// SPDX-License-Identifier: BSD-2-Clause-Patent
// Uses the pinned upstream A830PowerFakes.h register/scheduler model.
#include "A830PowerFakes.h"
#include "erhai/ErhaiGpuInputs.h"
#include "A830Idle.h"
#include "A830Suspend.h"
#include "Adreno830OppMax.h"
#include "../../thermal/ThermalEnvelope.h"

static const Adreno830Level bins[][16] = {SM8750_GPU_BIN0_LEVELS, SM8750_GPU_BIN1_LEVELS,
    SM8750_GPU_BIN2_LEVELS, SM8750_GPU_BIN3_LEVELS, SM8750_GPU_BIN4_LEVELS, SM8750_GPU_BIN5_LEVELS};
static const unsigned counts[] = {SM8750_GPU_BIN0_COUNT, SM8750_GPU_BIN1_COUNT, SM8750_GPU_BIN2_COUNT,
    SM8750_GPU_BIN3_COUNT, SM8750_GPU_BIN4_COUNT, SM8750_GPU_BIN5_COUNT};
static uint32_t temperature = 450;
static uint32_t tsens(void *, uint32_t) { return temperature | (1u << 21); }

static void initBin2(A830PowerState &power, A830Recovery &recovery, A830Dcvs &dcvs, A830DcvsConfig c)
{
    resetAll();
    gQueuePower=&power;
    CHECK(power.init(A830PowerConfig{},gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
    power.start(c.initialLevel,c.initialBus);
    static const A830DcvsTable table={bins[2],uint8_t(counts[2]),kDdr,12};
    static const Sm8750TsensIo sensors={nullptr,tsens};
    temperature=450;
    CHECK(dcvs.init(c,table,gIo,gPowerEnv,gDcvsOps,&power,&recovery,&sensors)==kIOReturnSuccess);
    CHECK(dcvs.start()==kIOReturnSuccess);
}

static void testDeadlineBoost()
{
    constexpr uint64_t Ms=1000000ull;
    A830DcvsConfig c;
    c.acd=true;c.sustainKhz=0;c.initialLevel=2;c.initialBus=2;c.wakeBoostKhz=0;
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    initBin2(power,recovery,dcvs,c);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==2 && dcvs.bus()==2);

    // 1. Fence retires before deadline - 3 ms: no boost.
    gOps.lastSubmitted=10;gOps.retired=9;
    dcvs.noteSubmit();
    dcvs.noteFenceDeadline(10,gEnv.now+8*Ms);
    uint64_t next=dcvs.serviceTick(gEnv.now);
    CHECK(next==gEnv.now+5*Ms);
    CHECK(dcvs.level()==2 && dcvs.stats().deadlineBoosts==0);
    gOps.retired=10;
    gEnv.now+=5*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==2 && dcvs.bus()==2 && dcvs.stats().deadlineBoosts==0);

    // 2. Fence still unretired at deadline - 3 ms: clock doubles (222 -> 525 MHz, level 6) and bus follows busOf(level) (4).
    gOps.lastSubmitted=11;gOps.retired=10;
    dcvs.noteSubmit();
    const uint64_t startNs=gEnv.now;
    dcvs.noteFenceDeadline(11,startNs+8*Ms);
    next=dcvs.serviceTick(gEnv.now);
    CHECK(next==startNs+5*Ms);
    CHECK(dcvs.level()==2);
    gEnv.now=startNs+5*Ms;
    next=dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1);
    CHECK(dcvs.level()==6 && dcvs.khz(dcvs.level())==525000);
    CHECK(dcvs.bus()==dcvs.busOf(6) && dcvs.bus()==bins[2][5].bus && dcvs.bus()==4);

    // 3. Consecutive confirmed missed deadlines while boosted double again (525 -> 1050 MHz, level 13, bus 11),
    //    then clamp at ceiling (1100 MHz): advance past prior fence's deadlineNs while it is still unretired.
    gEnv.now=startNs+8*Ms;
    gOps.lastSubmitted=12;
    dcvs.noteSubmit();
    dcvs.noteFenceDeadline(12,gEnv.now+2*Ms);   // prior fence 11 missed at startNs+8 ms; fence 12 inside 3 ms lead
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==2);
    CHECK(dcvs.level()==13 && dcvs.khz(dcvs.level())==1050000 && dcvs.bus()==11);
    gEnv.now=startNs+10*Ms;
    gOps.lastSubmitted=13;gOps.retired=11;
    dcvs.noteFenceDeadline(13,gEnv.now+1*Ms);   // prior fence 12 still unretired past startNs+10 ms
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==14 && dcvs.khz(dcvs.level())==1100000 && dcvs.bus()==11);

    // 4. After 50 ms hold, boost hands back to normal DCVS (both clock and bus return to policy/busOf).
    gOps.retired=13;
    gEnv.now+=50*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(!dcvs.deadlineBoostActive(gEnv.now));
    CHECK(dcvs.level()==dcvs.policyLevel() && dcvs.bus()==dcvs.busOf(dcvs.level()));

    // 5. Pipelined two fences: earlier retires before trigger, later still fires at its own trigger.
    initBin2(power,recovery,dcvs,c);
    dcvs.serviceTick(gEnv.now);
    gOps.lastSubmitted=21;gOps.retired=19;
    dcvs.noteSubmit();
    const uint64_t t0=gEnv.now;
    dcvs.noteFenceDeadline(20,t0+7*Ms);   // trigger t0+4 ms
    dcvs.noteFenceDeadline(21,t0+15*Ms);  // trigger t0+12 ms
    next=dcvs.serviceTick(t0);
    CHECK(next==t0+4*Ms);
    gOps.retired=20;
    gEnv.now=t0+4*Ms;
    next=dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==0 && dcvs.level()==2 && next==t0+12*Ms);
    gEnv.now=t0+12*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.level()==6 && dcvs.bus()==4);

    // 6. 32-bit wrap-around fence comparison.
    initBin2(power,recovery,dcvs,c);
    dcvs.serviceTick(gEnv.now);
    gOps.lastSubmitted=0xffffffffu;gOps.retired=0xfffffffeu;
    dcvs.noteFenceDeadline(0xffffffffu,gEnv.now+2*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.level()==6);
    gOps.retired=0u;
    gEnv.now+=50*Ms;
    dcvs.serviceTick(gEnv.now);
    dcvs.noteFenceDeadline(0xffffffffu,gEnv.now+1*Ms);  // already retired across wrap
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1);

    // 7. Runtime toggle (machdep.sm8750_gpu_deadline_boost): 0 cancels active boost at once and blocks new deadlines.
    initBin2(power,recovery,dcvs,c);
    dcvs.serviceTick(gEnv.now);
    gOps.lastSubmitted=2;gOps.retired=1;
    dcvs.noteFenceDeadline(2,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.deadlineBoostActive(gEnv.now) && dcvs.level()==6 && dcvs.bus()==4);
    CHECK(adreno830_dcvs_deadline_boost_enabled()==1);
    adreno830_dcvs_set_deadline_boost(0);
    CHECK(adreno830_dcvs_deadline_boost_enabled()==0);
    dcvs.serviceTick(gEnv.now);
    CHECK(!dcvs.deadlineBoostActive(gEnv.now) && dcvs.level()==dcvs.policyLevel() && dcvs.bus()==dcvs.busOf(dcvs.level()));
    const uint32_t boostsBefore=dcvs.stats().deadlineBoosts;
    adreno830_dcvs_fence_deadline(2,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==boostsBefore && !dcvs.deadlineBoostActive(gEnv.now));
    adreno830_dcvs_set_deadline_boost(1);
    CHECK(adreno830_dcvs_deadline_boost_enabled()==1);

    // 8. The external ceiling (the thermal control's) still caps the deadline boost.
    adreno830_dcvs_set_ceiling(160000);
    gEnv.now+=16*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.ceiling()==1 && dcvs.level()==1);
    gOps.lastSubmitted=3;gOps.retired=2;
    dcvs.noteFenceDeadline(3,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==1);
    adreno830_dcvs_set_ceiling(0);

    // 9. Transient non-input wakeBoost (342 MHz / 50 ms) must not ratchet on the first missed deadline
    //    even while wakeBoost is already active (level_ == 342 MHz): doubles policy floor 160 -> 342 MHz
    //    rather than doubling active wakeBoost 342 -> 734 MHz, while a second consecutive miss still escalates.
    A830DcvsConfig wc;
    wc.acd=true;wc.sustainKhz=0;wc.initialLevel=1;wc.initialBus=2;
    wc.wakeBoostKhz=342000;wc.wakeBoostMs=50;wc.touchBoostKhz=734000;wc.touchHoldMs=300;
    initBin2(power,recovery,dcvs,wc);
    for(unsigned i=0;i<10;++i) {
        gEnv.now+=16*Ms;
        dcvs.serviceTick(gEnv.now);
    }
    CHECK(dcvs.level()==1 && dcvs.policyLevel()==1);
    // Establish active wakeBoost FIRST (steer() sets wakeUntil_ and votes 342 MHz), then trigger a deadline
    // inside the 50 ms wakeBoost window so pre-fix max8(level_, wanted(now)) would ratchet 342 -> 734 MHz.
    gOps.lastSubmitted=40;gOps.retired=39;
    dcvs.noteSubmit();
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().wakeBoosts==1 && dcvs.khz(dcvs.level())==342000);
    gEnv.now+=5*Ms;
    dcvs.noteFenceDeadline(40,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1);
    CHECK(dcvs.khz(dcvs.level())==342000);   // 2x floor (160 -> 342 MHz), not ratcheted above wakeBoost
    gEnv.now+=1*Ms;   // advance past fence 40's deadlineNs while fence 40 is still unretired
    gOps.lastSubmitted=41;
    dcvs.noteFenceDeadline(41,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==2 && dcvs.khz(dcvs.level())==734000);   // consecutive confirmed miss still escalates

    // 10. Interactive touchBoost (734 MHz) and explicit requestBoost (734 MHz): speculative 3 ms pre-VSync trigger
    //     caps at touchBoostKhz (734 MHz, g9) + nominal bus 8, while a confirmed miss (now >= deadlineNs) keeps them
    //     in baseLevel and immediately escalates to ceiling (1100 MHz, g14) + bus 11.
    initBin2(power,recovery,dcvs,wc);
    for(unsigned i=0;i<10;++i) {
        gEnv.now+=16*Ms;
        dcvs.serviceTick(gEnv.now);
    }
    CHECK(dcvs.level()==1 && dcvs.policyLevel()==1);
    sm8750_gpu_input_boost();
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==734000 && dcvs.bus()==8);
    gOps.lastSubmitted=50;gOps.retired=49;
    const uint64_t d50=gEnv.now+1*Ms;
    dcvs.noteFenceDeadline(50,d50);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.khz(dcvs.level())==734000 && dcvs.bus()==8);
    // Still unretired at now == deadlineNs: confirmed miss immediately escalates to 1100 MHz + bus 11.
    gEnv.now=d50;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==2 && dcvs.khz(dcvs.level())==1100000 && dcvs.bus()==11);

    initBin2(power,recovery,dcvs,wc);
    for(unsigned i=0;i<10;++i) {
        gEnv.now+=16*Ms;
        dcvs.serviceTick(gEnv.now);
    }
    dcvs.requestBoost(734000,300);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==734000 && dcvs.bus()==8);
    gOps.lastSubmitted=60;gOps.retired=59;
    dcvs.noteFenceDeadline(60,gEnv.now);   // confirmed miss (now >= deadlineNs)
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.khz(dcvs.level())==1100000 && dcvs.bus()==11);
}

