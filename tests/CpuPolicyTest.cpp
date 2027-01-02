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
    sched.rateLimitAbs = 1;
    sched.downRateLimitAbs = 28;
    sched.lastUpdate = 10;
    assert(!sched.shouldUpdate(10, true) && sched.shouldUpdate(11, true));
    assert(!sched.shouldUpdate(20, false) && sched.shouldUpdate(38, false));

    // Verify Tracker::liveKhz escapes the 384 MHz low-frequency trap.
    {
        Tracker tr = {};
        tr.halfLife = 32;
        tr.base = 1;
        ThreadLoad t = {};
        // Start running at 384 MHz (max 3628 MHz) and accumulate ~60% wall util (24 ms / 32 ms half-life -> ~41%..~60%).
        tr.contextSwitch(0, 100, nullptr, &t, 384000, 3628000, true, 0);
        // Ephemeral newly spawned thread must not spike dom0 straight to 3 GHz.
        assert(tr.liveKhz(0, 100, 384000, 3628000) < 1500000u);
        const uint32_t reqMid = tr.liveKhz(0, 128, 384000, 3628000);
        assert(reqMid > 1000000u);
        // High busy (>= 78%) requests maxKhz even while curKhz is 384 MHz.
        const uint32_t reqHigh = tr.liveKhz(0, 220, 384000, 3628000);
        assert(reqHigh == 3628000u);
        // Idle core decays toward 0.
        tr.contextSwitch(0, 220, &t, nullptr, 384000, 3628000, true, 0);
        const uint32_t reqIdle = tr.liveKhz(0, 1220, 384000, 3628000);
        assert(reqIdle == 0u);
    }
    // Verify idle background handoffs (1-2) do not trigger kInteractiveFloorKhz, while 3+ rapid handoffs do.
    {
        Tracker tr = {};
        tr.halfLife = 32;
        tr.base = 1;
        ThreadLoad a = {}, b = {};
        tr.contextSwitch(0, 100, &a, &b, 384000, 3628000, true, 0);
        assert(tr.coreInteractiveFloorKhz(0, 100) == 0u);
        tr.contextSwitch(0, 101, &b, &a, 384000, 3628000, true, 0);
        assert(tr.coreInteractiveFloorKhz(0, 101) == 0u);
        tr.contextSwitch(0, 102, &a, &b, 384000, 3628000, true, 0);
        assert(tr.coreInteractiveFloorKhz(0, 102) == kInteractiveFloorKhz);
        // Idle gap >= halfLife / 4 (8 ms) clears burst floor.
        tr.contextSwitch(0, 102, &b, nullptr, 384000, 3628000, true, 0);
        tr.contextSwitch(0, 110, nullptr, &a, 384000, 3628000, true, 0);
        assert(tr.coreInteractiveFloorKhz(0, 110) == 0u);
    }
    // Simulated 100 MHz spacing exercises down-rounding independently of hardware tables.
    OppTable dom = {};
    for (unsigned i = 0; i < 40; ++i) dom.levels[dom.count++] = {i, (i + 1) * 100000, 20};
    unsigned checks = 0;
    for (unsigned d = 0; d < 2; ++d) {
        CpuCaps caps = {};
        caps.init(dom, d, 39);
        assert(caps.effective(39, 0, false, false) == (d ? 21u : 19u));
        assert(caps.effective(39, 1, false, false) == (d ? 36u : 30u));
        assert(caps.effective(39, 1, true, false) == 21u);
        assert(caps.effective(39, 1, false, true) == 20u);
        assert(caps.effective(39, 0, false, true) == 15u);
        assert(caps.effective(39, 3, true, true) == 39u);
        CpuThermal t = {39, 0};
        t.sample(caps, 1, false, 800, 350, 0, false);
        assert(t.level == 39u);
        t.sample(caps, 1, false, 840, 350, 0, false);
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


static void idleBackoffTests() {
    using namespace iceland_cpu_gov;
    CpuMonitorIdleBackoff b;
    assert(b.longMs == 1000u);
    assert(CpuMonitorIdleBackoff::clamp(0u) == 0u);
    assert(CpuMonitorIdleBackoff::clamp(200u) == 0u);
    assert(CpuMonitorIdleBackoff::clamp(1000u) == 1000u);
    assert(CpuMonitorIdleBackoff::clamp(9999u) == 5000u);

    // Needs 2000 ms of quiet floor before stepping up from 200 ms -> 1000 ms.
    for (int i = 0; i < 9; ++i)
        assert(b.next(true, 2u, false, false, 450, 320, 200u) == 200u);
    assert(b.next(true, 2u, false, false, 450, 320, 200u) == 1000u);

    // Any spike (util, boost, throttle, hot die, hot battery) drops immediately back to 200 ms.
    assert(b.next(true, 6u, false, false, 450, 320, 1000u) == 200u);
    assert(b.next(true, 2u, false, false, 450, 320, 2000u) == 1000u);
    assert(b.next(false, 2u, false, false, 450, 320, 1000u) == 200u);
    assert(b.next(true, 2u, false, false, 450, 320, 2000u) == 1000u);
    assert(b.next(true, 2u, false, true, 450, 320, 1000u) == 200u);
    assert(b.next(true, 2u, false, false, 450, 320, 2000u) == 1000u);
    assert(b.next(true, 2u, false, false, 650, 320, 1000u) == 200u);
    assert(b.next(true, 2u, false, false, 450, 320, 2000u) == 1000u);
    assert(b.next(true, 2u, false, false, 450, 380, 1000u) == 200u);

    CpuDarkCapPolicy d;
    assert(!d.hold(false, 10u, 1000u));
    assert(d.hold(true, 10u, 1000u));
    // Sustained >= 50% work releases cap at 10 s.
    assert(d.hold(true, 60u, 9000u));
    assert(!d.hold(true, 60u, 1000u));
    // After 3 s quiet, dark cap re-engages.
    assert(!d.hold(true, 10u, 2000u));
    assert(d.hold(true, 10u, 1000u));
    std::puts("CPU idle backoff & dark cap tests passed");
}

static void bandwidthPolicyTests() {
    using namespace iceland_cpu_gov;
    CpuBandwidthPolicy bw;
    // Single-core moderate load stays low.
    bw.update(false, 52u, 60u, 200u);
    assert(!bw.busy && !bw.flat);
    bw.update(false, 80u, 190u, 2000u);
    assert(!bw.busy && !bw.flat);

    // Single-core saturated (>= 95%) stays low before 600 ms and requires 2 consecutive polls,
    // escalating to busy only (not flat 5333 MHz DDR).
    bw.update(false, 95u, 95u, 400u);
    assert(!bw.busy && !bw.flat);
    bw.update(false, 96u, 96u, 200u);
    assert(!bw.busy && !bw.flat);
    bw.update(false, 96u, 96u, 200u);
    assert(bw.busy && !bw.flat);
    // Releases after 1000 ms quiet below leave thresholds.
    bw.update(false, 10u, 20u, 800u);
    assert(bw.busy && !bw.flat);
    bw.update(false, 10u, 20u, 200u);
    assert(!bw.busy && !bw.flat);

    // Multi-core busy (210%) requires 2 consecutive polls; stays busy at 100%.
    bw.update(false, 40u, 210u, 200u);
    assert(!bw.busy && !bw.flat);
    bw.update(false, 40u, 210u, 200u);
    assert(bw.busy && !bw.flat);
    bw.update(false, 30u, 100u, 2000u);
    assert(bw.busy && !bw.flat);
    // Multi-core flat (330%) requires 2 consecutive polls; holds at 180%.
    bw.update(false, 60u, 330u, 200u);
    assert(bw.busy && !bw.flat);
    bw.update(false, 60u, 330u, 200u);
    assert(bw.busy && bw.flat);
    bw.update(false, 40u, 180u, 2000u);
    assert(bw.busy && bw.flat);
    // Drops back after 1000 ms below leave thresholds.
    bw.update(false, 10u, 50u, 999u);
    assert(bw.busy && bw.flat);
    bw.update(false, 10u, 50u, 1u);
    assert(!bw.busy && !bw.flat);

    // Dark display drops immediately below dark thresholds (200% / 320%).
    bw.update(false, 90u, 330u, 200u);
    bw.update(false, 90u, 330u, 200u);
    assert(bw.busy && bw.flat);
    bw.update(true, 90u, 190u, 10u);
    assert(!bw.busy && !bw.flat);
    bw.update(true, 60u, 200u, 10u);
    assert(bw.busy && !bw.flat);
    bw.update(true, 80u, 320u, 10u);
    assert(bw.busy && bw.flat);
    bw.update(true, 50u, 199u, 10u);
    assert(!bw.busy && !bw.flat);

    std::puts("CPU bandwidth policy tests passed");
}

int main() {
    firmwareTests();
    policyTests();
    idleBackoffTests();
    bandwidthPolicyTests();
}
