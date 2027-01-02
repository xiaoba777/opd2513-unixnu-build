// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurGpuIdle.h on the published GPU. baldur-gpu-idle=N (milliseconds; 0
// or absent: off, the start's row for the whole boot) votes the lowest row
// once there was no activity for N ms and no fence is outstanding, and the
// start's row again at the next submit or touch. kern.baldur_gpu.idle_row (0 the
// start's row, 1 the lowest), idle_votes and idle_failures report it.
// The votes go from a thread call, never from the submit path: a submit
// only stamps the time and, on the low row, enters the call. A submit and a
// vote for the low row at the same moment: the submit stores its time and
// then reads the row, the vote stores the row and then reads the time, all
// four sequentially consistent, so one of the two sees the other and enters
// the call.
// Off by default. Round 81 (300 ms): 29 votes, none failed, the desktop as
// before. Rounds 95 and 96, ten minutes each from the same 34.6 C shell:
// 40.0 C without, 38.3 C with (round 81 had seemed no cooler, from a start
// 1.7 C lower than its comparison's). The GMU's vote alone does not move
// the DDR, though. Round 95 read where that sits: 5333 MHz
// for three quarters of the time once the GPU has launched (the tablet's
// Linux idles at 1353 MHz), which is the host's own bandwidth vote
// (A840HostBandwidth: the start row's 16.5 GB/s on MC0 and SH0).
// baldur-gpu-idle-host=1 moves that vote too, to the lowest row's peak on
// the low row and back before the row rises (A840Platform::hostBandwidth),
// and holds it at the launch's while BaldurCpu calls the CPUs busy, the row
// staying low: round 101 found a 64 MiB copy 2.4 times slower (four at once
// 3.5 times) with the DDR at its idle 1353 MHz.
// Round 82 withdrew it instead and lost WindowServer at its first submit:
// without the vote the translation's fault lease is gone.
// baldur-gpu-dark-bw=1 (with baldur-gpu-idle-host=1) takes the display out
// of the other clients' share of the low vote while its timing engines are
// stopped (BaldurGpuPlatform.cpp kDark*): the display says so through
// Sm8750PowerContract.h gpuDisplayScanout, after its engines stopped and
// before they start. The fall goes from the thread call; the rise is sent
// before gpuDisplayScanout(true) returns, so the DPU never fetches under a
// vote that does not count it, unless that transaction was refused (then it
// returns kIOReturnNotReady and the call tries again every 100 ms until the
// votes stop, as for a rise of the GPU's row). The
// GPU's client stays voted throughout: the same transaction, other figures.
// baldur-gpu-usb-bw=1 or 2 (with baldur-gpu-dark-bw=1) takes the USB controller out as well while it rests (baldur-usb-rest,
// Sm8750PowerContract.h gpuUsbResting; BaldurGpuPlatform.cpp has the figures). Both low rows cover a high-speed controller with or
// without its share, so it needs no order: the low vote in force goes again after the word, and a refusal is left to the next vote.
// The video core has no bandwidth vote of its own: its driver votes MM1, which only switches the multimedia NoC's path on, where
// Linux's iris also puts its demand on MC0, SH0 and ACV, a DRV's one word each, which are sent from here alone. Neither low
// demand counts it, so while the core is powered the vote is the launch's (Sm8750PowerContract.h gpuVideoPowered), as for busy
// CPUs, or with baldur-gpu-need=1 the work's (below). kern.baldur_gpu.video says so. The camera's receiver is the same case (gpuCameraPowered, kern.baldur_gpu.camera),
// and so is a monitor's picture (gpuMonitorPowered, kern.baldur_gpu.monitor).
// baldur-gpu-need=1 (with baldur-gpu-idle-host=1): the vote that is not the low one has two sizes. The launch's, as Linux holds it
// until its drivers have spoken, for CPUs that are flat out, the camera and a monitor's picture; for a GPU at work and for the video core a demand
// of their size (BaldurGpuPlatform.cpp kWork*), with the GMU's own vote for its row on top. kern.baldur_gpu.need is the switch, which
// root can turn, kern.baldur_gpu.host the vote in force.
// kern.baldur_gpu.dark (1: the vote in force does not count the display),
// dark_votes and dark_refusals report it.
// The call also reports a ring that makes no progress (BaldurGpuWatch.h
// Stall). It is the one thing here that runs while work is outstanding
// whoever waits for it, every 100 ms, and it stops with the last fence and
// the quiet time after it, so the report wakes nothing of its own. Without
// baldur-gpu-idle, or once a vote failed, nothing looks.
//
// Two of the parts of BaldurGpuWatch.h parts() live in the same call, each absent without its argument:
// baldur-gpu-active=1 (baldurGpuIdleScale): while the row is up, each look takes it to the row the load needs, between
// 461 MHz and the start's row (BaldurGpuIdle.h BaldurLoad), and to the start's at once for a finger or a late frame. The busy
// counter runs with the raised row alone. A vote that fails is followed by one for the start's row, and only when that
// fails too, or the third time, do the votes end as above. kern.baldur_gpu.perf_level is the row in force (0: not known).
// Root can write kern.baldur_gpu.active: 0 keeps the start's row while work runs, as without the argument, 1 follows the
// load again. Both sides of a comparison are then one boot (tools/baldur-smooth.sh --toggle).
// baldur-gpu-top=MHz (baldurGpuIdleTop), with or without baldur-gpu-active=1: a late frame takes the row above the start's, to
// that clock, until 300 ms after the last one, not longer than a burst, and less when the GPU is hot (BaldurGpuIdle.h
// BaldurTop). A vote for such a row that fails, or a hang on one, ends them until root asks again. kern.baldur_gpu.top is the clock, which root can change, 0 for none; the start's own clock as the argument adds
// the controls and raises nothing. top_row tells what became of it, clock measures the GPU's real clock.
// baldur-gpu-irq=1 (baldurGpuIdleWatch): each look also finds a completion whose interrupt did not come, and judges
// what the interrupt said about errors (BaldurGpuWatch.h Hangcheck); with baldur-gpu-recover=1 also a ring that stands still.
//
// The GPU core's housekeeping (GpuDevice::tick) goes from the same call: once a second while there is work, and kTicks times after the
// last of it, which is what an idle surface needs to give its pages back. Then nothing wakes for it, and with the GPU at rest neither.
// Every look asks whether the GPU's address space is still alive.
//
// baldur-gpu-dark-off=1 (baldurGpuIdleRest, BaldurGpuRest.h), once root has written kern.baldur_gpu.dark_off=1, so that a restart
// after a failure stays without it: with the display dark and nothing to do for 5 s the call turns the
// whole GPU off, and on again when the display starts to light or a job comes. Jobs pass the gate of BaldurGpuGate.h: one that finds
// it shut stays in the core's line, its program goes on, and this call, which it enters, brings the GPU back and has the line put
// on the ring.
// The display does not wait: its call only enters this one, while the panel wakes. While the GPU is off no row is voted; the
// host's vote goes on for the CPUs, the video core and the display, without the GPU's own demand.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include "BaldurGpuGate.h"
#include "BaldurGpuIdle.h"
#include "BaldurGpuRest.h"
#include "BaldurGpuWatch.h"
#include "BaldurStorageStream.h"
#include "BaldurWakeTrace.h"

// BaldurGpuPlatform.cpp
extern BaldurGpuGate baldurGpuGate;
bool baldurGpuFences(uint32_t *submitted, uint32_t *retired);   // the ring's last and the CP's last; false: the device was given up
void baldurGpuDrive();                                 // whoever opened the gate: what waits in the line goes on the ring
void baldurGpuTick();
void baldurGpuCheckSpace();                            // a dead address space gives the device up
void baldurGpuStalled(uint32_t seconds);
void baldurGpuCheckCompletion();                       // baldur-gpu-irq=1
void baldurGpuErrorPassed();                           // the work went on after the interrupt named an error
bool baldurGpuHung(uint32_t retired, bool told);       // it did not. True: the GPU runs again, on the start's row
uint32_t baldurGpuHead();
bool baldurGpuFaultMatches(uint32_t retired);           // the job the interrupt complained about is still the next one

SYSCTL_NODE_MANUAL(_kern, OID_AUTO, baldur_gpu, CTLFLAG_RD, 0, "GPU");

// kern.baldur_gpu itself, for the controls below and BaldurGpuWatch.cpp's: once, whoever comes first of the two, which
// the thread that publishes the GPU starts one after the other.
void baldurGpuSysctls() {
    static bool registered;
    if (!registered) sysctl_register_oid(&sysctl__kern_baldur_gpu);
    registered = true;
}