static void testDeadlineBoostCoalesceAndVerify()
{
    constexpr uint64_t Ms=1000000ull;

    // 1. Same-VSync coalescing (Linux msm_fence.c:142-158): two unretired fences targeting the same deadlineNs
    //    inside the 3 ms lead trigger only 1 boost (no 222 -> 525 -> 1050 MHz double-ratchet inside 1 VSync).
    {
        A830DcvsConfig c;
        c.acd=true;c.sustainKhz=0;c.initialLevel=2;c.initialBus=2;c.wakeBoostMs=0;
        A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
        initBin2(power,recovery,dcvs,c);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.level()==2 && dcvs.khz(dcvs.level())==222000);

        const uint64_t vsyncDeadline=gEnv.now+8*Ms;
        gOps.lastSubmitted=10;gOps.retired=9;
        dcvs.noteSubmit();
        dcvs.noteFenceDeadline(10,vsyncDeadline);
        gEnv.now=vsyncDeadline-2*Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.level()==6 && dcvs.khz(dcvs.level())==525000);

        // Second unretired fence on the same VSync deadline arrives 500 us later: must coalesce, not double to 1050 MHz.
        gOps.lastSubmitted=11;
        dcvs.noteSubmit();
        gEnv.now+=500000ull;
        dcvs.noteFenceDeadline(11,vsyncDeadline);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.level()==6 && dcvs.khz(dcvs.level())==525000);

        // Only the first fence retired. The second still needs a confirmed-miss boost at VSync.
        gOps.retired=10;
        gEnv.now=vsyncDeadline;
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==2 && dcvs.level()==13);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==2);

        // The earlier fence can retire before the display announces another one for this VSync.
        for(bool onTime:{false,true}) {
            initBin2(power,recovery,dcvs,c);
            dcvs.serviceTick(gEnv.now);
            const uint64_t deadline=gEnv.now+8*Ms;
            gOps.retired=9;gOps.lastSubmitted=10;
            dcvs.noteFenceDeadline(10,deadline);
            gEnv.now=deadline-2*Ms;
            CHECK(dcvs.serviceTick(gEnv.now)==deadline);
            gOps.retired=10;
            dcvs.serviceTick(gEnv.now);
            gOps.lastSubmitted=11;
            dcvs.noteFenceDeadline(11,deadline);
            gEnv.now=deadline-Ms;
            CHECK(dcvs.serviceTick(gEnv.now)==deadline);
            CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.level()==6);
            if(onTime)gOps.retired=11;
            gEnv.now=deadline;
            dcvs.serviceTick(gEnv.now);
            CHECK(dcvs.stats().deadlineBoosts==(onTime?1u:2u));
            CHECK(dcvs.level()==(onTime?6:13));
        }

        // Inbox order can differ from ring order, including across the reserved zero fence.
        initBin2(power,recovery,dcvs,c);
        dcvs.serviceTick(gEnv.now);
        gOps.retired=0xfffffffeu;gOps.lastSubmitted=1;
        const uint64_t wrapDeadline=gEnv.now+2*Ms;
        dcvs.noteFenceDeadline(1,wrapDeadline);
        dcvs.noteFenceDeadline(0xffffffffu,wrapDeadline);
        CHECK(dcvs.serviceTick(gEnv.now)==wrapDeadline);
        CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.level()==6);
        gOps.retired=0xffffffffu;
        gEnv.now=wrapDeadline;
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==2 && dcvs.level()==13);

        // The tick confirming a miss may also drain the second notification for that deadline.
        initBin2(power,recovery,dcvs,c);
        dcvs.serviceTick(gEnv.now);
        gOps.retired=9;gOps.lastSubmitted=10;
        const uint64_t due=gEnv.now+2*Ms;
        dcvs.noteFenceDeadline(10,due);
        CHECK(dcvs.serviceTick(gEnv.now)==due);
        gOps.lastSubmitted=11;
        dcvs.noteFenceDeadline(11,due);
        gEnv.now=due;
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==2 && dcvs.level()==13);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==2);

        // Two frames in the lead window still need separate checks at their own deadlines.
        initBin2(power,recovery,dcvs,c);
        dcvs.serviceTick(gEnv.now);
        gOps.retired=9;gOps.lastSubmitted=11;
        const uint64_t first=gEnv.now+Ms;
        const uint64_t later=gEnv.now+2*Ms;
        dcvs.noteFenceDeadline(11,later);
        dcvs.noteFenceDeadline(10,first);
        CHECK(dcvs.serviceTick(gEnv.now)==first);
        CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.level()==6);
        gEnv.now=first;
        CHECK(dcvs.serviceTick(gEnv.now)==later);
        CHECK(dcvs.stats().deadlineBoosts==2 && dcvs.level()==13);
        gOps.retired=11;
        gEnv.now=later;
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==2);

        // An on-time follow-up must not erase the real miss from this hold.
        gEnv.now=first+50*Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(!dcvs.deadlineBoostActive(gEnv.now));
        gOps.lastSubmitted=12;
        dcvs.noteFenceDeadline(12,gEnv.now+2*Ms);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==3 && dcvs.deadlineBoostActive(gEnv.now));

        // A miss in this tick must not mark the next frame as already checked.
        initBin2(power,recovery,dcvs,c);
        dcvs.serviceTick(gEnv.now);
        gOps.retired=9;gOps.lastSubmitted=11;
        const uint64_t followUp=gEnv.now+2*Ms;
        dcvs.noteFenceDeadline(10,gEnv.now);
        dcvs.noteFenceDeadline(11,followUp);
        CHECK(dcvs.serviceTick(gEnv.now)==followUp);
        CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.level()==6);
        gOps.retired=10;
        gEnv.now=followUp;
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==2 && dcvs.level()==13);
        dcvs.noteFenceDeadline(11,followUp);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==2);
    }

    // 2. Mid-window mixed-clock attribution + continuous light 120 Hz stream reproducer:
    //    2a. With 6 ms busy before the vote and 1 ms during it, 2.5 ms after the ACK lands
    //        exactly at g6 demand: (7*525 + 2.5*1050) / (16*0.75) = 525 MHz. Another 100 us needs g7.
    for(unsigned tailUs:{2500u,2600u}) {
        A830DcvsConfig c;
        c.acd=true;c.sustainKhz=0;c.initialLevel=6;c.initialBus=4;c.wakeBoostMs=0;c.touchBoostKhz=734000;
        A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
        initBin2(power,recovery,dcvs,c);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.policyLevel()==6 && dcvs.level()==6 && dcvs.khz(dcvs.level())==525000);

        gEnv.now+=7*Ms;
        gHw.busyTicks+=uint64_t(A830_XO_HZ)*6000/1000000ull;
        dcvs.noteSubmit();
        dcvs.requestBoost(1050000,50);
        gOps.during=[](const std::string &name) {
            if(name=="perfVote") {
                gEnv.now+=Ms;
                gHw.busyTicks+=A830_XO_HZ/1000;
            }
        };
        dcvs.serviceTick(gEnv.now);
        gOps.during={};
        CHECK(dcvs.level()==13 && dcvs.khz(dcvs.level())==1050000);

        gEnv.now+=8*Ms;
        gHw.busyTicks+=uint64_t(A830_XO_HZ)*tailUs/1000000ull;
        dcvs.noteSubmit();
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.policyLevel()==(tailUs==2500?6:7));
    }

    //    2b. Continuous light 120 Hz stream with real pre-boost busyTicks before the mid-window jump: 60 frames at 8 ms
    //        cadence, ~330 MHz work per frame, armed 2.8 ms before deadline and retiring 1.3 ms before deadline.
    //        Post-fix never hits g13/g14, never suffers a phantom policy_ bump, exits after 1 validation hold,
    //        and settles at policy_ (525 MHz, bus 4) with deadlineBoosts == 1.
    {
        A830DcvsConfig c;
        c.acd=true;c.sustainKhz=0;c.initialLevel=6;c.initialBus=4;c.wakeBoostMs=0;c.touchBoostKhz=734000;
        A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
        initBin2(power,recovery,dcvs,c);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.level()==6 && dcvs.khz(dcvs.level())==525000);

        uint32_t seq=100;
        gOps.retired=seq;gOps.lastSubmitted=seq;
        unsigned g14Frames=0,g13Frames=0;
        for(unsigned frame=0;frame<60;++frame) {
            const uint64_t frameStart=gEnv.now;
            const uint64_t frameEnd=frameStart+8*Ms;
            // Real pre-boost work at current clock before swap/deadline trigger (75% of 330 MHz*8ms = 1980 MHz*ms).
            const uint32_t preKhz=dcvs.khz(dcvs.level());
            const uint64_t preWorkKhzUs=uint64_t(8000)*330000*3/4;
            const uint64_t preBusyUs=preWorkKhzUs/(preKhz?preKhz:160000);
            gHw.busyTicks+=uint64_t(A830_XO_HZ)*preBusyUs/1000000ull;

            // Submit & arm deadline 2.8 ms before frameEnd (inside 3 ms lead, matching WindowServer swap phase).
            gEnv.now=frameEnd-2800000ull;
            gOps.lastSubmitted=++seq;
            dcvs.noteSubmit();
            dcvs.noteFenceDeadline(seq,frameEnd);
            dcvs.serviceTick(gEnv.now);

            // Remaining 25% of frame work runs at post-boost clock; retires 1.3 ms before deadline.
            const uint32_t postKhz=dcvs.khz(dcvs.level());
            const uint64_t postWorkKhzUs=uint64_t(8000)*330000/4;
            const uint64_t postBusyUs=postWorkKhzUs/(postKhz?postKhz:160000);
            gHw.busyTicks+=uint64_t(A830_XO_HZ)*postBusyUs/1000000ull;
            gEnv.now=frameEnd-1300000ull;
            gOps.retired=seq;
            dcvs.serviceTick(gEnv.now);
            if(dcvs.level()==14)++g14Frames;
            if(dcvs.level()==13)++g13Frames;

            gEnv.now=frameEnd;
            dcvs.serviceTick(gEnv.now);
        }
        CHECK(g14Frames==0 && g13Frames==0);
        CHECK(dcvs.stats().deadlineBoosts==1);
        CHECK(!dcvs.deadlineBoostActive(gEnv.now));
        CHECK(dcvs.policyLevel()==6 && dcvs.level()==6 && dcvs.khz(dcvs.level())==525000 && dcvs.bus()==4);
    }

    // 3. Heavy ~600 MHz 120 Hz + confirmed-miss wake from !deadlinePreempt_:
    //    speculative boost caps at touchBoostKhz (734 MHz, g9), decide() climbs policy_ >= 832 MHz,
    //    steady 120 Hz converges without locking 1100 MHz, and a sudden real miss at now >= deadlineNs while
    //    !deadlinePreempt_ immediately boosts to 1100 MHz and restores 3 ms pre-VSync lead.
    {
        A830DcvsConfig c;
        c.acd=true;c.sustainKhz=0;c.initialLevel=6;c.initialBus=4;c.wakeBoostMs=0;c.touchBoostKhz=734000;
        A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
        initBin2(power,recovery,dcvs,c);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.policyLevel()==6 && dcvs.khz(dcvs.level())==525000);

        uint32_t seq=200;
        gOps.retired=seq;gOps.lastSubmitted=seq;
        bool sawSpecCap734=false;
        for(unsigned frame=0;frame<40;++frame) {
            const uint64_t frameEnd=gEnv.now+8*Ms;
            gEnv.now=frameEnd-2800000ull;
            gOps.lastSubmitted=++seq;
            dcvs.noteSubmit();
            dcvs.noteFenceDeadline(seq,frameEnd);
            dcvs.serviceTick(gEnv.now);
            if(frame==0) {
                CHECK(dcvs.khz(dcvs.level())==734000 && dcvs.bus()==8);
                sawSpecCap734=true;
            }
            const uint32_t curKhz=dcvs.khz(dcvs.level());
            uint64_t busyUs=uint64_t(8000)*600000/(curKhz?curKhz:160000);
            if(busyUs>7500)busyUs=7500;
            gHw.busyTicks+=uint64_t(A830_XO_HZ)*busyUs/1000000ull;
            gEnv.now=frameEnd-1000000ull;
            gOps.retired=seq;
            dcvs.serviceTick(gEnv.now);
            gEnv.now=frameEnd;
            dcvs.serviceTick(gEnv.now);
        }
        CHECK(sawSpecCap734);
        CHECK(dcvs.policyLevel()>=10 && dcvs.khz(dcvs.policyLevel())>=832000);
        CHECK(!dcvs.deadlineBoostActive(gEnv.now) && dcvs.level()==dcvs.policyLevel() && dcvs.level()<14);

        // Now !deadlinePreempt_: arm a frame 2.8 ms before deadline (must NOT speculatively fire yet), then let it
        // actually miss at now == deadlineNs -> immediately boosts to 1100 MHz (level 14) and restores lead!
        const uint32_t boostsBeforeMiss=dcvs.stats().deadlineBoosts;
        const uint64_t missDeadline=gEnv.now+8*Ms;
        gEnv.now=missDeadline-2800000ull;
        gOps.lastSubmitted=++seq;
        dcvs.noteSubmit();
        dcvs.noteFenceDeadline(seq,missDeadline);
        uint64_t next=dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==boostsBeforeMiss && !dcvs.deadlineBoostActive(gEnv.now));
        CHECK(next<=missDeadline);
        // Actual miss at missDeadline (fence still unretired).
        gEnv.now=missDeadline;
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==boostsBeforeMiss+1);
        CHECK(dcvs.deadlineBoostActive(gEnv.now) && dcvs.level()==14 && dcvs.khz(dcvs.level())==1100000);
        // Let fence retire and 50 ms hold expire: deadlinePreempt_ must remain restored (because the boost caught a real miss).
        gOps.retired=seq;
        gEnv.now+=50*Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(!dcvs.deadlineBoostActive(gEnv.now));
        // Next frame armed 2.8 ms before deadline fires immediately again (3 ms lead restored).
        const uint64_t afterDeadline=gEnv.now+2800000ull;
        gOps.lastSubmitted=++seq;
        dcvs.noteSubmit();
        dcvs.noteFenceDeadline(seq,afterDeadline);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==boostsBeforeMiss+2 && dcvs.deadlineBoostActive(gEnv.now));
    }

    // 4. Idle (64 ms) and new-touch (sm8750_gpu_input_boost) restoration of 3 ms pre-VSync lead while !deadlinePreempt_,
    //    without a second touch sample inside an active 300 ms hold re-enabling speculative thrashing.
    {
        auto reachSuppressed=[&](A830PowerState &power,A830Recovery &recovery,A830Dcvs &dcvs,uint32_t &seq) {
            A830DcvsConfig c;
            c.acd=true;c.sustainKhz=0;c.initialLevel=6;c.initialBus=4;c.wakeBoostMs=0;
            c.touchBoostKhz=734000;c.touchHoldMs=300;
            initBin2(power,recovery,dcvs,c);
            dcvs.serviceTick(gEnv.now);
            seq=300;gOps.retired=seq;gOps.lastSubmitted=seq;
            for(unsigned frame=0;frame<12;++frame) {
                const uint64_t frameEnd=gEnv.now+8*Ms;
                gEnv.now=frameEnd-2800000ull;
                gOps.lastSubmitted=++seq;
                dcvs.noteSubmit();
                dcvs.noteFenceDeadline(seq,frameEnd);
                dcvs.serviceTick(gEnv.now);
                const uint32_t curKhz=dcvs.khz(dcvs.level());
                const uint64_t busyUs=uint64_t(8000)*330000/(curKhz?curKhz:160000);
                gHw.busyTicks+=uint64_t(A830_XO_HZ)*busyUs/1000000ull;
                gEnv.now=frameEnd-1300000ull;
                gOps.retired=seq;
                dcvs.serviceTick(gEnv.now);
                gEnv.now=frameEnd;
                dcvs.serviceTick(gEnv.now);
            }
            CHECK(dcvs.stats().deadlineBoosts==1 && !dcvs.deadlineBoostActive(gEnv.now));
        };

        // 4a. Idle restoration: 64 ms quiet -> idle_ = true -> restores 3 ms pre-VSync trigger on next frame.
        {
            A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
            uint32_t seq=0;
            reachSuppressed(power,recovery,dcvs,seq);
            for(unsigned i=0;i<6;++i) {gEnv.now+=16*Ms;dcvs.serviceTick(gEnv.now);}
            CHECK(dcvs.isIdle());
            gOps.lastSubmitted=++seq;
            dcvs.noteSubmit();
            dcvs.noteFenceDeadline(seq,gEnv.now+2*Ms);
            dcvs.serviceTick(gEnv.now);
            CHECK(dcvs.stats().deadlineBoosts==2 && dcvs.deadlineBoostActive(gEnv.now));
        }

        // 4b. New-touch restoration vs mid-hold drag suppression:
        //     - A new touch burst (now >= touchUntil_) restores 3 ms lead;
        //     - Once that boost expires cleanly without a miss (!deadlinePreempt_), a second touch sample inside
        //       the same 300 ms touchHoldMs window does NOT re-enable speculative thrashing.
        {
            A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
            uint32_t seq=0;
            reachSuppressed(power,recovery,dcvs,seq);
            sm8750_gpu_input_boost();
            dcvs.serviceTick(gEnv.now);
            gOps.lastSubmitted=++seq;
            dcvs.noteSubmit();
            dcvs.noteFenceDeadline(seq,gEnv.now+2*Ms);
            dcvs.serviceTick(gEnv.now);
            CHECK(dcvs.stats().deadlineBoosts==2 && dcvs.deadlineBoostActive(gEnv.now));

            // Retire on time and let 50 ms boost expire while still inside the 300 ms touch hold.
            gOps.retired=seq;
            for(unsigned i=0;i<8;++i) {
                const uint64_t frameEnd=gEnv.now+8*Ms;
                gEnv.now=frameEnd-2800000ull;
                gOps.lastSubmitted=++seq;
                dcvs.noteSubmit();
                dcvs.noteFenceDeadline(seq,frameEnd);
                dcvs.serviceTick(gEnv.now);
                gEnv.now=frameEnd-1300000ull;
                gOps.retired=seq;
                dcvs.serviceTick(gEnv.now);
                gEnv.now=frameEnd;
                dcvs.serviceTick(gEnv.now);
            }
            CHECK(!dcvs.deadlineBoostActive(gEnv.now) && dcvs.stats().deadlineBoosts==2);

            // Second touch event INSIDE the active 300 ms touch hold: must NOT re-arm speculative 3 ms lead!
            sm8750_gpu_input_boost();
            dcvs.serviceTick(gEnv.now);
            gOps.lastSubmitted=++seq;
            dcvs.noteSubmit();
            dcvs.noteFenceDeadline(seq,gEnv.now+2*Ms);
            dcvs.serviceTick(gEnv.now);
            CHECK(dcvs.stats().deadlineBoosts==2 && !dcvs.deadlineBoostActive(gEnv.now));
        }
    }

    // 5. Speculative cap decoupled from decide() (production sustainKhz = 0, touchBoostKhz = 734 MHz):
    //    speculative 3 ms triggers cap at max(policy_, touchBoostKhz) (734 MHz, g9) + nominal bus 8 even with touchBoost
    //    active; confirmed misses (now >= deadlineNs) immediately escalate to 1100 MHz (g14) + bus 11; heavy 750-920 MHz
    //    120 Hz rescue and 97% compute ramp reach 1100 MHz quickly with zero g9 <-> g14 stutter loop.
    {
        A830DcvsConfig c;
        c.acd=true;c.sustainKhz=0;c.initialLevel=6;c.initialBus=4;c.wakeBoostMs=0;
        c.touchBoostKhz=734000;c.touchHoldMs=300;
        A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
        initBin2(power,recovery,dcvs,c);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.level()==6 && dcvs.khz(dcvs.level())==525000 && dcvs.bus()==4);

        // 5a. Speculative 3 ms trigger from 525 MHz (even with 734 MHz touchBoost active): capped at touchBoostKhz (734 MHz, g9)
        //     with nominal busOf(9) == 8 (not bus_max 10 or 11).
        sm8750_gpu_input_boost();
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.level()==9 && dcvs.khz(dcvs.level())==734000 && dcvs.bus()==8);

        uint32_t seq=500;
        gOps.retired=seq;gOps.lastSubmitted=++seq;
        dcvs.noteSubmit();
        const uint64_t d1=gEnv.now+8*Ms;
        dcvs.noteFenceDeadline(seq,d1);
        gEnv.now=d1-2*Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.deadlineBoostActive(gEnv.now));
        CHECK(dcvs.level()==9 && dcvs.khz(dcvs.level())==734000);
        CHECK(dcvs.bus()==bins[2][8].bus && dcvs.bus()==8);

        // 5b. Confirmed miss (fence still unretired at now >= deadlineNs): immediately breaks past speculative cap
        //     to 1100 MHz (g14) + bus 11.
        gEnv.now=d1;
        gOps.lastSubmitted=++seq;
        dcvs.noteSubmit();
        dcvs.noteFenceDeadline(seq,d1+2*Ms);
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.stats().deadlineBoosts==2);
        CHECK(dcvs.level()==14 && dcvs.khz(dcvs.level())==1100000 && dcvs.bus()==11);

        // 5c. Heavy 780 MHz and 920 MHz 120 Hz rescue (120 VSyncs = 1 s each): must climb policy_ past g9 to 1100 MHz
        //     with zero g9 <-> g14 stutter loop (drops <= 3, deadlineBoosts <= 4, sustainHolds == 0).
        const uint32_t heavyLoadsKhz[]={780000,920000};
        for(const uint32_t loadKhz:heavyLoadsKhz) {
            initBin2(power,recovery,dcvs,c);
            dcvs.serviceTick(gEnv.now);
            uint32_t hseq=600;
            gOps.retired=hseq;gOps.lastSubmitted=hseq;
            unsigned drops=0;
            constexpr uint64_t FrameUs=8333;
            for(unsigned frame=0;frame<120;++frame) {
                const uint64_t frameStart=gEnv.now;
                const uint64_t frameEnd=frameStart+FrameUs*1000ull;
                const uint64_t triggerAt=frameEnd-2800000ull;
                const uint64_t preSpanUs=(triggerAt-frameStart)/1000ull;
                uint64_t remWorkKhzUs=FrameUs*uint64_t(loadKhz);

                // Phase 1: work before 2.8 ms speculative trigger at current clock.
                const uint32_t preKhz=dcvs.khz(dcvs.level());
                const uint64_t preCapWork=preSpanUs*uint64_t(preKhz);
                const uint64_t preDoneWork=remWorkKhzUs<preCapWork?remWorkKhzUs:preCapWork;
                const uint64_t preBusyUs=preDoneWork/preKhz;
                remWorkKhzUs-=preDoneWork;
                gHw.busyTicks+=uint64_t(A830_XO_HZ)*preBusyUs/1000000ull;

                gEnv.now=triggerAt;
                gOps.lastSubmitted=++hseq;
                dcvs.noteSubmit();
                dcvs.noteFenceDeadline(hseq,frameEnd);
                dcvs.serviceTick(gEnv.now);

                // Phase 2: remaining work between triggerAt and frameEnd at post-trigger clock.
                const uint32_t postKhz=dcvs.khz(dcvs.level());
                const uint64_t postSpanUs=(frameEnd-triggerAt)/1000ull;
                const uint64_t postCapWork=postSpanUs*uint64_t(postKhz);
                if(remWorkKhzUs<=postCapWork) {
                    const uint64_t postBusyUs=remWorkKhzUs/postKhz;
                    gHw.busyTicks+=uint64_t(A830_XO_HZ)*postBusyUs/1000000ull;
                    gEnv.now=triggerAt+postBusyUs*1000ull;
                    gOps.retired=hseq;
                    dcvs.serviceTick(gEnv.now);
                    gEnv.now=frameEnd;
                    dcvs.serviceTick(gEnv.now);
                } else {
                    // Genuine deadline miss: fence is still unretired at now == frameEnd.
                    ++drops;
                    gHw.busyTicks+=uint64_t(A830_XO_HZ)*postSpanUs/1000000ull;
                    gEnv.now=frameEnd;
                    dcvs.serviceTick(gEnv.now);
                    gOps.retired=hseq;
                }
            }
            CHECK(drops<=3);
            CHECK(dcvs.stats().sustainHolds==0);
            CHECK(dcvs.stats().deadlineBoosts<=4);
            CHECK(!dcvs.deadlineBoostActive(gEnv.now));
            const uint8_t minLevel=loadKhz>=800000?14:13;
            const uint32_t minKhz=loadKhz>=800000?1100000u:1050000u;
            CHECK(dcvs.policyLevel()>=minLevel && dcvs.level()==dcvs.policyLevel());
            CHECK(dcvs.khz(dcvs.level())>=minKhz && dcvs.bus()==11);
        }

        // 5d. Sustained 97% heavy compute ramp under production sustainKhz = 0 reaches 1100 MHz (g14) + bus 11
        //     within 6 windows (<= 96 ms, vs 61 windows / 976 ms when sustainKhz=734000 was enabled).
        initBin2(power,recovery,dcvs,c);
        dcvs.serviceTick(gEnv.now);
        unsigned reachedWin=0;
        for(unsigned w=1;w<=20;++w) {
            gEnv.now+=16*Ms;
            gHw.busyTicks+=uint64_t(A830_XO_HZ)*15500/1000000ull;   // ~97% busy per 16 ms window
            dcvs.noteSubmit();
            dcvs.serviceTick(gEnv.now);
            if(!reachedWin && dcvs.policyLevel()==14)reachedWin=w;
        }
        CHECK(reachedWin>0 && reachedWin<=6);
        CHECK(dcvs.stats().deadlineBoosts==0 && dcvs.stats().sustainHolds==0);
        CHECK(dcvs.policyLevel()==14 && dcvs.level()==14 && dcvs.khz(dcvs.level())==1100000 && dcvs.bus()==11);
    }
}

