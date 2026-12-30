// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure Wi-Fi MSI wait, storm-disable sync, lost-interrupt tightening, and dark-screen poll backoff.
// Adapted conceptually from bobsixsixsix-boop/legion-y700-macos (docs/baldur-wifi.md).
#pragma once

#include <stdint.h>

namespace iceland_wifi {

struct WaitPolicy {
    static constexpr uint32_t kMsiWaitMs         = 200u;
    static constexpr uint32_t kLostMsiWaitMs     = 10u;
    static constexpr uint32_t kLitStep1Polls     = 16u;
    static constexpr uint32_t kLitStep2Polls     = 64u;
    static constexpr uint32_t kDarkStep1Polls    = 8u;
    static constexpr uint32_t kDarkSlowPollMs    = 32u;

    bool msiAttached = false;
    bool irqModeSynced = false;
    bool waitedForIrq = false;
    uint32_t lastMsiCount = 0u;
    uint32_t irqLostStreak = 0u;
    uint32_t irqLostTotal = 0u;
    uint32_t noMsiIdlePolls = 0u;

    void init(bool attached, uint32_t initialMsiCount) {
        msiAttached = attached;
        irqModeSynced = attached;
        waitedForIrq = false;
        lastMsiCount = initialMsiCount;
        irqLostStreak = 0u;
        irqLostTotal = 0u;
        noMsiIdlePolls = 0u;
    }

    // Returns true once when MSI was disabled asynchronously (e.g. IRQ storm guard) so
    // the worker syncs nw_wifi_irq_mode(0).
    bool needsIrqModeDisable(bool msiAttachedNow) {
        msiAttached = msiAttachedNow;
        if (irqModeSynced && !msiAttachedNow) {
            irqModeSynced = false;
            waitedForIrq = false;
            irqLostStreak = 0u;
            return true;
        }
        return false;
    }

    void onStep(bool busy, uint32_t curMsiCount) {
        if (curMsiCount != lastMsiCount) {
            lastMsiCount = curMsiCount;
            irqLostStreak = 0u;
        } else if (busy && waitedForIrq && msiAttached) {
            ++irqLostStreak;
            ++irqLostTotal;
        }
        waitedForIrq = false;
        if (busy) {
            noMsiIdlePolls = 0u;
        }
    }

    uint32_t nextWaitCapMs(bool msiAttachedNow, bool dark) {
        msiAttached = msiAttachedNow;
        if (msiAttachedNow) {
            waitedForIrq = true;
            noMsiIdlePolls = 0u;
            return irqLostStreak > 0u ? kLostMsiWaitMs : kMsiWaitMs;
        }
        waitedForIrq = false;
        ++noMsiIdlePolls;
        if (dark) {
            return noMsiIdlePolls <= kDarkStep1Polls ? 4u : kDarkSlowPollMs;
        }
        return noMsiIdlePolls <= kLitStep1Polls ? 1u
             : (noMsiIdlePolls <= kLitStep2Polls ? 4u : 10u);
    }
};

} // namespace iceland_wifi
