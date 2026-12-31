// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// What BaldurGpu decides about a ring that no longer completes work, without the kernel: when to report one that makes
// no progress and when to call it hung (BaldurGpuIdle.cpp asks), and what follows a poisoning (BaldurGpuWatch.cpp).
namespace BaldurGpuWatch {

// A boot argument in whole seconds. Absent or 0 is off; so is anything outside least to most, which is refused. The kernel
// hands over the letters of a value that is no number as if they were one: a word is out of range, a single letter is
// its character code and is not told from that number.
struct Seconds {
    uint32_t value;   // 0: off
    bool refused;
};
constexpr Seconds seconds(uint64_t given, uint32_t least, uint32_t most) {
    const bool good = given >= least && given <= most;
    return {good ? uint32_t(given) : 0, given && !good};
}

// baldur-gpu-restart=N. The flight recorder reads the kernel's messages every 2 s and forces its file to the medium
// (userland/baldur-flightrec): 5 s is two of its reads. 600 s is a choice.
constexpr uint32_t kRestartLeast = 5, kRestartMost = 600;
constexpr Seconds restartSeconds(uint64_t given) { return seconds(given, kRestartLeast, kRestartMost); }

// baldur-gpu-poison-test=N, for trying out all of this: N seconds after the publish. Refused outside a trial bundle
// (baldur-trial=1), whose count of starts no shutdown clears. The limits are a choice: past the publish's own
// submissions, and within an hour.
constexpr uint32_t kTestLeast = 30, kTestMost = 3600;
constexpr Seconds testSeconds(uint64_t given, bool trial) {
    const Seconds s = seconds(given, kTestLeast, kTestMost);
    return trial || !s.value ? s : Seconds{0, true};
}

// A start of a daily bundle that ends without a published GPU, whichever step refused it, has no desktop, and nobody else restarts it:
// the kernel's boot guard sees WindowServer run and calls it healthy. baldur-gpu-restart restarts it too, kNoneMost times in a row, for
// a refusal that came once does not come back; after that the tablet stays up, for ssh and the logs. The number of them in a row is on
// the Data volume (BaldurGpuTries.cpp), and a start with a GPU puts it back to 0. DarwinBoot's own count goes on meanwhile and takes
// BOOT.PREV.BIN after two such starts (docs/baldur-boot-safety.md), but it does not hold with every boot manager, so it is not what ends
// this. before: the starts in a row before this one, counted: whether they are known and this one is written down.
// Null, or why the tablet stays as it is.
constexpr uint32_t kNoneMost = 2;
constexpr const char *noneStays(bool trial, uint32_t before, bool counted) {
    return trial ? "a trial bundle has its own deadline"
         : before >= kNoneMost ? "the starts before this one had none either"
         : !counted ? "the starts without one cannot be counted" : nullptr;
}

// The parts of the GPU's work that are asked for one by one, three with =1 and the rings with =2, each off without it. What one needs of
// another is settled here, once, before the GPU is published:
//   baldur-gpu-irq      the CP's completion interrupt ends the waits. Needs baldur-gpu-idle: its worker looks for completions
//                       whose interrupt did not come and judges the error bits (Hangcheck)
//   baldur-gpu-active   the active GPU's row follows its load (BaldurGpuIdle.h BaldurLoad). Needs baldur-gpu-idle, and starts
//                       the busy counter by itself (baldur-gpu-busy=1 need not be there)
//   baldur-gpu-recover  a hang is recovered from. Needs the interrupt, whose drain it stops the GPU with, and
//                       baldur-gpu-restart, which every failure of it ends in
//   baldur-gpu-rings=2  a ring of its own for the desktop, which can interrupt the other (A830Rings). Needs the interrupt: nothing
//                       else says that the CP has changed rings
struct Asked { uint32_t irq = 0, active = 0, recover = 0, idleMs = 0, restart = 0, rings = 1; };   // restart: restartSeconds().value
struct Parts {
    bool irq = false, active = false, recover = false, rings = false;
    const char *irqNeeds = nullptr, *activeNeeds = nullptr, *recoverNeeds = nullptr, *ringsNeeds = nullptr;   // asked for and not there: what lacks
};
constexpr Parts parts(const Asked &a) {
    Parts p;
    const char *idle = a.idleMs ? nullptr : "baldur-gpu-idle";
    if (a.irq == 1) p.irq = !(p.irqNeeds = idle);
    if (a.active == 1) p.active = !(p.activeNeeds = idle);
    if (a.recover == 1) p.recover = !(p.recoverNeeds = !p.irq ? "baldur-gpu-irq=1" : a.restart ? nullptr : "baldur-gpu-restart");
    if (a.rings == 2) p.rings = !(p.ringsNeeds = p.irq ? nullptr : "baldur-gpu-irq=1");
    return p;
}

// baldur-gpu-hang-test=1, for trying out the recovery: kern.baldur_gpu.hang takes a process's number, and its next submission
// starts with a wait that never ends (GpuLegacy::holdNext), a real hang of a job whose owner is known. In a trial
// bundle alone, as the poison test, and only with the recovery: without it nothing would end that wait but a restart by hand.
constexpr const char *hangTestNeeds(bool trial, bool recover) {
    return !trial ? "baldur-trial=1" : !recover ? "baldur-gpu-recover=1" : nullptr;
}

// What the kernel side does now.
enum class Act : uint8_t {
    None,
    Arm,       // make the call N seconds from now
    Restart,   // ask for the restart
    Leave      // the system is shutting down already, and that ends this session
};

// The one restart after a poisoning or a loss of the device. Nothing on this board lifts either, so one that is armed for
// them is not taken back; it is made once, and never into a shutdown somebody else began: that one may be a power-off.
// poisoned() runs in the thread that found the fault, which can hold the ring's locks, due() in the timer's.
// The hang recovery arms it too, before its first write to the hardware, and takes it back once the GPU runs again
// (recovered()): a recovery that stops half way, its thread with it, ends in the same restart.
class Restart {
public:
    // seconds from restartSeconds(). A poisoning before this finds nothing to arm, and the ring tells its hook once: the
    // caller asks the ring afterwards, and calls poisoned() for one that is poisoned already. The ring is marked before
    // its hook runs, so with the two fences at least one of the two threads sees what the other wrote.
    void start(uint32_t seconds) {
        seconds_ = seconds;
        if (seconds) __atomic_store_n(&state_, Ready, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    uint32_t seconds() const { return seconds_; }
    Act poisoned(bool shuttingDown) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return step(Ready, shuttingDown, Armed, Act::Arm);
    }
    // Only by the thread whose poisoned() returned Arm. False: it was made already, or left. A poisoning in between found it
    // armed and changed nothing: the caller asks the ring again afterwards, as after start().
    bool recovered() {
        uint32_t from = Armed;
        const bool back = __atomic_compare_exchange_n(&state_, &from, uint32_t(Ready), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return back;
    }
    Act due(bool shuttingDown) { return step(Armed, shuttingDown, Asked, Act::Restart); }

private:
    enum State : uint32_t { Off, Ready, Armed, Asked, Left };
    Act step(uint32_t from, bool shuttingDown, uint32_t to, Act act) {
        const uint32_t next = shuttingDown ? uint32_t(Left) : to;
        if (!__atomic_compare_exchange_n(&state_, &from, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return Act::None;
        return shuttingDown ? Act::Leave : act;
    }
    uint32_t state_ = Off, seconds_ = 0;
};

// Whether work that does not complete is a hang, for baldur-gpu-irq=1 and baldur-gpu-recover=1. Two things speak for one:
// the GPU's interrupt named an error (told, A840Completion), or nothing moves although nobody complained (silent, asked for
// by the recovery alone: without it such a ring is reported by Stall and left alone, as before).
//
// Neither is taken at its word. After the interrupt the completed fence and the CP's read pointer have kToldMs to move: the
// error bits had no reader on this board before, so how often one comes by itself is not known, and y38 goes on after a CP
// error (a8xx_gpu.c:1207-1256). Without one they have kSilentMs, upstream's A830RecoveryConfig::busyMs: an endless shader names no
// error, and a display that waits for the frame behind it without a deadline would stand still for good. A single job that computes
// for longer than that is taken for one; its program is told (GpuDevice::rewind) and the others go on.
//
// The time is counted in looks, kStepMs at most for each, so that a worker that did not run for a while judges nothing.
class Hangcheck {
public:
    enum class Say : uint8_t {
        Quiet,
        Wait,     // told, not judged yet: look again soon
        Passed,   // told, and the work completed all the same
        Hung,     // told, and it did not. Said once; the next look starts over
        Silent    // the same without an error, only where the caller asks for it
    };
    static constexpr uint64_t kStepMs = 250, kToldMs = 2000, kSilentMs = 10000;

    // Each look: work is outstanding (pending), the completed fence and the CP's read pointer, and whether the interrupt
    // named an error since the last look.
    Say look(uint64_t nowMs, bool pending, uint32_t done, uint32_t head, bool told, bool silent) {
        if (!pending) {
            const bool was = told_ || told;
            *this = Hangcheck{};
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
            *this = Hangcheck{};
            return say;
        }
        return told_ ? Say::Wait : Say::Quiet;
    }

private:
    bool watching_ = false, told_ = false;
    uint32_t done_ = 0, head_ = 0;
    uint64_t lastMs_ = 0, stuckMs_ = 0;
};

// How often a hang may be recovered from. The skipped job is the one the CP stood in, so each recovery gets past one; a
// program that sends one after another would hold the desktop at two seconds of picture for each. Three in ten minutes are a
// choice; the one after them ends in the restart.
class Attempts {
public:
    static constexpr unsigned kMost = 3;
    static constexpr uint64_t kWithinMs = 600000;
    bool take(uint64_t nowMs) {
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

// Work is outstanding on the ring and its completed fence has not moved for kStallMs: one report, and another every
// kAgainMs for as long as nothing moves. Neither is a hardware limit: a hang ends nothing here and is only reported, a
// frame's work takes milliseconds, and a single submission that computes for longer than kStallMs is reported too. It
// looks only when it is asked, and starts to count at the first look that finds work outstanding.
class Stall {
public:
    static constexpr uint64_t kStallMs = 10000, kAgainMs = 60000;

    // The seconds without progress when a report is due, else 0.
    uint32_t look(uint64_t nowMs, bool outstanding, uint32_t completed) {
        if (!outstanding) {
            watching_ = false;
            return 0;
        }
        // Progress, or a clock that went back: count from here.
        if (!watching_ || completed != completed_ || nowMs < sinceMs_) {
            watching_ = true;
            completed_ = completed;
            sinceMs_ = nowMs;
            nextMs_ = nowMs + kStallMs;
            return 0;
        }
        if (nowMs < nextMs_) return 0;
        nextMs_ = nowMs + kAgainMs;
        return uint32_t((nowMs - sinceMs_) / 1000);
    }

private:
    bool watching_ = false;
    uint32_t completed_ = 0;
    uint64_t sinceMs_ = 0, nextMs_ = 0;
};

} // namespace BaldurGpuWatch
