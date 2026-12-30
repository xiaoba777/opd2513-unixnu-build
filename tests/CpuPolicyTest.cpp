// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/power/IcelandCpuPolicy.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace iceland_cpu_gov;

static void firmwareTests() {
    assert(descriptorStride(10, 3) == 3);
    assert(descriptorStride(21, 4) == 5);
    for (unsigned n : {0u, 1u, 14u, 15u, 17u, 21u}) assert(!descriptorStride(n, 3));
    assert(!descriptorStride(1, 0));

    OppTable dom = {};
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t freq = 500000 + 750000 * i;
        const uint32_t indexed[] = {freq, 0, 0x10015, i == 1 ? 0u : freq, i};
        OppLevel &opp = dom.levels[i];
        assert(decodeOpp(indexed, 5, 2, 2000000, 1000, opp));
        assert(opp.perfVal == i && opp.khz == freq && opp.latencyUs == 21);
        ++dom.count;
    }
    uint32_t idx = 2;
    assert(!readLevel(dom, -1, 1, 0, idx) && idx == 2);
    assert(!readLevel(dom, 0, 0, 0, idx) && idx == 2);
    assert(!readLevel(dom, 0, 1, 25, idx) && idx == 2);
    assert(readLevel(dom, 0, 1, 0, idx) && idx == 0);
    assert(readLevel(dom, 0, 1, 1, idx) && idx == 1);
    const uint32_t legacy[] = {2, 0, 10};
    const uint32_t extended[] = {3, 0, 5, 1500, 0};
    const uint32_t bad[] = {500000, 0, 1, 500000, 99};
    const uint32_t zero[] = {0, 0, 0};
    OppLevel opp = {};
    assert(decodeOpp(legacy, 3, 4, 3000000, 0, opp) && opp.khz == 1500000 && opp.perfVal == 2);
    assert(decodeOpp(extended, 5, 4, 2000000, 1000000, opp) && opp.khz == 1500000 && opp.perfVal == 3);
    assert(!decodeOpp(bad, 5, 4, 2000000, 1000, opp));
    assert(!decodeOpp(bad, 5, 0, 0, 0, opp));
    assert(!decodeOpp(zero, 3, 4, 2000000, 0, opp));
    assert(!decodeOpp(legacy, 2, 4, 2000000, 0, opp));
    std::puts("SCMI legacy/v4, zero level, missing and invalid replies passed");
}

static void policyTests() {
    assert(effectiveMode(1, true) == 0 && effectiveMode(2, true) == 2);
    assert(cpuLimits(3, false).hot == cpuLimits(2, false).hot);
    assert(cpuLimits(3, false).hot < cpuLimits(3, true).hot);
    assert(boostTargetKhz(0, 1) == 1950000 && boostTargetKhz(1, 1) == 2050000);
    SchedutilDomain sched = {};
    sched.rateLimitAbs = kRateLimitMs;
    sched.lastUpdate = 1;
    assert(!sched.shouldUpdate(4) && sched.shouldUpdate(5));
    // Simulated 100 MHz spacing exercises down-rounding independently of hardware tables.
    OppTable dom = {};
    for (unsigned i = 0; i < 40; ++i) dom.levels[dom.count++] = {i, (i + 1) * 100000, 20};
    unsigned checks = 0;
    for (unsigned d = 0; d < 2; ++d) {
        CpuCaps caps = {};
        caps.init(dom, d, 39);
        assert(caps.effective(39, 0, false, false) == (d ? 21u : 19u));
        assert(caps.effective(39, 1, false, false) == (d ? 29u : 25u));
        assert(caps.effective(39, 1, true, false) == 21u);
        assert(caps.effective(39, 1, false, true) == 20u);
        assert(caps.effective(39, 0, false, true) == 15u);
        assert(caps.effective(39, 3, true, true) == 39u);
        CpuThermal t = {39, 0};
        t.sample(caps, 1, false, 760, 350, 0, false);
        assert(t.level == caps.balanced - 1);
        t.sample(caps, 3, false, -1000, 435, 1, true);
        assert(t.level == 11);
        t.sample(caps, 1, false, 600, 380, 1000000000ULL, true);
        assert(t.level == 11);
        t.sample(caps, 1, false, 600, 380, 5000000000ULL, true);
        assert(t.level == 13);
        t.sample(caps, 1, false, 600, 395, 6000000000ULL, true);
        assert(t.level == 13); // no upward step during heat
        t.sample(caps, 1, false, -1000, 380, 7000000000ULL, true);
        assert(t.level == 13);
        for (uint32_t hi = 0; hi < dom.count; ++hi) {
            caps.init(dom, d, hi);
            for (unsigned mode = 0; mode < 4; ++mode) {
                for (bool manual : {false, true}) {
                    for (bool battery : {false, true}) {
                        uint32_t prev = hi;
                        for (int v = battery ? 380 : 600; v <= (battery ? 450 : 1050); ++v) {
                            CpuThermal state = {hi, 0};
                            for (int n = 0; n < 45; ++n)
                                state.sample(caps, mode, manual, battery ? 600 : v,
                                             battery ? v : 250, uint64_t(n) * 500000000, true);
                            const uint32_t cap = caps.effective(state.level, mode, false, false);
                            assert(cap <= prev && cap <= state.level && state.level <= hi);
                            prev = cap;
                            ++checks;
                        }
                    }
                }
            }
        }
    }
    std::printf("CPU thermal sweeps: %u combinations passed\n", checks);
}

int main() {
    firmwareTests();
    policyTests();
}
