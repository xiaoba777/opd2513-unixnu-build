// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A830Regs.h"
#include "A830Rings.h"
#include "../../../common/include/Sm8750Observe.h"

// The health of the CP's ring as BaldurGpu shows it (BaldurGpuPlatform.cpp): the "baldur-gpu-ring" dictionary on the
// service, built when it is read, and the console's report when the ring took a submission no more. Nothing on this board lifts
// that: the device is given up (GpuDevice::lose), which ends every program's waits and which Turnip reports as a lost device, and
// what can follow is a restart (BaldurGpuWatch.cpp, docs/baldur-boot-safety.md).
// The fenced WPTR write's counters say how much of its retries the GMU's wake of GX takes.
// Both are set up before publishGpu's handoff and its publish and do not depend on their success: published says whether
// NativeAdrenoGpu got registered. While it is 0 no client can have reached the ring.
namespace BaldurGpuRing {

// A840Platform::state() (after a publish 9, Running, or 13, Retain) and faultSources(); A840Irq's latched AO status
// (bit 0 watchdog bite, 3 fence error, 5 AHB bus error), the AHB fence status it read at a fence error, and its HFI
// status. A retained or faulted platform refuses the ring's every access: the next WPTR write then poisons the ring.
// failed is A840Platform::controllerFailed(), the controller's own latch (an HFI register access it was refused):
// no fault source shows it, it never clears, and it refuses the ring's accesses the same way.
struct Platform {
    uint32_t state, faults, ao, fence, hfi;
    bool failed;
};

// The ring at the moment it was given up, the uptime, the process whose call found the fault (pid 0: a kernel thread), and the
// platform. reason: null, or kRing (the WPTR write did not get through: wptr-failures says whether its retries ran out) or kTest.
struct Found {
    const char *reason;
    uint64_t ms;
    int32_t pid;
    uint32_t state, faults, issued, completed, rptr, wptr;
};
constexpr char kRing[] = "ring", kTest[] = "test";

struct Item {
    const char *key;
    uint64_t number;
    const char *text;   // not null: a string instead of the number
    bool console;       // also in the console's report
};
constexpr unsigned kItems = 33;
// What the serial console keeps of one line (drivers/common/log/LogLine.h kMaxLine): it drops the rest, and the newline
// with it. report() keeps every line within it, the driver's name included.
constexpr unsigned kLineMax = 254;
constexpr char kReportHead[] = "BaldurGpu: ring poisoned:";
constexpr char kStallHead[] = "BaldurGpu: no progress for";

// Lock-free reads of the rings and of the memptrs page: a counter being written may read one behind. issued, completed, rptr and wptr are of the
// ring that the CP runs (current-ring, 0 the desktop's), the write counters of all. lost: the device was given up,
// for whatever reason; spaceDead: its address space gave itself up (GpuSpace::dead), after which no job runs. stalls is how many lines stall() below has written. The poisoning comes first, as the console's report reads.
inline unsigned items(const A830Rings &rings, bool published, bool lost, bool spaceDead, uint32_t stalls, const Platform &now, uint64_t nowMs,
                      const Found &found, Item (&out)[kItems]) {
    const NativeAdrenoRing &ring = rings[rings.current()];
    NativeAdrenoRingWptrStats w = rings[0].wptrStats();
    for (unsigned i = 1; i < rings.count(); ++i) {
        const NativeAdrenoRingWptrStats &other = rings[i].wptrStats();
        w.writes += other.writes;
        w.dropped += other.dropped;
        w.retries += other.retries;
        w.slow += other.slow;
        w.failures += other.failures;
    }
    const volatile uint32_t *memptrs = ring.memptrs();
    unsigned n = 0;
    auto number = [&](const char *key, uint64_t value, bool console = false) { out[n++] = {key, value, nullptr, console}; };
    out[n++] = {"poison-reason", 0, found.reason ? found.reason : "none", true};
    number("poison-rptr", found.rptr, true);
    number("poison-wptr", found.wptr, true);
    number("poison-issued", found.issued, true);
    number("poison-completed", found.completed, true);
    number("poison-count", found.reason != nullptr, true);
    number("poison-uptime-ms", found.ms);
    number("poison-platform-state", found.state, true);
    number("poison-fault-sources", found.faults, true);
    number("poison-pid", uint32_t(found.pid), true);
    number("published", published);
    number("lost", lost);
    number("space-dead", spaceDead);
    number("issued", ring.lastSubmitted());
    number("completed", memptrs ? memptrs[A830_MEMPTRS_FENCE / 4] : 0);
    number("rptr", memptrs ? memptrs[A830_MEMPTRS_RPTR / 4] : 0);
    number("wptr", ring.writeIndex());
    number("wptr-writes", w.writes, true);
    number("wptr-dropped", w.dropped, true);
    number("wptr-retries", w.retries, true);
    number("wptr-slow", w.slow, true);
    number("wptr-failures", w.failures, true);
    number("stalls", stalls);
    number("platform-state", now.state);
    number("fault-sources", now.faults);
    number("controller-failed", now.failed, true);
    number("gmu-ao-status", now.ao, true);
    number("gmu-fence-status", now.fence, true);
    number("gmu-hfi-status", now.hfi, true);
    number("rings", rings.count());
    number("current-ring", rings.current(), true);
    number("switching", rings.switching(), true);
    number("uptime-ms", nowMs);
    return n;
}

// The poisoning for the console: the console items as key=value on as many lines as they need. Every line is
// kReportHead (one grep finds them all) and then whole items, kLineMax characters at most; emit gets each once,
// without a newline. line is the caller's, kLineMax + 1 bytes. An item no line can hold goes out cut, on its own line.
inline void report(const Item *list, unsigned count, char *line, void (*emit)(void *, const char *), void *cookie) {
    sm8750observe::Text text{line, kLineMax + 1};
    size_t whole = 0;   // the line up to the end of its last item; 0: it holds none
    for (unsigned i = 0; i < count;) {
        if (!list[i].console) {
            ++i;
            continue;
        }
        if (!text.used) text.add("%s", kReportHead);
        if (list[i].text) text.add(" %s=%s", list[i].key, list[i].text);
        else text.add(" %s=%llu", list[i].key, static_cast<unsigned long long>(list[i].number));
        if (!text.truncated) {
            whole = text.used;
            ++i;
            continue;
        }
        // No room left for this item: the line goes out without it, and it opens the next one.
        if (whole) line[whole] = 0;
        else ++i;
        emit(cookie, line);
        text.used = whole = 0;
        text.truncated = false;
    }
    if (whole) emit(cookie, line);
}

// The console's line for work outstanding on a healthy ring without progress for seconds (BaldurGpuWatch.h Stall), one
// line of kLineMax characters at most with every number at its widest; line as in report(). (low): of the ring that is not the desktop's; (leaving): the CP was asked for the other one and has not got there.
inline void stall(const A830Rings &rings, uint32_t seconds, uint32_t stalls, const Platform &now, char *line) {
    const NativeAdrenoRing &ring = rings[rings.current()];
    const volatile uint32_t *memptrs = ring.memptrs();
    sm8750observe::Text text{line, kLineMax + 1};
    text.add("%s %u s%s%s: issued=%u completed=%u rptr=%u wptr=%u platform-state=%u fault-sources=%u controller-failed=%u "
             "stalls=%u bv-rptr=%u bv-fence=%u", kStallHead, seconds, rings.current() ? " (low)" : "", rings.switching() ? " (leaving)" : "", ring.lastSubmitted(), memptrs ? memptrs[A830_MEMPTRS_FENCE / 4] : 0,
             memptrs ? memptrs[A830_MEMPTRS_RPTR / 4] : 0, ring.writeIndex(), now.state, now.faults,
             unsigned(now.failed), stalls, memptrs ? memptrs[A830_MEMPTRS_BV_RPTR / 4] : 0,
             memptrs ? memptrs[A830_MEMPTRS_BV_FENCE / 4] : 0);
}

} // namespace BaldurGpuRing