namespace {
// The launched platform's vote (A840Platform::vote): it outlives the boot. Not its header: A840Cx.h's names and
// sys/sysctl.h's do not share a file.
IOReturn (*gVote)(void *, uint32_t);
bool (*gHost)(void *, bool);   // A840Platform::hostBandwidth, or null (baldur-gpu-idle-host is not 1)
bool (*gCanVote)(void *);
bool (*gGxPower)(void *, uint32_t &, uint32_t &);
bool (*gBusyTicks)(void *, uint64_t &);
void *gContext;
bool gHostLow;                 // the host's vote is the idle demand (under gLock)
bool gCpuBusy;                 // BaldurCpu's answer (BaldurCpuBusy.h): the memory should run fast
bool gCpuFlat;                 // its other one, by the time threads ran: a core hardly stops, or several work (for kern.baldur_gpu.need)
int gCpuEdges;                 // times it changed (the sysctl reads it)
int gVideo;                    // atomic: the video core is powered, or about to be
int gCamera;                   // the same of the camera's receiver
int gMonitor;                  // and of a second picture: DMA0 fetches a frame for the monitor (BaldurDp)
int gHostVotes, gHostRefusals; // host bandwidth votes asked for, and of them refused (the sysctls read them)
// The provider's share of the other clients for the display (baldur-gpu-dark-bw=1), or null: dark sets what the next
// low vote counts; with send the vote in force goes again with it (A840Platform::hostAgain). Under gLock.
bool (*gShare)(void *, bool dark, bool send);
bool (*gWork)(void *, bool work, bool send);   // what the full vote stands for (baldur-gpu-need=1), or null. Under gLock
int gNeed;                     // atomic: kern.baldur_gpu.need
BaldurStorageStream gStorage;  // baldur-gpu-storage=1
int gStorageOn;                // atomic: kern.baldur_gpu.storage
int gStreams;                  // times it was a stream (the sysctl reads it)
thread_call_t gStorageCall;
bool gWorkNow;                 // the full vote is the work's, not the launch's (under gLock)
bool gResize;                  // it was sent by a start of the GPU, which mixes the two (under gLock)
void (*gUsbShare)(void *, bool resting);   // the same for the USB controller, or null; what the next low vote counts. Under gLock
BaldurGpuDark gDark;           // under gLock
int gDarkNow, gDarkVotes, gDarkRefusals;   // copies for the sysctls
BaldurGpuIdle gIdle;
BaldurGpuWatch::Stall gStall;  // under gLock
IOLock *gLock;
thread_call_t gCall;
uint64_t gLastActivity;      // nanoseconds
uint64_t gBusyNs;            // the last look that found work under way (under gLock): a long job is activity until it ends
uint32_t gHigh, gLow = 1;
// baldur-gpu-active=1, under gLock but for the atomics.
uint32_t (*gKhz)(void *, uint32_t);   // null: the part is off
bool (*gCounter)(void *, bool);       // the busy counter, on or off
int gFollow = 1;                       // atomic: kern.baldur_gpu.active
BaldurLoad gLoad;
BaldurBoost gBoost;
int gLevel;                    // the row in force, 0 not known
uint32_t gCurMhz;              // atomic: cached MHz of gLevel for telemetry
bool gFinger, gRush;           // atomic: the touch screen's answer; somebody wants the ceiling now
// baldur-gpu-top, under gLock but for the atomics.
uint32_t (*gTopKhz)(void *, uint32_t);   // every row's clock; null: the part is off
BaldurTop gTop;
int gTopRow;
int gSustained;                   // atomic: the row a request gets at most, 0 the start's
int gAim;                      // atomic: the row a request gets now
uint64_t gLateNs;              // atomic: the last late frame
int32_t gHeatMilliC;           // atomics: BaldurCpu's word on the GPU's zones
bool gHeatWarm;
uint64_t gHeatMs, gHeatTaken;  // the reading's uptime (atomic, stored last), and the one gTop has
uint64_t gRaisedNs, gAboveNs;  // since when the row is above the start's (0: it is not); the time before that
uint64_t gLoweredNs;           // when it last was (0: never)
bool gToldAbove;               // the error under judgement was named on such a row, or within kAfterNs of one
constexpr uint64_t kAfterNs = 1000000000;
int gRaises;
int gScaled, gBoosted;         // votes for another active row; looks that a finger or a late frame decided (the sysctls)
constexpr uint32_t kMostFailures = 3;
// baldur-gpu-irq=1.
bool gWatch, gSilent;          // the part is on; a ring that stands still without an error is a hang as well
bool gTold;                    // atomic: the interrupt named an error
BaldurGpuWatch::Hangcheck gHangcheck;   // under gLock
int gRow, gVotes, gFailures;   // copies for the sysctls
// baldur-gpu-dark-off=1, under gLock but for the atomics.
BaldurGpuRestResult (*gRestDown)(BaldurGpuRestReport &);   // null: the part is off
bool (*gRestUp)(BaldurGpuRestReport &);
BaldurGpuRest gRest;
int gRestOn;                   // atomic: kern.baldur_gpu.dark_off
bool gRestFailed;              // atomic: no more this boot
thread_call_t gRestCall;       // enters gCall when the quiet time is over: its own, so that it never puts gCall off
bool gComing, gLitMeanwhile;   // atomics: the gate opens soon; the display lit since then
uint64_t gKnockNs;             // atomic: when the first of the jobs in the line found it shut, 0: none did
uint32_t gWaited, gWaitedMost; // times a job waited there, the longest in us
// The core's housekeeping, under gLock.
constexpr uint64_t kTickNs = 1000000000;
constexpr unsigned kTicks = 3;
thread_call_t gTickCall;       // enters gCall, as gRestCall
uint64_t gTickNs, gTickedFor;  // the next tick's time; the activity that the ones left are for
unsigned gTicksLeft;
uint32_t gForced, gOffUs, gOffMost, gOnUs, gOnMost, gLitOn, gRestFailures, gCxStayed;
const char *gRestStep = "none";   // where the last one that did not succeed stopped

uint64_t nowNs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

// baldur-wake-trace=1: the votes of the second after the display said that it lights, under gLock.
constexpr uint64_t kWakeNs = 1000000000;
uint64_t gLitAt;
void trace(baldur_wake::Step step, uint32_t detail) {
    if (gLitAt && nowNs() - gLitAt < kWakeNs) baldur_wake::mark(step, detail);
}

// The host's bandwidth vote toward the launch's (full) or the idle demand, under gLock. A refusal leaves gHostLow as
// it was: nothing was sent (the DRV-2 word busy for 200 ms, A840Platform::transact), or the outcome was uncertain and
// the platform has retained itself, after which gVote fails and ends the votes.
void host(bool full) {
    ++gHostVotes;
    trace(baldur_wake::Step::gpuHost, 2u | (full ? 4u : 0u));
    const bool sent = gHost(gContext, full);
    trace(baldur_wake::Step::gpuHost, 3u | (full ? 4u : 0u) | (sent ? 0u : 8u));
    if (sent) {
        gHostLow = !full;
        gDark.hostVoted(!full);
        gDarkNow = gHostLow && gDark.sent;
    } else ++gHostRefusals;
}

// Storage commands follow each other, and somebody may be waiting for them.
bool storageStreams() {
    return __atomic_load_n(&gStorageOn, __ATOMIC_SEQ_CST) && __atomic_load_n(&gStorage.stream, __ATOMIC_SEQ_CST);
}

void lookAtStorage(uint32_t inMs) {
    const thread_call_t call = __atomic_load_n(&gStorageCall, __ATOMIC_ACQUIRE);
    if (!call || !inMs) return;
    uint64_t deadline;
    clock_interval_to_deadline(inMs, kMillisecondScale, &deadline);
    thread_call_enter_delayed(call, deadline);
}

// Whether the full vote has to be the launch's: for CPUs flat out, whose traffic nothing here measures, for a stream of storage commands,
// for the camera, and for a monitor; and once a row's vote failed, for then nobody knows what the GMU asks for. Under gLock.
bool wantsCeiling() {
    return gIdle.stopped || !__atomic_load_n(&gNeed, __ATOMIC_SEQ_CST) || __atomic_load_n(&gCpuFlat, __ATOMIC_SEQ_CST) ||
           storageStreams() || __atomic_load_n(&gCamera, __ATOMIC_SEQ_CST) || __atomic_load_n(&gMonitor, __ATOMIC_SEQ_CST);
}

// The full vote's size as it is wanted now, sent at once when that vote is in force, under gLock. False: refused, as before.
bool size() {
    const bool work = !wantsCeiling();
    if (!gWork || (work == gWorkNow && !gResize)) return true;
    const bool send = !gHostLow;
    if (send && !gCanVote(gContext)) return false;
    if (send) ++gHostVotes;
    if (!gWork(gContext, work, send)) {
        ++gHostRefusals;
        return false;
    }
    gWorkNow = work;
    gResize = false;
    return true;
}

// The launch's in place of a low vote, under gLock. False: refused, the low one is still in force.
bool hostUp() {
    const bool sized = size();
    if (gHostLow && gCanVote(gContext)) host(true);
    return !gHostLow && sized;
}

// The low vote in force again, counting the display as it now is, under gLock. A refusal leaves the vote as it was.
void share() {
    ++gDarkVotes;
    if (gShare(gContext, gDark.dark, true)) gDark.resent();
    else ++gDarkRefusals;
    gDarkNow = gHostLow && gDark.sent;
}

// Whether the row moves while work runs (baldur-gpu-active=1, baldur-gpu-top).
bool moves() { return gKhz || gTopKhz; }

void updateCurMhz(uint32_t row) {
    const uint32_t khz = row ? (gTopKhz ? gTopKhz(gContext, row) : (gKhz ? gKhz(gContext, row) : 0)) : 0;
    __atomic_store_n(&gCurMhz, khz / 1000, __ATOMIC_RELAXED);
}

// The row is above the start's from now on, or it is not. Under gLock.
void raised(bool above) {
    if (above == (gRaisedNs != 0)) return;
    const uint64_t now = nowNs();
    if (above) ++gRaises;
    else gAboveNs += now - gRaisedNs, gLoweredNs = now;
    gRaisedNs = above ? now : 0;
}

// The GMU's vote for a row, under gLock. Where the row moves a failure is answered by the start's row, once: votes are
// then common, and one lost answer should not leave the GPU low for the rest of the boot. False: the row is not known.
bool vote(uint32_t level) {
    trace(baldur_wake::Step::gpuRow, level);
    IOReturn rc = gVote(gContext, level);
    if (rc && moves() && gIdle.failures + 1 < kMostFailures) {
        const bool above = level > gHigh;
        if (above) __atomic_store_n(&gTopRow, 0, __ATOMIC_RELAXED);
        IOLog("BaldurGpu: the vote for perf row %u failed (%#x): the start's row again%s\n", level, rc,
              above ? ", and none above it" : "");
        ++gIdle.failures;
        ++gIdle.votes;
        level = gHigh;
        rc = gVote(gContext, level);
    }
    if (rc) IOLog("BaldurGpu: the vote for perf row %u failed (%#x): the row stays unknown, no more GMU votes\n", level, rc);
    trace(baldur_wake::Step::gpuRow, level | (rc ? 0x300u : 0x100u));
    __atomic_store_n(&gLevel, rc ? 0 : int(level), __ATOMIC_RELAXED);
    updateCurMhz(rc ? 0 : level);
    raised(!rc && level > gHigh);
    return rc == kIOReturnSuccess;
}

// baldur-gpu-top, under gLock: the heat, the time spent, and the row of this look (the start's without the part, or when no
// frame was late). gAim is what a late frame gets.
uint32_t aim(uint64_t now, bool wanted) {
    const uint32_t top = uint32_t(__atomic_load_n(&gTopRow, __ATOMIC_RELAXED));
    if (const uint64_t ms = __atomic_load_n(&gHeatMs, __ATOMIC_ACQUIRE); ms != gHeatTaken) {
        gHeatTaken = ms;
        gTop.reading(now, __atomic_load_n(&gHeatMilliC, __ATOMIC_RELAXED), __atomic_load_n(&gHeatWarm, __ATOMIC_RELAXED),
                     top > gHigh ? top - gHigh : 0);
    }
    const bool sustained = __atomic_load_n(&gSustained, __ATOMIC_RELAXED) != 0;
    gTop.ask(now, wanted || sustained, gRaisedNs != 0);
    // None while the display is dark or in its first second: a wake is where this board has reset itself, and the tap that
    // asks for it is a finger too.
    const bool lit = !gDark.dark && !(gLitAt && now - gLitAt < kWakeNs);
    const uint32_t row = lit ? gTop.row(now, gHigh, top, sustained) : gHigh;
    __atomic_store_n(&gAim, int(row), __ATOMIC_RELAXED);
    return (wanted || sustained) ? row : gHigh;
}

// Under gLock, with the row up: row while somebody asks for more, else the row for the load (baldur-gpu-active=1) or the
// start's.
void scale(uint64_t now, bool outstanding, uint32_t row) {
    uint64_t ticks = 0;
    const bool sustained = __atomic_load_n(&gSustained, __ATOMIC_RELAXED) != 0 && gTopKhz && row > gHigh;
    const uint32_t ceiling = sustained ? row : gHigh;
    uint32_t to = ceiling;
    const bool boost = gBoost.on(now);
    if (boost) to = row;
    if (!gKhz || !__atomic_load_n(&gFollow, __ATOMIC_RELAXED)) gLoad.forget();
    else if (boost || !gBusyTicks(gContext, ticks)) {
        gLoad.forget();
        ++gBoosted;
    } else {
        auto khzFn = sustained ? gTopKhz : gKhz;
        const uint32_t cur = uint32_t(gLevel) < ceiling ? uint32_t(gLevel) : ceiling;
        to = gLoad.target(now, ticks, cur, ceiling,
                          [khzFn](uint32_t i) { return khzFn(gContext, i); }, outstanding);
    }
    if (to == uint32_t(gLevel) || !gCanVote(gContext)) return;
    ++gScaled;
    gIdle.voted(BaldurGpuIdle::Row::High, vote(to));
}

// The GPU was started anew, under gLock: the start's row and the launch's bandwidth are in force, whatever was before.
void startsAgain() {
    gIdle.row = BaldurGpuIdle::Row::High;
    gIdle.stopped = false;
    __atomic_store_n(&gRow, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gLevel, int(gHigh), __ATOMIC_RELAXED);
    updateCurMhz(gHigh);
    raised(false);
    gLoad.forget();
    gHostLow = false;
    gResize = true;   // by the next look, whichever size it wants
    gDark.hostVoted(false);
    gDarkNow = 0;
    gStall = {};
}

// baldur-gpu-irq=1, under gLock: work that does not complete, and what the interrupt said about it.
void judge(bool outstanding, uint32_t retired, bool told) {
    using Say = BaldurGpuWatch::Hangcheck::Say;
    if (const uint64_t now = nowNs(); told) gToldAbove = gRaisedNs || (gLoweredNs && now - gLoweredNs < kAfterNs);
    if (told && !baldurGpuFaultMatches(retired)) {
        gHangcheck = {};
        baldurGpuErrorPassed();
        return;
    }
    const Say say = gHangcheck.look(nowNs() / 1000000, outstanding, retired, outstanding ? baldurGpuHead() : 0, told, gSilent);
    if (say == Say::Passed) baldurGpuErrorPassed();
    if ((say != Say::Hung && say != Say::Silent) || !baldurGpuHung(retired, say == Say::Hung)) return;
    // A clock the GPU hangs on is not asked for again: the same finger would take it back there in this very look. By the time
    // of the verdict the row has long gone down.
    if (say == Say::Hung && gToldAbove && __atomic_exchange_n(&gTopRow, 0, __ATOMIC_RELAXED))
        IOLog("BaldurGpu: the hang came on a row above the start's: none above it from here on\n");
    startsAgain();
}

// baldur-gpu-dark-off=1, all under gLock. The caller's look ends with baldurGpuDrive(), outside the lock.
bool gOpened;
void openDoor() {
    baldurGpuGate.open(BaldurGpuGate::Dark);
    gOpened = true;
    if (const uint64_t since = __atomic_exchange_n(&gKnockNs, 0, __ATOMIC_SEQ_CST)) {
        const uint32_t us = uint32_t((nowNs() - since) / 1000);
        ++gWaited;
        if (us > gWaitedMost) gWaitedMost = us;
    }
}

void restEnds(const char *step) {
    gRestStep = step;
    __atomic_store_n(&gRestFailed, true, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gRestOn, 0, __ATOMIC_SEQ_CST);
}

// The device is given up, and no row can be voted any more. Whoever comes is told so.
void restFailed(const char *way, const BaldurGpuRestReport &r) {
    ++gRestFailures;
    restEnds(r.step);
    gIdle.stopped = true;
    IOLog("BaldurGpu: dark: the GPU did not %s, it stopped at %s after %u, %u, %u, %u us (platform %#010x, slumber %u, halt %u, "
          "TCM_RET_CNTL %#x then %#x): baldur-gpu-dark-off ends for this boot\n", way, r.step, r.us[0], r.us[1], r.us[2], r.us[3],
          r.diagnosis, r.slumber, r.halt, r.kept[0], r.kept[1]);
}

// The display's word that it lights came while the GPU did.
void litMeanwhile() {
    if (!__atomic_exchange_n(&gLitMeanwhile, false, __ATOMIC_SEQ_CST)) return;
    gDark.dark = false;
    gLitAt = nowNs();
    (void)gShare(gContext, false, false);
}

void comeBack(bool job, bool stayed = false);
void goOff() {
    __atomic_store_n(&gKnockNs, 0, __ATOMIC_SEQ_CST);   // whom a recovery refused since the last time does not wait for this
    baldurGpuGate.shut(BaldurGpuGate::Dark);
    uint32_t submitted = 0, retired = 0;
    const bool quiet = baldurGpuGate.empty() && baldurGpuFences(&submitted, &retired) && submitted == retired;
    BaldurGpuRestReport r{};
    r.step = "a submission is under way";
    const uint64_t began = nowNs();
    const auto result = quiet ? gRestDown(r) : BaldurGpuRestResult::NotNow;
    const uint64_t now = nowNs();
    if (result == BaldurGpuRestResult::Done) {
        gRest.went(now);
        gForced += r.forced;
        gOffUs = uint32_t((now - began) / 1000);
        if (gOffUs > gOffMost) gOffMost = gOffUs;
        __atomic_store_n(&gLevel, 0, __ATOMIC_RELAXED);
        updateCurMhz(0);
        return;
    }
    if (result == BaldurGpuRestResult::NotNow) {
        gRestStep = r.step;
        gRest.later(now);
    } else if (result == BaldurGpuRestResult::Stayed) {
        // Nothing is lost and little was saved: not a rest, and not tried again.
        ++gCxStayed;
        restEnds(r.step);
        IOLog("BaldurGpu: dark: CX stayed on for a second without the GPU's vote, another client may hold it: the GPU comes back, "
              "baldur-gpu-dark-off ends for this boot\n");
        gRest.down = true;
        gRest.downNs = now;
        comeBack(false, true);
        thread_call_enter(gCall);   // the row goes down again
        return;
    } else restFailed("go off", r);
    openDoor();
}

void comeBack(bool job, bool stayed) {
    const uint64_t began = nowNs();
    // The launch's share for everybody else first: with that in force the display need not wait for the rest.
    if (gHostLow && gCanVote(gContext)) host(true);
    if (!gHostLow) __atomic_store_n(&gComing, true, __ATOMIC_SEQ_CST);
    BaldurGpuRestReport r{};
    const bool ok = gRestUp(r);
    const uint64_t now = nowNs(), rested = gRest.came(now, job);
    __atomic_store_n(&gComing, false, __ATOMIC_SEQ_CST);
    if (ok) {
        startsAgain();
        gLitOn += !job && !stayed;
        gOnUs = uint32_t((now - began) / 1000);
        if (gOnUs > gOnMost) gOnMost = gOnUs;
        // The row stays up as after any activity.
        uint64_t last = __atomic_load_n(&gLastActivity, __ATOMIC_SEQ_CST);
        while (last < now && !__atomic_compare_exchange_n(&gLastActivity, &last, now, true, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
        IOLog("BaldurGpu: dark: the GPU is on again after %llu ms, for %s, in %u us (CX %u, votes and SMMU %u, GMU %u, CP %u; "
              "TCM_RET_CNTL %#x before CX went, %#x after)\n", static_cast<unsigned long long>(rested / 1000000),
              job ? "a job" : stayed ? "CX that stayed on" : "the display or root", gOnUs, r.us[0], r.us[1], r.us[2], r.us[3],
              r.kept[0], r.kept[1]);
    } else restFailed("come back", r);
    litMeanwhile();
    openDoor();
}

void run(thread_call_param_t, thread_call_param_t) {
    IOLockLock(gLock);
    litMeanwhile();
    gOpened = false;
    // Somebody was refused. The gate can have opened since: its line goes on the ring at the end of this look all the same.
    const bool knock = baldurGpuGate.knocked();
    if (gRest.down && (knock || !gDark.dark || !__atomic_load_n(&gRestOn, __ATOMIC_SEQ_CST))) {
        comeBack(knock && gDark.dark);
        IOLockUnlock(gLock);
        baldurGpuDrive();
        thread_call_enter(gCall);   // as after any activity: the look that follows is an ordinary one
        return;
    }
    uint32_t submitted = 0, retired = 0;
    const bool told = __atomic_load_n(&gWatch, __ATOMIC_ACQUIRE) && __atomic_exchange_n(&gTold, false, __ATOMIC_ACQ_REL);
    bool known = baldurGpuFences(&submitted, &retired);
    if (told && !known) __atomic_store_n(&gTold, true, __ATOMIC_RELEASE);
    if (gWatch && known) {
        judge(submitted != retired, retired, told);
        known = baldurGpuFences(&submitted, &retired);
    }
    const bool outstanding = known && submitted != retired;
    const bool cpuBusy = __atomic_load_n(&gCpuBusy, __ATOMIC_SEQ_CST);
    const bool rush = moves() && __atomic_exchange_n(&gRush, false, __ATOMIC_SEQ_CST);
    // Read the last activity before the time now: activity in between is then the future, not long ago.
    const uint64_t last = __atomic_load_n(&gLastActivity, __ATOMIC_SEQ_CST), now = nowNs();
    const uint32_t stalled = gStall.look(now / 1000000, outstanding, retired);
    if (outstanding) gBusyNs = now;
    if (rush) gBoost.hold(now);
    gBoost.finger = moves() && __atomic_load_n(&gFinger, __ATOMIC_SEQ_CST);
    // A late frame that found the row it can get entered nothing; it keeps it.
    const uint64_t late = __atomic_load_n(&gLateNs, __ATOMIC_RELAXED);
    if (gTopKhz && uint32_t(gLevel) > gHigh) gBoost.hold(late);
    const uint32_t row = aim(now, gTopKhz && late && now < late + BaldurBoost::kHoldNs);
    bool again = false, tried = false;
    const bool sized = size();   // before a rise, which goes out in it
    if (!gRest.down && gIdle.due(now, last, outstanding)) {
        const auto to = gIdle.want(now, last, outstanding);
        // The row is the GMU's vote, and only its failure ends the votes. The host's bandwidth is the launch's again
        // before the row rises; what it is otherwise is settled below. A refused host vote does not hold the row back: the
        // GMU's vote carries its own bus index (A840Startup.h), and it alone is what y38 sends (a6xx_gmu.c:227-243).
        const bool up = to == BaldurGpuIdle::Row::High;
        if (up && gHostLow && gCanVote(gContext)) {
            host(true);
            tried = true;
        }
        if (gKhz) {
            // The counter keeps the GMU busy, and y38 stops it before the GMU sleeps (a6xx_gmu.c:587-595).
            if (!up && !gCounter(gContext, false)) IOLog("BaldurGpu: the busy counter was not stopped\n");
            gLoad.forget();
        }
        const bool ok = vote(!up ? gLow : gBoost.on(now) ? row : gHigh);
        // A fall that failed and was answered by the start's row leaves the row up.
        gIdle.voted(ok && !up && uint32_t(gLevel) != gLow ? BaldurGpuIdle::Row::High : to, ok);
        if (gKhz && ok && gIdle.row == BaldurGpuIdle::Row::High) (void)gCounter(gContext, true);
        __atomic_store_n(&gRow, gIdle.row == BaldurGpuIdle::Row::Low, __ATOMIC_SEQ_CST);
        gVotes = int(gIdle.votes);
        gFailures = int(gIdle.failures);
        // A submit during the vote read the old row and entered nothing: look again now.
        again = __atomic_load_n(&gLastActivity, __ATOMIC_SEQ_CST) != last;
    } else if (!gRest.down && moves() && known && !gIdle.stopped && gIdle.row == BaldurGpuIdle::Row::High) {
        scale(now, outstanding, row);
        gVotes = int(gIdle.votes);
        gFailures = int(gIdle.failures);
    }
    // The host's bandwidth vote: the launch's while the row is high, the CPUs are busy, storage streams or the video core is powered (the
    // GPU's row stays low for those), the idle demand otherwise. Its transaction can find the DRV-2 word busy and send nothing (host()): a
    // fall not sent leaves the larger vote, a rise not sent is tried again at every look.
    const bool full = gIdle.hostFull(cpuBusy || __atomic_load_n(&gVideo, __ATOMIC_SEQ_CST) || __atomic_load_n(&gCamera, __ATOMIC_SEQ_CST) ||
                                      __atomic_load_n(&gMonitor, __ATOMIC_SEQ_CST) || storageStreams());
    // A failed GMU row vote forbids further reductions. A healthy host can still restore bandwidth.
    if (gHost && !tried && full == gHostLow && gCanVote(gContext)) host(full);
    if (gShare && gDark.due(gHostLow, gIdle.stopped) && gCanVote(gContext)) share();
    const bool retry = gHost && ((full && gHostLow) || !sized || (gShare && gDark.starved(gHostLow))) && gCanVote(gContext);
    // A submit on the low row or a change of the CPUs' answer during this look read stale state and entered nothing:
    // look again now. Otherwise the call looks again in 100 ms while the row is high or a rise waits to be sent, and
    // stops on the low row, where the next submit or the next change enters it.
    const bool turned = __atomic_load_n(&gCpuBusy, __ATOMIC_SEQ_CST) != cpuBusy;
    const bool soon = !gIdle.stopped && (turned || (again && gIdle.row == BaldurGpuIdle::Row::Low));
    again = (!gIdle.stopped && gIdle.row == BaldurGpuIdle::Row::High) || retry ||
            (gWatch && outstanding && gIdle.stopped);   // the votes ended, the watch does not
    uint64_t restAt = 0;
    if (__atomic_load_n(&gRestOn, __ATOMIC_SEQ_CST) && !gRest.down && gDark.dark && known && !outstanding && !again && !soon &&
        !gIdle.stopped && gIdle.row == BaldurGpuIdle::Row::Low) {
        restAt = gRest.due(last > gBusyNs ? last : gBusyNs);
        if (now >= restAt) {
            // A new share of the low vote that was refused is still owed. The way off would send it, and nobody would know.
            if (gShare && gDark.due(gHostLow, gIdle.stopped)) gRest.later(now);
            else goOff();
            restAt = gRest.down ? 0 : gRest.againNs;
        }
    }
    // Off, the GPU core has nothing to do that cannot wait for the next job.
    if (outstanding || last != gTickedFor) gTicksLeft = kTicks;
    gTickedFor = last;
    const bool tick = known && gTicksLeft && now >= gTickNs && !gRest.down;
    if (tick) {
        gTickNs = now + kTickNs;
        --gTicksLeft;
    }
    const bool tickLater = known && gTicksLeft && !gRest.down && !again && !soon;
    const uint64_t tickAt = gTickNs;
    const bool drive = gOpened || knock;
    IOLockUnlock(gLock);
    const auto enterAt = [now](thread_call_t call, uint64_t at) {
        uint64_t deadline;
        clock_interval_to_deadline(uint32_t((at > now ? at - now : 0) / 1000000 + 1), kMillisecondScale, &deadline);
        thread_call_enter_delayed(call, deadline);
    };
    if (restAt) enterAt(gRestCall, restAt);
    if (tickLater && gTickCall) enterAt(gTickCall, tickAt);
    if (known) baldurGpuCheckSpace();
    if (tick) baldurGpuTick();
    if (drive) baldurGpuDrive();
    if (gWatch && known) baldurGpuCheckCompletion();
    if (stalled) baldurGpuStalled(stalled);
    if (soon) thread_call_enter(gCall);
    else if (again) {
        uint64_t deadline;
        clock_interval_to_deadline(100, kMillisecondScale, &deadline);
        thread_call_enter_delayed(gCall, deadline);
        // What came during this look entered the call, and the line above may have put it off.
        if (__atomic_load_n(&gRush, __ATOMIC_SEQ_CST) || __atomic_load_n(&gTold, __ATOMIC_ACQUIRE)) thread_call_enter(gCall);
    }
}

// Like gx_power this exists only with the idle worker and two distinct
// rows. No new wakeups. Compare deltas within one boot, never across reset.
int readBusyTicks(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr || !kauth_cred_issuser(kauth_cred_get())) return EPERM;
    uint64_t ticks;
    IOLockLock(gLock);
    const bool ok = !gIdle.stopped && gCanVote(gContext) && gBusyTicks(gContext, ticks);
    IOLockUnlock(gLock);
    if (!ok) return EIO;
    return SYSCTL_OUT(req, &ticks, sizeof ticks);
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, busy_ticks, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
                  readBusyTicks, "Q", "GMU XOCLK_0 GPU busy ticks at 19.2 MHz (still without baldur-gpu-busy=1)");

int readLevel(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    IOLockLock(gLock);
    const int level = gLevel;
    IOLockUnlock(gLock);
    return SYSCTL_OUT(req, &level, sizeof level);
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, perf_level, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
                  readLevel, "I", "The GMU's perf row in force, 0 not known (baldur-gpu-active=1, baldur-gpu-top)");

// A830Regs.h:502-506: gfx_pwr_clk bit 0 is GX GDSC off, bit 1 clock off. Neither is residency.
int readGxPower(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr || !kauth_cred_issuser(kauth_cred_get())) return EPERM;
    uint32_t rpmh, pwrClk;
    IOLockLock(gLock);
    const bool ok = !gIdle.stopped && gGxPower(gContext, rpmh, pwrClk);
    IOLockUnlock(gLock);
    if (!ok) return EIO;
    char text[sizeof "rpmh=0xffffffff gfx_pwr_clk=0xffffffff"]{};
    snprintf(text, sizeof text, "rpmh=0x%08x gfx_pwr_clk=0x%08x", rpmh, pwrClk);
    return SYSCTL_OUT(req, text, sizeof text);
}

SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, gx_power, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
                  readGxPower, "A", "GMU RPMh state then GX power/clock status (bit 0 power off, bit 1 clock off)");
