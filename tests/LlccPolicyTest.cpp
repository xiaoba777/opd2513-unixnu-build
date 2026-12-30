// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <map>
#include "../package/power/IcelandLlccPolicy.h"

struct FakeLlccIo {
    std::map<uint32_t, uint32_t> regs;
    uint32_t failAttrOff = 0xffffffffu;
    bool hangTurn = false;
    bool andTouchedAttr = false;

    uint32_t read(uint32_t off) const {
        auto it = regs.find(off);
        return it == regs.end() ? 0u : it->second;
    }
    uint32_t every(uint32_t off) {
        if (off >= 0x41000u) andTouchedAttr = true;
        if (hangTurn) return 0u;
        return iceland_llcc::kComplete;
    }
    void write(uint32_t off, uint32_t val) {
        if (off == failAttrOff) {
            regs[off] = val ^ 0x55u;
            return;
        }
        regs[off] = val;
        // Simulate hardware status transition on opcode write.
        if (off % 0x1000u == 0u && off < 0x40000u && (val & 1u) == 0u) {
            const uint32_t stOff = off + 4u;
            if (val == (1u << 1)) regs[stOff] = iceland_llcc::kActive;
            if (val == (1u << 2)) regs[stOff] = iceland_llcc::kInactive;
        }
    }
    void pause() {}
};

int main() {
    using namespace iceland_llcc;
    assert(kCount == 7u);
    assert(kAndBytes == status(32u) + 4u);
    assert(kBank0Status0PagePa == 0x31864000ULL);
    assert(kBcastOrPa == 0x34800000ULL);
    assert(kBcastAndPa == 0x34c00000ULL);

    FakeLlccIo io;
    for (const Slice &s : kSlices) io.regs[status(s.id)] = kInactive;

    // Wrong bank count must refuse programming.
    Cache<FakeLlccIo> badBanks{ io, 2u };
    assert(!badBanks.program(kSlices[0]));

    // Attribute readback mismatch aborts cleanly.
    io.failAttrOff = attributes(kSlices[0].id) + kAttribute[3];
    Cache<FakeLlccIo> cache{ io, 4u };
    assert(!cache.program(kSlices[0]));
    io.failAttrOff = 0xffffffffu;

    // Timeout on turn() returns false cleanly.
    io.hangTurn = true;
    uint32_t us = 0u;
    assert(cache.program(kSlices[0]));
    assert(!cache.turn(kSlices[0], true, us));
    assert(us == Cache<FakeLlccIo>::kWaitUs);
    io.hangTurn = false;

    // CPU-only activation leaves GPU slices inactive and never reads AND attrs.
    io.regs.clear();
    for (const Slice &s : kSlices) io.regs[status(s.id)] = kInactive;
    for (const Slice &s : kSlices) {
        if ((s.whose & kCpu) == 0u) continue;
        assert(cache.program(s));
        assert(cache.turn(s, true, us));
        assert(cache.active(s));
    }
    assert(!cache.active(kSlices[5])); // GPU
    assert(!cache.active(kSlices[6])); // GPUHTW
    assert(!io.andTouchedAttr);

    // Check CPUSS ALGO bits programmed properly (id 1).
    assert(io.read(kWrites) & (1u << 1));
    assert(io.read(kStale) & (1u << 1));
    assert(io.read(kMruUncapped) & (1u << 1));
    assert(io.read(kVictims) & (1u << 1));
    assert(!(io.read(kCacheableWrites) & (1u << 1)));

    // GPU slice (id 9) cacheableWrites bit set.
    assert(cache.program(kSlices[5]));
    assert(cache.turn(kSlices[5], true, us));
    assert(io.read(kCacheableWrites) & (1u << 9));
    // Verify lines per bank formula: 5120 KiB / 4 banks / 64 B = 20480.
    assert(attribute(kSlices[0], 3u, 4u) == 20480u);

    std::puts("LlccPolicyTest passed");
    return 0;
}
