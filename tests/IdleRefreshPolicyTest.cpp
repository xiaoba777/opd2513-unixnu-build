// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include "../package/IcelandIdleRefreshPolicy.h"

int main() {
    using namespace iceland_idle_refresh;

    // validateSeamlessVtotal checks.
    const uint32_t htot = 700u; // OPD2513 DSI horizontal total in the 120/60 family.
    const uint32_t fastTotal = (2699u << 16) | (htot - 1u);
    const uint32_t slowTotal = (5399u << 16) | (htot - 1u);
    assert(!validateSeamlessVtotal(2700u, 5400u, htot, 2700u * htot, fastTotal, 2699u * htot, true));
    assert(!validateSeamlessVtotal(5400u, 2700u, htot, 5400u * htot, slowTotal, 2699u * htot, true));
    assert(validateSeamlessVtotal(2700u, 5400u, htot, 2701u * htot, fastTotal, 0, false));
    assert(validateSeamlessVtotal(2700u, 5400u, htot, 2700u * htot, fastTotal + 1u, 0, false));
    assert(validateSeamlessVtotal(2700u, 5400u, htot, 2700u * htot, slowTotal, 0, false));
    assert(validateSeamlessVtotal(2700u, 5400u, htot, 2700u * htot, fastTotal, 2700u * htot, true));
    assert(validateSeamlessVtotal(5400u, 2700u, htot, 5400u * htot, slowTotal, 2700u * htot, true));
    assert(!validateSeamlessVtotal(5400u, 2700u, htot, 5400u * htot, slowTotal, 2700u * htot, false));
    assert(validateSeamlessVtotal(2700u, 2480u, htot, 2700u * htot, fastTotal, 0, false));

    assert(parseHidIdleUs("<integer size=\"64\">0x77359400</integer>") == kNoInputUs);
    assert(parseHidIdleUs("<integer>2000000999</integer>") == kNoInputUs);
    assert(!parseHidIdleUs("<integer>18446744073709551616</integer>"));
    assert(!parseHidIdleUs("<integer>2000000999"));
    assert(!parseHidIdleUs(nullptr));

    // Disabled by default -> always stays at baseHz.
    IdleRefreshPolicy p;
    p.configure(0u, 120u);
    assert(p.desiredHz(20000000ULL, UINT64_MAX) == 120u);
    assert(!p.onInput(1000000ULL));

    // Enabled at 120 Hz base.
    p = {};
    p.configure(60u, 120u);
    p.onInput(1000000ULL);
    assert(p.desiredHz(2500000ULL, UINT64_MAX) == 120u);
    assert(p.desiredHz(3100000ULL, 0) == 120u);
    assert(p.desiredHz(3100000ULL, kNoInputUs - 1) == 120u);
    assert(p.desiredHz(3100000ULL, kNoInputUs) == 60u);

    // 10 Hz caret blink (~100 ms apart) stays quiet -> allows 60 Hz!
    for (uint64_t t = 4000000ULL; t <= 15000000ULL; t += 100000ULL) {
        assert(p.onFlip(t)); // Check for HID input, but don't promote on this alone.
        assert(p.desiredHz(t, UINT64_MAX) == 60u);
    }
    assert(p.desiredHz(15100000ULL, UINT64_MAX) == 60u);
    p.setActiveHz(60u);

    // Touch input while idled at 60 Hz triggers immediate restore.
    assert(p.onInput(16000000ULL));
    assert(p.desiredHz(16100000ULL, UINT64_MAX) == 120u);
    p.setActiveHz(120u);

    // Check HID on frame one. A fast pair gets a one-second provisional hold.
    p.setActiveHz(60u);
    assert(p.onFlip(20000000ULL));
    assert(p.desiredHz(20000000ULL, UINT64_MAX) == 60u);
    assert(p.desiredHz(20000000ULL, 5000u) == 120u);
    assert(p.onFlip(20020000ULL));
    assert(p.desiredHz(20020000ULL, UINT64_MAX) == 120u);
    IdleRefreshPolicy isolatedPair = p;
    assert(isolatedPair.desiredHz(21020000ULL, UINT64_MAX) == 60u);
    p.setActiveHz(120u);
    assert(!p.onFlip(20040000ULL));
    assert(!p.onFlip(20060000ULL));
    // Autonomous motion holds 120 Hz for kHoldUs (10 s).
    assert(p.desiredHz(25000000ULL, UINT64_MAX) == 120u);
    assert(p.desiredHz(30060000ULL, UINT64_MAX) == 60u);
    // The same burst during mouse scrolling uses a shorter quiet window.
    assert(p.desiredHz(21059999ULL, 2059999ULL) == 120u);
    assert(p.desiredHz(21060000ULL, 2060000ULL) == 60u);

    // Non-120 Hz base (90/144) or asleep stays untouched.
    p.setBaseHz(90u);
    assert(p.desiredHz(40000000ULL, 0) == 90u);
    assert(p.onFlip(40000000ULL));
    assert(!p.shouldBoostScroll(40000000ULL, 0)); // Missing HID data.
    assert(!p.shouldBoostScroll(40000000ULL, UINT64_MAX));
    assert(p.shouldBoostScroll(40000000ULL, 5000u));
    assert(!p.shouldBoostScroll(40010000ULL, 5000u));
    unsigned boostCount = 0;
    for (uint64_t elapsed = 11111; elapsed < 2000000; elapsed += 11111) {
        const uint64_t current = 40000000ULL + elapsed;
        if (p.onFlip(current) && p.shouldBoostScroll(current, elapsed + 5000u)) {
            assert(elapsed < kScrollTailUs);
            ++boostCount;
        }
        assert(p.desiredHz(current, elapsed) == 90u);
    }
    assert(boostCount >= 7 && boostCount <= 9);
    assert(!p.shouldBoostScroll(43000000ULL, 5000u)); // Stale frame.
    p.setBaseHz(60u);
    assert(p.desiredHz(40000000ULL, 0) == 60u);
    assert(!p.onInput(40000000ULL));
    p.setBaseHz(144u);
    assert(p.desiredHz(40000000ULL, UINT64_MAX) == 144u);
    p.setBaseHz(120u);
    p.setAsleep(true);
    assert(p.desiredHz(50000000ULL, UINT64_MAX) == 120u);
    assert(!p.onInput(40000000ULL));

    std::puts("IdleRefreshPolicyTest passed");
    return 0;
}