#define GPU_CTL(name, value, description) \
    SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, name, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, value, 0, \
                      sysctl_handle_int, "I", description)
GPU_CTL(idle_row, &gRow, "0 the start's perf row, 1 the lowest");
GPU_CTL(idle_votes, &gVotes, "Perf row votes sent");
GPU_CTL(idle_failures, &gFailures, "Of them failed");
GPU_CTL(idle_host_votes, &gHostVotes, "Host bandwidth votes asked for (baldur-gpu-idle-host=1)");
GPU_CTL(idle_host_refusals, &gHostRefusals, "Of them refused: not sent, or uncertain");
GPU_CTL(idle_cpu_edges, &gCpuEdges, "Times the CPUs turned busy or quiet (BaldurCpu)");
GPU_CTL(video, &gVideo, "1: the video core is powered and keeps the host's bandwidth vote at the launch's");
GPU_CTL(camera, &gCamera, "1: the camera's receiver is powered and does the same");
GPU_CTL(monitor, &gMonitor, "1: a picture for a monitor on the USB-C port is fetched beside the panel's, and does the same");
struct sysctl_oid *controls[] = {&sysctl__kern_baldur_gpu_idle_row, &sysctl__kern_baldur_gpu_idle_votes,
                                 &sysctl__kern_baldur_gpu_idle_failures, &sysctl__kern_baldur_gpu_idle_host_votes,
                                 &sysctl__kern_baldur_gpu_idle_host_refusals, &sysctl__kern_baldur_gpu_idle_cpu_edges,
                                 &sysctl__kern_baldur_gpu_video, &sysctl__kern_baldur_gpu_camera,
                                 &sysctl__kern_baldur_gpu_monitor,
                                 &sysctl__kern_baldur_gpu_gx_power, &sysctl__kern_baldur_gpu_busy_ticks};
