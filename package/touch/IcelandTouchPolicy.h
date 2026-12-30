// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

extern "C" {
#include "IcelandNvtProtocol.h"
}

namespace iceland_touch {
// The controller can reorder slots. Compare contacts by ID, but preserve the
// controller's original ordering when forwarding an accepted frame to HID.
constexpr unsigned contactMask(const nvt_finger *points, unsigned count) {
    if (count > NVT_MAX_FINGERS) return 0u;
    unsigned mask = 0u;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned id = points[i].id;
        if (!id || id > NVT_MAX_FINGERS || (mask & (1u << id))) return 0u;
        mask |= 1u << id;
    }
    return mask;
}

struct PublishedContacts {
    unsigned mask = 0;
    uint64_t timeUs = 0;
    uint16_t x[NVT_MAX_FINGERS + 1u] = {};
    uint16_t y[NVT_MAX_FINGERS + 1u] = {};

    constexpr bool accept(const nvt_finger *points, unsigned count,
                          uint64_t nowUs, uint64_t moveMinUs) {
        const unsigned next = contactMask(points, count);
        if (!next && count) return false;
        if (next == mask) {
            if (!next || nowUs - timeUs < moveMinUs) return false;
            bool moved = false;
            for (unsigned i = 0; i < count; ++i) {
                const auto &p = points[i];
                const int dx = int(p.x) - x[p.id], dy = int(p.y) - y[p.id];
                if (dx < -2 || dx > 2 || dy < -2 || dy > 2) {
                    moved = true;
                    break;
                }
            }
            if (!moved) return false;
        }
        mask = next;
        timeUs = nowUs;
        for (unsigned i = 0; i < count; ++i) {
            const auto &p = points[i];
            x[p.id] = p.x;
            y[p.id] = p.y;
        }
        return true;
    }

    constexpr bool release() {
        const bool held = mask != 0u;
        mask = 0u;
        timeUs = 0u;
        return held;
    }
};

struct FrameHealth {
    unsigned unusable = 0, busErrors = 0;

    // Drop short glitches. A sustained outage must lift once, even if
    // malformed packets alternate with transport failures.
    constexpr bool shouldRelease(bool readFailed, bool malformed) {
        busErrors = readFailed ? busErrors + 1u : 0u;
        unusable = readFailed || malformed ? unusable + 1u : 0u;
        return unusable == 5u;
    }
    constexpr bool needsRecovery() const {
        return busErrors == 5u || (busErrors != 0u && busErrors % 250u == 0u);
    }
};

// A correctly paired driver may never need a repair. Do not use the
// number of property writes as an indication of how long it has been stable.
constexpr unsigned guardDelayMs(unsigned stableMs) {
    return stableMs < 2000u ? 10u : (stableMs < 60000u ? 100u : 500u);
}
} // namespace iceland_touch
