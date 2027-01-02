// SPDX-License-Identifier: BSD-2-Clause-Patent
// Link-compatibility hooks for OPD display/power drivers that still name the
// retired C2 GPU and NativeMetal interfaces.  The Y700 TurnipMetal KMD does
// not provide these legacy hooks.  The old NativeMetal fence paths are unused
// in gpu-metal=2 and no C2 DCVS state machine is started, but
// iceland_gpu_telemetry() reports the live GPU TSENS temperature from
// tsens5@0x0c22e000 and feeds the Y700 GPU idle-top heat input.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <stdint.h>

extern "C" {
// Both are required by this Y700 4K image: the OPD battery probe provides the
// battery temperature, and the Y700 GPU idle driver consumes the heat reading.
void baldur_gpu_heat(int32_t milliC, uint64_t ms, bool warm);
void baldur_gpu_touch_down(void);
void baldur_gpu_late(void);
uint32_t iceland_dpu_dfps_hz(void) __attribute__((weak_import));
uint32_t baldur_gpu_cur_mhz(void);
int32_t iceland_battery_temp_deci(void);
}

struct LegacyNativeAdrenoSurfaceFenceInfo {
    uint32_t global_submitted;
    uint32_t global_retired;
    uint32_t ring_done[2];
    uint32_t surf_target[2];
    uint32_t recovery_epoch;
    uint32_t detail_state;
    uint32_t flags;
};

