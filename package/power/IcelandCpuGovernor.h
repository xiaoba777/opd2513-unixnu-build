// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from yzddmr6/onepluspad-2pro-macos (drivers/Sm8750Thermal/Governor.h) for OnePlus Pad 3 Pro (OPD2513 / SM8850P).
//
// CPU demand tracker for an SCMI performance domain using Linux PELT (kernel/sched/pelt.c):
//   - 32 ms half-life geometric decay traveling with each thread via sched_perfcontrol state.
//   - Decaying per-CPU runqueue busy utilisation preserving rapid WindowServer/Metal handoffs.
//   - Decaying ~1.48 GHz interactive activity floor cleared on >=2 ms idle and released when core idles.
//   - Mode-aware touch/input boost floors strictly subordinate to thermalCapKhz.
#pragma once
#include <stdint.h>

namespace iceland_cpu_gov {

constexpr unsigned kFracBits = 30;
constexpr uint64_t kOneFrac = uint64_t(1) << kFracBits;
constexpr uint32_t kUtilOne = 1u << 20;   // thread utilisation 1.0
constexpr uint32_t kSlotOne = 1u << 10;   // per-core snapshot 1.0

constexpr uint32_t kMaxOpps = 64u;
constexpr uint32_t kUpRateLimitMs = 1u;
constexpr uint32_t kDownRateLimitBalMs = 28u;
constexpr uint32_t kDownRateLimitLpmMs = 20u;

struct OppLevel {
  uint32_t perfVal;
  uint32_t khz;
  uint32_t latencyUs;
};

struct OppTable {
  OppLevel levels[kMaxOpps];
  uint32_t count;
};

inline uint32_t slowestAtLeast(const OppTable &dom, uint32_t khz) {
  if (!dom.count) return 0u;
  for (uint32_t i = 0; i < dom.count; ++i) {
    if (dom.levels[i].khz >= khz) return i;
  }
  return dom.count - 1u;
}

inline uint32_t fastestAtMost(const OppTable &dom, uint32_t khz) {
  if (!dom.count) return 0u;
  uint32_t best = 0u;
  for (uint32_t i = 0; i < dom.count; ++i) {
    if (dom.levels[i].khz <= khz) best = i;
  }
  return best;
}

// Interactive burst activity floor disabled (0 u): matches Y700 BaldurCpu.cpp so idle dom0 drops cleanly to floor.
constexpr uint32_t kInteractiveFloorKhz = 0u;
constexpr uint32_t kInteractiveThreshold = 512u;
constexpr uint32_t kInteractiveMax = 1024u;
constexpr uint32_t kHandoffBoost = 256u;
constexpr uint32_t kRapidWakeBoost = 192u;

// Input boost window (450 ms, renewed on each touch frame) and mode-aware perf/W floors.
constexpr uint32_t kInputBoostFloorLpmDom0Khz  = 1480000u;
constexpr uint32_t kInputBoostFloorLpmDom1Khz  = 1480000u;
constexpr uint32_t kInputBoostFloorBalDom0Khz  = 1950000u;
constexpr uint32_t kInputBoostFloorBalDom1Khz  = 2050000u;
constexpr uint32_t kInputBoostFloorPerfDom0Khz = 2600000u;
constexpr uint32_t kInputBoostFloorPerfDom1Khz = 2800000u;
constexpr uint32_t kInputBoostDurationMs = 300u;

// Mode ceilings for passively cooled tablet efficiency.
constexpr uint32_t kLowPowerCapDom0Khz = 2000000u;
constexpr uint32_t kLowPowerCapDom1Khz = 2200000u;
constexpr uint32_t kBalancedCapDom0Khz = 3100000u;
constexpr uint32_t kBalancedCapDom1Khz = 3700000u;

constexpr uint32_t boostTargetKhz(unsigned domain, uint32_t perfMode, uint32_t maxKhz = 0u) {
  if (perfMode == 0u) {
    return domain ? kInputBoostFloorLpmDom1Khz : kInputBoostFloorLpmDom0Khz;
  }
  if (perfMode == 2u) {
    return domain ? kInputBoostFloorPerfDom1Khz : kInputBoostFloorPerfDom0Khz;
  }
  if (perfMode >= 3u) {
    return domain ? (maxKhz ? maxKhz : 4224000u) : kInputBoostFloorPerfDom0Khz;
  }
  return domain ? kInputBoostFloorBalDom1Khz : kInputBoostFloorBalDom0Khz;
}

constexpr uint32_t effectiveTargetKhz(uint32_t thermalCapKhz, uint32_t utilFreqKhz, uint32_t interactiveFloorKhz) {
  const uint32_t demand = utilFreqKhz > interactiveFloorKhz ? utilFreqKhz : interactiveFloorKhz;
  return (thermalCapKhz && demand > thermalCapKhz) ? thermalCapKhz : demand;
}

// 2^(-k/32), 2^(-k/1024) and 2^(-k/32768) in Q30, k = 0..31.
constexpr uint32_t kHalf32[32] = {
  1073741824, 1050733751, 1028218693, 1006186087, 984625594, 963527098, 942880699, 922676710,
  902905651, 883558244, 864625413, 846098274, 827968132, 810226483, 792865000, 775875538,
  759250125, 742980960, 727060411, 711481005, 696235434, 681316545, 666717336, 652430958,
  638450708, 624770026, 611382493, 598281827, 585461881, 572916640, 560640218, 548626854};
constexpr uint32_t kHalf1024[32] = {
  1073741824, 1073015252, 1072289173, 1071563584, 1070838486, 1070113879, 1069389763, 1068666136,
  1067942999, 1067220351, 1066498193, 1065776523, 1065055341, 1064334647, 1063614442, 1062894723,
  1062175491, 1061456746, 1060738488, 1060020715, 1059303428, 1058586627, 1057870310, 1057154479,
  1056439131, 1055724268, 1055009888, 1054295992, 1053582579, 1052869649, 1052157201, 1051445235};
constexpr uint32_t kHalf32768[32] = {
  1073741824, 1073719111, 1073696399, 1073673687, 1073650976, 1073628265, 1073605554, 1073582844,
  1073560135, 1073537426, 1073514718, 1073492010, 1073469302, 1073446595, 1073423888, 1073401182,
  1073378477, 1073355772, 1073333067, 1073310363, 1073287659, 1073264956, 1073242253, 1073219551,
  1073196849, 1073174148, 1073151447, 1073128747, 1073106047, 1073083348, 1073060649, 1073037950};

inline uint64_t remains(uint64_t dt, uint64_t halfLife) {
  if (!halfLife) return 0;
  uint64_t halvings = dt / halfLife;
  if (halvings >= kFracBits) return 0;
  uint64_t step = ((dt - halvings * halfLife) * 32768 + halfLife / 2) / halfLife;
  if (step >= 32768) { step = 0; ++halvings; }
  uint64_t f = kHalf32[step >> 10];
  f = (f * kHalf1024[(step >> 5) & 31] + kOneFrac / 2) >> kFracBits;
  f = (f * kHalf32768[step & 31] + kOneFrac / 2) >> kFracBits;
  return f >> halvings;
}

inline uint32_t grow(uint32_t util, uint32_t one, uint64_t f) {
  return one - uint32_t((uint64_t(one - util) * f + kOneFrac / 2) >> kFracBits);
}

inline uint32_t fade(uint32_t util, uint64_t f) {
  return uint32_t((uint64_t(util) * f + kOneFrac / 2) >> kFracBits);
}

inline uint32_t moveToward(uint32_t util, uint32_t target, uint64_t f) {
  const uint64_t num = uint64_t(util) * f + uint64_t(target) * (kOneFrac - f) + kOneFrac / 2;
  return uint32_t(num >> kFracBits);
}

// Stored inside XNU thread perfcontrol_state (<= 64 B); updated only by the core switching the thread.
struct ThreadLoad {
  uint64_t stamp;
  uint32_t util;
  uint32_t fiUtil;
  uint32_t fiEst;
  uint32_t pad;
};
static_assert(sizeof(ThreadLoad) <= 64, "perfcontrol state must fit in 64 bytes");

struct CoreLoad {
  uint64_t slot;
  uint64_t fiSlot;
  uint64_t burstSlot;
  uint64_t rqStamp;
  uint64_t lastIdleStamp;
  uint32_t rqUtil;
  uint32_t rqFiUtil;
  uint32_t peak;
  // 1 while the last thread this core ran was Utility or Background. Kept
  // through idle, where that thread's load is still fading.
  uint32_t background;
  bool rqRunning;
};

constexpr unsigned kTargetPermille = 800u;
constexpr unsigned kBoostPermille = 900u;
constexpr uint32_t kMinScaleCurKhz = 1200000u;
constexpr unsigned kMinScaleWallPermille = 250u;

class Tracker {
 public:
  static constexpr unsigned kCores = 64u;
  uint64_t halfLife = 0;
  uint64_t base = 0;
  uint64_t inputBoostUntilAbs = 0;
  CoreLoad cores[kCores]{};

