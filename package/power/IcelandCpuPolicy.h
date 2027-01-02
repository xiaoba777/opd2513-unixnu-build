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
    return {950, 900, 840, 760};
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
        hot = cap(domain ? 2850000u : 2450000u);
        severe = cap(domain ? 2100000u : 1850000u);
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


// Monitor polling backoff when both domains sit quietly at their floor OPP and stay cool.
// Adapted conceptually from bobsixsixsix-boop/legion-y700-macos (BaldurCpuIdle.h).
struct CpuMonitorIdleBackoff {
    static constexpr uint32_t kNormalMs = 200u;
    static constexpr uint32_t kDefaultLongMs = 1000u;
    static constexpr uint32_t kMaxMs = 5000u;
    static constexpr uint32_t kSettleMs = 2000u;
    static constexpr uint32_t kQuietUtilPct = 5u;
    static constexpr int32_t kCoolDieDeci = 650;
    static constexpr int32_t kCoolBattDeci = 380;

    uint32_t longMs = kDefaultLongMs; // 0 disables backoff (always kNormalMs)
    uint32_t quietMs = 0u;

    static constexpr uint32_t clamp(uint32_t ms) {
        return ms <= kNormalMs ? 0u : (ms > kMaxMs ? kMaxMs : ms);
    }

    uint32_t next(bool atFloor, uint32_t peakUtilPct, bool throttled, bool boostActive,
                  int32_t maxDieDeci, int32_t battDeci, uint32_t dtMs) {
        if (!longMs || !atFloor || peakUtilPct > kQuietUtilPct || throttled || boostActive ||
            maxDieDeci >= kCoolDieDeci || battDeci >= kCoolBattDeci) {
            quietMs = 0u;
            return kNormalMs;
        }
        if (quietMs < kSettleMs) {
            const uint32_t remain = kSettleMs - quietMs;
            quietMs += dtMs < remain ? dtMs : remain;
        }
        return quietMs >= kSettleMs ? longMs : kNormalMs;
    }
};

// Opt-in dark-screen CPU ceiling (iceland-cpu-dark=1, default OFF).
// Caps background wakeups while display is dark unless sustained work lasts >= kSustainedMs.
// Adapted conceptually from bobsixsixsix-boop/legion-y700-macos (BaldurCpuDark.h).
struct CpuDarkCapPolicy {
    static constexpr uint32_t kDarkDom0Khz = 1785000u;
    static constexpr uint32_t kDarkDom1Khz = 1862000u;
    static constexpr uint32_t kWorkUtilPct = 50u;
    static constexpr uint32_t kSustainedMs = 10000u;
    static constexpr uint32_t kGoneMs = 3000u;

    uint32_t workMs = 0u;
    uint32_t goneMs = 0u;

    bool hold(bool dark, uint32_t peakUtilPct, uint32_t dtMs) {
        if (peakUtilPct >= kWorkUtilPct) {
            goneMs = 0u;
            const uint32_t remain = kSustainedMs - workMs;
            workMs += dtMs < remain ? dtMs : remain;
        } else {
            if (workMs < kSustainedMs) {
                workMs -= dtMs < workMs ? dtMs : workMs;
            }
            const uint32_t gRemain = kGoneMs - goneMs;
            goneMs += dtMs < gRemain ? dtMs : gRemain;
            if (goneMs == kGoneMs) workMs = 0u;
        }
        return dark && workMs < kSustainedMs;
    }
};

struct CpuBandwidthPolicy {
    static constexpr uint32_t kBusyEnterTotalPct = 200u;
    static constexpr uint32_t kBusyLeaveTotalPct = 100u;
    static constexpr uint32_t kFlatEnterTotalPct = 320u;
    static constexpr uint32_t kFlatLeaveTotalPct = 180u;
    static constexpr uint32_t kSingleCoreSaturatedPct = 95u;
    static constexpr uint32_t kSaturatedMs = 600u;
    static constexpr uint32_t kUpLooks = 2u;
    static constexpr uint32_t kHoldMs = 1000u;

    bool busy = false;
    bool flat = false;
    uint32_t busyOver = 0u;
    uint32_t flatOver = 0u;
    uint32_t busyQuietMs = 0u;
    uint32_t flatQuietMs = 0u;
    uint32_t satMs = 0u;

    void reset() {
        busy = false;
        flat = false;
        busyOver = 0u;
        flatOver = 0u;
        busyQuietMs = 0u;
        flatQuietMs = 0u;
        satMs = 0u;
    }

    void update(bool dark, uint32_t peakUtilPct, uint32_t totalUtilPct, uint32_t dtMs) {
        if (!dark && peakUtilPct >= kSingleCoreSaturatedPct) {
            const uint32_t remain = kSaturatedMs - satMs;
            satMs += dtMs < remain ? dtMs : remain;
        } else {
            satMs = 0u;
        }
        const bool singleSat = (satMs >= kSaturatedMs);
        if (dark) {
            busy = (totalUtilPct >= 200u);
            flat = (totalUtilPct >= 320u);
            busyOver = 0u;
            flatOver = 0u;
            busyQuietMs = 0u;
            flatQuietMs = 0u;
        } else {
            const bool enterBusy = (totalUtilPct >= kBusyEnterTotalPct) || singleSat;
            const bool stayBusy = (totalUtilPct >= kBusyLeaveTotalPct) || (peakUtilPct >= 90u && busy);
            if (enterBusy) {
                busyQuietMs = 0u;
                if (!busy && ++busyOver >= kUpLooks) {
                    busy = true;
                    busyOver = 0u;
                }
            } else {
                busyOver = 0u;
                if (busy) {
                    if (stayBusy) {
                        busyQuietMs = 0u;
                    } else {
                        const uint32_t remain = kHoldMs - busyQuietMs;
                        busyQuietMs += dtMs < remain ? dtMs : remain;
                        if (busyQuietMs >= kHoldMs) {
                            busy = false;
                            busyQuietMs = 0u;
                        }
                    }
                }
            }

            const bool enterFlat = (totalUtilPct >= kFlatEnterTotalPct);
            const bool stayFlat = (totalUtilPct >= kFlatLeaveTotalPct);
            if (enterFlat) {
                flatQuietMs = 0u;
                if (!flat && ++flatOver >= kUpLooks) {
                    flat = true;
                    flatOver = 0u;
                }
            } else {
                flatOver = 0u;
                if (flat) {
                    if (stayFlat) {
                        flatQuietMs = 0u;
                    } else {
                        const uint32_t remain = kHoldMs - flatQuietMs;
                        flatQuietMs += dtMs < remain ? dtMs : remain;
                        if (flatQuietMs >= kHoldMs) {
                            flat = false;
                            flatQuietMs = 0u;
                        }
                    }
                }
            }
        }
        if (flat) busy = true;
    }
};

} // namespace iceland_cpu_gov
