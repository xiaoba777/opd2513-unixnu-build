// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include "../package/wifi/IcelandWifiWaitPolicy.h"

int main() {
    using namespace iceland_wifi;

    WaitPolicy wp;
    wp.init(true, 10u);
    assert(!wp.needsIrqModeDisable(true));
    assert(wp.nextWaitCapMs(true, false) == 200u);

    // Work arrived while waiting for MSI without msiCount advancing -> lost streak tightens wait to 10 ms.
    wp.onStep(true, 10u);
    assert(wp.irqLostStreak == 1u && wp.irqLostTotal == 1u);
    assert(wp.nextWaitCapMs(true, false) == 10u);

    // Subsequent MSI clears lost streak back to 200 ms.
    wp.onStep(true, 11u);
    assert(wp.irqLostStreak == 0u && wp.irqLostTotal == 1u);
    assert(wp.nextWaitCapMs(true, false) == 200u);

    // Storm guard asynchronously clears gMsiAttached -> sync disable fires exactly once.
    assert(wp.needsIrqModeDisable(false));
    assert(!wp.needsIrqModeDisable(false));

    // Lit fallback backoff: 1 -> 4 -> 10 ms.
    for (int i = 0; i < 16; ++i) assert(wp.nextWaitCapMs(false, false) == 1u);
    for (int i = 0; i < 48; ++i) assert(wp.nextWaitCapMs(false, false) == 4u);
    assert(wp.nextWaitCapMs(false, false) == 10u);

    // Busy resets idle counter back to 1 ms.
    wp.onStep(true, 11u);
    assert(wp.nextWaitCapMs(false, false) == 1u);

    // Dark fallback backoff: 4 -> 32 ms.
    wp.init(false, 0u);
    for (int i = 0; i < 8; ++i) assert(wp.nextWaitCapMs(false, true) == 4u);
    assert(wp.nextWaitCapMs(false, true) == 32u);

    std::puts("WifiWaitPolicyTest passed");
    return 0;
}