static void testIdleExitWindow()
{
    constexpr uint64_t Ms=1000000ull;
    A830DcvsConfig c;
    c.acd=true;c.sustainKhz=0;c.initialLevel=1;c.initialBus=2;c.wakeBoostKhz=0;
    c.idleWindowMs=250;
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    initBin2(power,recovery,dcvs,c);
    // Enter idle at the floor.
    for(unsigned i=0;i<10;++i) {
        gEnv.now+=16*Ms;
        dcvs.serviceTick(gEnv.now);
    }
    CHECK(dcvs.isIdle() && dcvs.level()==1);
    const uint32_t winBefore=dcvs.stats().windows;
    // Stay idle for 100 ms (< 250 ms idleWindowMs), then submit a frame.
    gEnv.now+=100*Ms;
    gOps.lastSubmitted=1;gOps.retired=0;
    dcvs.noteSubmit();
    const uint64_t next=dcvs.serviceTick(gEnv.now);
    // Stretched idle window must close immediately at submit time, leaving a full 16 ms next window (no 1 ms catch-up).
    CHECK(!dcvs.isIdle());
    CHECK(dcvs.stats().windows==winBefore+1);
    CHECK(next==gEnv.now+16*Ms);
    // Next 16 ms of saturated GPU work must not be diluted by the prior 100 ms idle span and must ramp up immediately.
    gEnv.now+=16*Ms;
    gHw.busyTicks+=uint64_t(A830_XO_HZ)*15/1000;
    gOps.retired=1;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()>1);
}

