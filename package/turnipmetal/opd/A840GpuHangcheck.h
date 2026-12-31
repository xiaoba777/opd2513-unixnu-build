// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from Y700's BaldurGpuWatch::Hangcheck/Attempts (legion-y700-macos, BSD-2-Clause-Patent).
// This is the host-side hang state machine for A840's single physical ring. It decides when an error
// interrupt plus no completion/read-pointer progress, or prolonged silence, is a hang; it does not
// touch hardware, the interrupt lines or the recovery peer itself.
#pragma once
#include <stdint.h>

namespace a840 {

class A840GpuHangcheck {
public:
    enum class Say : uint8_t {
        Quiet,
        Wait,     // an error was reported, not judged yet: look again
        Passed,   // the error was reported, but work completed
        Hung,     // the error was reported and no progress followed
        Silent,   // no error, only called for; no progress for kSilentMs
    };
    static constexpr uint64_t kStepMs = 250, kToldMs = 2000, kSilentMs = 10000;

    /* Each look: pending work, the completed fence, the CP read pointer (head) and whether the
     * interrupt reported an error since the previous look. silent enables the slow silent-hang
     * verdict; a silent verdict is never produced when the caller does not ask for it. */
    Say look(uint64_t nowMs, bool pending, uint32_t done, uint32_t head, bool told, bool silent)
    {
        if (!pending) {
            const bool was = told_ || told;
            *this = A840GpuHangcheck{};
            return was ? Say::Passed : Say::Quiet;
        }
        const bool moved = watching_ && done != done_;
        const bool passed = told_ && moved && !told;
        if (told) told_ = true;
        else if (passed) told_ = false;
        if (told || !watching_ || moved || head != head_ || nowMs < lastMs_) stuckMs_ = 0;
        else stuckMs_ += nowMs - lastMs_ < kStepMs ? nowMs - lastMs_ : kStepMs;
        watching_ = true;
        done_ = done;
        head_ = head;
        lastMs_ = nowMs;
        if (passed) return Say::Passed;
        if (told_ ? stuckMs_ >= kToldMs : silent && stuckMs_ >= kSilentMs) {
            const Say say = told_ ? Say::Hung : Say::Silent;
            *this = A840GpuHangcheck{};
            return say;
        }
        return told_ ? Say::Wait : Say::Quiet;
    }

private:
    bool watching_ = false, told_ = false;
    uint32_t done_ = 0, head_ = 0;
    uint64_t lastMs_ = 0, stuckMs_ = 0;
};

/* At most three recoveries in ten minutes; the fourth is not attempted. */
class A840GpuHangAttempts {
public:
    static constexpr unsigned kMost = 3;
    static constexpr uint64_t kWithinMs = 600000;

    bool take(uint64_t nowMs)
    {
        uint64_t &oldest = at_[next_];
        if (taken_ >= kMost && nowMs - oldest < kWithinMs) return false;
        oldest = nowMs;
        next_ = (next_ + 1) % kMost;
        if (taken_ < kMost) ++taken_;
        return true;
    }

private:
    uint64_t at_[kMost]{};
    unsigned next_ = 0, taken_ = 0;
};

} // namespace a840
