// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/adreno840/IcelandGpuGovernor.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace iceland_gpu;

static uint32_t steady(uint32_t low, uint32_t high, int gpu, int cpu, int battery,
                       ThermalLimits limits) {
    ThermalCap cap(low, high);
    for (unsigned i = 0; i < 20; ++i) {
        const uint32_t previous = cap.level();
        const uint32_t value = cap.sample(gpu, cpu, battery, limits);
        assert(low <= value && value <= previous);
    }
    return cap.effective(limits.mode);
}

static void thermalTests() {
    const auto balanced = limitsFor(1, false);
    assert(effectiveMode(1, true) == 0 && effectiveMode(3, true) == 3);
    const auto perf = limitsFor(2, false);
    const auto saving = limitsFor(0, false);
    const int temperatures[] = {404, 405, 424, 425, 445};
    const uint32_t expected16[][5] = {{10, 9, 9, 8, 6}, {15, 12, 12, 10, 6},
                                      {16, 15, 15, 13, 10}, {16, 15, 15, 13, 10}};
    const uint32_t expected18[][5] = {{10, 9, 9, 8, 6}, {15, 12, 12, 10, 6},
                                      {18, 15, 15, 13, 10}, {18, 15, 15, 13, 10}};
    for (unsigned mode = 0; mode < 4; ++mode) {
        for (unsigned i = 0; i < 5; ++i) {
            for (bool unlock : {false, true}) {
                assert(steady(1, 16, 600, 600, temperatures[i], limitsFor(mode, unlock)) == expected16[mode][i]);
                assert(steady(1, 18, 600, 600, temperatures[i], limitsFor(mode, unlock)) == expected18[mode][i]);
            }
        }
    }
    assert(steady(1, 16, 600, 920, 250, balanced) == 6);
    assert(steady(1, 16, 760, 600, 250, balanced) == 12);
    assert(steady(1, 16, 830, 600, 250, balanced) == 10);
    assert(steady(1, 16, 900, 600, 250, balanced) == 6);
    assert(steady(1, 16, 700, 600, 250, saving) == 9);
    assert(steady(1, 18, 600, 600, 405, perf) == 15);
    assert(limitsFor(3, false).hot == limitsFor(2, false).hot);
    assert(limitsFor(3, false).hot < limitsFor(3, true).hot);

    unsigned cases = 0;
    for (uint32_t hi = 1; hi <= 18; ++hi) {
        for (uint32_t lo = 1; lo <= hi; ++lo) {
            for (unsigned mode = 0; mode < 4; ++mode) {
                for (bool manual : {false, true}) {
                    const auto limits = limitsFor(mode, manual);
                    uint32_t previous = hi;
                    for (int t = 380; t <= 460; ++t) {
                        const uint32_t cap = steady(lo, hi, 600, 600, t, limits);
                        assert(cap <= previous);
                        previous = cap;
                        ++cases;
                    }
                    previous = hi;
                    for (int t = 600; t <= 1050; ++t) {
                        const uint32_t cap = steady(lo, hi, t, 600, 250, limits);
                        assert(cap <= previous);
                        previous = cap;
                        ++cases;
                    }
                }
            }
        }
    }
    std::printf("Thermal sweeps: %u combinations passed\n", cases);

    // Emergency -> warm -> hot must not raise the cap. Sensor dropout,
    // hysteresis-band samples and sleep interrupt recovery.
    ThermalCap fallback(1, 16);
    fallback.sample(760, 760, 250, balanced, false);
    assert(fallback.reason(1) == CpuHeat);
    ThermalCap cap(1, 16);
    assert(cap.reason(0) == PowerSave && cap.reason(1) == Balanced && cap.reason(2) == Unrestricted);
    auto step = [&](int t) { return cap.sample(600, 600, t, perf); };
    assert(step(445) == 14 && step(445) == 12 && step(445) == 10);
    for (int t : {425, 405, 400, 390, 390, 390, 395, 390, 390, 390, -1000})
        assert(step(t) == 10);
    for (int i = 0; i < 3; ++i) assert(step(390) == 10);
    cap.resetCooling();
    for (int i = 0; i < 3; ++i) assert(step(390) == 10);
    assert(step(390) == 11);
    for (int i = 0; i < 10; ++i) step(390);
    assert(cap.level() == 16);
    cap.sample(760, 600, 250, balanced);
    assert(cap.reason(1) == GpuHeat && cap.effective(1) == 14);
    cap.sample(600, 920, 250, balanced);
    assert(cap.reason(1) == CpuHeat && cap.level() == 12);
    cap.sample(600, 600, 425, saving);
    assert(cap.reason(0) == BatteryHeat && cap.level() == 9);
    cap.sample(600, 600, 405, perf);
    assert(cap.level() == 9); // switching to performance cannot undo a hot cut
    cap.sample(600, 600, 390, perf);
    assert(cap.level() == 9 && cap.reason(2) == Recovering);
}