namespace {

// OPD2513 live.dts: tsens5@0x0c22e000 is the GPU TSENS block (12 sensors).
// gpuss-0..gpuss-10 use indices 0..10 and the DDR zone uses index 11; the
// retired C2 reader and OPD's CPU TSENS reader use the same status layout.
constexpr uint64_t kGpuTsensBase = 0x0c22e000ULL;
constexpr uint64_t kGpuTsensSize = 0x1000ULL;
constexpr uint32_t kGpuTsensSensors = 11u;
constexpr uint32_t kTsensStatusOffset = 0xa0u;
constexpr uint32_t kTsensValidBit = 1u << 21;
constexpr uint32_t kTsensTempMask = 0xfffu;
constexpr uint32_t kTsensTempSign = 0x800u;
constexpr int32_t kGpuTempUnavailable = -1000;

// The Y700 idle top consumes one GPU heat reading per second, with the
// battery at its 42.0 C limit (2 C hysteresis) suppressing the top.
constexpr uint64_t kGpuHeatPeriodMs = 1000ULL;
constexpr uint64_t kTouchBoostPeriodMs = 50ULL;
constexpr uint32_t kLateFrameWaitUs = 4000u;
constexpr int32_t kBatteryLimitDeci = 420;
constexpr int32_t kBatteryClearDeci = 400;

enum : uint32_t {
    kTsensUnmapped = 0u,
    kTsensMapping = 1u,
    kTsensMapped = 2u,
    kTsensFailed = 3u,
};

IOMemoryMap *gGpuTsensMap;
uintptr_t gGpuTsensBase;
volatile uint32_t gGpuTsensState;
volatile uint64_t gLastGpuHeatMs;
volatile uint64_t gLastTouchBoostMs;
volatile uint32_t gPanelFlips;
volatile uint32_t gBatteryAtLimit;

uint64_t nowMs()
{
    uint64_t ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

constexpr int32_t tsensTenths(uint32_t word)
{
    return static_cast<int32_t>(word & kTsensTempMask) -
           ((word & kTsensTempSign) ? 0x1000 : 0);
}
static_assert(tsensTenths(0x1c2u) == 450, "45.0 C must decode to deci-C");
static_assert(tsensTenths(0xf9cu) == -100, "-10.0 C must sign-extend to deci-C");

int32_t readGpuTempDeci()
{
    uint32_t state = __atomic_load_n(&gGpuTsensState, __ATOMIC_ACQUIRE);
    if (state == kTsensUnmapped) {
        uint32_t expected = kTsensUnmapped;
        if (__atomic_compare_exchange_n(&gGpuTsensState, &expected, kTsensMapping,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            IODeviceMemory *memory = IODeviceMemory::withRange(kGpuTsensBase, kGpuTsensSize);
            IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
            if (memory)
                memory->release();
            uintptr_t base = map ? static_cast<uintptr_t>(map->getVirtualAddress()) : 0u;
            if (map && base) {
                gGpuTsensMap = map;
                __atomic_store_n(&gGpuTsensBase, base, __ATOMIC_RELEASE);
                IOLog("Y700A840Compat: GPU TSENS tsens5 mapped (%u GPU sensors)\n",
                      kGpuTsensSensors);
                __atomic_store_n(&gGpuTsensState, kTsensMapped, __ATOMIC_RELEASE);
                state = kTsensMapped;
            } else {
                if (map)
                    map->release();
                IOLog("Y700A840Compat: GPU TSENS tsens5 mapping failed\n");
                __atomic_store_n(&gGpuTsensState, kTsensFailed, __ATOMIC_RELEASE);
                state = kTsensFailed;
            }
        } else {
            state = __atomic_load_n(&gGpuTsensState, __ATOMIC_ACQUIRE);
        }
    }
    if (state != kTsensMapped)
        return kGpuTempUnavailable;

    const uintptr_t base = __atomic_load_n(&gGpuTsensBase, __ATOMIC_ACQUIRE);
    if (!base)
        return kGpuTempUnavailable;

    int32_t hottest = kGpuTempUnavailable;
    for (uint32_t sensor = 0; sensor < kGpuTsensSensors; ++sensor) {
        volatile uint32_t *reg = reinterpret_cast<volatile uint32_t *>(
            base + kTsensStatusOffset + 4u * sensor);
        const uint32_t word = *reg;
        __asm__ volatile("dsb ld" ::: "memory");
        if (!(word & kTsensValidBit))
            continue;
        const int32_t tenths = tsensTenths(word);
        if (tenths > hottest)
            hottest = tenths;
    }
    return hottest;
}

void feedGpuHeat(int32_t deci)
{
    if (deci <= kGpuTempUnavailable)
        return;

    uint64_t nowNs = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
    const uint64_t nowMs = nowNs / 1000000ULL;
    uint64_t previous = __atomic_load_n(&gLastGpuHeatMs, __ATOMIC_RELAXED);
    if (previous && nowMs < previous + kGpuHeatPeriodMs)
        return;
    if (!__atomic_compare_exchange_n(&gLastGpuHeatMs, &previous, nowMs, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;

    bool warm = __atomic_load_n(&gBatteryAtLimit, __ATOMIC_RELAXED) != 0u;
    const int32_t battery = iceland_battery_temp_deci();
    if (battery > kGpuTempUnavailable) {
        if (battery >= kBatteryLimitDeci)
            warm = true;
        else if (battery < kBatteryClearDeci)
            warm = false;
        __atomic_store_n(&gBatteryAtLimit, warm ? 1u : 0u, __ATOMIC_RELAXED);
    }
    baldur_gpu_heat(deci * 100, nowMs, warm);
}

}

extern "C" {

void iceland_adreno840_irq_diag(uint32_t out[6])
{
    if (out)
        for (unsigned i = 0; i < 6u; ++i)
            out[i] = 0u;
}

void iceland_gpu_display_latched(uint64_t latchAbs, uint32_t waitUs)
{
    (void)latchAbs;
    __atomic_fetch_add(&gPanelFlips, 1u, __ATOMIC_RELAXED);
    if (waitUs >= kLateFrameWaitUs)
        baldur_gpu_late();
}

uint64_t iceland_gpu_panel_sample(void)
{
    // Same sample ABI as IcelandGpuPower: milliseconds above confirmed flips.
    return (nowMs() << 32) | __atomic_load_n(&gPanelFlips, __ATOMIC_RELAXED);
}

uint64_t iceland_gpu_limit_status(void)
{
    return 0u;
}

void iceland_gpu_policy_telemetry(uint32_t out[2])
{
    if (out) {
        out[0] = 0u;
        out[1] = iceland_dpu_dfps_hz ? iceland_dpu_dfps_hz() : 0u;
    }
}

uint32_t iceland_gpu_real_mhz(void)
{
    return baldur_gpu_cur_mhz();
}

void iceland_gpu_sleep(bool entering)
{
    (void)entering;
}

void iceland_gpu_input_boost(uint32_t ms)
{
    if (ms == 0u)
        return;
    const uint64_t now = nowMs();
    uint64_t previous = __atomic_load_n(&gLastTouchBoostMs, __ATOMIC_RELAXED);
    if (previous && now < previous + kTouchBoostPeriodMs)
        return;
    if (!__atomic_compare_exchange_n(&gLastTouchBoostMs, &previous, now, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    baldur_gpu_touch_down();
}

void iceland_gpu_telemetry(uint32_t out[6])
{
    if (!out)
        return;
    out[0] = baldur_gpu_cur_mhz();
    out[1] = 0u;
    out[2] = 0u;
    const int32_t gpuDeci = readGpuTempDeci();
    out[3] = static_cast<uint32_t>(gpuDeci);
    out[4] = 0u;
    out[5] = 0u;
    if (gpuDeci > kGpuTempUnavailable)
        feedGpuHeat(gpuDeci);
}

bool native_adreno_fences(uint32_t *submitted, uint32_t *retired)
{
    if (submitted)
        *submitted = 0u;
    if (retired)
        *retired = 0u;
    return false;
}

bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *detail)
{
    if (submitted)
        *submitted = 0u;
    if (retired)
        *retired = 0u;
    if (detail)
        for (unsigned i = 0; i < 3u; ++i)
            detail[i] = 0u;
    return false;
}

bool native_adreno_surface_fence(uint64_t first_pa, uint64_t mid_pa, uint64_t last_pa,
                                 LegacyNativeAdrenoSurfaceFenceInfo *info)
{
    (void)first_pa;
    (void)mid_pa;
    (void)last_pa;
    if (info)
        *info = LegacyNativeAdrenoSurfaceFenceInfo{};
    return false;
}

void native_adreno_register_display_wake(void (*cb)(void *ctx), void *ctx)
{
    (void)cb;
    (void)ctx;
}

void native_adreno_arm_display_watch(uint32_t r0Target, uint32_t r1Target,
                                     uint32_t globalTarget, bool useSurface)
{
    (void)r0Target;
    (void)r1Target;
    (void)globalTarget;
    (void)useSurface;
}

void native_adreno_disarm_display_watch(void)
{
}

int native_gpu_trace_enabled(void)
{
    return 0;
}

void native_gpu_trace_record(uint32_t event, uint32_t pid, const uint64_t *values, uint32_t count)
{
    (void)event;
    (void)pid;
    (void)values;
    (void)count;
}

}
