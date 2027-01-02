// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace iceland_backlight {

constexpr uint32_t kMaxLevel     = 3542u; // Stock manual ceiling (12-bit KTZ8869)
constexpr uint32_t kMinLevel     = 18u;   // ~3.0 nits dim-readable floor on positive brightness
constexpr uint32_t kDefaultLevel = 1417u;
constexpr uint32_t kMinNits      = 3u;
constexpr uint32_t kMidNits      = 122u;
constexpr uint32_t kMaxNits      = 600u;

// 17-point CIE 1976 L* perceptual marketing table (signed 16.16 nits), linearly
// spaced from L*=4.5 (3.00 nits) to L*=100.0 (600.00 nits) matching macOS's 16 bars.
constexpr int32_t kMarketingTable[17] = {
    0x00030000, 0x000720cf, 0x000d1e9c, 0x0015c6b8,
    0x002196b1, 0x00310c13, 0x0044a46d, 0x005cdd49,
    0x007a3436, 0x009d26c1, 0x00c63275, 0x00f5d4e1,
    0x012c8b92, 0x016ad413, 0x01b12bf3, 0x020010bd,
    0x02580000,
};

constexpr uint32_t levelForNits(int32_t fixed) {
    if (fixed <= 0) return 0u;
    if (fixed <= kMarketingTable[0]) return kMinLevel;
    if (fixed >= kMarketingTable[16]) return kMaxLevel;
    const uint64_t scale = static_cast<uint64_t>(kMaxNits) << 16;
    const uint64_t sc = (static_cast<uint64_t>(static_cast<uint32_t>(fixed)) * kMaxLevel + scale / 2ULL) / scale;
    if (sc < kMinLevel) return kMinLevel;
    if (sc > kMaxLevel) return kMaxLevel;
    return static_cast<uint32_t>(sc);
}

constexpr uint32_t milliNitsForLevel(uint32_t level) {
    if (level == 0u) return 0u;
    if (level >= kMaxLevel) return kMaxNits * 1000u;
    const uint64_t mn = (static_cast<uint64_t>(level) * kMaxNits * 1000ULL + kMaxLevel / 2ULL) / kMaxLevel;
    const uint32_t minMn = kMinNits * 1000u;
    return mn < minMn ? minMn : static_cast<uint32_t>(mn);
}

constexpr uint32_t stepLevel(uint32_t current, int steps) {
    int idx = 0;
    uint32_t bestDist = 0xffffffffu;
    for (int i = 0; i < 17; ++i) {
        const uint32_t barLvl = levelForNits(kMarketingTable[i]);
        const uint32_t dist = (current >= barLvl) ? (current - barLvl) : (barLvl - current);
        if (dist < bestDist) {
            bestDist = dist;
            idx = i;
        }
    }
    const int clampedSteps = steps > 16 ? 16 : (steps < -16 ? -16 : steps);
    int next = idx + clampedSteps;
    if (next < 0) next = 0;
    if (next > 16) next = 16;
    return levelForNits(kMarketingTable[next]);
}

}  // namespace iceland_backlight
