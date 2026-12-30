// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include "../package/power/IcelandBatteryIdlePolicy.h"

int main() {
    using namespace iceland_battery;

    assert(clampDarkPollMs(0u) == 0u);
    assert(clampDarkPollMs(15000u) == 0u);
    assert(clampDarkPollMs(60000u) == 60000u);
    assert(clampDarkPollMs(999999u) == kMaxDarkPollMs);

    // Busy always stays fast (10 ms sleep, 500 ms telemetry).
    auto b = computeBatteryIntervals(true, true, false, 250, 60000u);
    assert(b.sleepMs == 10u && b.telemMs == 500u && b.glinkPollMs == 15000u);

    // Dark + idle + cool + no cable/OTG -> slow poll.
    auto d = computeBatteryIntervals(false, true, false, 300, 60000u);
    assert(d.sleepMs == 2000u && d.telemMs == 5000u && d.glinkPollMs == 60000u);

    // Dark but warm (>= 40 C) -> stay at lit intervals.
    auto warm = computeBatteryIntervals(false, true, false, 400, 60000u);
    assert(warm.sleepMs == 500u && warm.telemMs == 500u && warm.glinkPollMs == 15000u);

    // Dark but cableNoChg/OTG active -> stay responsive (2 s GLINK poll, 500 ms sleep).
    auto otg = computeBatteryIntervals(false, true, true, 300, 60000u);
    assert(otg.sleepMs == 500u && otg.telemMs == 500u && otg.glinkPollMs == 2000u);

    // Dark disabled (0) -> stay at lit intervals.
    auto off = computeBatteryIntervals(false, true, false, 250, 0u);
    assert(off.sleepMs == 500u && off.telemMs == 500u && off.glinkPollMs == 15000u);

    // Lit idle -> 500 ms sleep, 500 ms telem, 15 s GLINK poll.
    auto lit = computeBatteryIntervals(false, false, false, 250, 60000u);
    assert(lit.sleepMs == 500u && lit.telemMs == 500u && lit.glinkPollMs == 15000u);

    std::puts("BatteryIdlePolicyTest passed");
    return 0;
}
