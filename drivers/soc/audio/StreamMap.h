// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "ErhaiAudioBoard.h"
#include "../wifi/Sm8750Wifi/WifiSmmuWindow.h"
namespace erhai {
using namespace sm8750wifi::iova;
constexpr unsigned count = sizeof(erhai_audio_sids) / sizeof(*erhai_audio_sids);
constexpr unsigned kSmmuContextFields = 12;
// 100 ms bounded TLB sync wait carried over from PcmDma.cpp (matches QupDma.cpp:108,132 and Sm8750Wifi.cpp:1576 / WifiSmmuWindow.h).
constexpr uint64_t kSmmuTimeoutMs = 100;
struct Match { unsigned slot; uint32_t oldSmr, oldS2cr, desired; };
struct SmmuContextSnapshot {
    unsigned offsets[kSmmuContextFields];
    uint32_t values[kSmmuContextFields];
};
inline bool sameMatch(const Match &a, const Match &b) {
    return a.slot == b.slot && a.oldSmr == b.oldSmr && a.oldS2cr == b.oldS2cr && a.desired == b.desired;
}
inline void setSmmuContextSnapshotOffsets(SmmuContextSnapshot &snapshot, unsigned bank, unsigned cb) {
    snapshot.offsets[0] = cba2rOffset(bank);
    snapshot.offsets[1] = cbarOffset(bank);
    snapshot.offsets[2] = cb + kCbTcr2;
    snapshot.offsets[3] = cb + kCbTcr;
    snapshot.offsets[4] = cb + kCbTtbr0Lo;
    snapshot.offsets[5] = cb + kCbTtbr0Hi;
    snapshot.offsets[6] = cb + kCbTtbr1Lo;
    snapshot.offsets[7] = cb + kCbTtbr1Lo + 4;
    snapshot.offsets[8] = cb + kCbContextIdr;
    snapshot.offsets[9] = cb + kCbMair0;
    snapshot.offsets[10] = cb + kCbMair1;
    snapshot.offsets[11] = cb + kCbSctlr;
}
template<class Registers>
bool findAudioBank(Registers &mmu, Match (&matches)[count], unsigned &nMatches, unsigned &bank, unsigned &cb, unsigned &oas) {
    const unsigned id0 = mmu.read(kIdr0), id1 = mmu.read(kIdr1), id2 = mmu.read(kIdr2);
    unsigned groups = id0 & 255, banks = id1 & 255, pages = 2u << ((id1 >> 28) & 7);
    if (groups > 128) groups = 128;
    oas = idr2Oas(id2);
    if (!(id0 & kIdr0S1ts) || !(id2 & kIdr2Ptfs4k) || (id1 >> 31) || !groups || banks < 2 ||
        banks > 128 || (pages + banks)*4096 > ERHAI_AUDIO_SMMU_SIZE || !oas || oas > 5) return false;
    bool used[128] = {}, covered[count] = {};
    unsigned freeSlots[count], nFree = 0;
    nMatches = 0;
    for (unsigned i=0; i<groups; ++i) {
        unsigned smr = mmu.read(smrOffset(i)), s2cr = mmu.read(s2crOffset(i));
        if (!(smr >> 31)) { if (nFree < count) freeSlots[nFree++] = i; continue; }
        const unsigned type = (s2cr >> 16) & 3, assigned = s2cr & 255, mask = (smr >> 16) & 0x7fff;
        if (type == 0 && assigned < banks) used[assigned] = true;
        unsigned hit = 0;
        for (unsigned j=0; j<count; ++j) {
            if ((erhai_audio_sids[j] ^ smr) & 0x7fff & ~mask) continue;
            if (covered[j]) return false;
            covered[j] = true;
            ++hit;
        }
        if (!hit) continue;
        // A masked firmware entry can be redirected only if ALL its IDs belong to audio.
        if (hit != (1u << __builtin_popcount(mask)) || nMatches == count ||
            (type == 0 && (assigned >= banks || (mmu.read((pages+assigned)*4096) & kSctlrM)))) return false;
        matches[nMatches++] = {i,smr,s2cr,smr};
    }
    for (unsigned i=0; i<count; ++i) if (!covered[i]) {
        if (!nFree) return false;
        unsigned slot = freeSlots[--nFree];
        matches[nMatches++] = {slot, mmu.read(smrOffset(slot)), mmu.read(s2crOffset(slot)), 0x80000000u | erhai_audio_sids[i]};
    }
    // Stage-2-only banks precede the stage-1 banks. Allocate from the high end like Sm8750Wifi and Sm8750Sensors.
    const unsigned firstS1 = (id1 >> 16) & 255;
    for (unsigned b = banks - 1; b-- > firstS1;) {
        if (used[b] || (mmu.read((pages+b)*4096) & kSctlrM)) continue;
        bank = b; cb = (pages+b)*4096;
        return true;
    }
    return false;
}
template<class Registers, class Clock>
bool smmuSync(Registers &mmu, Clock nowMs, uint64_t timeoutMs) {
    mmu.write(kTlbiAllNsNh, ~0u);
    mmu.write(kTlbGSync, ~0u);
    const uint64_t deadline = nowMs() + timeoutMs;
    while (mmu.read(kTlbGStatus) & 1) if (nowMs() >= deadline) return false;
    return true;
}
// Save and restore all 12 context-bank registers matching drivers/board/erhai/keyboard/QupDma.cpp:102-138.
template<class Registers, class Clock>
bool bindSmmu(Registers &mmu, Match (&matches)[count], unsigned nMatches, unsigned &nWritten,
              unsigned bank, unsigned cb, unsigned oas, uint64_t tablePa,
              SmmuContextSnapshot &snapshot, bool &bankTouched, Clock nowMs, uint64_t timeoutMs) {
    Match verify[count];
    unsigned found=0, b=0, context=0, size=0;
    if(!findAudioBank(mmu,verify,found,b,context,size) || b!=bank || context!=cb || size!=oas || found!=nMatches)
        return false;
    for (unsigned i=0; i<found; ++i) if (!sameMatch(verify[i], matches[i])) return false;
    setSmmuContextSnapshotOffsets(snapshot, bank, cb);
    for (unsigned i=0; i<kSmmuContextFields; ++i) snapshot.values[i] = mmu.read(snapshot.offsets[i]);
    nWritten = 0;
    bankTouched = true;
    mmu.write(cba2rOffset(bank), 1);
    mmu.write(cbarOffset(bank), kCbarStage1);
    mmu.write(cb+kCbTcr2, tcr2Window(oas));
    mmu.write(cb+kCbTcr, kTcrWindow);
    mmu.write(cb+kCbTtbr0Lo, uint32_t(tablePa));
    mmu.write(cb+kCbTtbr0Hi, ttbr0Hi(tablePa,bank));
    mmu.write(cb+kCbTtbr1Lo, 0); mmu.write(cb+kCbTtbr1Lo+4, 0);
    mmu.write(cb+kCbContextIdr, 0); mmu.write(cb+kCbMair0, kMair0Nc); mmu.write(cb+kCbMair1, 0);
    mmu.write(cb+kCbTlbiAll, ~0u); mmu.write(cb+kCbTlbSync, ~0u);
    const uint64_t deadline = nowMs() + timeoutMs;
    while (mmu.read(cb+kCbTlbStatus) & 1) if (nowMs() >= deadline) return false;
    if (unsigned fsr = mmu.read(cb+kCbFsr) & kFsrFaults) mmu.write(cb+kCbFsr,fsr);
    mmu.write(cb+kCbSctlr,kSctlrWindow);
    if ((mmu.read(cb+kCbSctlr)&kSctlrRequired)!=kSctlrRequired || mmu.read(cba2rOffset(bank))!=1 ||
        mmu.read(cbarOffset(bank))!=kCbarStage1 || mmu.read(cb+kCbTtbr0Lo)!=uint32_t(tablePa) ||
        mmu.read(cb+kCbTtbr0Hi)!=ttbr0Hi(tablePa,bank) || mmu.read(cb+kCbTcr)!=kTcrWindow) return false;
    for (unsigned i=0; i<nMatches; ++i) {
        const Match &m = matches[i];
        if (mmu.read(smrOffset(m.slot))!=m.oldSmr || mmu.read(s2crOffset(m.slot))!=m.oldS2cr) return false;
        ++nWritten;
        mmu.write(s2crOffset(m.slot), bank);
        if (m.oldSmr!=m.desired) mmu.write(smrOffset(m.slot), m.desired);
        if ((mmu.read(s2crOffset(m.slot))&0x300ffu)!=bank || mmu.read(smrOffset(m.slot))!=m.desired) return false;
    }
    return smmuSync(mmu, nowMs, timeoutMs);
}
template<class Registers, class Clock>
bool rollbackSmmu(Registers &mmu, Match (&matches)[count], unsigned &nWritten, unsigned cb,
                  SmmuContextSnapshot &snapshot, bool &bankTouched, Clock nowMs, uint64_t timeoutMs) {
    if (!bankTouched) {
        nWritten = 0;
        return true;
    }
    if (nWritten) {
        for (unsigned i=nWritten; i>0; --i) {
            const Match &m=matches[i-1];
            mmu.write(smrOffset(m.slot),m.oldSmr); mmu.write(s2crOffset(m.slot),m.oldS2cr);
            if (mmu.read(smrOffset(m.slot))!=m.oldSmr || mmu.read(s2crOffset(m.slot))!=m.oldS2cr) return false;
        }
        if (!smmuSync(mmu, nowMs, timeoutMs)) return false;
    }
    mmu.write(cb+kCbSctlr,0);
    if (mmu.read(cb+kCbSctlr)&kSctlrM) return false;
    bool restored = true;
    for (unsigned i=0; i<kSmmuContextFields; ++i) {
        mmu.write(snapshot.offsets[i], snapshot.values[i]);
        restored &= mmu.read(snapshot.offsets[i]) == snapshot.values[i];
    }
    if (!restored) return false;
    bankTouched = false;
    nWritten = 0;
    return true;
}
}
