// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef OPD2513_HUD_POLICY_H
#define OPD2513_HUD_POLICY_H
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t sampleMs;
    uint32_t flips;
    double fps;
    bool primed;
    bool valid;
} HudPanelRate;

// High word is the kernel sample clock, low word counts accepted internal
// panel flips. Unsigned subtraction permits both counters to wrap.
static inline bool hudReadPanelRate(HudPanelRate *rate, uint64_t sample, uint32_t nowMs) {
    uint32_t ms = (uint32_t)(sample >> 32);
    uint32_t count = (uint32_t)sample;
    if ((uint32_t)(nowMs - ms) > 2000u) {
        rate->primed = rate->valid = false;
        return false;
    }
    uint32_t elapsed = ms - rate->sampleMs;
    uint32_t frames = count - rate->flips;
    if (rate->primed && elapsed < 250u) return rate->valid;
    rate->valid = rate->primed && elapsed <= 3000u &&
                  (uint64_t)frames * 1000u <= (uint64_t)elapsed * 160u;
    if (rate->valid) rate->fps = (double)frames * 1000.0 / elapsed;
    rate->sampleMs = ms;
    rate->flips = count;
    rate->primed = true;
    return rate->valid;
}

// On pre-counter kernels, keep trying after a miss without 8 ms bursts.
static inline double hudLegacyDelay(unsigned *misses, bool advanced) {
    if (advanced) {
        *misses = 0;
        return 0.30;
    }
    if (*misses < 4) ++*misses;
    return *misses == 1 ? 0.35 : (*misses == 2 ? 0.5 : 1.0);
}
#endif
