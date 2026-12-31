// SPDX-License-Identifier: BSD-2-Clause-Patent
// Link-compatibility hooks for OPD display/power drivers that still name the
// retired C2 GPU and NativeMetal interfaces.  The Y700 TurnipMetal KMD does
// not provide these legacy hooks.  They deliberately report no old-C2 data:
// the optional GPU temperature input stays absent, the old NativeMetal fence
// paths are not used in gpu-metal=2, and no C2 DCVS state machine is started.
#include <stdint.h>

struct LegacyNativeAdrenoSurfaceFenceInfo {
    uint32_t global_submitted;
    uint32_t global_retired;
    uint32_t ring_done[2];
    uint32_t surf_target[2];
    uint32_t recovery_epoch;
    uint32_t detail_state;
    uint32_t flags;
};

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
    (void)waitUs;
}

uint64_t iceland_gpu_panel_sample(void)
{
    return 0u;
}

uint64_t iceland_gpu_limit_status(void)
{
    return 0u;
}

void iceland_gpu_policy_telemetry(uint32_t out[2])
{
    if (out) {
        out[0] = 0u;
        out[1] = 0u;
    }
}

uint32_t iceland_gpu_real_mhz(void)
{
    return 0u;
}

void iceland_gpu_sleep(bool entering)
{
    (void)entering;
}

void iceland_gpu_input_boost(uint32_t ms)
{
    (void)ms;
}

void iceland_gpu_telemetry(uint32_t out[6])
{
    if (out)
        for (unsigned i = 0; i < 6u; ++i)
            out[i] = 0u;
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