static void testHangcheckAlignment()
{
    constexpr uint64_t Ms=1000000ull;
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    A830DcvsConfig c;
    c.acd=true;c.sustainKhz=0;c.initialLevel=2;c.initialBus=2;c.wakeBoostKhz=0;
    initBin2(power,recovery,dcvs,c);
    CHECK(recovery.config().watchdogPeriodMs==250);
    CHECK(recovery.config().watchdogLimitMs==500);

    // 1. Stuck CP without progress fires at 500 ms after first arming (strictly < display 2000 ms).
    gOps.lastSubmitted=10;gOps.retired=9;
    gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=100;
    gPipeRegs[A8XX_CP_IB1_BASE]=0x1000;
    gPipeRegs[A8XX_CP_IB1_REM_SIZE]=16;
    CHECK(!recovery.watchdogTick(gEnv.now));
    gEnv.now+=250*Ms;
    CHECK(!recovery.watchdogTick(gEnv.now));
    gEnv.now+=250*Ms;
    CHECK(recovery.watchdogTick(gEnv.now));
    CHECK(recovery.pending() && recovery.stats().reports==1);

    // 2. Advancing CP without fence retirement allows at most 3 progress retries, then declares hang.
    initBin2(power,recovery,dcvs,c);
    gOps.lastSubmitted=20;gOps.retired=19;
    gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=200;
    CHECK(!recovery.watchdogTick(gEnv.now));
    for(unsigned retry=0;retry<3;++retry) {
        gEnv.now+=250*Ms;
        gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=201+retry;
        CHECK(!recovery.watchdogTick(gEnv.now));
    }
    gEnv.now+=250*Ms;
    gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=204;
    CHECK(!recovery.watchdogTick(gEnv.now));
    gEnv.now+=250*Ms;
    gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=205;
    CHECK(recovery.watchdogTick(gEnv.now));
    CHECK(recovery.pending() && recovery.stats().reports==1);
}

