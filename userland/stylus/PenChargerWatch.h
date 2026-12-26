// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Tracks ErhaiPenCharger across late publication and termination using Mach port handles
// (<IOKit/IOTypes.h>: io_object_t/io_service_t are mach_port_t with IO_OBJECT_NULL == 0; <mach/port.h>: uint32_t).
typedef struct {
    uint32_t charger;
    uint32_t interest;
} PenChargerWatch;

typedef struct {
    uint32_t releaseInterest;
    uint32_t releaseCharger;
    uint32_t releaseExtra;
    bool refresh;
} PenChargerWatchAction;

typedef enum {
    PenChargerWatchEventIgnored,
    PenChargerWatchEventPropertyChange,
    PenChargerWatchEventTerminated,
} PenChargerWatchEvent;

typedef bool (*PenChargerAddInterestFn)(uint32_t service, uint32_t *interest, void *ctx);

// Claim SERVICE while idle and subscribe to interest notifications; release SERVICE if already watching
// or if interest registration fails (an unwatched service never gets kIOMessageServiceIsTerminated).
static inline PenChargerWatchAction penChargerWatchMatch(PenChargerWatch *watch,
                                                         uint32_t service,
                                                         PenChargerAddInterestFn addInterest,
                                                         void *ctx) {
    PenChargerWatchAction action = {0, 0, 0, false};
    if (!service) return action;
    if (watch->charger) {
        action.releaseExtra = service;
        return action;
    }
    uint32_t interest = 0;
    if (!addInterest || !addInterest(service, &interest, ctx) || !interest) {
        action.releaseInterest = interest;
        action.releaseExtra = service;
        return action;
    }
    watch->charger = service;
    watch->interest = interest;
    action.refresh = true;
    return action;
}

static inline PenChargerWatchAction penChargerWatchMessage(PenChargerWatch *watch,
                                                           uint32_t service,
                                                           PenChargerWatchEvent event) {
    PenChargerWatchAction action = {0, 0, 0, false};
    if (!service || service != watch->charger) return action;
    if (event == PenChargerWatchEventTerminated) {
        action.releaseInterest = watch->interest;
        action.releaseCharger = watch->charger;
        watch->charger = 0;
        watch->interest = 0;
        action.refresh = true;
    } else if (event == PenChargerWatchEventPropertyChange) {
        action.refresh = true;
    }
    return action;
}

#ifdef __cplusplus
}
#endif
