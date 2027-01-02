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


// Balanced mode's ceiling between full speed and the CpuThermal guard above,
// which keeps its own trips and always wins. Instead of a fixed trip it steers
// toward a die temperature, looking ahead along the trend, so that
//   - a short burst runs at full speed on credit, and only lasting heat costs clock;
//   - the clock settles where the tablet can hold it, not between two levels;
//   - a warm shell (the battery stands for it) lowers the aim and the credit;
//   - someone at the screen gets a higher aim and a higher floor than work alone.
// Credit that is spent and comes back follows BaldurTop in
// bobsixsixsix-boop/legion-y700-macos. Integer arithmetic only: kernel code.
struct CpuHeatBudget {
    static constexpr int32_t kNoReading = -1000;
    // Tenths of a degree C. Measured on the tablet with eight busy cores for 90 s:
    // aimed at 70 C the die stayed at 70.6 C and did 24 % less work than with the
    // fixed trips alone, which let it stand at 87 C. These are between the two.
    static constexpr int32_t kAimInteractive = 790, kAimAlone = 770;
    static constexpr int32_t kCoolShell = 365, kWarmShell = 415;
    static constexpr int32_t kWarmShellDrop = 100;  // off the aim at kWarmShell
    static constexpr int32_t kDeadband = 15;
    static constexpr int32_t kFreshBelow = 60;      // this far under the aim a touch gets everything back
    static constexpr int32_t kLookAheadMs = 500, kMostRise = 80, kMostFall = 30;
    static constexpr uint32_t kFilterMs = 300u;
    static constexpr uint32_t kCreditCoolMs = 3000u, kCreditWarmMs = 500u;
    static constexpr uint32_t kInteractiveHoldMs = 2000u;
    static constexpr uint32_t kDownKhzPerDeciMs = 8u, kUpKhzPerDeciMs = 4u;
    static constexpr uint32_t kMostStepMs = 400u, kGapMs = 1500u;

    struct Input {
        int32_t dieDeci = kNoReading, battDeci = kNoReading;
        bool interactive = false;
        uint32_t maxKhz = 0;   // the mode's own ceiling
        uint32_t dtMs = 0;
    };

    uint32_t capKhz = 0;       // 0: not started, everything allowed
    uint32_t creditMs = kCreditCoolMs;
    uint32_t touchedMs = 0;    // left of the interactive hold
    int32_t filtered = kNoReading, predicted = kNoReading, aim = kAimInteractive;

    void reset() { *this = {}; }
    bool limits(uint32_t maxKhz) const { return capKhz && capKhz < maxKhz; }

    static constexpr int32_t shellWarmth(int32_t battDeci) { // 0 cool .. 50 warm
        return battDeci <= kCoolShell ? 0 : battDeci >= kWarmShell ? kWarmShell - kCoolShell : battDeci - kCoolShell;
    }
    static constexpr int32_t aimFor(int32_t battDeci, bool interactive) {
        return (interactive ? kAimInteractive : kAimAlone) -
               shellWarmth(battDeci) * kWarmShellDrop / (kWarmShell - kCoolShell);
    }
    static constexpr uint32_t creditFor(int32_t battDeci) {
        return kCreditCoolMs - uint32_t(shellWarmth(battDeci)) * (kCreditCoolMs - kCreditWarmMs) /
                                   uint32_t(kWarmShell - kCoolShell);
    }
    // The touch boost's own target while somebody is there, so that it is never cut.
    static constexpr uint32_t floorKhz(unsigned domain, bool interactive) {
        return interactive ? (domain ? kInputBoostFloorBalDom1Khz : kInputBoostFloorBalDom0Khz)
                           : (domain ? 1700000u : 1550000u);
    }

    uint32_t update(unsigned domain, const Input &in) {
        if (!capKhz || capKhz > in.maxKhz) capKhz = in.maxKhz;
        const bool wasInteractive = touchedMs != 0u;
        if (in.interactive) touchedMs = kInteractiveHoldMs;
        else touchedMs -= in.dtMs < touchedMs ? in.dtMs : touchedMs;
        const bool interactive = touchedMs != 0u;
        const uint32_t floor = floorKhz(domain, interactive) < in.maxKhz ? floorKhz(domain, interactive) : in.maxKhz;
        aim = aimFor(in.battDeci, interactive);
        const uint32_t most = creditFor(in.battDeci);
        if (creditMs > most) creditMs = most;

        // A missing TSENS reading isn't evidence of cooling. Even a fresh touch
        // must respect the fallback ceiling until this domain reports again.
        if (in.dieDeci <= kNoReading) {
            filtered = predicted = kNoReading;
            creditMs = 0;
            const uint32_t fallback = floorKhz(domain, false);
            if (capKhz > fallback) capKhz = fallback;
            return capKhz;
        }
        int32_t ahead = 0;
        if (filtered <= kNoReading || !in.dtMs || in.dtMs > kGapMs) {
            filtered = in.dieDeci;
        } else {
            const int32_t before = filtered, dt = int32_t(in.dtMs);
            filtered += (in.dieDeci - filtered) * dt / (int32_t(kFilterMs) + dt);
            ahead = (filtered - before) * kLookAheadMs / dt;
            if (ahead > kMostRise) ahead = kMostRise;
            if (ahead < -kMostFall) ahead = -kMostFall;
        }
        predicted = filtered + ahead;

        const uint32_t step = in.dtMs < kMostStepMs ? in.dtMs : kMostStepMs;
        const int32_t room = aim - predicted;
        if (interactive && !wasInteractive && room >= kFreshBelow && creditMs >= most / 2u) {
            capKhz = in.maxKhz;
        } else if (room < -kDeadband) {
            const uint32_t spend = interactive ? step : step * 2u;
            if (creditMs > spend) {
                creditMs -= spend;
            } else {
                creditMs = 0u;
                const uint32_t cut = uint32_t(-room) * kDownKhzPerDeciMs * step;
                capKhz = capKhz > floor + cut ? capKhz - cut : floor;
            }
        } else if (room > kDeadband) {
            const uint32_t give = uint32_t(room) * kUpKhzPerDeciMs * step;
            capKhz = in.maxKhz - capKhz > give ? capKhz + give : in.maxKhz;
            if (room > 2 * kDeadband) creditMs = most - creditMs > step / 2u ? creditMs + step / 2u : most;
        }
        if (capKhz < floor) capKhz = floor;
        return capKhz;
    }

    // What Utility and Background work alone may ask for: from the clock where a
    // cycle is cheap up to more of it while the die is far under the aim.
    uint32_t backgroundKhz(unsigned domain) const {
        const uint32_t low = domain ? 1900000u : 1700000u, high = domain ? 2700000u : 2400000u;
        if (predicted <= kNoReading) return low;
        const int32_t room = aim - predicted;
        constexpr int32_t kFullRoom = 250;
        return room <= 0 ? low : room >= kFullRoom ? high
                                 : low + (high - low) / uint32_t(kFullRoom) * uint32_t(room);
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
