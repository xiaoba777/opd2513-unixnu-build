// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A830Clock.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#include "BaldurGpuCore.h"
#include "BaldurGpuGate.h"
#include "BaldurGpuRecover.h"
#include "BaldurGpuRest.h"

// What BaldurGpuPlatform.cpp does with upstream's GPU core (../Sm8750Gpu/core/GpuDevice.h), over the board M: its answers to the core, the
// worker's looks, the parts of the recovery and of the two ways of the dark. A template, so that tests/core.cpp runs these lines against
// the real GpuDevice and not a copy of them.
//
// M, all of it static:
//   device(), rings(), gate(), banks()
//   platform()             A840Platform: cannotRecover, canRecover, halt, restartGmu, rest, powerOff, powerOn, takeGpuFault, takeParkedFault
//   line()                 the completion interrupt (A840Completion), null where the fences are polled. The recovery and the dark have one
//   enter(), placed()      the worker's part of GpuServices::acquire and placed (BaldurGpuIdle.cpp)
//   ringFailed(), lose(reason), lost()   the ring takes nothing any more; the device is given up; it was: arm the restart for it
//   spaceGone()            the address space gave itself up: say so and give the device up
//   ahead(), back(), rest(), rested()    the restart armed and taken back, for a recovery and for the dark (BaldurGpuWatch.cpp)
//   oneMore()              whether another recovery is let begin (BaldurGpuWatch.h Attempts)
//   startCp(), pairClocks(pair)          the CP on its empty ring; the GPU's counter against the CPU's
//   launchBandwidth()      the next host votes are the launch's
//   parkable()             the SMMU's banks are as a way off has to find them
//   slept(), times(r), diagnose(r, down) for BaldurGpuRestReport
//   nowUs(), sleepMs(ms), log(line)

template <class M> uint32_t baldurGpuCompleted() {
    return M::rings().completed();
}
// Work or a switch between the rings under way: the CP and its registers are needed.
template <class M> bool baldurGpuIdle() {
    return baldurGpuCompleted<M>() == M::rings().submitted() && !M::rings().switching();
}
// Nothing reaches a ring any more. A write that failed for the interrupt or a timer has no caller to tell.
template <class M> bool baldurGpuRingsFailed() {
    return M::rings().failed() || M::rings()[A830Rings::High].poisoned();
}

// GpuPower of the core, any thread. Nobody waits here: BaldurGpuGate.h.
template <class M> GpuPower baldurGpuPower() {
    GpuPower p{};
    p.acquire = [](void *) -> IOReturn {
        return M::device().lost() ? kIOReturnNotResponding : M::enter() ? kIOReturnSuccess : kIOReturnNotReady;
    };
    p.release = [](void *) { M::gate().leave(); };
    p.awake = [](void *) { return true; };
    p.placed = [](void *) { M::placed(); };
    p.polled = [](void *) { return !M::line() || M::line()->behind(); };
    p.ring_failed = [](void *) { M::ringFailed(); };
    p.log = [](const char *line) { M::log(line); };
    return p;
}

// The worker's once a second, its lock not held. Whose shader read or wrote where nothing is: CB0 goes on after a fault and has no
// interrupt here, and its first fault stays in its registers until somebody looks.
template <class M> void baldurGpuHousekeep() {
    uint64_t far = 0;
    bool fault = false;
    if (M::gate().enter()) {
        fault = M::platform().takeGpuFault(far) != 0;
        M::gate().leave();
    }
    if (fault) M::device().faulted(far);
    M::device().tick();
}

// At every look, the same. A ring that failed while nobody submitted is said here. A TLB flush without an answer makes the core turn the GPU's streams off for good (GpuSpace::fail) and tell
// nobody: every new buffer fails from then on, and no job gets past its first fetch. Nothing here brings the space back.
template <class M> void baldurGpuWatchSpace() {
    if (M::device().space().dead() && !M::device().lost()) M::spaceGone();
    if (baldurGpuRingsFailed<M>() && !M::device().lost()) M::ringFailed();
}

// After every start of the CP its counter begins again. Without a pair the programs' GPU times stay with the last one, and nothing else
// is wrong; but a CP that has not got to those few words on an empty ring in the time they are given does not run.
template <class M> bool baldurGpuRestartCp() {
    if (!M::startCp()) return false;
    A830ClockPair pair{};
    const IOReturn rc = M::pairClocks(pair);
    if (!rc) M::device().setClock(pair.gpu, pair.cpu);
    return rc != kIOReturnTimeout;
}

// Whose fault the way off found. Not under the banks' lock: it takes the core's.
template <class M> void baldurGpuParkedFault() {
    if (uint64_t far = 0; M::platform().takeParkedFault(far)) M::device().faulted(far);
}

