// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../PenChargerWatch.h"
#include "../PenSession.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <unordered_map>

struct FakeHandles {
    std::unordered_map<uint32_t, int> refs;
    uint32_t nextInterest = 0;
    bool interestOk = true;

    void retain(uint32_t handle) {
        if (handle) ++refs[handle];
    }

    void release(uint32_t handle) {
        if (!handle) return;
        auto it = refs.find(handle);
        assert(it != refs.end() && it->second > 0);
        if (--it->second == 0) refs.erase(it);
    }

    void apply(const PenChargerWatchAction &action) {
        release(action.releaseInterest);
        release(action.releaseCharger);
        release(action.releaseExtra);
    }

    static bool addInterest(uint32_t service, uint32_t *out, void *ctx) {
        (void)service;
        auto *self = static_cast<FakeHandles *>(ctx);
        *out = self->nextInterest;
        self->retain(*out);
        return self->interestOk;
    }
};

static PenChargerWatchAction doMatch(PenChargerWatch &watch,
                                     FakeHandles &handles,
                                     uint32_t service,
                                     uint32_t interest,
                                     bool ok = true) {
    handles.retain(service);
    handles.nextInterest = interest;
    handles.interestOk = ok;
    const PenChargerWatchAction action = penChargerWatchMatch(&watch, service, FakeHandles::addInterest, &handles);
    handles.apply(action);
    return action;
}

static PenChargerWatchAction doMessage(PenChargerWatch &watch,
                                       FakeHandles &handles,
                                       uint32_t service,
                                       PenChargerWatchEvent event) {
    const PenChargerWatchAction action = penChargerWatchMessage(&watch, service, event);
    handles.apply(action);
    return action;
}

int main() {
    PenChargerWatch watch = {};
    FakeHandles handles;

    // Startup before ErhaiPenCharger publishes: handle stays 0 and messages are ignored.
    auto a = doMatch(watch, handles, 0, 0);
    assert(watch.charger == 0 && watch.interest == 0 && !a.refresh && handles.refs.empty());
    a = doMessage(watch, handles, 10, PenChargerWatchEventPropertyChange);
    assert(!a.refresh && handles.refs.empty());

    // Interest registration failure releases the matched service so it never wedges unwatched.
    a = doMatch(watch, handles, 10, 110, false);
    assert(!a.refresh && a.releaseExtra == 10 && a.releaseInterest == 110);
    assert(watch.charger == 0 && watch.interest == 0 && handles.refs.empty());

    a = doMatch(watch, handles, 11, 0, true);
    assert(!a.refresh && a.releaseExtra == 11 && watch.charger == 0 && watch.interest == 0 && handles.refs.empty());

    // Late ErhaiPenCharger match subscribes to interest and refreshes dock/session state.
    PenSession session = {};
    penLinked(&session, 3);
    assert(!session.docked && penInUse(&session, penScanType(session.docked, -1, session.type)));

    a = doMatch(watch, handles, 20, 220, true);
    assert(a.refresh && watch.charger == 20 && watch.interest == 220);
    penDock(&session, true);
    assert(session.docked && !penInUse(&session, penScanType(session.docked, -1, session.type)));

    // Property change refreshes; unrelated messages and non-active services do not.
    a = doMessage(watch, handles, 20, PenChargerWatchEventPropertyChange);
    assert(a.refresh && watch.charger == 20 && watch.interest == 220);
    penDock(&session, false);
    assert(!session.docked && penInUse(&session, penScanType(session.docked, -1, session.type)));

    a = doMessage(watch, handles, 20, PenChargerWatchEventIgnored);
    assert(!a.refresh && watch.charger == 20 && watch.interest == 220);
    a = doMessage(watch, handles, 99, PenChargerWatchEventPropertyChange);
    assert(!a.refresh && watch.charger == 20 && watch.interest == 220);

    // Extra matches while already watching release only the incoming handle (matching erhai-osk.m).
    a = doMatch(watch, handles, 21, 221, true);
    assert(!a.refresh && a.releaseExtra == 21);
    assert(watch.charger == 20 && watch.interest == 220 && handles.refs.size() == 2);

    // Active termination releases both handles, zeroes state, and triggers dock refresh.
    penDock(&session, true);
    a = doMessage(watch, handles, 20, PenChargerWatchEventTerminated);
    assert(a.refresh && a.releaseInterest == 220 && a.releaseCharger == 20);
    assert(watch.charger == 0 && watch.interest == 0 && handles.refs.empty());
    penDock(&session, false);
    assert(!session.docked);

    // Re-publication after termination attaches cleanly again and terminates with zero leaks.
    a = doMatch(watch, handles, 30, 330, true);
    assert(a.refresh && watch.charger == 30 && watch.interest == 330);
    a = doMessage(watch, handles, 30, PenChargerWatchEventTerminated);
    assert(a.refresh && a.releaseInterest == 330 && a.releaseCharger == 30);
    assert(watch.charger == 0 && watch.interest == 0 && handles.refs.empty());

    std::puts("pen charger watch PASS");
    return 0;
}
