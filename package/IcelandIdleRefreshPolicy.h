// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opt-in seamless 120 <-> 60 Hz idle display refresh (iceland-idle-hz=60 in the Y700 4K profile).
// Verified against OPD2513 XN251_P_D_A0024 DFPS timings in IcelandDpuDirect.cpp:
//   - 120 Hz: vact=2400, vpw=2, vbp=272, vfp=26   -> vtotal=2700
//   -  60 Hz: vact=2400, vpw=2, vbp=272, vfp=2726 -> vtotal=5400 (VFP-only change)
// Adapted conceptually from bobsixsixsix-boop/legion-y700-macos (BaldurIdleRefresh.h & BaldurQuiet.h).
#pragma once

#include <stdint.h>
#include <string.h>

namespace iceland_idle_refresh {

constexpr uint32_t kVtotal120 = 2700u;
constexpr uint32_t kVtotal60  = 5400u;
constexpr uint32_t kMostPerSec = 13u;
constexpr uint32_t kKept = kMostPerSec + 1u;
constexpr uint32_t kRunBurst = 4u;
constexpr uint64_t kFastPairUs = 23000ULL;
constexpr uint64_t kBoostPeriodUs = 150000ULL;
constexpr uint64_t kScrollTailUs = 1500000ULL;
constexpr uint64_t kApartUs = 72000ULL;
constexpr uint64_t kSecondUs = 1000000ULL;
constexpr uint64_t kNoInputUs = 2000000ULL;
constexpr uint64_t kHandUs = 3000000ULL;
constexpr uint64_t kHoldUs = 10000000ULL;

// IOHIDSystem can return a serializer instead of an OSNumber. Unknown input
// state is treated as active, never as permission to slow the panel.
inline uint64_t parseHidIdleUs(const char *xml) {
    if (!xml || strncmp(xml, "<integer", 8) != 0 || (xml[8] != ' ' && xml[8] != '>')) return 0;
    const char *cursor = strchr(xml, '>');
    if (!cursor) return 0;
    ++cursor;
    const bool hexadecimal = cursor[0] == '0' && (cursor[1] == 'x' || cursor[1] == 'X');
    if (hexadecimal) cursor += 2;
    const uint32_t radix = hexadecimal ? 16u : 10u;
    uint64_t nanoseconds = 0;
    while (*cursor != '<') {
        const char character = *cursor++;
        uint32_t digit;
        if (character >= '0' && character <= '9') digit = character - '0';
        else if (hexadecimal && character >= 'A' && character <= 'F') digit = character - 'A' + 10;
        else if (hexadecimal && character >= 'a' && character <= 'f') digit = character - 'a' + 10;
        else return 0;
        if (nanoseconds > (UINT64_MAX - digit) / radix) return 0;
        nanoseconds = nanoseconds * radix + digit;
    }
    return strncmp(cursor, "</integer>", 10) == 0 ? nanoseconds / 1000ULL : 0;
}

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
    uint32_t curDsiTotal,
    uint32_t progFetch,
    bool progFetchEnabled) {
    if (!((fromVtotal == kVtotal120 && toVtotal == kVtotal60) ||
          (fromVtotal == kVtotal60 && toVtotal == kVtotal120))) {
        return "not a 120/60 Hz transition";
    }
    if (!htotal || htotal > 0xffffu || curIntfPeriod != fromVtotal * htotal) {
        return "INTF period mismatch";
    }
    if (curDsiTotal != (((fromVtotal - 1u) << 16) | (htotal - 1u))) {
        return "DSI totals mismatch";
    }
    // Even on the way down, leave a valid fetch event for the trip back.
    if (progFetchEnabled && progFetch >= kVtotal120 * htotal) {
        return "prog fetch exceeds shortest frame";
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
    uint64_t fastPairUs = 0ULL;
    uint64_t lastMotionCheckUs = 0ULL;
    uint64_t lastBoostUs = 0ULL;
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

    // Ask the worker to check HID on the first flip, even at a fixed rate.
    // Only actual input or sustained motion should change the scan rate.
    bool onFlip(uint64_t nowUs) {
        const uint64_t prev = __atomic_load_n(&lastFlipUs, __ATOMIC_RELAXED);
        const uint32_t curRun = (prev && nowUs >= prev && (nowUs - prev) < kApartUs) ? (run + 1u) : 1u;
        run = curRun;
        __atomic_store_n(&lastFlipUs, nowUs, __ATOMIC_RELAXED);
        const uint32_t slot = __atomic_load_n(&at, __ATOMIC_RELAXED);
        const uint64_t oldest = __atomic_load_n(&recent[(slot + 1u) % kKept], __ATOMIC_RELAXED);
        const bool burst = (curRun >= kRunBurst) || (oldest != 0ULL && nowUs < oldest + kSecondUs);
        const bool fastPair = curRun >= 2u && nowUs > prev && nowUs - prev <= kFastPairUs;
        if (fastPair) __atomic_store_n(&fastPairUs, nowUs, __ATOMIC_RELEASE);
        if (burst) {
            __atomic_store_n(&movedUs, nowUs, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&recent[slot], nowUs, __ATOMIC_RELAXED);
        __atomic_store_n(&at, (slot + 1u) % kKept, __ATOMIC_RELEASE);
        if (__atomic_load_n(&idleTargetHz, __ATOMIC_ACQUIRE) != 60u ||
            __atomic_load_n(&asleep, __ATOMIC_ACQUIRE)) return false;
        const bool idled = __atomic_load_n(&baseHz, __ATOMIC_ACQUIRE) == 120u &&
                           __atomic_load_n(&activeHz, __ATOMIC_ACQUIRE) == 60u;
        // Keep checking for new input while an animation is already running.
        if (curRun == 1u || (idled && (fastPair || burst)) ||
            (burst && nowUs - lastMotionCheckUs >= kBoostPeriodUs)) {
            lastMotionCheckUs = nowUs;
            return true;
        }
        return false;
    }

    // Worker only. Extend the normal input boost through inertial scrolling,
    // not through unrelated animation or a stationary pointer.
    bool shouldBoostScroll(uint64_t nowUs, uint64_t hidIdleUs) {
        const uint64_t latest = __atomic_load_n(&lastFlipUs, __ATOMIC_ACQUIRE);
        if (!latest || nowUs < latest || nowUs - latest >= kApartUs ||
            __atomic_load_n(&asleep, __ATOMIC_ACQUIRE)) return false;
        const uint64_t touch = __atomic_load_n(&lastInputUs, __ATOMIC_ACQUIRE);
        const bool recentTouch = touch && nowUs >= touch && nowUs - touch < kScrollTailUs;
        if (!recentTouch && (hidIdleUs == 0 || hidIdleUs >= kScrollTailUs)) return false;
        if (lastBoostUs && nowUs - lastBoostUs < kBoostPeriodUs) return false;
        lastBoostUs = nowUs;
        return true;
    }

    // Returns true if panel is currently idled at 60 Hz and user input requires immediate restore to 120 Hz.
    bool onInput(uint64_t nowUs) {
        __atomic_store_n(&lastInputUs, nowUs, __ATOMIC_RELEASE);
        return __atomic_load_n(&idleTargetHz, __ATOMIC_ACQUIRE) == 60u &&
               __atomic_load_n(&baseHz, __ATOMIC_ACQUIRE) == 120u &&
               __atomic_load_n(&activeHz, __ATOMIC_ACQUIRE) == 60u &&
               __atomic_load_n(&asleep, __ATOMIC_ACQUIRE) == 0u;
    }

    uint32_t desiredHz(uint64_t nowUs, uint64_t hidIdleUs) const {
        const uint32_t base = __atomic_load_n(&baseHz, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&idleTargetHz, __ATOMIC_ACQUIRE) != 60u ||
            base != 120u ||
            __atomic_load_n(&asleep, __ATOMIC_ACQUIRE) != 0u) {
            return base;
        }
        const uint64_t touch = __atomic_load_n(&lastInputUs, __ATOMIC_ACQUIRE);
        const uint64_t hidInput = hidIdleUs < nowUs ? nowUs - hidIdleUs : 0ULL;
        const uint64_t hand = touch > hidInput ? touch : hidInput;
        // A fast pair is provisional: don't turn an isolated second repaint
        // into the ten-second hold reserved for sustained animation.
        const uint64_t pair = __atomic_load_n(&fastPairUs, __ATOMIC_ACQUIRE);
        if (nowUs < hand + kNoInputUs || (pair && nowUs < pair + kSecondUs)) {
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
