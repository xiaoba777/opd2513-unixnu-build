// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the board's actual DCVS loop with a synthetic clock, counter and GMU.
// scripts/test-gpu-policy.sh extracts the loop without XNU-only dependencies.
#include "IcelandGpuGovernor.h"
#include "IcelandHfi.h"
#include "IcelandGmu.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdlib>

using wait_result_t = int;
using event_t = void *;
constexpr uint64_t NSEC_PER_MSEC = 1000000, NSEC_PER_SEC = 1000000000;
constexpr unsigned kIOMapInhibitCache = 0;
constexpr int THREAD_UNINT = 0, THREAD_CONTINUE_NULL = 0;
struct Window { uint64_t phys, length; void *map; uintptr_t va; };
struct Ring {
    uint32_t lastSubmitted() { return 1; }
    uint32_t completedFence() { return 1; }
} gRing;
int gDcvsWait;
uint32_t gDcvsIdleSleep;
static uint64_t nowNs = NSEC_PER_SEC, stepNs, counter = 1000;
static const char *scenario;

uint64_t mach_absolute_time() { return nowNs; }
void nanoseconds_to_absolutetime(uint64_t n, uint64_t *out) { *out = n; }
void absolutetime_to_nanoseconds(uint64_t n, uint64_t *out) { *out = n; }
void IOLog(const char *, ...) __attribute__((format(printf, 1, 2)));
void IOLog(const char *, ...) {}
void clock_interval_to_deadline(unsigned n, unsigned unit, uint64_t *deadline) {
    stepNs = uint64_t(n) * unit;
    *deadline = nowNs + stepNs;
}
void assert_wait_deadline(event_t, int, uint64_t) {}
void thread_block(int);
void mapOne(Window &, unsigned) {}
int grd(void *, unsigned, uint32_t addr, uint32_t *out) {
    *out = addr == IGM_GMU(IGM_POWER_COUNTER_XO0_H) ? uint32_t(counter >> 32) : uint32_t(counter);
    return 0;
}
int gwr(void *, unsigned, uint32_t, uint32_t) { return 0; }
static uint32_t lastVoteBw = 0;
bool exchange(unsigned, unsigned, uint32_t *vote, unsigned) {
    assert(vote[1] >= 1 && vote[1] <= 16 && vote[2] <= 11);
    lastVoteBw = vote[2];
    return true;
}
bool PE_parse_boot_argn(const char *key, void *value, unsigned) {
    if (std::strcmp(key, "iceland-gpu-dcvs-max")) return false;
    *static_cast<unsigned *>(value) = 16;
    return true;
}
extern "C" uint32_t iceland_dpu_dfps_hz(void) __attribute__((weak_import));
#include "dcvs-loop.inc"

volatile uint32_t iceland_perf_mode = 1, iceland_thermal_unlock = 0, iceland_pm_lpm = 0;
uint32_t iceland_dpu_dfps_hz() { return 120; }
void iceland_gpu_activity_notify(uint32_t) {}
void iceland_cpu_telemetry(uint32_t out[8]) { out[2] = 20; }
int32_t iceland_battery_temp_deci() { return 350; }
int32_t iceland_soc_max_temp_deci() { return 600; }

void thread_block(int) {
    static int drop = -1, lowest = -1, rise = -1;
    static uint32_t minBwSeen = 99;
    const unsigned ms = unsigned((nowNs - NSEC_PER_SEC) / NSEC_PER_MSEC);
    unsigned demand = 95;
    assert(ms <= 2600 && stepNs && stepNs <= 16 * NSEC_PER_MSEC);
    if (ms >= 500 && ms < 2000) {
        const int elapsed = int(ms - 500);
        if (elapsed == 0) { assert(gGpuLiveMHz == 967); __atomic_store_n(&gDcvsBootEndTicks, 1ull, __ATOMIC_RELEASE); }
        if (!std::strcmp(scenario, "light")) demand = 10;
        else if (!std::strcmp(scenario, "sparse")) demand = elapsed % 90 < 10 ? 10 : 0;
        else if (!std::strcmp(scenario, "sparse_burst")) demand = elapsed % 90 < 10 ? 70 : 0;
        else if (!std::strcmp(scenario, "idle")) demand = 0;
        else if (!std::strcmp(scenario, "touch")) {
            demand = 10;
            gGpuInputBoostUntil = nowNs + 500 * NSEC_PER_MSEC;
            assert(gGpuLiveMHz >= 539);
        } else {
            assert(!std::strcmp(scenario, "heavy") && gGpuLiveMHz == 967);
        }
        if (gGpuLiveMHz != 967 && drop < 0) drop = elapsed;
        if (gGpuLiveMHz == 160 && lowest < 0) lowest = elapsed;
        if (lastVoteBw < minBwSeen) minBwSeen = lastVoteBw;
    } else if (ms >= 2000) {
        static const unsigned restart = ms;
        if (gGpuLiveMHz == 967 && rise < 0) rise = int(ms - restart);
        if (ms >= 2500) {
            std::printf("DCVS %s: leave 967 / reach 160 / return to 967 MHz = %d / %d / %d ms, minBw=%u (-1 means never)\n",
                        scenario, drop, lowest, rise, minBwSeen);
            const bool idle = !std::strcmp(scenario, "idle");
            const bool sparse = !std::strcmp(scenario, "sparse");
            const bool sparseBurst = !std::strcmp(scenario, "sparse_burst");
            if (idle || sparse || sparseBurst || !std::strcmp(scenario, "light")) {
                assert(drop >= 0 && drop <= (sparseBurst ? 250 : 160));
                assert(lowest >= 0 && lowest <= (idle ? 200 : (sparseBurst ? 1400 : (sparse ? 1300 : 650))));
                assert(minBwSeen == 2u);
            }
            assert(rise >= 0 && rise <= (idle ? 16 : 10));
            std::exit(0);
        }
    }
    nowNs += stepNs;
    counter += stepNs * 12 / 625 * demand / 100;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    scenario = argv[1];
    assert(iceland_gpu_panel_sample() == (UINT64_C(1000) << 32));
    iceland_gpu_display_latched(nowNs, 500);
    assert(iceland_gpu_panel_sample() == ((UINT64_C(1000) << 32) | 1u));
    gpuDcvsThread(nullptr, 0);
    return 1;
}
