// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include "../package/IcelandIdleRefreshPolicy.h"

int main() {
    using namespace iceland_idle_refresh;

    // validateSeamlessVtotal checks.
    const uint32_t htot = 1830u;
    assert(validateSeamlessVtotal(2700u, 5400u, htot, 2700u * htot, 2699u, 2699u * htot, true) == nullptr);
    assert(validateSeamlessVtotal(5400u, 2700u, htot, 5400u * htot, 5399u, 2699u * htot, true) == nullptr);
    assert(validateSeamlessVtotal(2700u, 5400u, htot, 2701u * htot, 2699u, 2699u * htot, true) != nullptr);
    assert(validateSeamlessVtotal(2700u, 5400u, htot, 2700u * htot, 2700u, 2699u * htot, true) != nullptr);
    assert(validateSeamlessVtotal(5400u, 2700u, htot, 5400u * htot, 5399u, 2700u * htot, true) != nullptr);
    assert(validateSeamlessVtotal(5400u, 2700u, htot, 5400u * htot, 5399u, 2700u * htot, false) == nullptr);

    // Disabled by default -> always stays at baseHz.
    IdleRefreshPolicy p;
    p.configure(0u, 120u);
    assert(p.desiredHz(20000000ULL) == 120u);
    assert(!p.onInput(1000000ULL));

    // Enabled at 120 Hz base.
    p = {};
    p.configure(60u, 120u);
    p.onInput(1000000ULL);
    assert(p.desiredHz(2500000ULL) == 120u);
    assert(p.desiredHz(3100000ULL) == 60u);

    // 10 Hz caret blink (~100 ms apart) stays quiet -> allows 60 Hz!
    for (uint64_t t = 4000000ULL; t <= 15000000ULL; t += 100000ULL) {
        assert(!p.onFlip(t));
    }
    assert(p.desiredHz(15100000ULL) == 60u);
    p.setActiveHz(60u);

    // Touch input while idled at 60 Hz triggers immediate restore.
    assert(p.onInput(16000000ULL));
    assert(p.desiredHz(16100000ULL) == 120u);
    p.setActiveHz(120u);

    // 4 consecutive frames < 72 ms apart marks motion -> 120 Hz, and triggers restore from 60 Hz.
    p.setActiveHz(60u);
    assert(!p.onFlip(20000000ULL));
    assert(!p.onFlip(20020000ULL));
    assert(!p.onFlip(20040000ULL));
    assert(p.onFlip(20060000ULL)); // 4th frame burst -> immediate restore!
    p.setActiveHz(120u);
    // Autonomous motion holds 120 Hz for kHoldUs (10 s).
    assert(p.desiredHz(25000000ULL) == 120u);
    assert(p.desiredHz(30060000ULL) == 60u);

    // Non-120 Hz base (90/144) or asleep stays untouched.
    p.setBaseHz(90u);
    assert(p.desiredHz(40000000ULL) == 90u);
    p.setBaseHz(120u);
    p.setAsleep(true);
    assert(p.desiredHz(40000000ULL) == 120u);
    assert(!p.onInput(40000000ULL));

    std::puts("IdleRefreshPolicyTest passed");
    return 0;
}
