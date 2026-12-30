// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stdint.h>

// An inactive panel may just be asleep. Only the ID recorded on successful
// auto-hide can authorize a restore, even before the sleep notification.
#ifdef __cplusplus
static constexpr
#else
static inline
#endif
bool padCanConfigurePanel(uint32_t panel, uint32_t hiddenByUs, bool enable,
                          bool asleep, bool configuring, bool changePending) {
    if (!panel || asleep || configuring || changePending) return false;
    return enable ? panel == hiddenByUs : hiddenByUs == 0;
}