  void boostInput(uint64_t now, uint64_t durationAbs) {
    if (!durationAbs) return;
    const uint64_t until = now + durationAbs;
    uint64_t prev = __atomic_load_n(&inputBoostUntilAbs, __ATOMIC_RELAXED);
    while (until > prev &&
           !__atomic_compare_exchange_n(&inputBoostUntilAbs, &prev, until, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
  }

  void clearInputBoost() {
    __atomic_store_n(&inputBoostUntilAbs, 0ULL, __ATOMIC_RELEASE);
  }

  uint32_t boostFloorKhz(unsigned domain, uint64_t now, uint32_t perfMode, uint32_t maxKhz) const {
    const uint64_t until = __atomic_load_n(&inputBoostUntilAbs, __ATOMIC_ACQUIRE);
    return (until && now < until) ? boostTargetKhz(domain, perfMode, maxKhz) : 0u;
  }

  void contextSwitch(unsigned cpu, uint64_t now, ThreadLoad *off, ThreadLoad *on,
                     uint32_t curKhz = 0, uint32_t maxKhz = 0, bool floorEligible = true, uint64_t onWait = 0) {
    if (cpu >= kCores) return;
    CoreLoad &core = cores[cpu];
    const uint32_t scale =
        (maxKhz && curKhz) ? (curKhz >= maxKhz ? kUtilOne : uint32_t(uint64_t(kUtilOne) * curKhz / maxKhz))
                           : kUtilOne;

    if (core.rqStamp && now > core.rqStamp) {
      const uint64_t rf = remains(now - core.rqStamp, halfLife);
      if (off != nullptr || core.rqRunning) {
        core.rqUtil = grow(core.rqUtil, kUtilOne, rf);
        core.rqFiUtil = moveToward(core.rqFiUtil, scale, rf);
      } else {
        core.rqUtil = fade(core.rqUtil, rf);
        core.rqFiUtil = fade(core.rqFiUtil, rf);
      }
    }
    core.rqStamp = now;
    core.rqRunning = (on != nullptr);
    if (on) __atomic_store_n(&core.background, floorEligible ? 0u : 1u, __ATOMIC_RELAXED);
    const uint32_t rqWallSlot = core.rqUtil >> 10;
    const uint32_t rqFiSlot = core.rqFiUtil >> 10;

    uint32_t leftWall = 0, leftFi = 0;
    if (off) {
      if (off->stamp && now > off->stamp) {
        const uint64_t f = remains(now - off->stamp, halfLife);
        off->util = grow(off->util, kUtilOne, f);
        off->fiUtil = moveToward(off->fiUtil, scale, f);
      }
      off->stamp = now;
      if (off->fiUtil > off->fiEst) off->fiEst = off->fiUtil;
      leftWall = off->util >> 10;
      leftFi = off->fiUtil >> 10;
      const uint32_t peakWall = leftWall > rqWallSlot ? leftWall : rqWallSlot;
      uint32_t seen = __atomic_load_n(&core.peak, __ATOMIC_RELAXED);
      while (peakWall > seen &&
             !__atomic_compare_exchange_n(&core.peak, &seen, peakWall, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      }
    }

    const uint64_t since = now > base ? now - base : 0;
    const uint64_t prevBurstSlot = __atomic_load_n(&core.burstSlot, __ATOMIC_RELAXED);
    const uint64_t bStamp = base + (prevBurstSlot >> 12);
    uint32_t burst = uint32_t(prevBurstSlot & 2047u);
    if (!off && on && halfLife && core.lastIdleStamp && now >= core.lastIdleStamp &&
        (now - core.lastIdleStamp) >= (halfLife >> 2)) {
      burst = 0;
    } else if (halfLife && now > bStamp) {
      burst = fade(burst, remains(now - bStamp, halfLife >> 2));
    }
    if (on && floorEligible) {
      if (off) {
        burst += kHandoffBoost;
      } else if (halfLife && core.lastIdleStamp && now >= core.lastIdleStamp &&
                 (now - core.lastIdleStamp) < (halfLife >> 3)) {
        burst += kRapidWakeBoost;
      }
    }
    if (burst > kInteractiveMax) burst = kInteractiveMax;
    const uint64_t burstActive = (on && floorEligible) ? (1u << 11) : 0u;
    __atomic_store_n(&core.burstSlot, (since << 12) | burstActive | burst, __ATOMIC_RELAXED);

    const uint32_t idleWall = rqWallSlot > leftWall ? rqWallSlot : leftWall;
    const uint32_t idleFi = rqFiSlot > leftFi ? rqFiSlot : leftFi;
    uint64_t slot = (since << 12) | idleWall;
    uint64_t fiSlot = (since << 12) | idleFi;
    if (on) {
      core.lastIdleStamp = 0;
      if (!on->stamp) {
        on->util = kUtilOne / 4;
        on->fiUtil = kUtilOne / 4;
      } else if (now > on->stamp) {
        if (now - on->stamp > onWait && on->fiEst > on->fiUtil) {
          const uint32_t diff = on->fiEst - on->fiUtil;
          if (diff >= kUtilOne / 100) on->fiEst -= diff >> 2;
        }
        const uint64_t f = remains(now - on->stamp, halfLife);
        on->util = fade(on->util, f);
        on->fiUtil = fade(on->fiUtil, f);
      }
      on->stamp = now;
      const uint32_t activeFi = on->fiEst > on->fiUtil ? on->fiEst : on->fiUtil;
      const uint32_t inWallSlot = on->util >> 10;
      const uint32_t inFiSlot = activeFi >> 10;
      const uint32_t effWall = idleWall > inWallSlot ? idleWall : inWallSlot;
      const uint32_t effFi = idleFi > inFiSlot ? idleFi : inFiSlot;
      slot = (since << 12) | (uint64_t(1) << 11) | effWall;
      fiSlot = (since << 12) | (uint64_t(1) << 11) | effFi;
    } else {
      core.lastIdleStamp = now;
    }
    __atomic_store_n(&core.slot, slot, __ATOMIC_RELAXED);
    __atomic_store_n(&core.fiSlot, fiSlot, __ATOMIC_RELAXED);
  }

  uint32_t sample(unsigned cpu, uint64_t now) {
    if (cpu >= kCores) return 0u;
    CoreLoad &core = cores[cpu];
    const uint64_t slot = __atomic_load_n(&core.slot, __ATOMIC_RELAXED);
    const uint32_t peak = __atomic_exchange_n(&core.peak, 0u, __ATOMIC_RELAXED);
    const uint64_t stamp = base + (slot >> 12);
    const uint32_t util = uint32_t(slot & 2047u);
    const uint64_t f = now > stamp ? remains(now - stamp, halfLife) : kOneFrac;
    const uint32_t current = ((slot >> 11) & 1u) ? grow(util, kSlotOne, f) : fade(util, f);
    return current > peak ? current : peak;
  }

  uint32_t liveKhz(unsigned cpu, uint64_t now, uint32_t curKhz, uint32_t maxKhz) const {
    if (cpu >= kCores || !maxKhz) return 0u;
    const CoreLoad &core = cores[cpu];
    const uint64_t slot = __atomic_load_n(&core.slot, __ATOMIC_RELAXED);
    const uint64_t fiSlot = __atomic_load_n(&core.fiSlot, __ATOMIC_RELAXED);

    const uint64_t wStamp = base + (slot >> 12);
    const uint32_t wUtil0 = uint32_t(slot & 2047u);
    const uint64_t wf = now > wStamp ? remains(now - wStamp, halfLife) : kOneFrac;
    const uint32_t wall = ((slot >> 11) & 1u) ? grow(wUtil0, kSlotOne, wf) : fade(wUtil0, wf);
    if (wall * 1000u >= kBoostPermille * kSlotOne) return maxKhz;

    uint32_t effCur = curKhz ? curKhz : maxKhz;
    if (wall * 1000u >= kMinScaleWallPermille * kSlotOne && effCur < kMinScaleCurKhz) {
      effCur = kMinScaleCurKhz < maxKhz ? kMinScaleCurKhz : maxKhz;
    }
    const uint32_t wallKhz = uint32_t(uint64_t(effCur) * wall * 1000u / (uint64_t(kTargetPermille) * kSlotOne));

    const uint64_t fStamp = base + (fiSlot >> 12);
    const uint32_t fUtil0 = uint32_t(fiSlot & 2047u);
    const uint64_t ff = now > fStamp ? remains(now - fStamp, halfLife) : kOneFrac;
    uint32_t fi = 0;
    if ((fiSlot >> 11) & 1u) {
      const uint32_t scaleSlot =
          effCur >= maxKhz ? kSlotOne : uint32_t(uint64_t(kSlotOne) * effCur / maxKhz);
      const uint32_t moved = moveToward(fUtil0, scaleSlot, ff);
      fi = moved > fUtil0 ? moved : fUtil0;
    } else {
      fi = fade(fUtil0, ff);
    }
    const uint32_t fiKhz = uint32_t(uint64_t(maxKhz) * fi * 1000u / (uint64_t(kTargetPermille) * kSlotOne));
    const uint32_t req = wallKhz > fiKhz ? wallKhz : fiKhz;
    return req > maxKhz ? maxKhz : req;
  }

  uint32_t coreInteractiveFloorKhz(unsigned cpu, uint64_t now) const {
    if (cpu >= kCores || !halfLife) return 0u;
    const uint64_t slot = __atomic_load_n(&cores[cpu].slot, __ATOMIC_RELAXED);
    if (!((slot >> 11) & 1u)) return 0u;
    const uint64_t bSlot = __atomic_load_n(&cores[cpu].burstSlot, __ATOMIC_RELAXED);
    if (!((bSlot >> 11) & 1u)) return 0u;
    uint32_t burst = uint32_t(bSlot & 2047u);
    if (!burst) return 0u;
    const uint64_t bStamp = base + (bSlot >> 12);
    if (now > bStamp) burst = fade(burst, remains(now - bStamp, halfLife >> 2));
    return burst >= kInteractiveThreshold ? kInteractiveFloorKhz : 0u;
  }

  uint32_t domainInteractiveFloorKhz(uint64_t coreMask, uint64_t now) const {
    for (uint64_t m = coreMask; m; m &= m - 1) {
      const unsigned cpu = unsigned(__builtin_ctzll(m));
      if (coreInteractiveFloorKhz(cpu, now)) return kInteractiveFloorKhz;
    }
    return 0u;
  }

  uint32_t domainDemandKhz(uint64_t coreMask, uint64_t now, uint32_t curKhz, uint32_t maxKhz,
                           uint32_t thermalCapKhz = 0, unsigned domain = 0, uint32_t perfMode = 1u,
                           uint32_t extraFloorKhz = 0u, uint32_t backgroundKhz = 0u) const {
    // backgroundKhz (0: none) limits what Utility and Background work alone may
    // ask for. Any other thread in the domain still raises it at once.
    uint32_t peak = 0u;
    for (uint64_t m = coreMask; m; m &= m - 1) {
      const unsigned cpu = unsigned(__builtin_ctzll(m));
      uint32_t req = liveKhz(cpu, now, curKhz, maxKhz);
      if (backgroundKhz && req > backgroundKhz && cpu < kCores &&
          __atomic_load_n(&cores[cpu].background, __ATOMIC_RELAXED)) req = backgroundKhz;
      if (req > peak) peak = req;
    }
    const uint32_t burstFloor = domainInteractiveFloorKhz(coreMask, now);
    const uint32_t boostFloor = boostFloorKhz(domain, now, perfMode, maxKhz);
    uint32_t floorKhz = boostFloor > burstFloor ? boostFloor : burstFloor;
    if (extraFloorKhz > floorKhz) floorKhz = extraFloorKhz;
    const uint32_t cap = thermalCapKhz ? thermalCapKhz : maxKhz;
    return effectiveTargetKhz(cap, peak, floorKhz);
  }
};

enum class FastRequest { Demand, RiseOnly, Clamp };

struct SchedutilDomain {
  uint64_t rateLimitAbs = 0;
  uint64_t downRateLimitAbs = 0;
  uint64_t lastUpdate = 0;
  uint32_t nextLevel = 0;
  uint32_t maxLevel = 0;

  bool shouldUpdate(uint64_t now, bool rising = true) const {
    const uint64_t prev = __atomic_load_n(&lastUpdate, __ATOMIC_ACQUIRE);
    const uint64_t downLimit = rising ? 0 : __atomic_load_n(&downRateLimitAbs, __ATOMIC_ACQUIRE);
    const uint64_t limit = downLimit ? downLimit : rateLimitAbs;
    return !prev || (now >= prev && now - prev >= limit);
  }

  uint32_t clampLevel(uint32_t target) const {
    const uint32_t cap = __atomic_load_n(&maxLevel, __ATOMIC_ACQUIRE);
    return target > cap ? cap : target;
  }
};

}  // namespace iceland_cpu_gov