// BaldurGpuRecover.h's parts. Every bound inside is a second or less, six together.
template <class M> struct BaldurGpuRecoveryPeer {
    const char *refuses() {
        const char *lacks = M::platform().cannotRecover();
        return lacks ? lacks
             : broken() ? "the device is lost already"
             : !M::line()->usable() ? "the interrupt was given up"
             : !M::oneMore() ? "too many hangs in ten minutes" : nullptr;
    }
    bool ahead() { return M::ahead(); }
    bool back() { return M::back(); }
    // Whoever is at the ring has some register writes left; a WPTR write that the GMU does not let through takes 2 ms.
    bool close() {
        M::gate().shut(BaldurGpuGate::Recovering);
        for (unsigned ms = 0; !M::gate().empty(); ++ms) {
            if (ms == 1000) return false;
            M::sleepMs(1);
        }
        M::device().halt(true);
        M::launchBandwidth();   // which halt() votes for and the new start keeps
        return true;
    }
    bool pause() { return M::line()->pause(); }
    bool resume() { return M::line()->resume(); }
    bool broken() { return baldurGpuRingsFailed<M>() || M::device().lost(); }
    bool halt() { return M::platform().halt(); }
    uint32_t completed() { return baldurGpuCompleted<M>(); }
    bool plan(bool charge, uint32_t &replayed) {
        if (!charge) M::log("work completed during halt, no client charged");
        M::rings().wipe();
        M::device().rewind(charge, &replayed);
        return true;
    }
    bool cycle() {
        const bool cycled = M::banks().up([] { return M::platform().restartGmu(); });
        baldurGpuParkedFault<M>();
        return cycled;
    }
    bool start() { return baldurGpuRestartCp<M>(); }
    bool whole() { return M::line()->usable() && !(M::line()->errors() & A8XX_INT_FATAL) && M::platform().canRecover(); }
    void open(bool ok) {
        if (!ok) {             // the gate stays shut
            M::line()->stop();
            M::device().lose();
            return;
        }
        M::gate().open(BaldurGpuGate::Recovering);
        M::device().halt(false);
        M::device().retired();
    }
    void retell() {
        if (M::device().lost()) M::lost();
    }
};

// BaldurGpuRestSteps' parts, for baldur-gpu-dark-off: the worker's lock is held, which keeps every vote and every other owner of the
// platform out, and its gate shut: no submission is under way and none begins. The recovery's own parts in its order, for a ring with
// nothing on it: the same power cycle with a pause in the middle. What fails gives the device up as a hang without a recovery does.
template <class M> struct BaldurGpuRestPeer {
    const char *refuses() {
        return !M::platform().canRecover() || broken() || !M::line()->usable() || M::line()->hangPending() ? "the platform is not whole"
             : !M::parkable() ? "the GPU's SMMU bank is not as it was programmed" : nullptr;
    }
    bool ahead() { return M::rest(); }
    bool votes() { return M::platform().hostAgain(); }
    bool back() { return M::rested(); }
    bool broken() { return M::device().lost() || baldurGpuRingsFailed<M>(); }
    void retell() { M::lost(); }
    // The gate is shut and nobody inside (BaldurGpuIdle.cpp goOff). The core's own halt as well: it asks for no power then. A completion
    // that nobody was told of is work, too: whoever waits for it would look every millisecond while the GPU is off.
    bool close(bool &shut) {
        M::device().halt(true);
        shut = true;
        return baldurGpuIdle<M>() && !M::line()->pending();
    }
    bool open() {
        M::rings().go();   // halt() stopped them, also where no start of the CP came after it
        M::device().halt(false);
        return true;
    }
    bool pause() { return M::line()->pause(); }
    bool resume() { return M::line()->resume(); }
    bool undo() { return M::line()->undo(); }
    bool fatal() { return M::line()->errors() & A8XX_INT_FATAL; }
    bool rest(BaldurGpuRestReport &r) {
        const bool rested = M::platform().rest();
        r.forced = !M::slept();
        return rested;
    }
    bool off(bool &stayed) {
        const bool gone = M::banks().down([&] { return M::platform().powerOff(&stayed); });
        baldurGpuParkedFault<M>();
        return gone;
    }
    bool on(BaldurGpuRestReport &r) {
        const bool up = M::banks().up([] { return M::platform().powerOn(); });
        M::times(r);
        return up;
    }
    bool start() { return baldurGpuRestartCp<M>(); }
    bool whole() { return M::platform().canRecover(); }
    void lose(BaldurGpuRestReport &r, bool down) {
        M::diagnose(r, down);
        M::lose(A830ReasonUnexpectedState);
    }
    uint64_t nowUs() { return M::nowUs(); }
};
