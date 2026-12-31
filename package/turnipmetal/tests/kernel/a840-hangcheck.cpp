/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2: A840 external Hangcheck state machine, ported from Y700's BaldurGpuWatch tests. */
#include "A840GpuHangcheck.h"
#include <cstdio>

namespace {

using namespace a840;

int failures;

#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

}

int main()
{
    using Say = A840GpuHangcheck::Say;
    auto quietFor = [](A840GpuHangcheck &hang, uint64_t &t, uint64_t ms, uint32_t done, uint32_t head, bool silent) {
        for (const uint64_t end = t + ms; t < end;) {
            t += 100;
            const Say say = hang.look(t, true, done, head, false, silent);
            if (say != Say::Quiet && say != Say::Wait) return say;
        }
        return Say::Quiet;
    };

    uint64_t t = 1000;
    A840GpuHangcheck hang;
    // Nobody complains and nobody asks: never, however long.
    CHECK(hang.look(t, true, 7, 1, false, false) == Say::Quiet);
    CHECK(quietFor(hang, t, 3600000, 7, 1, false) == Say::Quiet);
    // Asked: ten seconds without a completion and without the CP reading on, wherever the looks fall.
    for (uint64_t phase = 0; phase < 100; ++phase) {
        A840GpuHangcheck silent;
        uint64_t u = 5000 + phase;
        CHECK(silent.look(u, true, 7, 1, false, true) == Say::Quiet);
        const uint64_t from = u;
        CHECK(quietFor(silent, u, 60000, 7, 1, true) == Say::Silent);
        CHECK(u - from == A840GpuHangcheck::kSilentMs);
    }
    // A completion and a step of the read pointer each start the count over.
    {
        A840GpuHangcheck moved;
        uint64_t u = t;
        CHECK(quietFor(moved, u, 9900, 7, 1, true) == Say::Quiet);
        CHECK(quietFor(moved, u, 9900, 8, 1, true) == Say::Quiet);
        CHECK(quietFor(moved, u, 10000, 8, 2, true) == Say::Quiet);
        CHECK(quietFor(moved, u, 200, 8, 2, true) == Say::Silent);
    }
    // An error: two seconds from then, whatever the time before; said once.
    {
        A840GpuHangcheck error;
        uint64_t u = t + 1000000;
        CHECK(quietFor(error, u, 9000, 7, 1, true) == Say::Quiet);
        u += 50;
        CHECK(error.look(u, true, 7, 1, true, true) == Say::Wait);
        CHECK(quietFor(error, u, 1900, 7, 1, true) == Say::Quiet);
        CHECK(quietFor(error, u, 200, 7, 1, true) == Say::Hung);
        CHECK(quietFor(error, u, 9000, 7, 1, true) == Say::Quiet);
        // The work passed the error: forgotten. An outstanding-less look passes at once.
        u += 100;
        CHECK(error.look(u, true, 7, 1, true, false) == Say::Wait);
        u += 100;
        CHECK(error.look(u, true, 8, 1, false, false) == Say::Passed);
        CHECK(quietFor(error, u, 100000, 8, 1, false) == Say::Quiet);
        CHECK(error.look(u, false, 8, 1, true, false) == Say::Passed);
        CHECK(error.look(u, false, 8, 1, false, false) == Say::Quiet);
        u += 100;
        CHECK(error.look(u, true, 8, 1, true, false) == Say::Wait);
        u += 100;
        CHECK(error.look(u, false, 9, 1, false, false) == Say::Passed);
        // The completion the error look found may predate the error: not enough.
        u += 100;
        CHECK(error.look(u, true, 9, 1, false, false) == Say::Quiet);
        u += 100;
        CHECK(error.look(u, true, 10, 1, true, false) == Say::Wait);
        // Late looks count at most kStepMs; a clock that went back counts from there.
        u += 60000;
        CHECK(error.look(u, true, 10, 1, false, false) == Say::Wait);
        u -= 1000;
        CHECK(error.look(u, true, 10, 1, false, false) == Say::Wait);
        unsigned late = 0;
        for (Say say = Say::Wait; say == Say::Wait; ++late) {
            u += 60000;
            say = error.look(u, true, 10, 1, false, false);
        }
        CHECK(late == A840GpuHangcheck::kToldMs / A840GpuHangcheck::kStepMs);
    }

    A840GpuHangAttempts attempts;
    CHECK(attempts.take(1000) && attempts.take(2000) && attempts.take(3000));
    CHECK(!attempts.take(4000) && !attempts.take(600999) && attempts.take(601000));
    CHECK(!attempts.take(601001) && attempts.take(602000) && attempts.take(603000) && !attempts.take(603001));

    if (!failures) std::puts("a840 hangcheck: ok");
    return failures != 0;
}
