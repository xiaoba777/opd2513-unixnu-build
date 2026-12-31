// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD C2: the external hang-watch sample loop around A840GpuHangcheck. It only classifies a
// sample; it never resets, powers cycles or reboots the GPU/tablet. Recovery attempts are
// counted only when the board explicitly calls takeRecoveryAttempt() for a recovery it is
// actually starting.
#pragma once
#include <stdint.h>
#include "A840GpuHangcheck.h"

namespace a840 {

class A840GpuHangMonitor final {
public:
    enum class Action : uint8_t {
        None,
        ErrorPassed,   // an error was reported but the work completed
        Hung,          // an error was reported and no progress followed
        Silent,        // no error, but no progress for kSilentMs
    };
    struct Sample {
        uint64_t nowMs = 0;
        bool pending = false;      // work is outstanding on the ring
        uint32_t done = 0;         // completed fence
        uint32_t head = 0;         // CP read pointer (0 when nothing is outstanding)
        bool told = false;         // an error interrupt since the previous look; the board must
                                   // snapshot and clear its latch, so this is true once per error
        bool silent = false;       // allow the no-error silent verdict
    };
    struct Verdict {
        A840GpuHangcheck::Say say = A840GpuHangcheck::Say::Quiet;
        Action action = Action::None;
    };

    // Each look consumes the sample. A Hung or Silent verdict is returned once; the board
    // then decides what to do. With recovery disabled it should only log/mark the ring
    // failed (and optionally lose the device) and must not call takeRecoveryAttempt().
    Verdict look(const Sample &sample);
    // Count one recovery that is about to begin: at most three in ten minutes. This first
    // C2 path leaves automatic recovery off, so nothing calls this yet.
    bool takeRecoveryAttempt(uint64_t nowMs);

private:
    A840GpuHangcheck hang_{};
    A840GpuHangAttempts attempts_{};
};

} // namespace a840
