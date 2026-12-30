// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "IcelandCpuGovernor.h"

namespace iceland_cpu_gov {

// One count word followed by complete three- or five-word descriptions.
// A truncated v4 page must not shift all subsequent records by two words.
inline unsigned descriptorStride(unsigned words, unsigned count) {
    if (!count || words <= 1 || (words - 1) % count) return 0;
    const unsigned stride = (words - 1) / count;
    return stride == 3 || stride == 5 ? stride : 0;
}

inline bool decodeOpp(const uint32_t *w, unsigned stride, uint32_t sustained,
                      uint32_t sustainedKhz, uint32_t mult, OppLevel &opp) {
    if (stride != 3 && stride != 5) return false;
    const uint32_t raw = w[0];
    const uint64_t maxLevel = uint64_t(sustained) + 24;
    const uint32_t freq = stride == 5 ? w[3] : 0;
    // SM8850P PDP-SCMI v4 reports kHz in words 0/3 and a zero-based
    // fast-channel level in word 4. Legacy descriptors carry the level in word 0.
    const bool indexed = stride == 5 && sustained && raw > maxLevel;
    if (indexed) {
        if (w[4] > maxLevel) return false;
    } else {
        // Without domain metadata a frequency-shaped word is not a known command ID.
        if (!raw || (sustained && raw > maxLevel) || (stride == 5 && !sustained && raw > 10000))
            return false;
    }
    uint64_t khz;
    if (freq) khz = mult ? uint64_t(freq) * mult / 1000 : freq;
    else if (indexed) khz = raw;
    else if (sustained && sustainedKhz) khz = uint64_t(raw) * sustainedKhz / sustained;
    else khz = raw > 10000 ? raw : uint64_t(raw) * 1000;
    if (!khz || khz > 0xffffffffULL) return false;
    opp = {indexed ? w[4] : raw, uint32_t(khz), w[2] & 0xffffu};
    return true;
}

// A successful zero read is valid. Failed transfers may leave stale payloads.
inline bool readLevel(const OppTable &dom, int rc, unsigned words, uint32_t perf, uint32_t &idx) {
    if (rc != 0 || !words) return false;
    for (uint32_t i = 0; i < dom.count; ++i) {
        if (dom.levels[i].perfVal == perf) {
            idx = i;
            return true;
        }
    }
    return false;
}

inline uint32_t effectiveMode(uint32_t mode, bool systemLpm) {
    return mode == 1 && systemLpm ? 0 : mode;
}

struct CpuLimits {
    int32_t emergency, severe, hot, cool; // tenths of a degree C
};

inline CpuLimits cpuLimits(uint32_t mode, bool manual) {
    if (manual) return {1040, 1010, 960, 910};
    if (mode >= 2) return {990, 930, 860, 800};
    if (mode == 0) return {860, 780, 700, 640};
    return {900, 830, 760, 700};
}

constexpr int32_t kBatteryHot = 395, kBatterySevere = 415, kBatteryEmergency = 435;

struct CpuCaps {
    uint32_t boot, balanced, lowPower, hot, severe, perfHot, perfSevere, emergency, battery;
    uint32_t bootQuiet, wakeBalanced, wakeLowPower;

    void init(const OppTable &dom, unsigned domain, uint32_t bootIndex) {
        boot = bootIndex;
        const auto cap = [&](uint32_t khz) {
            const uint32_t i = fastestAtMost(dom, khz);
            return i < boot ? i : boot;
        };
        balanced = cap(domain ? kBalancedCapDom1Khz : kBalancedCapDom0Khz);
        lowPower = cap(domain ? kLowPowerCapDom1Khz : kLowPowerCapDom0Khz);
        hot = cap(domain ? 2200000u : 1950000u);
        severe = cap(domain ? 1650000u : 1500000u);
        perfHot = cap(domain ? 2800000u : 2400000u);
        perfSevere = cap(domain ? 2200000u : 1950000u);
        emergency = cap(domain ? 1200000u : 1100000u);
        battery = cap(1200000u);
        bootQuiet = cap(2200000u);
        wakeBalanced = cap(2100000u);
        wakeLowPower = cap(1600000u);
    }

    uint32_t effective(uint32_t thermal, uint32_t mode, bool booting, bool quietWake) const {
        if (mode >= 2) return thermal;
        uint32_t limit = mode ? balanced : lowPower;
        if (booting && bootQuiet < limit) limit = bootQuiet;
        const uint32_t wake = mode ? wakeBalanced : wakeLowPower;
        if (quietWake && wake < limit) limit = wake;
        return thermal < limit ? thermal : limit;
    }
};

struct CpuThermal {
    uint32_t level;
    uint64_t holdUntilNs;

    void sample(const CpuCaps &caps, uint32_t mode, bool manual, int32_t die, int32_t batt,
                uint64_t nowNs, bool allowClimb) {
        const CpuLimits limits = cpuLimits(mode, manual);
        const bool perf = mode >= 2 || manual;
        const uint32_t hot = perf ? caps.perfHot : caps.hot;
        // Start derating from the active profile, even when boot allows a higher OPP.
        if (die >= limits.hot || batt >= kBatteryHot)
            level = caps.effective(level, mode, false, false);
        // Enforce battery protection even with an unavailable die sensor.
        if (batt >= kBatteryEmergency) {
            holdUntilNs = nowNs + 4000000000ULL;
            reduce(caps.battery, kMaxOpps);
        }
        if (die >= limits.emergency) {
            hold(nowNs + (manual ? 500000000ULL : 2000000000ULL));
            reduce(caps.emergency, manual ? 2u : 4u);
        } else if (die >= limits.severe || batt >= kBatterySevere) {
            hold(nowNs + (manual ? 500000000ULL : 1000000000ULL));
            reduce(perf ? caps.perfSevere : caps.severe, manual ? 1u : 2u);
        } else if (die >= limits.hot || batt >= kBatteryHot) {
            reduce(hot, 1u);
        } else if (allowClimb && die > -1000 && die <= limits.cool && batt > -1000 &&
                   batt < 390 && nowNs >= holdUntilNs) {
            const uint32_t next = level + (manual ? 4u : 2u);
            level = next < caps.boot ? next : caps.boot;
        }
    }

private:
    void hold(uint64_t until) {
        if (until > holdUntilNs) holdUntilNs = until;
    }
    void reduce(uint32_t target, uint32_t step) {
        if (level > target) level -= level - target < step ? level - target : step;
    }
};

} // namespace iceland_cpu_gov