static void testThermalVoteRounding()
{
    A830PowerState power;
    A830Recovery recovery;
    A830Dcvs dcvs;
    A830DcvsConfig config;
    config.acd=true;
    initBin2(power,recovery,dcvs,config);
    sm8750thermal::envelope::GpuVote slot;
    unsigned attempts=0;
    bool online=true;
    auto vote=[&](unsigned khz) {
        ++attempts;
        if(online)adreno830_dcvs_set_ceiling(khz);
        return online;
    };
    auto update=[&](unsigned khz,unsigned required) {
        slot.update(khz,required,vote,adreno830_dcvs_park_if_above);
        dcvs.serviceTick(gEnv.now);
        return dcvs.khz(dcvs.ceiling());
    };

    CHECK(update(825000,0)==734000);
    online=false;
    CHECK(update(734000,734000)==734000);
    CHECK(update(734000,734000)==734000 && attempts==3);
    online=true;
    CHECK(update(734000,734000)==734000 && attempts==4);
    CHECK(update(0,0)==1100000);  // A permanent park would prevent this release.
    online=false;
    adreno830_dcvs_set_ceiling(525000);  // Another client holds a tighter slot.
    CHECK(update(734000,734000)==525000);
    adreno830_dcvs_set_ceiling(0);
    CHECK(update(734000,734000)==160000);  // An unprotected 1100 MHz bin still parks.
}

