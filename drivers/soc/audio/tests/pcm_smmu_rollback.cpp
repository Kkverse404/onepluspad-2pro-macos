// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "StreamMap.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace {

constexpr unsigned kNoOffset = ~0u;

struct MockRegisters {
    std::unordered_map<unsigned, uint32_t> regs;
    std::vector<unsigned> writes;
    unsigned corruptOffset = kNoOffset;
    unsigned busyOffset = kNoOffset;
    unsigned failOnNthWriteOffset = kNoOffset;
    unsigned failOnNthWriteCount = 0;
    unsigned matchWriteCount = 0;
    uint64_t ticks = 0;

    uint32_t read(unsigned offset) {
        auto it = regs.find(offset);
        uint32_t value = it == regs.end() ? 0u : it->second;
        if (offset == busyOffset) {
            ticks += 25;
            return value | 1u;
        }
        if (offset == corruptOffset)
            return value ^ 1u;
        return value;
    }

    void write(unsigned offset, uint32_t value) {
        writes.push_back(offset);
        if (offset == failOnNthWriteOffset) {
            ++matchWriteCount;
            if (matchWriteCount == failOnNthWriteCount)
                return;
        }
        regs[offset] = value;
    }
};

struct Scenario {
    MockRegisters mmu;
    erhai::Match matches[erhai::count] = {};
    unsigned nMatches = 0, bank = 0, cb = 0, oas = 0;
    erhai::SmmuContextSnapshot expected = {};

    Scenario() {
        using namespace erhai;
        using namespace sm8750wifi::iova;
        mmu.regs[kIdr0] = kIdr0S1ts | (count + 2u);
        mmu.regs[kIdr1] = 4u;
        mmu.regs[kIdr2] = kIdr2Ptfs4k | (2u << 4);
        // Pre-seed slot 0 as an existing firmware bypass entry for erhai_audio_sids[0]
        // and leave the remaining audio SIDs unallocated to exercise both redirect and new-slot paths.
        mmu.regs[smrOffset(0)] = 0x80000000u | erhai_audio_sids[0];
        mmu.regs[s2crOffset(0)] = 1u << 16;   // bypass
        assert(findAudioBank(mmu, matches, nMatches, bank, cb, oas));
        assert(nMatches == count);
        setSmmuContextSnapshotOffsets(expected, bank, cb);
        for (unsigned i = 0; i < kSmmuContextFields; ++i) {
            expected.values[i] = 0x51000000u + (i + 1u) * 0x100u;
            mmu.regs[expected.offsets[i]] = expected.values[i];
        }
        assert(!(mmu.regs[expected.offsets[kSmmuContextFields - 1]] & kSctlrM));
    }

    uint64_t nowMs() const { return mmu.ticks; }

    void assertFullyRestored() {
        using namespace erhai;
        for (unsigned i = 0; i < kSmmuContextFields; ++i) {
            if (mmu.regs[expected.offsets[i]] != expected.values[i]) {
                std::fprintf(stderr, "FAIL reg[%u] off=%#x got=%#x want=%#x\n",
                             i, expected.offsets[i], mmu.regs[expected.offsets[i]], expected.values[i]);
                assert(mmu.regs[expected.offsets[i]] == expected.values[i]);
            }
        }
        for (unsigned i = 0; i < nMatches; ++i) {
            assert(mmu.regs[smrOffset(matches[i].slot)] == matches[i].oldSmr);
            assert(mmu.regs[s2crOffset(matches[i].slot)] == matches[i].oldS2cr);
        }
    }
};

constexpr uint64_t kTablePa = 0x12345000ULL;

