// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840GpuHangMonitor.h"

namespace a840 {

A840GpuHangMonitor::Verdict A840GpuHangMonitor::look(const Sample &sample)
{
    const A840GpuHangcheck::Say say =
        hang_.look(sample.nowMs, sample.pending, sample.done, sample.head, sample.told, sample.silent);
    Verdict verdict{};
    verdict.say = say;
    switch (say) {
        case A840GpuHangcheck::Say::Quiet:
        case A840GpuHangcheck::Say::Wait:
            break;
        case A840GpuHangcheck::Say::Passed:
            verdict.action = Action::ErrorPassed;
            break;
        case A840GpuHangcheck::Say::Hung:
            verdict.action = Action::Hung;
            break;
        case A840GpuHangcheck::Say::Silent:
            verdict.action = Action::Silent;
            break;
    }
    return verdict;
}

bool A840GpuHangMonitor::takeRecoveryAttempt(uint64_t nowMs)
{
    return attempts_.take(nowMs);
}

} // namespace a840