static void testOppMaxPublication()
{
    for (unsigned bin = 0; bin < 6; ++bin) {
        Adreno830OppMax published;
        A830VoteTables votes{};
        CHECK(published.mhz() == 0);
        for (unsigned i = 0; i < counts[bin]; ++i) {
            votes.level[i] = bins[bin][i];
            ++votes.levels;
            CHECK(published.mhz() == 0);
        }
        published.publish(votes);
        CHECK(published.mhz() == bins[bin][counts[bin] - 1].khz / 1000);
    }
}

/* The DCVS on erhai's fused bin 2 under a saturating load: the whole table (1100 MHz) with ACD, the fastest level without an ACD value
 * (342 MHz) without it, said so in ceilingWhy; the sensors decide nothing here (105 C reported, the ceiling unchanged): only the external
 * ceiling, the thermal control's, lowers it. */
static void testFullTableAndAcd()
{
    for (unsigned bin=0; bin<6; ++bin) {
        resetAll();
        A830PowerState power;
        A830Recovery recovery;
        A830Dcvs dcvs;
        gQueuePower=&power;
        CHECK(power.init(A830PowerConfig{},gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
        CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
        power.start(1,2);
        A830DcvsConfig c;
        c.acd=true;c.sustainKhz=0;c.initialLevel=1;c.initialBus=2;
        const A830DcvsTable table={bins[bin],uint8_t(counts[bin]),kDdr,12};
        const Sm8750TsensIo sensors={nullptr,tsens};
        temperature=450;
        CHECK(dcvs.init(c,table,gIo,gPowerEnv,gDcvsOps,&power,&recovery,&sensors)==kIOReturnSuccess);
        CHECK(dcvs.start()==kIOReturnSuccess);
        const auto step=[&] {
            gEnv.now+=16000000;
            gHw.busyTicks+=uint64_t(A830_XO_HZ)*16/1000;
            dcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
            dcvs.serviceTick(gEnv.now);
        };
        for(unsigned i=0;i<20;++i)step();
        CHECK(dcvs.khz(dcvs.ceiling())==bins[bin][counts[bin]-1].khz && dcvs.stats().ceilingWhy==0);
        CHECK(dcvs.khz(dcvs.level())==bins[bin][counts[bin]-1].khz);
        if(bin==2)CHECK(dcvs.khz(dcvs.ceiling())==1100000);
        dcvs.setAcd(false);
        CHECK(dcvs.khz(dcvs.ceiling())==342000 && dcvs.stats().ceilingWhy==A830DcvsCeilingAcdOff);
        dcvs.setAcd(true);
        for(unsigned i=0;i<4;++i)step();
        temperature=1100;step();step();
        uint32_t flags=0;
        CHECK(adreno830_thermal_state(&flags)==1100 && (flags&A830ThermalEmergency) && !(flags&A830ThermalLimiting));
        CHECK(dcvs.ceiling()==counts[bin] && dcvs.khz(dcvs.level())==bins[bin][counts[bin]-1].khz);
        adreno830_dcvs_set_ceiling(342000);step();
        CHECK(dcvs.khz(dcvs.ceiling())==342000 && dcvs.khz(dcvs.level())==342000);
        CHECK(adreno830_thermal_state(&flags)==1100 && (flags&A830ThermalLimiting));
        adreno830_dcvs_set_ceiling(0);step();
        CHECK(dcvs.ceiling()==counts[bin]);
        temperature=450;
    }
}

/* A vote the GMU refuses keeps the level and goes again with the next window's decision (never ends the frequency changes); a vote
 * with no answer is a GMU failure for the recovery. */
static void testVoteFailures()
{
    resetAll();
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    A830DcvsConfig c;
    c.acd=true;c.sustainKhz=0;c.initialLevel=1;c.initialBus=2;
    initBin2(power,recovery,dcvs,c);
    const auto step=[&] {
        gEnv.now+=16000000;
        gHw.busyTicks+=uint64_t(A830_XO_HZ)*16/1000;
        dcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
        dcvs.serviceTick(gEnv.now);
    };
    step();
    const uint8_t before=dcvs.level();
    gOps.fail["perfVote"]=kIOReturnIOError;
    step();
    CHECK(dcvs.stats().voteFailures==1 && dcvs.level()==before && !recovery.pending());
    const unsigned votes=gOps.count("perfVote");
    dcvs.serviceTick(gEnv.now);   /* the same decision: not sent again */
    CHECK(gOps.count("perfVote")==votes);
    for(unsigned i=0;i<20;++i)step();
    CHECK(dcvs.level()==14 && dcvs.stats().voteFailures==1);
    dcvs.setAcd(false);step();
    gOps.fail["perfVote"]=A830ReturnNotResponding;
    dcvs.setAcd(true);step();
    CHECK(dcvs.stats().voteTimeouts==1 && recovery.pending());
}

/* The idle votes: a failed Down is tried again after the next activity's quiet time, never given up for the boot; the system
 * suspend: a failed entry leaves the next sleep free to take part. */
static void testIdleAndSuspendFailures()
{
    A830IdleVotes v;
    uint64_t next=0;
    const uint64_t s=1000000000ull;
    CHECK(v.step(2*s,true,s/2,1000,&next)==A830IdleDown);
    v.done(A830IdleDown,false,2*s,s/2);
    CHECK(v.step(3*s,true,s/2,1000,&next)==A830IdleKeep && v.failures==1);
    CHECK(v.step(5*s,true,3*s,1000,&next)==A830IdleDown);
    v.done(A830IdleDown,true,5*s,3*s);
    CHECK(v.down && v.downs==1);
    CHECK(v.step(6*s,true,(11*s)/2,1000,&next)==A830IdleUp);
    v.done(A830IdleUp,false,6*s,(11*s)/2);
    CHECK(v.down && v.step(6*s,true,(11*s)/2,1000,&next)==A830IdleUp);
    v.done(A830IdleUp,true,6*s,(11*s)/2);
    CHECK(!v.down && v.ups==1);
    A830SuspendMachine m;
    CHECK(m.sleepWanted());
    m.sleepDone(A830SuspendFailed);
    CHECK(A830SuspendMachine::cancelWanted(A830SuspendFailed) && m.sleepWanted() && m.refusals==1);
    m.sleepDone(A830SuspendOk);
    CHECK(!m.sleepWanted() && m.wakeWanted());
}

/* A failed P1 slumber entry goes to the recovery; once the GPU is back, the next quiet period slumbers again. */
static void testSlumberAfterFailure()
{
    resetAll();
    A830PowerState power;A830Recovery recovery;
    gQueuePower=&power;
    A830PowerConfig pc;
    pc.slumber=A830SlumberFull;pc.idleMs=50;
    CHECK(power.init(pc,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
    power.start(1,2);
    gOps.fail["rsccSleep"]=kIOReturnTimeout;
    power.tick(gEnv.now);
    gEnv.now+=100000000ull;
    power.tick(gEnv.now);
    CHECK(power.stats().failures==1 && recovery.pending());
    CHECK(recovery.runPending()==kIOReturnSuccess && power.phase()==A830PowerActive);
    const uint32_t entries=power.stats().entries;
    gEnv.now+=100000000ull;
    power.tick(gEnv.now);
    gEnv.now+=100000000ull;
    power.tick(gEnv.now);
    CHECK(power.stats().entries==entries+1 && power.phase()==A830PowerSlumber);
}

static void testInputPrewakeAndBoost()
{
    constexpr uint64_t Ms=1000000ull;
    resetAll();
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    gQueuePower=&power;
    A830PowerConfig pc;
    pc.slumber=A830SlumberFull;pc.idleMs=500;pc.touchPrewake=true;
    CHECK(power.init(pc,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
    power.start(1,2);
    A830DcvsConfig c;
    c.acd=true;c.sustainKhz=0;c.initialLevel=1;c.initialBus=2;
    c.wakeBoostKhz=660000;c.wakeBoostMs=80;c.touchBoostKhz=734000;c.touchHoldMs=300;
    c.idleWindowMs=250;
    static const A830DcvsTable table={bins[2],uint8_t(counts[2]),kDdr,12};
    static const Sm8750TsensIo sensors={nullptr,tsens};
    temperature=450;
    CHECK(dcvs.init(c,table,gIo,gPowerEnv,gDcvsOps,&power,&recovery,&sensors)==kIOReturnSuccess);
    CHECK(dcvs.start()==kIOReturnSuccess);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==1 && power.phase()==A830PowerActive);

    // 1. Active GPU: sm8750_gpu_input_boost wakes thread and jumps to 734 MHz immediately, then drops on time at 300 ms.
    const uint32_t wakesBefore=gEnv.wakes;
    sm8750_gpu_input_boost();
    CHECK(gEnv.wakes==wakesBefore+1);
    const uint64_t boostStart=gEnv.now;
    uint64_t next=dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==734000 && dcvs.stats().touchBoosts==1);
    gEnv.now=boostStart+299*Ms;
    next=dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==734000 && next==boostStart+300*Ms);
    gEnv.now=boostStart+300*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==1);

    // 2. Quiet past idleMs: enters full slumber; on ADRENO830_MACOS slumber must not schedule 16 ms touch polling.
    gEnv.now+=600*Ms;
    dcvs.serviceTick(gEnv.now);
    gEnv.now+=600*Ms;
    next=dcvs.serviceTick(gEnv.now);
    CHECK(power.phase()==A830PowerSlumber);
    CHECK(next>=gEnv.now+500*Ms);

    // 3. Input while asleep: sm8750_gpu_input_boost wakes DCVS and pre-wakes GPU at 734 MHz before any Metal submit.
    const uint32_t wakesSlumber=gEnv.wakes;
    sm8750_gpu_input_boost();
    CHECK(gEnv.wakes==wakesSlumber+1);
    gEnv.now+=1*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(power.phase()==A830PowerActive && dcvs.khz(dcvs.level())==734000);

    // 4. Thermal/external ceiling still dominates touch boost.
    adreno830_dcvs_set_ceiling(525000);
    gEnv.now+=1*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==525000);
    adreno830_dcvs_set_ceiling(0);
}

int main()
{
    testOppMaxPublication();
    testFullTableAndAcd();
    testVoteFailures();
    testIdleAndSuspendFailures();
    testSlumberAfterFailure();
    testThermalVoteRounding();
    testDeadlineBoost();
    testDeadlineBoostCoalesceAndVerify();
    testIdleExitWindow();
    testHangcheckAlignment();
    testInputPrewakeAndBoost();
    std::printf("PASS: six fused tables to their tops (1100 MHz on bin 2), 342 MHz without ACD, no thermal decision of the DCVS's own, "
                "refused and unanswered votes, idle and suspend failures, slumber after a failure, deadline boost, idle-exit window, "
                "hangcheck, input pre-wake and boost\n");
}
