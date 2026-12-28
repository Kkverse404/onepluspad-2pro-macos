// SPDX-License-Identifier: BSD-2-Clause-Patent
// Notification-driven hall watcher for ErhaiKeyboard's 0=closed, 1=open property.
#ifndef SM8750_KEYBOARD_HALL_H
#define SM8750_KEYBOARD_HALL_H

#include <IOKit/IOMessage.h>
#include <IOKit/IONotifier.h>
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSNumber.h>
#include <Sm8750BoardServices.h>
#include <string.h>

namespace sm8750touch {

constexpr const char *kKeyboardHallKey = "erhai-keyboard-hall";

inline int readKeyboardHall(IOService *service)
{
    if (service == nullptr) return -1;
    OSObject *object = service->copyProperty(kKeyboardHallKey);
    int hall = -1;
    if (OSNumber *number = OSDynamicCast(OSNumber, object)) {
        const uint32_t value = number->unsigned32BitValue();
        hall = value <= 1 ? int(value) : -1;
    }
    OSSafeReleaseNULL(object);
    return hall;
}

class HallWatch {
public:
    using ChangeFn = void (*)(void *context, int hall);

    bool start(ChangeFn fn, void *context)
    {
        if (lock_ != nullptr) return true;
        callback_ = fn;
        context_ = context;
        lock_ = IOLockAlloc();
        if (lock_ == nullptr) return false;
        __atomic_store_n(&stopped_, 0u, __ATOMIC_RELEASE);
        OSDictionary *matching = IOService::nameMatching(SM8750_KEYBOARD_SERVICE);
        if (matching == nullptr) {
            IOLockFree(lock_);
            lock_ = nullptr;
            callback_ = nullptr;
            context_ = nullptr;
            return false;
        }
        notifier_ = IOService::addMatchingNotification(gIOFirstPublishNotification, matching,
                                                       &HallWatch::published, this, nullptr);
        matching->release();
        if (notifier_ == nullptr) {
            stop();
            return false;
        }
        return true;
    }

    void stop()
    {
        if (lock_ == nullptr) return;
        IOLockLock(lock_);
        __atomic_store_n(&stopped_, 1u, __ATOMIC_RELEASE);
        IONotifier *notifier = notifier_;
        IONotifier *interest = interest_;
        IOService *provider = provider_;
        notifier_ = nullptr;
        interest_ = nullptr;
        provider_ = nullptr;
        ++generation_;
        IOLockUnlock(lock_);

        if (notifier != nullptr) notifier->remove();
        if (interest != nullptr) interest->remove();

        IOLockLock(lock_);
        while (__atomic_load_n(&callbacks_, __ATOMIC_ACQUIRE) != 0)
            IOLockSleep(lock_, const_cast<uint32_t *>(&callbacks_), THREAD_UNINT);
        callback_ = nullptr;
        context_ = nullptr;
        __atomic_store_n(&hall_, 1, __ATOMIC_RELEASE);
        IOLockUnlock(lock_);
        OSSafeReleaseNULL(provider);
        IOLock *lock = lock_;
        lock_ = nullptr;
        IOLockFree(lock);
    }

    int hall() const { return __atomic_load_n(&hall_, __ATOMIC_ACQUIRE); }
    bool closed() const { return hall() == 0; }

private:
    static bool published(void *target, void *, IOService *service, IONotifier *)
    {
        auto *self = static_cast<HallWatch *>(target);
        if (!self->beginCallback()) return true;
        self->adopt(service);
        self->endCallback();
        return true;
    }

    static IOReturn interest(void *target, void *, UInt32 type, IOService *provider, void *arg, vm_size_t)
    {
        auto *self = static_cast<HallWatch *>(target);
        if (!self->beginCallback()) return kIOReturnSuccess;
        if (type == kIOMessageServiceIsTerminated) {
            self->detach(provider);
            self->endCallback();
            return kIOReturnSuccess;
        }
        if (type != kIOMessageServicePropertyChange) {
            self->endCallback();
            return kIOReturnUnsupported;
        }
        const char *name = static_cast<const char *>(arg);
        if (name != nullptr && strcmp(name, kKeyboardHallKey) != 0) {
            self->endCallback();
            return kIOReturnSuccess;
        }

        IOLockLock(self->lock_);
        const uint32_t generation = self->generation_;
        const bool current = __atomic_load_n(&self->stopped_, __ATOMIC_ACQUIRE) == 0 && self->provider_ == provider;
        IOLockUnlock(self->lock_);
        if (!current) {
            self->endCallback();
            return kIOReturnSuccess;
        }

        const int hall = readKeyboardHall(provider);
        self->publishIfCurrent(provider, generation, hall);
        self->endCallback();
        return kIOReturnSuccess;
    }