GPU_CTL(dark, &gDarkNow, "1: the host's low vote leaves the stopped display out (baldur-gpu-dark-bw=1)");
GPU_CTL(dark_votes, &gDarkVotes, "Low votes sent again for the display");
GPU_CTL(dark_refusals, &gDarkRefusals, "Of them refused: not sent, or uncertain");
struct sysctl_oid *darkControls[] = {&sysctl__kern_baldur_gpu_dark, &sysctl__kern_baldur_gpu_dark_votes,
                                     &sysctl__kern_baldur_gpu_dark_refusals};
GPU_CTL(active_votes, &gScaled, "Votes for another row of an active GPU (baldur-gpu-active=1)");
GPU_CTL(active_boosts, &gBoosted, "Looks a finger or a late frame decided");
int follow(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int value = __atomic_load_n(&gFollow, __ATOMIC_RELAXED);
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (req->newlen != sizeof value) return EINVAL;
    if ((error = SYSCTL_IN(req, &value, sizeof value))) return error;
    if (value != 0 && value != 1) return EINVAL;
    __atomic_store_n(&gFollow, value, __ATOMIC_RELAXED);
    return 0;   // the next look, 100 ms at most
}
int needed(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int value = __atomic_load_n(&gNeed, __ATOMIC_RELAXED);
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (req->newlen != sizeof value) return EINVAL;
    if ((error = SYSCTL_IN(req, &value, sizeof value))) return error;
    if (value != 0 && value != 1) return EINVAL;
    __atomic_store_n(&gNeed, value, __ATOMIC_SEQ_CST);
    thread_call_enter(gCall);
    return 0;
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, need, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, needed, "I",
                  "1: a GPU or a video core at work gets a bandwidth vote of its size, 0: the launch's (baldur-gpu-need=1)");