void testPreBindVerificationMismatch() {
    using namespace erhai;
    Scenario s;
    SmmuContextSnapshot snap = {};
    bool bankTouched = false;
    unsigned nWritten = 0;
    const unsigned wrongBank = s.bank == 0 ? 1u : 0u;
    assert(!bindSmmu(s.mmu, s.matches, s.nMatches, nWritten, wrongBank, s.cb, s.oas,
                     kTablePa, snap, bankTouched, [&] { return s.nowMs(); }, kSmmuTimeoutMs));
    assert(!bankTouched && nWritten == 0 && s.mmu.writes.empty());
    assert(rollbackSmmu(s.mmu, s.matches, nWritten, s.cb, snap, bankTouched,
                        [&] { return s.nowMs(); }, kSmmuTimeoutMs));
    assert(!bankTouched && nWritten == 0 && s.mmu.writes.empty());
    s.assertFullyRestored();
}

void testContextTlbTimeoutRollback() {
    using namespace erhai;
    Scenario s;
    SmmuContextSnapshot snap = {};
    bool bankTouched = false;
    unsigned nWritten = 0;
    s.mmu.busyOffset = s.cb + kCbTlbStatus;
    assert(!bindSmmu(s.mmu, s.matches, s.nMatches, nWritten, s.bank, s.cb, s.oas,
                     kTablePa, snap, bankTouched, [&] { return s.nowMs(); }, kSmmuTimeoutMs));
    assert(bankTouched && nWritten == 0);
    s.mmu.busyOffset = kNoOffset;
    s.mmu.writes.clear();
    assert(rollbackSmmu(s.mmu, s.matches, nWritten, s.cb, snap, bankTouched,
                        [&] { return s.nowMs(); }, kSmmuTimeoutMs));
    assert(!bankTouched && nWritten == 0);
    for (unsigned off : s.mmu.writes)
        assert(off != kTlbiAllNsNh && off != kTlbGSync);
    s.assertFullyRestored();
}

void testContextReadbackMismatchRollback() {
    using namespace erhai;
    Scenario s;
    SmmuContextSnapshot snap = {};
    bool bankTouched = false;
    unsigned nWritten = 0;
    s.mmu.failOnNthWriteOffset = s.cb + kCbTcr;
    s.mmu.failOnNthWriteCount = 1;
    assert(!bindSmmu(s.mmu, s.matches, s.nMatches, nWritten, s.bank, s.cb, s.oas,
                     kTablePa, snap, bankTouched, [&] { return s.nowMs(); }, kSmmuTimeoutMs));
    assert(bankTouched && nWritten == 0);
    s.mmu.failOnNthWriteOffset = kNoOffset;
    assert(rollbackSmmu(s.mmu, s.matches, nWritten, s.cb, snap, bankTouched,
                        [&] { return s.nowMs(); }, kSmmuTimeoutMs));
    assert(!bankTouched && nWritten == 0);
    s.assertFullyRestored();
}