static void displayTests() {
    assert(refreshRate(0, 90) == 90 && refreshRate(75, 0) == 120);
    assert(pollMs(1, true, 144, true, 160000) == 16);
    assert(pollMs(1, true, 120, false, 90000) == 10);
    assert(pollMs(1, true, 120, true, 75000) == 8);
    assert(pollMs(0, true, 120, false, 90000) == 60);
    assert(pollMs(1, false, 144, false) == 10);
    assert(pollMs(0, false, 60, true) == 16);
    assert(pollMs(0, false, 90, true) == 11);
    assert(pollMs(1, false, 120, true) == 8);
    assert(pollMs(1, false, 144, true) == 6);
    IcelandGpuDisplayFeedback feedback = {};
    IcelandGpuGovernor gov;
    uint64_t now = 5000000000ULL;
    for (uint32_t hz : {60u, 90u, 120u, 144u}) {
        assert(refreshRate(hz, 0) == hz);
        const auto frame = [&](uint32_t periods, uint32_t wait) {
            now += periods * 1000000u / hz;
            feedback.publish(now, wait);
            assert(gov.display(feedback.read(), now, hz));
            assert(!gov.display(feedback.read(), now, hz)); // don't replay the same flip
        };
        frame(1, 0);
        assert(!gov.interactive());
        frame(1, 0);
        frame(1, 0);
        assert(gov.interactive());
        frame(2, 0);
        assert(!gov.interactive());
        assert(gov.window(now, 600000, 300) == 300000);
        frame(1, 5000); // exceeds half a frame only for 120/144 Hz
        assert(gov.window(now, 600000, 300) == (hz >= 120 ? 750000u : 300000u));
        frame(1, 99000);
        assert((feedback.read() & 65535u) == 65535u);
        gov.reset(feedback.read(), hz);
        assert(!gov.display(feedback.read(), now, hz));
        assert(!gov.presenting(now));
    }
    feedback.publish(now + 1, 0);
    assert(!gov.display(feedback.read(), now, 144));
    assert(gov.display(feedback.read(), now + 1, 144));
    now += 100000;
    assert(!gov.presenting(now));
    assert(gov.window(now, 600000, 300) == 400000); // compute-only load
    assert(gov.window(now, 600000, 950) == 1200000);
    gov.pause();
    assert(gov.window(now, 160000, 100) == IcelandGpuGovernor::ResumeKhz);
    assert(gov.window(now, 160000, 100) < IcelandGpuGovernor::ResumeKhz);
    std::puts("Panel cadence, fence waits, idle, compute and resume passed");
}

static void quietTests() {
    IcelandGpuGovernor g;
    g.reset(0, 120);
    assert(g.window(100000, 967000, 960) > 967000);
    assert(!g.balancedQuiet(110000, 1, false, false, 100, 10));
    assert(!g.balancedQuiet(189999, 1, false, false, 120, 15));
    assert(g.balancedQuiet(190000, 1, false, false, 120, 15));
    assert(g.window(190000, 967000, 100) < 300000); // discard peak even when samples are sparse
    g.pause();
    assert(g.window(200000, 160000, 100) < IcelandGpuGovernor::ResumeKhz);
    assert(!g.balancedQuiet(210000, 1, false, true, 100, 10));
    assert(!g.balancedQuiet(300000, 1, false, false, 100, 10));
    assert(!g.balancedQuiet(400000, 1, true, false, 100, 10));
    for (unsigned mode : {0u, 2u, 3u})
        assert(!g.balancedQuiet(500000, mode, false, false, 0, 0));
    assert(!g.balancedQuiet(600000, 1, false, false, 0, 0));
    assert(!g.balancedQuiet(700000, 1, false, false, 121, 10));
    assert(!g.balancedQuiet(800000, 1, false, false, 120, 16));
    assert(g.balancedQuiet(900000, 1, false, false, 0, 0));
    assert(g.balancedQuiet(980000, 1, false, false, 0, 0));
    assert(!g.balancedQuiet(990000, 1, false, false, 950, 5));
    assert(g.window(990000, 967000, 950) > 967000);
    assert(!g.balancedQuiet(1000000, 1, false, false, 0, 0));
    IcelandGpuDisplayFeedback fb = {};
    fb.publish(1100000, 5300);
    assert(g.display(fb.read(), 1100000, 120));
    assert(!g.balancedQuiet(1100000, 1, false, false, 0, 0));
    for (uint64_t i : {1, 2}) {
        uint64_t t = 1100000 + i * 8333;
        fb.publish(t, 0);
        assert(g.display(fb.read(), t, 120));
    }
    assert(g.interactive());
    assert(!g.balancedQuiet(1116666, 1, false, false, 100, 10));
    g.reset(fb.read(), 90);
    assert(!g.balancedQuiet(2000000, 1, false, false, 0, 0));
    std::puts("Balanced quiet interval, peak expiry, touch, fence and workload recovery passed");
}

int main() {
    thermalTests();
    displayTests();
    quietTests();
    return 0;
}