int storageSwitch(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int value = __atomic_load_n(&gStorageOn, __ATOMIC_RELAXED);
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (req->newlen != sizeof value) return EINVAL;
    if ((error = SYSCTL_IN(req, &value, sizeof value))) return error;
    if (value != 0 && value != 1) return EINVAL;
    __atomic_store_n(&gStorageOn, value, __ATOMIC_SEQ_CST);
    thread_call_enter(gCall);
    return 0;
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, storage, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, storageSwitch, "I",
                  "1: storage commands that follow each other get the launch's bandwidth vote while the display is lit (baldur-gpu-storage=1)");
int readHost(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    IOLockLock(gLock);
    const char *text = gHostLow ? gDarkNow ? "dark" : "idle" : gWorkNow ? "work" : "launch";
    IOLockUnlock(gLock);
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, host, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, readHost, "A",
                  "The host's bandwidth vote in force: dark, idle, work or launch");
struct sysctl_oid *needControls[] = {&sysctl__kern_baldur_gpu_need, &sysctl__kern_baldur_gpu_host};
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, active, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, follow, "I",
                  "1: an active GPU's row follows its load, 0: it stays the start's (baldur-gpu-active=1)");
struct sysctl_oid *activeControls[] = {&sysctl__kern_baldur_gpu_active, &sysctl__kern_baldur_gpu_perf_level,
                                       &sysctl__kern_baldur_gpu_active_votes, &sysctl__kern_baldur_gpu_active_boosts};

