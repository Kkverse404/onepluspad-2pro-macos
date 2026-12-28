// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for the keyboard hall service watcher.
#include "Sm8750KeyboardHall.h"
#include <assert.h>
#include <cstdio>

namespace {
struct Harness {
    sm8750touch::HallWatch watch{};
    int changes = 0;
    int lastHall = 1;
    static void onHall(void *ctx, int hall) {
        auto *h = static_cast<Harness *>(ctx);
        ++h->changes;
        h->lastHall = hall;
    }
};
IOService *keyboard(int hall, bool publish)
{
    auto *service = new IOService(SM8750_KEYBOARD_SERVICE);
    if (hall >= 0) service->setProp("erhai-keyboard-hall", new OSNumber(uint32_t(hall)));
    if (publish) host_iokit::publishService(service);
    return service;
}
void testAlreadyPublishedAndFiltering()
{
    host_iokit::reset();
    auto *kb = keyboard(0, true);
    Harness h;
    assert(h.watch.start(&Harness::onHall, &h));
    assert(h.watch.hall() == 0 && h.watch.closed());
    assert(h.changes == 1 && h.lastHall == 0);
    const int changes = h.changes;
    kb->messagePropertyChange("other");
    assert(h.changes == changes);
    kb->setProp("erhai-keyboard-hall", new OSNumber(1));
    kb->messagePropertyChange("erhai-keyboard-hall");
    assert(h.watch.hall() == 1 && !h.watch.closed() && h.changes == changes + 1);
    kb->messagePropertyChange("erhai-keyboard-attached");
    assert(h.changes == changes + 1);
    h.watch.stop();
    assert(kb->interestCount() == 0);
    kb->release();
    assert(host_iokit::liveLocks == 0 && host_iokit::liveNotifiers == 0 && host_iokit::liveObjects == 0);
}
void testLatePublishUnknownAndTermination()
{
    host_iokit::reset();
    Harness h;
    assert(h.watch.start(&Harness::onHall, &h));
    assert(h.watch.hall() == 1 && h.changes == 0);
    auto *kb = keyboard(-1, true);
    assert(h.watch.hall() == 1 && h.changes == 0);
    kb->messagePropertyChange("erhai-keyboard-hall");
    assert(h.changes == 0);
    kb->message(kIOMessageServiceIsTerminated, nullptr);
    assert(h.watch.hall() == 1 && !h.watch.closed() && h.changes == 0);
    assert(kb->interestCount() == 0);
    h.watch.stop();
    kb->release();
    assert(host_iokit::liveLocks == 0 && host_iokit::liveNotifiers == 0 && host_iokit::liveObjects == 0);
}
void testProviderReplacementAndStop()
{
    host_iokit::reset();
    auto *first = keyboard(0, true);
    Harness h;
    assert(h.watch.start(&Harness::onHall, &h));
    assert(h.watch.hall() == 0 && h.changes == 1);
    auto *second = keyboard(1, true);
    assert(h.watch.hall() == 1 && h.changes == 2);
    assert(first->interestCount() == 0 && first->retainCount() == 1);
    assert(second->interestCount() == 1 && second->retainCount() == 2);
    h.watch.stop();
    assert(second->interestCount() == 0);
    first->release();
    second->release();
    assert(host_iokit::liveLocks == 0 && host_iokit::liveNotifiers == 0 && host_iokit::liveObjects == 0);
}
}
int main()
{
    testAlreadyPublishedAndFiltering();
    testLatePublishUnknownAndTermination();
    testProviderReplacementAndStop();
    std::printf("PASS keyboard hall watch host\n");
    return 0;
}
