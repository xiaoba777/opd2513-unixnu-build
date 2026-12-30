// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/touch/IcelandTouchPolicy.h"
#include "../tools/PadMonitor/PadDisplayPolicy.h"

namespace {
using namespace iceland_touch;

constexpr bool twoFingerScroll() {
    PublishedContacts s{};
    nvt_finger p[] = {{1, 1, 100, 200, 0, 0}, {10, 1, 300, 400, 0, 0}};
    if (!s.accept(p, 2, 1000, 3500)) return false;
    nvt_finger reordered[] = {p[1], p[0]};
    if (s.accept(reordered, 2, 4500, 3500)) return false;
    p[0].x += 2;
    if (s.accept(p, 2, 5000, 3500)) return false;
    p[0].x += 1;
    if (!s.accept(p, 2, 5001, 3500)) return false;
    p[1].y -= 3;
    if (s.accept(p, 2, 8500, 3500) || !s.accept(p, 2, 8501, 3500)) return false;
    p[1].id = 3; // replacement inside the MOVE gate, unchanged count
    if (!s.accept(p, 2, 8502, 3500)) return false;
    if (!s.accept(p, 1, 8503, 3500) || !s.accept(nullptr, 0, 8504, 3500)) return false;
    return !s.accept(nullptr, 0, 9000, 0) && !s.release();
}
static_assert(twoFingerScroll());

constexpr bool staleContact() {
    PublishedContacts s{};
    FrameHealth h{};
    nvt_finger p[] = {{2, 1, 900, 700, 0, 0}, {2, 1, 0, 0, 0, 0}};
    if (!s.accept(p, 1, 100, 3500)) return false;
    if (s.accept(p, 2, 200, 3500) || contactMask(p, 2)) return false;
    p[1].id = 0;
    if (contactMask(p, 2)) return false;
    p[1].id = 11;
    if (contactMask(p, 2)) return false;
    for (unsigned i = 1; i <= 250; ++i) {
        if (h.shouldRelease(true, false) != (i == 5)) return false;
        if (i == 5 && !s.release()) return false;
        if (h.needsRecovery() != (i == 5 || i == 250)) return false;
    }
    if (s.release() || !s.accept(p, 1, 300, 3500)) return false;
    if (h.shouldRelease(false, false) || h.needsRecovery()) return false;
    for (unsigned i = 1; i <= 6; ++i) {
        if (h.shouldRelease(i % 2 == 0, i % 2 != 0) != (i == 5) || h.needsRecovery()) return false;
    }
    return true;
}
static_assert(staleContact());
static_assert(contactMask(nullptr, NVT_MAX_FINGERS + 1) == 0);
static_assert(guardDelayMs(0) == 10 && guardDelayMs(1999) == 10);
static_assert(guardDelayMs(2000) == 100 && guardDelayMs(59999) == 100);
static_assert(guardDelayMs(60000) == 500);

// The CG callback may precede the sleep notification. Inactivity alone
// never permits a restore, even for the usual built-in display ID 1.
static_assert(!padCanConfigurePanel(1, 0, true, false, false, false));
static_assert(!padCanConfigurePanel(0, 0, false, false, false, false));
static_assert(!padCanConfigurePanel(9, 1, true, false, false, false));
static_assert(!padCanConfigurePanel(1, 1, false, false, false, false));
static_assert(padCanConfigurePanel(1, 0, false, false, false, false));
static_assert(padCanConfigurePanel(1, 1, true, false, false, false));
static_assert(!padCanConfigurePanel(1, 1, true, true, false, false));
static_assert(!padCanConfigurePanel(1, 1, true, false, true, false));
static_assert(!padCanConfigurePanel(1, 1, true, false, false, true));
static_assert(!padCanConfigurePanel(1, 0, false, false, false, true));
} // namespace