// The row with that clock, above the start's; 0 for 0 and for the start's own; -1: there is none.
int topRow(uint32_t mhz) {
    if (!mhz || gTopKhz(gContext, gHigh) / 1000 == mhz) return 0;
    for (uint32_t row = gHigh + 1; gTopKhz(gContext, row); ++row)
        if (gTopKhz(gContext, row) / 1000 == mhz) return int(row);
    return -1;
}
int topMhz(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    const int row = __atomic_load_n(&gTopRow, __ATOMIC_RELAXED);
    int value = row ? int(gTopKhz(gContext, uint32_t(row)) / 1000) : 0;
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (req->newlen != sizeof value) return EINVAL;
    if ((error = SYSCTL_IN(req, &value, sizeof value))) return error;
    const int to = value < 0 ? -1 : topRow(uint32_t(value));
    if (to < 0) return EINVAL;
    __atomic_store_n(&gTopRow, to, __ATOMIC_RELAXED);
    return 0;   // the next look, 100 ms at most
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, top, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, topMhz, "I",
                  "MHz a late frame gets, above the start's row; 0: that row (baldur-gpu-top)");
int readTop(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    char text[144]{};
    IOLockLock(gLock);
    const uint64_t now = nowNs();
    const uint64_t above = gAboveNs + (gRaisedNs ? now - gRaisedNs : 0);
    snprintf(text, sizeof text, "row=%d raises=%d ms=%llu gpu=%d age=%d less=%u warm=%d spent=%llu%s", gLevel, gRaises,
             static_cast<unsigned long long>(above / 1000000), int(gTop.milliC / 1000),
             gTop.readNs ? int((now - gTop.readNs) / 1000000000) : -1, gTop.less, int(gTop.warm),
             static_cast<unsigned long long>(gTop.spentNs / 1000000), gTop.spent ? " over" : "");
    IOLockUnlock(gLock);
    return SYSCTL_OUT(req, text, sizeof text);
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, top_row, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, readTop, "A",
                  "The row in force, times and milliseconds above the start's, the GPU's zones in C, their age in s, rows off "
                  "the top for the heat, the battery at its limit, milliseconds of the burst spent");

// The clock of the next submission: the CP's cycles over the 19.2 MHz counter's ticks (arm, sample; not there with this GPU core). A row's
// name is no proof of it: this tablet's Linux ran 17 rows by name and 7 in fact until the GMU got its CLX table.
bool (*gArmClock)();
bool (*gSampleClock)(uint64_t *, uint64_t *);
bool gClockBusy;
int readClock(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr || !kauth_cred_issuser(kauth_cred_get())) return EPERM;
    if (__atomic_exchange_n(&gClockBusy, true, __ATOMIC_ACQUIRE)) return EBUSY;
    uint64_t cycles = 0, ticks = 0;
    bool got = false;
    const int before = __atomic_load_n(&gLevel, __ATOMIC_RELAXED);
    if (gArmClock())
        for (unsigned waited = 0; waited < 500 && !(got = gSampleClock(&cycles, &ticks)); ++waited) IOSleep(1);
    const int after = __atomic_load_n(&gLevel, __ATOMIC_RELAXED);
    __atomic_store_n(&gClockBusy, false, __ATOMIC_RELEASE);
    // Nothing was drawn. Not EAGAIN: userland_sysctl calls again for as long as it gets that, so with the panel dark a read of
    // kern.baldur_gpu lasted until the next frame (2026-12-23: 28 and 48 s) and could not be killed. DpuFlip.cpp has the same.
    if (!got || !ticks) return ENODATA;
    char text[96]{};
    snprintf(text, sizeof text, "khz=%llu us=%llu row=%d-%d named=%u", static_cast<unsigned long long>(cycles * 19200 / ticks),
             static_cast<unsigned long long>(ticks * 10 / 192), before, after, after > 0 ? gTopKhz(gContext, uint32_t(after)) : 0);
    return SYSCTL_OUT(req, text, sizeof text);
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, clock, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, readClock, "A",
                  "The GPU's real clock over the next submission, its length, the row before and after it and that row's name");

int restLevel(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int value = __atomic_load_n(&gRestOn, __ATOMIC_SEQ_CST);
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (req->newlen != sizeof value) return EINVAL;
    if ((error = SYSCTL_IN(req, &value, sizeof value))) return error;
    if (value != 0 && value != 1) return EINVAL;
    if (value && __atomic_load_n(&gRestFailed, __ATOMIC_SEQ_CST)) return EIO;
    __atomic_store_n(&gRestOn, value, __ATOMIC_SEQ_CST);
    thread_call_enter(gCall);
    return 0;   // in the dark period under way as in the next
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, dark_off, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, restLevel, "I",
                  "1: the whole GPU goes off in the dark once it has nothing to do; 0 at every start (baldur-gpu-dark-off=1 allows it)");
// For tests: with a short time the GPU goes off and comes back between the jobs of whatever runs in the dark, some thousand times an hour.
int restQuiet(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    IOLockLock(gLock);
    int value = int(gRest.baseNs / 1000000);
    IOLockUnlock(gLock);
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (req->newlen != sizeof value) return EINVAL;
    if ((error = SYSCTL_IN(req, &value, sizeof value))) return error;
    if (value < 0 || uint64_t(value) * 1000000 > BaldurGpuRest::kQuietNs) return EINVAL;
    IOLockLock(gLock);
    gRest.quietNs = gRest.baseNs = uint64_t(value) * 1000000;
    IOLockUnlock(gLock);
    thread_call_enter(gCall);
    return 0;
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, dark_quiet, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, restQuiet, "I",
                  "ms without a job in the dark before the GPU goes off; less than 5000 is for tests, 5000 at every start");
int readRest(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    char text[448]{};
    IOLockLock(gLock);
    const uint64_t now = nowNs();
    snprintf(text, sizeof text, "off=%d rests=%u off_ms=%llu jobs=%u lit=%u quiet_ms=%llu refused=%u forced=%u failures=%u cx_stayed=%u "
             "off_us=%u off_most=%u on_us=%u on_most=%u waits=%u wait_most=%u last=%s", int(gRest.down), gRest.rests,
             static_cast<unsigned long long>((gRest.restedNs + (gRest.down ? now - gRest.downNs : 0)) / 1000000), gRest.jobs, gLitOn,
             static_cast<unsigned long long>(gRest.quietNs / 1000000), gRest.refused, gForced, gRestFailures, gCxStayed, gOffUs,
             gOffMost, gOnUs, gOnMost, gWaited, gWaitedMost,
             gRestStep);
    IOLockUnlock(gLock);
    return SYSCTL_OUT(req, text, sizeof text);
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, dark_off_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, readRest, "A",
                  "Off now, times and milliseconds off, ended by a job and by the display, the quiet time asked for, attempts put off, "
                  "slumbers forced, failures, CX that stayed on, the way off and back in us, the submissions that waited, what stopped the "
                  "last attempt");
struct sysctl_oid *restControls[] = {&sysctl__kern_baldur_gpu_dark_off, &sysctl__kern_baldur_gpu_dark_quiet, &sysctl__kern_baldur_gpu_dark_off_state};
int sustainedSwitch(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int value = __atomic_load_n(&gSustained, __ATOMIC_RELAXED);
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (req->newlen != sizeof value) return EINVAL;
    if ((error = SYSCTL_IN(req, &value, sizeof value))) return error;
    if (value != 0 && value != 1) return EINVAL;
    __atomic_store_n(&gSustained, value, __ATOMIC_RELAXED);
    if (const thread_call_t call = __atomic_load_n(&gCall, __ATOMIC_ACQUIRE)) thread_call_enter(call);
    return 0;
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, sustained, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
                  sustainedSwitch, "I",
                  "1: busy GPU scales up to thermally-governed kern.baldur_gpu.top without the 10 s burst cap, 0: burst only");
struct sysctl_oid *topControls[] = {&sysctl__kern_baldur_gpu_top, &sysctl__kern_baldur_gpu_top_row, &sysctl__kern_baldur_gpu_sustained};
GPU_CTL(storage_streams, &gStreams, "Times storage commands followed each other for longer than one takes");
struct sysctl_oid *storageControls[] = {&sysctl__kern_baldur_gpu_storage, &sysctl__kern_baldur_gpu_storage_streams};
} // namespace

// Who else wants the display's word: BaldurCpu (BaldurCpuDark.h), which links after this driver and enters its function here.
extern "C" void (*baldur_gpu_display_told)(bool scanout);
void (*baldur_gpu_display_told)(bool scanout);

// BaldurCpu's poll (BaldurCpuBusy.h), in thread context, when its answer changes; before baldurGpuIdleStart the answer
// is only kept.
extern "C" void baldur_gpu_cpu_busy(bool busy) {
    if (__atomic_exchange_n(&gCpuBusy, busy, __ATOMIC_SEQ_CST) == busy) return;
    __atomic_fetch_add(&gCpuEdges, 1, __ATOMIC_RELAXED);
    const thread_call_t call = __atomic_load_n(&gCall, __ATOMIC_ACQUIRE);
    if (call) thread_call_enter(call);
}

// Whether a core hardly stops or several cores' worth of threads run, when that changes.
extern "C" void baldur_gpu_cpu_flat(bool flat) {
    if (__atomic_exchange_n(&gCpuFlat, flat, __ATOMIC_SEQ_CST) == flat) return;
    const thread_call_t call = __atomic_load_n(&gCall, __ATOMIC_ACQUIRE);
    if (call && __atomic_load_n(&gNeed, __ATOMIC_SEQ_CST)) thread_call_enter(call);
}