    bool beginCallback()
    {
        IOLockLock(lock_);
        const bool active = __atomic_load_n(&stopped_, __ATOMIC_ACQUIRE) == 0;
        if (active) __atomic_add_fetch(&callbacks_, 1u, __ATOMIC_ACQ_REL);
        IOLockUnlock(lock_);
        return active;
    }

    void endCallback()
    {
        IOLockLock(lock_);
        if (__atomic_fetch_sub(&callbacks_, 1u, __ATOMIC_ACQ_REL) == 1)
            IOLockWakeup(lock_, const_cast<uint32_t *>(&callbacks_), false);
        IOLockUnlock(lock_);
    }

    void waitForOtherCallbacks()
    {
        IOLockLock(lock_);
        while (__atomic_load_n(&callbacks_, __ATOMIC_ACQUIRE) > 1)
            IOLockSleep(lock_, const_cast<uint32_t *>(&callbacks_), THREAD_UNINT);
        IOLockUnlock(lock_);
    }

    void adopt(IOService *service)
    {
        if (service == nullptr) return;
        service->retain();

        IOLockLock(lock_);
        if (__atomic_load_n(&stopped_, __ATOMIC_ACQUIRE) != 0 || provider_ == service) {
            IOLockUnlock(lock_);
            service->release();
            return;
        }
        IOService *oldProvider = provider_;
        IONotifier *oldInterest = interest_;
        provider_ = service;
        interest_ = service->registerInterest(gIOGeneralInterest, &HallWatch::interest, this, service);
        const uint32_t generation = ++generation_;
        IOLockUnlock(lock_);

        if (oldInterest != nullptr) oldInterest->remove();
        if (oldProvider != nullptr) {
            waitForOtherCallbacks();
            OSSafeReleaseNULL(oldProvider);
        }
        publishIfCurrent(service, generation, readKeyboardHall(service));
    }

    void publishIfCurrent(IOService *service, uint32_t generation, int hall)
    {
        IOLockLock(lock_);
        const bool current = __atomic_load_n(&stopped_, __ATOMIC_ACQUIRE) == 0 &&
                             provider_ == service && generation_ == generation;
        IOLockUnlock(lock_);
        if (!current) return;

        const int value = hall == 0 ? 0 : 1;
        const int before = __atomic_exchange_n(&hall_, value, __ATOMIC_ACQ_REL);
        if (before == value) return;
        ChangeFn fn;
        void *context;
        IOLockLock(lock_);
        fn = callback_;
        context = context_;
        IOLockUnlock(lock_);
        if (fn != nullptr && __atomic_load_n(&stopped_, __ATOMIC_ACQUIRE) == 0) fn(context, value);
    }

    void detach(IOService *service)
    {
        IOLockLock(lock_);
        if (__atomic_load_n(&stopped_, __ATOMIC_ACQUIRE) != 0 || provider_ != service) {
            IOLockUnlock(lock_);
            return;
        }
        IOService *oldProvider = provider_;
        IONotifier *oldInterest = interest_;
        provider_ = nullptr;
        interest_ = nullptr;
        ++generation_;
        IOLockUnlock(lock_);

        if (oldInterest != nullptr) oldInterest->remove();
        if (oldProvider != nullptr) {
            waitForOtherCallbacks();
            OSSafeReleaseNULL(oldProvider);
        }
        const int before = __atomic_exchange_n(&hall_, 1, __ATOMIC_ACQ_REL);
        if (before == 0) {
            IOLockLock(lock_);
            ChangeFn fn = callback_;
            void *context = context_;
            const bool active = __atomic_load_n(&stopped_, __ATOMIC_ACQUIRE) == 0;
            IOLockUnlock(lock_);
            if (active && fn != nullptr) fn(context, 1);
        }
    }

    IOLock *lock_ = nullptr;
    IONotifier *notifier_ = nullptr;
    IONotifier *interest_ = nullptr;
    IOService *provider_ = nullptr;
    ChangeFn callback_ = nullptr;
    void *context_ = nullptr;
    uint32_t generation_ = 0;
    volatile uint32_t stopped_ = 0;
    volatile uint32_t callbacks_ = 0;
    volatile int hall_ = 1;
};

}  // namespace sm8750touch

#endif
