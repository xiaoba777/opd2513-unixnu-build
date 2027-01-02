// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/audio/IcelandVolumeCurve.h"
#include "../package/power/IcelandBacklightCurve.h"
#include <cassert>
#include <cmath>
#include <cstdio>

static void volumeCurveTests() {
    using namespace iceland_audio;
    assert(volumeCorrQ14(0u) == 0u);
    assert(volumeCorrQ14(1000u) == 16384u);
    assert(volumeCorrQ14(1500u) == 16384u);
    for (uint32_t m = 0u; m <= 1000u; ++m) {
        assert(volumeCorrQ14(m) <= 16384u);
    }
    // Sub-bar fine interpolation rises smoothly from 0 to bar 1.
    assert(volumeCorrQ14(31u) > 0u && volumeCorrQ14(31u) < volumeCorrQ14(63u));

    double prevDb = -1000.0;
    for (unsigned i = 1u; i <= 16u; ++i) {
        const uint32_t volMilli = (i * 1000u + 8u) / 16u;
        const double s = static_cast<double>(i) / 16.0;
        const double halDb = -36.0 * (1.0 - s) * (1.0 - s);
        const uint32_t corr = volumeCorrQ14(volMilli);
        const double effDb = halDb + 20.0 * std::log10(static_cast<double>(corr) / 16384.0);
        if (i == 1u) assert(effDb >= -47.0 && effDb <= -45.0);
        if (i == 8u) assert(effDb >= -18.5 && effDb <= -16.5);
        if (i == 12u) assert(effDb >= -9.0 && effDb <= -7.0);
        if (i == 16u) assert(std::fabs(effDb) < 0.05);
        if (i > 1u) {
            const double step = effDb - prevDb;
            assert(step > 0.0);
            if (i == 2u) assert(step >= 1.5 && step <= 7.0);
            else assert(step >= 1.5 && step <= 5.5);
        }
        prevDb = effDb;
    }
    std::puts("Volume curve tests passed");
}

static void backlightCurveTests() {
    using namespace iceland_backlight;
    static_assert(kMarketingTable[0] == static_cast<int32_t>(kMinNits << 16), "min nits");
    static_assert(kMarketingTable[16] == static_cast<int32_t>(kMaxNits << 16), "max nits");
    for (int i = 1; i < 17; ++i) {
        assert(kMarketingTable[i] > kMarketingTable[i - 1]);
    }
    const double nits1 = static_cast<double>(kMarketingTable[1]) / 65536.0;
    const double nits8 = static_cast<double>(kMarketingTable[8]) / 65536.0;
    assert(nits1 < 10.0);
    assert(nits8 >= 115.0 && nits8 <= 140.0);

    assert(levelForNits(0) == 0u);
    assert(levelForNits(-100) == 0u);
    assert(levelForNits(1) == kMinLevel);
    assert(levelForNits(kMarketingTable[0]) == kMinLevel);
    assert(levelForNits(kMarketingTable[16]) == kMaxLevel);
    assert(levelForNits(kMarketingTable[16] + 100000) == kMaxLevel);

    assert(milliNitsForLevel(0u) == 0u);
    assert(milliNitsForLevel(1u) == kMinNits * 1000u);
    assert(milliNitsForLevel(kMaxLevel) == kMaxNits * 1000u);

    // Stepping cleanly climbs all 17 bars and clamps at both ends.
    uint32_t cur = levelForNits(kMarketingTable[0]);
    for (int i = 1; i < 17; ++i) {
        const uint32_t next = stepLevel(cur, 1);
        assert(next > cur);
        assert(next == levelForNits(kMarketingTable[i]));
        cur = next;
    }
    assert(stepLevel(cur, 1) == kMaxLevel);
    assert(stepLevel(cur, 16) == kMaxLevel);
    for (int i = 15; i >= 0; --i) {
        const uint32_t prev = stepLevel(cur, -1);
        assert(prev < cur);
        assert(prev == levelForNits(kMarketingTable[i]));
        cur = prev;
    }
    assert(stepLevel(cur, -1) == kMinLevel);
    assert(stepLevel(cur, -16) == kMinLevel);
    std::puts("Backlight curve tests passed");
}

int main() {
    volumeCurveTests();
    backlightCurveTests();
}