// Its other word, with each round of the GPU's zones: the hottest, the round's uptime, and whether the battery is at its limit.
extern "C" void baldur_gpu_heat(int32_t milliC, uint64_t ms, bool warm) {
    __atomic_store_n(&gHeatMilliC, milliC, __ATOMIC_RELAXED);
    __atomic_store_n(&gHeatWarm, warm, __ATOMIC_RELAXED);
    __atomic_store_n(&gHeatMs, ms, __ATOMIC_RELEASE);
}
extern "C" bool baldur_gpu_raised(void) {
    return __atomic_load_n(&gTopKhz, __ATOMIC_ACQUIRE) && __atomic_load_n(&gLevel, __ATOMIC_RELAXED) > int(gHigh);
}

bool baldurGpuIdleActive() {
    return __atomic_load_n(&gKhz, __ATOMIC_ACQUIRE) != nullptr || __atomic_load_n(&gTopKhz, __ATOMIC_ACQUIRE) != nullptr;
}

// A contact can arrive while the idle vote is in flight. Use the same
// row/time handoff as a submit, never a synchronous RPMh vote from input.
static void activeNow() {
    const thread_call_t call = __atomic_load_n(&gCall, __ATOMIC_ACQUIRE);   // published last, with release
    if (!call) return;
    const uint64_t now = nowNs();
    uint64_t last = __atomic_load_n(&gLastActivity, __ATOMIC_SEQ_CST);
    while (last < now && !__atomic_compare_exchange_n(&gLastActivity, &last, now, true,
                                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
    if (__atomic_load_n(&gRow, __ATOMIC_SEQ_CST)) thread_call_enter(call);
}

// The row can be below what a request gets while it is up: ask for that, and look now.
static void rushNow() {
    const thread_call_t call = __atomic_load_n(&gCall, __ATOMIC_ACQUIRE);
    if (!call || !baldurGpuIdleActive()) return;
    __atomic_store_n(&gRush, true, __ATOMIC_SEQ_CST);
    thread_call_enter(call);
}

// The GPU core put jobs on the ring, no lock held (GpuServices::placed).
void baldurGpuIdlePlaced() { activeNow(); }

// GpuServices::acquire, any thread, possibly with locks held. False: the gate is shut, the job waits in the line, and whoever opens
// puts it on the ring.
bool baldurGpuIdleEnter() {
    if (baldurGpuGate.enter()) return true;
    uint64_t none = 0;
    (void)__atomic_compare_exchange_n(&gKnockNs, &none, nowNs(), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (const thread_call_t call = __atomic_load_n(&gCall, __ATOMIC_ACQUIRE)) thread_call_enter(call);
    return false;
}
extern "C" void baldur_gpu_touch_down(void) {
    activeNow();
    rushNow();
}
// The touch screen, when its answer changes: a finger is down. The look that finds it lifted holds the ceiling on.
extern "C" void baldur_gpu_contact(bool down) {
    const bool was = __atomic_exchange_n(&gFinger, down, __ATOMIC_SEQ_CST);
    if (was && !down) rushNow();
}
// On the row a request gets there is nothing to ask for: a load that keeps the display waiting holds the start's row by itself,
// and one above it by the time left here.
void baldurGpuIdleLate() {
    __atomic_store_n(&gLateNs, nowNs(), __ATOMIC_RELAXED);
    if (__atomic_load_n(&gLevel, __ATOMIC_RELAXED) != __atomic_load_n(&gAim, __ATOMIC_RELAXED)) rushNow();
}

extern "C" void baldur_gpu_late(void) {
    baldurGpuIdleLate();
}

extern "C" uint32_t baldur_gpu_cur_mhz(void) {
    return __atomic_load_n(&gCurMhz, __ATOMIC_RELAXED);
}

// Armed only after baldurGpuIdleWatch. Wake even on the low row or after
// the last failed vote. A firmware fault never sets the CP's gTold.
void baldurGpuIdleFirmware() {
    thread_call_enter(__atomic_load_n(&gCall, __ATOMIC_ACQUIRE));
}

// Interrupt context, from A840Completion with its line masked: an error was named. False: nobody will look.
bool baldurGpuIdleHang() {
    const thread_call_t call = __atomic_load_n(&gCall, __ATOMIC_ACQUIRE);
    if (!call || !__atomic_load_n(&gWatch, __ATOMIC_ACQUIRE)) return false;
    __atomic_store_n(&gTold, true, __ATOMIC_RELEASE);
    thread_call_enter(call);
    return true;
}

// Once, after the GPU is published: high is the row the start voted for.
void baldurGpuIdleStart(uint32_t high, IOReturn (*vote)(void *, uint32_t), bool (*host)(void *, bool),
                        bool (*canVote)(void *), bool (*gxPower)(void *, uint32_t &, uint32_t &),
                        bool (*busyTicks)(void *, uint64_t &), void *context) {
    uint32_t ms = 0, withHost = 0;
    if (gCall || !vote || !canVote || !gxPower || !busyTicks || !PE_parse_boot_argn("baldur-gpu-idle", &ms, sizeof ms) || !ms) return;
    if (!high || high == gLow) return;
    gHigh = high;
    gLevel = gAim = int(high);
    gLock = IOLockAlloc();
    auto *call = thread_call_allocate(run, nullptr);
    gTickCall = thread_call_allocate([](thread_call_param_t, thread_call_param_t) { thread_call_enter(gCall); }, nullptr);
    if (!gLock || !call) return;
    gVote = vote;
    gCanVote = canVote;
    gGxPower = gxPower;
    gBusyTicks = busyTicks;
    PE_parse_boot_argn("baldur-gpu-idle-host", &withHost, sizeof withHost);
    gHost = withHost == 1 ? host : nullptr;
    gContext = context;
    gIdle.idleNs = uint64_t(ms) * 1000000;
    gLastActivity = nowNs();
    baldurGpuSysctls();
    for (auto *oid : controls) sysctl_register_oid(oid);
    __atomic_store_n(&gCall, call, __ATOMIC_RELEASE);
    IOLog("BaldurGpu: perf row %u while work is submitted, row %u after %u ms without%s\n", gHigh, gLow, ms,
          gHost ? ", the host's bandwidth vote lowered with it" : "");
    thread_call_enter(gCall);
}

// After baldurGpuIdleStart, from the same thread: baldur-gpu-dark-bw=1 hands the display's share to share. Nothing
// without the host's vote (baldur-gpu-idle-host=1): the launch's covers the display.
void baldurGpuIdleDark(bool (*share)(void *, bool, bool)) {
    uint32_t on = 0;
    if (!share || !gCall || !gHost || !PE_parse_boot_argn("baldur-gpu-dark-bw", &on, sizeof on) || on != 1) return;
    IOLockLock(gLock);
    gShare = share;
    IOLockUnlock(gLock);
    for (auto *oid : darkControls) sysctl_register_oid(oid);
    IOLog("BaldurGpu: the host's low vote leaves the display out while its engines are stopped\n");
}

// After baldurGpuIdleStart, from the same thread: baldur-gpu-need=1 hands the full vote's size to work. Nothing without the host's vote
// (baldur-gpu-idle-host=1).
void baldurGpuIdleNeed(bool (*work)(void *, bool, bool)) {
    uint32_t on = 0;
    if (!work || !gCall || !gHost || !PE_parse_boot_argn("baldur-gpu-need", &on, sizeof on) || on != 1) return;
    IOLockLock(gLock);
    gWork = work;
    __atomic_store_n(&gNeed, 1, __ATOMIC_SEQ_CST);
    IOLockUnlock(gLock);
    for (auto *oid : needControls) sysctl_register_oid(oid);
    IOLog("BaldurGpu: work gets a bandwidth vote of its size, the launch's only CPUs flat out, the camera and a monitor\n");
    thread_call_enter(gCall);
}

// NativeUfs (Sm8750Bandwidth.h), with its lock held: its commands begin, or there have been none for 10 ms.
void baldurGpuIdleStorage(bool begin) { lookAtStorage(gStorage.told(begin)); }

// After baldurGpuIdleNeed, from the same thread: baldur-gpu-storage=1. Nothing without the host's vote (baldur-gpu-idle-host=1).
void baldurGpuIdleStorageStart() {
    uint32_t on = 0;
    if (!gCall || !gHost || !PE_parse_boot_argn("baldur-gpu-storage", &on, sizeof on) || on != 1) return;
    const thread_call_t call = thread_call_allocate([](thread_call_param_t, thread_call_param_t) {
        if (!gStorage.look()) return;
        gStreams += gStorage.stream;
        thread_call_enter(gCall);
    }, nullptr);
    if (!call) return;
    __atomic_store_n(&gStorageOn, 1, __ATOMIC_SEQ_CST);
    for (auto *oid : storageControls) sysctl_register_oid(oid);
    __atomic_store_n(&gStorageCall, call, __ATOMIC_RELEASE);
    IOLog("BaldurGpu: storage commands that follow each other for %u ms get the launch's bandwidth vote while the display is lit\n",
          BaldurStorageStream::kStreamMs);
}

// After baldurGpuIdleDark, from the same thread: baldur-gpu-usb-bw. Nothing without the display's part, whose way to send the low
// vote again it uses.
void baldurGpuIdleUsbShare(void (*usb)(void *, bool)) {
    IOLockLock(gLock);
    if (gShare) gUsbShare = usb;
    IOLockUnlock(gLock);
}

// Sm8750Dwc3 (Sm8750PowerContract.h gpuUsbResting), thread context.
IOReturn baldurGpuIdleUsb(bool resting) {
    if (!__atomic_load_n(&gCall, __ATOMIC_ACQUIRE)) return kIOReturnUnsupported;
    IOLockLock(gLock);
    const bool on = gUsbShare != nullptr;
    if (on) {
        gUsbShare(gContext, resting);
        if (gHostLow && !gIdle.stopped && gCanVote(gContext)) share();
    }
    IOLockUnlock(gLock);
    return on ? kIOReturnSuccess : kIOReturnUnsupported;
}

// Sm8750Dpu (Sm8750PowerContract.h gpuDisplayScanout), thread context: false once its timing engines stopped, true
// before they fetch again. The rise is sent before this returns; the fall goes from the call.
IOReturn baldurGpuIdleDisplay(bool scanout) {
    if (const auto tell = __atomic_load_n(&baldur_gpu_display_told, __ATOMIC_ACQUIRE)) tell(scanout);
    lookAtStorage(gStorage.display(scanout));
    const thread_call_t call = __atomic_load_n(&gCall, __ATOMIC_ACQUIRE);
    if (!call) return kIOReturnNotReady;
    // The GPU is on its way back, the launch's vote is in force and counts the display: nothing here to wait for.
    if (scanout && __atomic_load_n(&gComing, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&gLitMeanwhile, true, __ATOMIC_SEQ_CST);
        thread_call_enter(call);
        return kIOReturnSuccess;
    }
    IOLockLock(gLock);
    if (!gShare) {
        IOLockUnlock(gLock);
        return kIOReturnUnsupported;
    }
    gDark.dark = !scanout;
    gLitAt = scanout ? nowNs() : 0;
    if (!scanout) gRest.dark(nowNs());
    (void)gShare(gContext, gDark.dark, false);   // what the next low vote counts
    // Even after a failed vote: a rise can only cover the display more, and a retained platform refuses it.
    if (gDark.starved(gHostLow) && gCanVote(gContext)) share();
    const bool starved = gDark.starved(gHostLow);
    const bool retry = starved && gCanVote(gContext);
    const bool off = gRest.down;
    IOLockUnlock(gLock);
    if (starved) IOLog("BaldurGpu: display bandwidth restore refused, retry %u\n", unsigned(retry));
    if (!scanout || retry || off) thread_call_enter(call);
    return starved ? kIOReturnNotReady : kIOReturnSuccess;
}

// After baldurGpuIdleStart, from the same thread: baldur-gpu-active=1, granted (BaldurGpuWatch.h parts()). khz is a row's
// clock, 0 for one an active GPU may not take; counter starts and stops the busy counter, which the start left running.
// False: there is no worker (the start's row is the lowest, or no memory), and the row stays the start's while work runs.
bool baldurGpuIdleScale(uint32_t (*khz)(void *, uint32_t), bool (*counter)(void *, bool)) {
    if (!gCall || !khz || !counter) return false;
    IOLockLock(gLock);
    gCounter = counter;
    // The first look may have voted the lowest row already.
    if (gIdle.row == BaldurGpuIdle::Row::Low) (void)counter(gContext, false);
    __atomic_store_n(&gKhz, khz, __ATOMIC_RELEASE);
    if (gLevel > 0) updateCurMhz(uint32_t(gLevel));
    const uint32_t row = BaldurLoad::floor(gHigh, [](uint32_t i) { return gKhz(gContext, i); });
    IOLockUnlock(gLock);
    for (auto *oid : activeControls) sysctl_register_oid(oid);
    IOLog("BaldurGpu: an active GPU's row follows its load, %u to %u\n", row, gHigh);
    return true;
}

// After baldurGpuIdleScale, from the same thread: baldur-gpu-top=MHz, one of the rows above the start's, or the start's own for
// the controls alone. khz is any row's clock, 0 past the last; arm and sample measure the next submission's, or null: there is no
// kern.baldur_gpu.clock then. False: not asked for,
// no such row, or no worker.
bool baldurGpuIdleTop(uint32_t (*khz)(void *, uint32_t), bool (*arm)(), bool (*sample)(uint64_t *, uint64_t *)) {
    uint32_t mhz = 0;
    if (!khz || !PE_parse_boot_argn("baldur-gpu-top", &mhz, sizeof mhz) || !mhz) return false;
    if (!gCall) {
        IOLog("BaldurGpu: baldur-gpu-top needs baldur-gpu-idle: no row above the start's\n");
        return false;
    }
    IOLockLock(gLock);
    gTopKhz = khz;
    const int row = topRow(mhz);
    if (row < 0) gTopKhz = nullptr;
    gArmClock = arm;
    gSampleClock = sample;
    gTopRow = row < 0 ? 0 : row;
    if (gLevel > 0) updateCurMhz(uint32_t(gLevel));
    IOLockUnlock(gLock);
    if (row < 0) {
        IOLog("BaldurGpu: baldur-gpu-top=%u is no row's clock: no row above the start's\n", mhz);
        return false;
    }
    if (!gKhz) sysctl_register_oid(&sysctl__kern_baldur_gpu_perf_level);
    for (auto *oid : topControls) sysctl_register_oid(oid);
    if (arm && sample) sysctl_register_oid(&sysctl__kern_baldur_gpu_clock);
    IOLog("BaldurGpu: a late frame gets perf row %u\n", row ? unsigned(row) : gHigh);
    return true;
}

// After baldurGpuIdleDark and baldurGpuIdleWatch, from the same thread: baldur-gpu-dark-off=1. down null: there is no recovery,
// whose power cycle this is. False: asked for, and something it needs is not there.
bool baldurGpuIdleRest(BaldurGpuRestResult (*down)(BaldurGpuRestReport &), bool (*up)(BaldurGpuRestReport &)) {
    uint32_t on = 0;
    if (!PE_parse_boot_argn("baldur-gpu-dark-off", &on, sizeof on) || on != 1) return true;
    if (!down || !up || !gCall || !gWatch || !gShare) return false;
    gRestCall = thread_call_allocate([](thread_call_param_t, thread_call_param_t) { thread_call_enter(gCall); }, nullptr);
    if (!gRestCall) return false;
    IOLockLock(gLock);
    gRestDown = down;
    gRestUp = up;
    gRest.darkNs = nowNs();
    IOLockUnlock(gLock);
    for (auto *oid : restControls) sysctl_register_oid(oid);
    IOLog("BaldurGpu: kern.baldur_gpu.dark_off=1 turns the whole GPU off in the dark after %u s without a job\n",
          unsigned(BaldurGpuRest::kQuietNs / BaldurGpuRest::kSecond));
    return true;
}

// The same for baldur-gpu-irq=1 once the interrupt is attached. silent (baldur-gpu-recover=1): a ring that stands still
// without an error is a hang too. False: no worker, and an error is a loss at once (A840Completion).
bool baldurGpuIdleWatch(bool silent) {
    if (!gCall) return false;
    IOLockLock(gLock);
    gSilent = silent;
    __atomic_store_n(&gWatch, true, __ATOMIC_RELEASE);
    IOLockUnlock(gLock);
    return true;
}

// Sm8750Video (Sm8750PowerContract.h gpuVideoPowered), thread context: true before its rails and its bus port come up, false
// once they are down. The rise is sent before this returns and nothing lowers the vote until the false: the worker decides
// under the same lock and reads the flag there. A refused rise is tried again every 100 ms, as every other. The fall goes from
// the call. Without a low vote (no worker, or not baldur-gpu-idle-host=1) the launch's is in force for good.
static IOReturn clientPowered(int *flag, bool powered) {
    __atomic_store_n(flag, int(powered), __ATOMIC_SEQ_CST);   // kept for a worker that starts later
    const thread_call_t call = __atomic_load_n(&gCall, __ATOMIC_ACQUIRE);
    if (!call || !gHost) return kIOReturnUnsupported;
    if (!powered) {
        thread_call_enter(call);
        return kIOReturnSuccess;
    }
    IOLockLock(gLock);
    const bool up = hostUp();
    IOLockUnlock(gLock);
    if (!up) thread_call_enter(call);
    return up ? kIOReturnSuccess : kIOReturnNotReady;
}
IOReturn baldurGpuIdleVideo(bool powered) { return clientPowered(&gVideo, powered); }
// BaldurCamera (gpuCameraPowered), by the same rules.
IOReturn baldurGpuIdleCamera(bool powered) { return clientPowered(&gCamera, powered); }
// BaldurDp (gpuMonitorPowered): the low vote counts the panel's picture and no second one.
IOReturn baldurGpuIdleMonitor(bool powered) { return clientPowered(&gMonitor, powered); }
