/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2 slice 3f: the external hang monitor around A840GpuHangcheck (host only). */
#include "A840GpuHangMonitor.h"
#include <cstdio>

namespace {

using namespace a840;

int failures;

#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

using Action = A840GpuHangMonitor::Action;
using Say = A840GpuHangcheck::Say;

A840GpuHangMonitor::Verdict lookAt(A840GpuHangMonitor &monitor, uint64_t nowMs, bool pending, uint32_t done,
                                   uint32_t head, bool told = false, bool silent = false)
{
    A840GpuHangMonitor::Sample sample{};
    sample.nowMs = nowMs;
    sample.pending = pending;
    sample.done = done;
    sample.head = head;
    sample.told = told;
    sample.silent = silent;
    return monitor.look(sample);
}

void errorHang()
{
    A840GpuHangMonitor monitor;
    auto verdict = lookAt(monitor, 1000, true, 7, 1, true);
    CHECK(verdict.say == Say::Wait && verdict.action == Action::None);
    uint64_t now = 1000;
    bool hung = false;
    for (unsigned i = 0; i < 21 && !hung; ++i) {
        now += 100;
        verdict = lookAt(monitor, now, true, 7, 1);
        if (verdict.action == Action::Hung)
            hung = true;
        else
            CHECK(verdict.action == Action::None);
    }
    CHECK(hung && now == 3000 && verdict.say == Say::Hung);
    verdict = lookAt(monitor, 3100, true, 7, 1);
    CHECK(verdict.say == Say::Quiet && verdict.action == Action::None);

    // Classification alone consumed no recovery attempt; the board counts only a real one.
    CHECK(monitor.takeRecoveryAttempt(3200));
    CHECK(monitor.takeRecoveryAttempt(3300));
    CHECK(monitor.takeRecoveryAttempt(3400));
    CHECK(!monitor.takeRecoveryAttempt(3500));
}

void errorPassed()
{
    A840GpuHangMonitor monitor;
    auto verdict = lookAt(monitor, 1000, true, 7, 1, true);
    CHECK(verdict.say == Say::Wait && verdict.action == Action::None);
    verdict = lookAt(monitor, 1100, true, 8, 2);
    CHECK(verdict.say == Say::Passed && verdict.action == Action::ErrorPassed);
    verdict = lookAt(monitor, 1200, true, 8, 2);
    CHECK(verdict.say == Say::Quiet && verdict.action == Action::None);

    A840GpuHangMonitor idle;
    verdict = lookAt(idle, 5000, false, 0, 0, true);
    CHECK(verdict.say == Say::Passed && verdict.action == Action::ErrorPassed);
    verdict = lookAt(idle, 5100, false, 0, 0);
    CHECK(verdict.say == Say::Quiet && verdict.action == Action::None);
}

void silentHang()
{
    A840GpuHangMonitor monitor;
    auto verdict = lookAt(monitor, 1000, true, 7, 1, false, true);
    CHECK(verdict.action == Action::None);
    uint64_t now = 1000;
    bool silent = false;
    for (unsigned i = 0; i < 48 && !silent; ++i) {
        now += 250;
        verdict = lookAt(monitor, now, true, 7, 1, false, true);
        if (verdict.action == Action::Silent)
            silent = true;
        else
            CHECK(verdict.action == Action::None);
    }
    CHECK(silent && now == 11000 && verdict.say == Say::Silent);

    A840GpuHangMonitor disabled;
    for (unsigned i = 0; i < 48; ++i)
        verdict = lookAt(disabled, 1000 + (i + 1) * 250, true, 7, 1, false, false);
    CHECK(verdict.action == Action::None && verdict.say == Say::Quiet);
}

void attempts()
{
    A840GpuHangMonitor monitor;
    CHECK(monitor.takeRecoveryAttempt(1000));
    CHECK(monitor.takeRecoveryAttempt(2000));
    CHECK(monitor.takeRecoveryAttempt(3000));
    CHECK(!monitor.takeRecoveryAttempt(4000));
    CHECK(!monitor.takeRecoveryAttempt(600999));
    CHECK(monitor.takeRecoveryAttempt(601000));
    CHECK(!monitor.takeRecoveryAttempt(601001));
    CHECK(monitor.takeRecoveryAttempt(602000));
    CHECK(monitor.takeRecoveryAttempt(603000));
    CHECK(!monitor.takeRecoveryAttempt(603001));
}

} // namespace

int main()
{
    errorHang();
    errorPassed();
    silentHang();
    attempts();
    if (!failures)
        std::puts("a840 watch: ok");
    return failures != 0;
}