void testPartialSmrAndGlobalSyncTimeoutRollback() {
    using namespace erhai;
    // Fail on global sync after all SMR/S2CR slots are written.
    {
        Scenario s;
        SmmuContextSnapshot snap = {};
        bool bankTouched = false;
        unsigned nWritten = 0;
        s.mmu.busyOffset = kTlbGStatus;
        assert(!bindSmmu(s.mmu, s.matches, s.nMatches, nWritten, s.bank, s.cb, s.oas,
                         kTablePa, snap, bankTouched, [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        assert(bankTouched && nWritten == s.nMatches);
        s.mmu.busyOffset = kNoOffset;
        assert(rollbackSmmu(s.mmu, s.matches, nWritten, s.cb, snap, bankTouched,
                            [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        assert(!bankTouched && nWritten == 0);
        s.assertFullyRestored();
    }
    // Fail mid-SMR loop when the second slot's S2CR readback mismatches.
    static_assert(count >= 2, "board must define at least 2 audio SIDs for partial SMR rollback test");
    {
        Scenario s;
        SmmuContextSnapshot snap = {};
        bool bankTouched = false;
        unsigned nWritten = 0;
        s.mmu.failOnNthWriteOffset = s2crOffset(s.matches[1].slot);
        s.mmu.failOnNthWriteCount = 1;
        assert(!bindSmmu(s.mmu, s.matches, s.nMatches, nWritten, s.bank, s.cb, s.oas,
                         kTablePa, snap, bankTouched, [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        assert(bankTouched && nWritten == 2);
        s.mmu.failOnNthWriteOffset = kNoOffset;
        assert(rollbackSmmu(s.mmu, s.matches, nWritten, s.cb, snap, bankTouched,
                            [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        assert(!bankTouched && nWritten == 0);
        s.assertFullyRestored();
    }
}

void testRollbackFailClosedPreservesPinnedState() {
    using namespace erhai;
    // 1. Context register readback failure during restore returns false, preserves bankTouched & nWritten,
    //    and writes all 12 registers in order with SCTLR last.
    {
        Scenario s;
        SmmuContextSnapshot snap = {};
        bool bankTouched = false;
        unsigned nWritten = 0;
        assert(bindSmmu(s.mmu, s.matches, s.nMatches, nWritten, s.bank, s.cb, s.oas,
                        kTablePa, snap, bankTouched, [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        assert(bankTouched && nWritten == s.nMatches);
        s.mmu.writes.clear();
        s.mmu.corruptOffset = snap.offsets[3];   // kCbTcr readback mismatch
        assert(!rollbackSmmu(s.mmu, s.matches, nWritten, s.cb, snap, bankTouched,
                             [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        assert(bankTouched && nWritten == s.nMatches);
        assert(s.mmu.writes.size() >= kSmmuContextFields);
        const size_t restoreStart = s.mmu.writes.size() - kSmmuContextFields;
        for (unsigned i = 0; i < kSmmuContextFields; ++i)
            assert(s.mmu.writes[restoreStart + i] == snap.offsets[i]);
        assert(snap.offsets[kSmmuContextFields - 1] == s.cb + kCbSctlr);
    }
    // 2. Global TLB sync timeout during rollback fails closed (keeps bankTouched true).
    {
        Scenario s;
        SmmuContextSnapshot snap = {};
        bool bankTouched = false;
        unsigned nWritten = 0;
        assert(bindSmmu(s.mmu, s.matches, s.nMatches, nWritten, s.bank, s.cb, s.oas,
                        kTablePa, snap, bankTouched, [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        s.mmu.busyOffset = kTlbGStatus;
        assert(!rollbackSmmu(s.mmu, s.matches, nWritten, s.cb, snap, bankTouched,
                             [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        assert(bankTouched && nWritten == s.nMatches);
    }
    // 3. SCTLR.M stuck at 1 during rollback fails closed before writing context registers.
    {
        Scenario s;
        SmmuContextSnapshot snap = {};
        bool bankTouched = false;
        unsigned nWritten = 0;
        assert(bindSmmu(s.mmu, s.matches, s.nMatches, nWritten, s.bank, s.cb, s.oas,
                        kTablePa, snap, bankTouched, [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        s.mmu.corruptOffset = s.cb + kCbSctlr;   // flips bit 0 (kSctlrM) when reading 0 back
        assert(!rollbackSmmu(s.mmu, s.matches, nWritten, s.cb, snap, bankTouched,
                             [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        assert(bankTouched && nWritten == s.nMatches);
    }
    // 4. SMR/S2CR restore readback mismatch fails closed.
    {
        Scenario s;
        SmmuContextSnapshot snap = {};
        bool bankTouched = false;
        unsigned nWritten = 0;
        assert(bindSmmu(s.mmu, s.matches, s.nMatches, nWritten, s.bank, s.cb, s.oas,
                        kTablePa, snap, bankTouched, [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        s.mmu.corruptOffset = s2crOffset(s.matches[0].slot);
        assert(!rollbackSmmu(s.mmu, s.matches, nWritten, s.cb, snap, bankTouched,
                             [&] { return s.nowMs(); }, kSmmuTimeoutMs));
        assert(bankTouched && nWritten == s.nMatches);
    }
}

}  // namespace

int main() {
    testPreBindVerificationMismatch();
    testContextTlbTimeoutRollback();
    testContextReadbackMismatchRollback();
    testPartialSmrAndGlobalSyncTimeoutRollback();
    testRollbackFailClosedPreservesPinnedState();
    std::printf("audio pcm smmu rollback: ok\n");
    return 0;
}
