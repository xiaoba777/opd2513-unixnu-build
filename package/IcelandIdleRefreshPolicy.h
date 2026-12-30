// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure policy for opt-in seamless 120 <-> 60 Hz idle display refresh (iceland-idle-hz=60, default OFF).
// Verified against OPD2513 XN251_P_D_A0024 DFPS timings in IcelandDpuDirect.cpp:
//   - 120 Hz: vact=2400, vpw=2, vbp=272, vfp=26   -> vtotal=2700
//   -  60 Hz: vact=2400, vpw=2, vbp=272, vfp=2726 -> vtotal=5400 (VFP-only change)
// Adapted conceptually from bobsixsixsix-boop/legion-y700-macos (BaldurIdleRefresh.h & BaldurQuiet.h).
#pragma once

#include <stdint.h>

namespace iceland_idle_refresh {

constexpr uint32_t kVtotal120 = 2700u;
constexpr uint32_t kVtotal60  = 5400u;
constexpr uint32_t kMostPerSec = 13u;
constexpr uint32_t kKept = kMostPerSec + 1u;
constexpr uint32_t kRunBurst = 4u;
constexpr uint64_t kApartUs = 72000ULL;
constexpr uint64_t kSecondUs = 1000000ULL;
constexpr uint64_t kNoInputUs = 2000000ULL;
constexpr uint64_t kHandUs = 3000000ULL;
constexpr uint64_t kHoldUs = 10000000ULL;

constexpr uint32_t vtotalForHz(uint32_t hz) {
    return hz == 120u ? kVtotal120 : (hz == 60u ? kVtotal60 : 0u);
}

// Validate that a seamless VFP-only timing swap matches hardware state and keeps
// programmable fetch strictly inside the target frame.
inline const char *validateSeamlessVtotal(
    uint32_t fromVtotal,
    uint32_t toVtotal,
    uint32_t htotal,
    uint32_t curIntfPeriod,
    uint32_t curDsiVtotal,
    uint32_t progFetch,
    bool progFetchEnabled) {
    if (!fromVtotal || !toVtotal || fromVtotal > 0xffffu || toVtotal > 0xffffu) {
        return "vtotal out of range";
    }
    if (!htotal || curIntfPeriod != fromVtotal * htotal) {
        return "INTF period mismatch";
    }
    if (curDsiVtotal != fromVtotal - 1u) {
        return "DSI V_TOTAL mismatch";
    }
    if (progFetchEnabled && progFetch >= toVtotal * htotal) {
        return "prog fetch exceeds target frame";
    }
    return nullptr;
}

struct IdleRefreshPolicy {
    uint64_t recent[kKept]{};
    uint32_t at = 0u;
    uint32_t run = 0u;
    uint64_t lastFlipUs = 0ULL;
    uint64_t movedUs = 0ULL;
    uint64_t lastInputUs = 0ULL;
    uint32_t baseHz = 120u;
    uint32_t activeHz = 120u;
    uint32_t idleTargetHz = 0u; // 0 = disabled, 60 = enabled
    uint32_t asleep = 0u;

    void configure(uint32_t targetHz, uint32_t initialBaseHz) {
        __atomic_store_n(&idleTargetHz, targetHz == 60u ? 60u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&baseHz, initialBaseHz, __ATOMIC_RELEASE);
        __atomic_store_n(&activeHz, initialBaseHz, __ATOMIC_RELEASE);
    }

    void setBaseHz(uint32_t hz) {
        __atomic_store_n(&baseHz, hz, __ATOMIC_RELEASE);
        __atomic_store_n(&activeHz, hz, __ATOMIC_RELEASE);
    }

    void setActiveHz(uint32_t hz) {
        __atomic_store_n(&activeHz, hz, __ATOMIC_RELEASE);
    }

    void setAsleep(bool isAsleep) {
        __atomic_store_n(&asleep, isAsleep ? 1u : 0u, __ATOMIC_RELEASE);
    }

    // Returns true if panel is currently idled at 60 Hz and motion requires immediate restore to 120 Hz.
    bool onFlip(uint64_t nowUs) {
        const uint64_t prev = __atomic_load_n(&lastFlipUs, __ATOMIC_RELAXED);
        const uint32_t curRun = (prev && nowUs >= prev && (nowUs - prev) < kApartUs) ? (run + 1u) : 1u;
        run = curRun;
        __atomic_store_n(&lastFlipUs, nowUs, __ATOMIC_RELAXED);
        const uint32_t slot = __atomic_load_n(&at, __ATOMIC_RELAXED);
        const uint64_t oldest = __atomic_load_n(&recent[(slot + 1u) % kKept], __ATOMIC_RELAXED);
        const bool burst = (curRun >= kRunBurst) || (oldest != 0ULL && nowUs < oldest + kSecondUs);
        if (burst) {
            __atomic_store_n(&movedUs, nowUs, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&recent[slot], nowUs, __ATOMIC_RELAXED);
        __atomic_store_n(&at, (slot + 1u) % kKept, __ATOMIC_RELEASE);
        return burst &&
               __atomic_load_n(&idleTargetHz, __ATOMIC_ACQUIRE) == 60u &&
               __atomic_load_n(&baseHz, __ATOMIC_ACQUIRE) == 120u &&
               __atomic_load_n(&activeHz, __ATOMIC_ACQUIRE) == 60u &&
               __atomic_load_n(&asleep, __ATOMIC_ACQUIRE) == 0u;
    }

    // Returns true if panel is currently idled at 60 Hz and user input requires immediate restore to 120 Hz.
    bool onInput(uint64_t nowUs) {
        __atomic_store_n(&lastInputUs, nowUs, __ATOMIC_RELEASE);
        return __atomic_load_n(&idleTargetHz, __ATOMIC_ACQUIRE) == 60u &&
               __atomic_load_n(&baseHz, __ATOMIC_ACQUIRE) == 120u &&
               __atomic_load_n(&activeHz, __ATOMIC_ACQUIRE) == 60u &&
               __atomic_load_n(&asleep, __ATOMIC_ACQUIRE) == 0u;
    }

    uint32_t desiredHz(uint64_t nowUs) const {
        const uint32_t base = __atomic_load_n(&baseHz, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&idleTargetHz, __ATOMIC_ACQUIRE) != 60u ||
            base != 120u ||
            __atomic_load_n(&asleep, __ATOMIC_ACQUIRE) != 0u) {
            return base;
        }
        const uint64_t hand = __atomic_load_n(&lastInputUs, __ATOMIC_ACQUIRE);
        if (nowUs < hand + kNoInputUs) {
            return 120u;
        }
        const uint64_t moved = __atomic_load_n(&movedUs, __ATOMIC_ACQUIRE);
        if (moved == 0ULL) {
            return 60u;
        }
        const uint64_t quietWindow = (moved < hand + kHandUs) ? kSecondUs : kHoldUs;
        return nowUs >= moved + quietWindow ? 60u : 120u;
    }
};

} // namespace iceland_idle_refresh
