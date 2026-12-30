// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure LLCC v6 system cache slice activation policy for OPD2513 (SM8850P / qcom,canoe-llcc).
// Hardware bases verified from OPD2513 factory live.dts (cache-controller@31800000):
//   - llcc0_base:              0x31800000 (STATUS0 at +0x6400c)
//   - llcc_broadcast_or_base:  0x34800000 (attributes read/write & status OR)
//   - llcc_broadcast_and_base: 0x34c00000 (status AND ONLY; NEVER read attributes here!)
// Adapted from bobsixsixsix-boop/legion-y700-macos (BaldurCache.h) and Linux llcc-qcom.c kaanapali_data.
#pragma once

#include <stdint.h>

namespace iceland_llcc {

constexpr uint64_t kBank0Status0PagePa = 0x31864000ULL;
constexpr uint32_t kStatus0Offset      = 0x0000000cu;
constexpr uint64_t kBcastOrPa          = 0x34800000ULL;
constexpr uint64_t kBcastAndPa         = 0x34c00000ULL;
constexpr uint32_t kExpectedBanks      = 4u;

enum : uint32_t {
    kCpu = 1u,
    kGpu = 2u,
    kEverybody = 3u,
};

struct Slice {
    const char *name;
    uint32_t whose;
    uint32_t id;
    uint32_t kib;
    uint32_t priority;
    uint32_t bonusWays;
    bool fixed;
    bool writes;
    bool cacheableWrites;
    bool stale;
};

constexpr Slice kSlices[] = {
    { "CPUSS",     kCpu,  1u, 5120u, 1u, 0xffffffffu, false, true,  false, true  },
    { "CPUSSMPAM", kCpu, 17u, 2048u, 1u, 0xffffffffu, true,  true,  false, true  },
    { "MMUHWT",    kCpu, 18u,  768u, 1u, 0xffffffffu, true,  false, false, false },
    { "WRCACHE",   kCpu, 31u,  512u, 1u, 0xffffffffu, true,  false, false, false },
    { "CPUSS_OPP", kCpu, 32u,    0u, 0u, 0x00000000u, true,  true,  false, false },
    { "GPU",       kGpu,  9u, 5632u, 1u, 0xffffffffu, true,  false, true,  false },
    { "GPUHTW",    kGpu, 11u,  512u, 1u, 0xffffffffu, true,  false, false, false },
};
constexpr unsigned kCount = sizeof(kSlices) / sizeof(kSlices[0]);

constexpr uint32_t control(uint32_t id)    { return id * 0x1000u; }
constexpr uint32_t status(uint32_t id)     { return id * 0x1000u + 4u; }
constexpr uint32_t clear(uint32_t id)      { return id * 0x1000u + 8u; }
constexpr uint32_t attributes(uint32_t id) { return 0x41000u + id * 64u; }
constexpr uint32_t kAttribute[4] = { 0x00u, 0x08u, 0x10u, 0x14u }; // res_ways, bonus_ways, mode, lines/bank
constexpr uint32_t kStale           = 0x42008u;
constexpr uint32_t kMruUncapped     = 0x42018u;
constexpr uint32_t kVictims         = 0x42040u;
constexpr uint32_t kWrites          = 0x42080u;
constexpr uint32_t kCacheableWrites = 0x42088u;
constexpr uint32_t kActive          = 1u << 0;
constexpr uint32_t kInactive        = 1u << 1;
constexpr uint32_t kComplete        = 1u << 4;
constexpr uint32_t kOrBytes         = 0x43000u;
constexpr uint32_t kAndBytes        = status(32u) + 4u;

constexpr uint32_t attribute(const Slice &s, unsigned i, uint32_t banks) {
    if (i == 0u) return 0u;
    if (i == 1u) return s.bonusWays;
    if (i == 2u) return (uint32_t(s.fixed) << 8) | (s.priority << 12);
    return banks ? (s.kib * 1024u / banks / 64u) : 0u;
}

// Io requires: read(off), write(off, val) on OR view; every(off) on AND view; pause() (1 us).
template <class Io>
struct Cache {
    Io &io;
    uint32_t banks;
    static constexpr uint32_t kWaitUs = 1000u;

    bool active(const Slice &s) const {
        return (io.read(status(s.id)) & kActive) != 0u;
    }

    // Call ONLY while slice is inactive. Returns false if readback mismatches.
    bool program(const Slice &s) const {
        if (banks != kExpectedBanks) return false;
        for (unsigned i = 0u; i < 4u; ++i) {
            io.write(attributes(s.id) + kAttribute[i], attribute(s, i, banks));
        }
        bit(kWrites, s.id, s.writes);
        bit(kCacheableWrites, s.id, s.cacheableWrites);
        bit(kStale, s.id, s.stale);
        bit(kMruUncapped, s.id, true);
        bit(kVictims, s.id, true);
        for (unsigned i = 0u; i < 4u; ++i) {
            if (io.read(attributes(s.id) + kAttribute[i]) != attribute(s, i, banks)) {
                return false;
            }
        }
        return true;
    }

    // Returns false if any bank failed to finish within kWaitUs.
    bool turn(const Slice &s, bool on, uint32_t &us) const {
        const uint32_t opcode = on ? (1u << 1) : (1u << 2);
        io.write(control(s.id), opcode | 1u);
        io.write(control(s.id), opcode);
        for (us = 0u;
             !(io.every(status(s.id)) & kComplete) ||
             (io.read(status(s.id)) & (on ? kInactive : kActive));
             ++us) {
            if (us == kWaitUs) return false;
            io.pause();
        }
        io.write(clear(s.id), 1u);
        return true;
    }

private:
    void bit(uint32_t word, uint32_t id, bool set) const {
        word += (id / 32u) * 4u;
        const uint32_t old = io.read(word);
        const uint32_t mask = 1u << (id % 32u);
        io.write(word, set ? (old | mask) : (old & ~mask));
    }
};

} // namespace iceland_llcc
