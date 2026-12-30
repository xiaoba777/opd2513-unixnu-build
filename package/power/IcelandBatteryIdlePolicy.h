// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure idle polling policy for IcelandBatteryProbe (dark-screen poll backoff).
// Adapted conceptually from bobsixsixsix-boop/legion-y700-macos (BaldurBattery.cpp baldur-batt-dark-ms).
#pragma once

#include <stdint.h>

namespace iceland_battery {

constexpr uint32_t kBusySleepMs       = 10u;
constexpr uint32_t kLitSleepMs        = 500u;
constexpr uint32_t kDarkSleepMs       = 2000u;
constexpr uint32_t kLitTelemMs        = 500u;
constexpr uint32_t kDarkTelemMs       = 5000u;
constexpr uint32_t kCableNoChgPollMs  = 2000u;
constexpr uint32_t kLitPollMs         = 15000u;
constexpr uint32_t kDefaultDarkPollMs = 60000u;
constexpr uint32_t kMaxDarkPollMs     = 120000u;
constexpr int32_t  kDarkMaxTempDeci   = 400; // 40.0 C

struct BatteryIdleIntervals {
    uint32_t sleepMs;
    uint32_t telemMs;
    uint32_t glinkPollMs;
};

constexpr uint32_t clampDarkPollMs(uint32_t arg) {
    return arg <= kLitPollMs ? 0u : (arg > kMaxDarkPollMs ? kMaxDarkPollMs : arg);
}

constexpr BatteryIdleIntervals computeBatteryIntervals(
    bool busy,
    bool dark,
    bool cableNoChgOrOtg,
    int32_t battTempDeci,
    uint32_t darkPollMs) {
    if (busy) {
        return { kBusySleepMs, kLitTelemMs, cableNoChgOrOtg ? kCableNoChgPollMs : kLitPollMs };
    }
    if (dark && !cableNoChgOrOtg && darkPollMs > kLitPollMs && battTempDeci < kDarkMaxTempDeci) {
        return { kDarkSleepMs, kDarkTelemMs, darkPollMs };
    }
    return { kLitSleepMs, kLitTelemMs, cableNoChgOrOtg ? kCableNoChgPollMs : kLitPollMs };
}

} // namespace iceland_battery
