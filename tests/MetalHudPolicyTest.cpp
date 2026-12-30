// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/adreno840/IcelandMetalBoot.h"
#include "../tools/PadFpsHud/HudPolicy.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

static void bootTests() {
    // A missing parent is the only retryable stage. A wrong class must
    // reach the caller's ABI check immediately, never a second load.
    for (unsigned ready : {0u, 1u, 2u, 5u, 7u, 99u}) {
        unsigned lookups = 0, loads = 0, waited = 0;
        int status = -1;
        uint32_t delay = 99;
        auto parent = iceland_gpu::waitForAccelerator(
            [&]() { return lookups++ >= ready ? &ready : nullptr; },
            [&]() { ++loads; return 123; },
            [&](uint32_t ms) { waited += ms; assert(waited <= 3150); }, status, delay);
        assert(loads == (ready ? 1u : 0u));
        assert(status == (ready ? 123 : 0));
        assert(delay == waited);
        assert(parent == (ready <= 7 ? &ready : nullptr));
        if (ready <= 1) assert(delay == 0);
        if (ready == 5) assert(delay == 750);
        if (ready >= 7) assert(delay == 3150 && lookups == 8);
    }
    struct Cpu {
        uint64_t kernel_page_bytes, kernel_map_page_bytes, tcr, sctlr, ttbr1;
    };
    const Cpu good{16384, 16384, UINT64_C(2) << 30, 1, 0x4001};
    using iceland_gpu::hybridPages;
    assert(hybridPages(good, 16384, 12));
    assert(!hybridPages(good, 4096, 12));
    assert(!hybridPages(good, 16384, 14));
    for (unsigned i = 0; i < 7; ++i) {
        Cpu bad = good;
        if (i == 0) bad.kernel_page_bytes = 4096;
        if (i == 1) bad.kernel_map_page_bytes = 4096;
        if (i == 2) bad.tcr |= 1u << 14;
        if (i == 3) bad.tcr = 0;
        if (i == 4) bad.sctlr = 0;
        if (i == 5) bad.ttbr1 = 0;
        if (i == 6) bad.ttbr1 |= 2;
        assert(!hybridPages(bad, 16384, 12));
    }
}

static void hudTests() {
    HudPanelRate r{};
    auto sample = [&](uint32_t ms, uint32_t count, uint32_t age = 0) {
        return hudReadPanelRate(&r, (uint64_t(ms) << 32) | count, ms + age);
    };
    assert(!sample(1000, 50));
    assert(sample(1500, 110) && r.fps == 120.0);
    assert(sample(1500, 110, 250) && r.fps == 120.0);
    assert(sample(1600, 116) && r.fps == 120.0);
    assert(sample(2250, 155) && r.fps == 60.0);
    assert(sample(2750, 155) && r.fps == 0.0);
    assert(!sample(2750, 155, 2001));
    assert(!sample(5000, 300));
    assert(!sample(5500, 1)); // reset
    assert(sample(6000, 73) && r.fps == 144.0);
    assert(!sample(10000, 193)); // long gap
    assert(!sample(10500, 293)); // impossible panel rate
    r = {};
    assert(!sample(UINT32_MAX - 249, UINT32_MAX - 29));
    assert(sample(250, 30) && r.fps == 120.0);
    unsigned misses = 0;
    for (int i = 0; i < 50; ++i) {
        const double seconds = hudLegacyDelay(&misses, false);
        assert(seconds >= 0.35 && (i < 2 || seconds == 1.0));
    }
    assert(hudLegacyDelay(&misses, true) == 0.30 && misses == 0);
}

int main() {
    bootTests();
    hudTests();
    std::puts("Metal parent readiness, VM16K geometry, panel counters and legacy HUD backoff passed");
}
