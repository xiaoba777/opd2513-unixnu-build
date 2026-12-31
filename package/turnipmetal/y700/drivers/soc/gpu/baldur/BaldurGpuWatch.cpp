// SPDX-License-Identifier: BSD-2-Clause-Patent
// What follows a poisoned ring on baldur (BaldurGpuWatch.h). Nothing here lifts a poison: every Metal client has lost its
// device, WindowServer among them, and the panel keeps its last frame while the rest of the system runs on.
//
// baldur-gpu-restart=N (5 to 600 seconds; absent, 0 or any other number: off) restarts the tablet in order N seconds after
// the poisoning. kern.baldur_gpu.restart is the N in force (0: off), kern.baldur_gpu.restart_armed 1 from the poisoning
// on, when a restart follows it: the boot confirmation job confirms nothing then (image/baldur-boot-confirm.sh).
// kern.baldur_gpu.restarting is 1 from the moment the restart is asked for. All three are there from the publish on.
//
// The restart is the kernel's own reboot_kernel (bsd/kern/kern_shutdown.c), from a thread call as Sm8750Thermal's
// critical temperature makes it. Called by a thread that is not launchd's it sends launchd a SIGTERM, which launchd
// takes as a shutdown begun by the kernel. The processes that handle SIGTERM then get it and at most 3 s; whatever is
// left gets SIGKILL and at most 10 s, and is ended by force after that; then the same again for the processes that
// asked to be last. It syncs and unmounts, ends the driver extensions in the same way, and resets. sm8750_reboot_begin
// is in it: the restart ends in the installed system, and one that has not ended after sm8750-reboot-grace seconds is
// ended by the boot guard.
//
// With baldur-gpu-irq=1 or baldur-gpu-recover=1 the driver can also give the device up without a poisoning (an error of the
// CP, a hang, a recovery that failed). To the programs that is the same end, and the same restart follows it
// (baldurGpuWatchLost). The recovery arms it before its first write to the hardware (baldurGpuWatchAhead) and takes it back
// when the GPU runs again (baldurGpuWatchBack), so that one that never returns ends in it too. The GPU's ways off and back in the
// dark do the same (baldurGpuWatchRest), several a night and without a line for each; one that has not ended after kRestLate
// seconds gets its line then. The flight recorder has it on the medium long before the restart, and dark-switches
// (image/baldur-dark-switches.sh) tells by it that the session did not end well.
//
// A start that ends without a GPU (baldurGpuWatchNone, in place of baldurGpuWatchStart) gets the same restart, twice in a row at most
// (BaldurGpuWatch.h noneStays). The three controls are there then too.
//
// baldur-gpu-poison-test=N (30 to 3600 seconds, with baldur-trial=1 only) poisons the healthy ring once, N seconds after
// the publish, the way a fault does: poison-reason=test, and everything after it is what a real one leaves.
//
// baldur-gpu-hang-test=1 (with baldur-trial=1 and baldur-gpu-recover=1 only) adds kern.baldur_gpu.hang: root writes a
// process's number, and the next submission of that process hangs the CP. It reads how many were armed.
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#include "BaldurGpuWatch.h"

extern "C" {
int reboot_kernel(int howto, char *message);
int get_system_inshutdown(void);                    // reboot_kernel has begun
boolean_t IOPMRootDomainGetWillShutdown(void);      // launchd has begun a shutdown (kern.willshutdown), or the above
}
SYSCTL_DECL(_kern_baldur_gpu);
void baldurGpuSysctls(void);   // BaldurGpuIdle.cpp
// BaldurGpuTries.cpp: the starts in a row without a GPU. False: not known, not written.
bool baldurGpuTriesRead(uint32_t *n);
bool baldurGpuTriesWrite(uint32_t n);

namespace {
using BaldurGpuWatch::Act;
BaldurGpuWatch::Restart gRestart;
thread_call_t gRestartCall, gPoisonCall;
void (*gPoison)();
int gRestartSeconds, gRestartArmed, gRestarting;   // for the sysctls
// What the armed restart follows, for the console and the reset's reason. Written by whoever armed it, before the call is
// entered.
char gPoisonedText[] = "BaldurGpu: ring poisoned", gLostText[] = "BaldurGpu: device lost",
     gRecoveryText[] = "BaldurGpu: hang recovery failed", gRestText[] = "BaldurGpu: dark power cycle failed",
     gNoneText[] = "BaldurGpu: no GPU was published";   // reboot_kernel takes a char *
struct Cause { const char *after; char *message; };
constexpr Cause kPoisoned{"the ring was poisoned", gPoisonedText}, kLost{"the GPU was given up", gLostText},
                kRecovery{"its recovery from a hang began", gRecoveryText},
                kRest{"its way off or back in the dark began", gRestText}, kNone{"no GPU was published", gNoneText};
Cause gCause = kPoisoned;
uint32_t gDelay;
// A recovery takes about 5 s at the most by its own bounds (BaldurGpuPeers.h BaldurGpuRecoveryPeer).
constexpr uint32_t kRecoveryLeast = 20;
// A way off or back in the dark has the recovery's bounds, and takes some tens of milliseconds.
constexpr uint32_t kRestLate = 6;
thread_call_t gLateCall;
bool gLateSaid;   // atomic

SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, restart, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, &gRestartSeconds, 0,
                  sysctl_handle_int, "I", "Seconds from a poisoned ring to the restart, 0 none (baldur-gpu-restart)");
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, restart_armed, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, &gRestartArmed,
                  0, sysctl_handle_int, "I", "1: the ring is poisoned and that restart is due, or asked for");
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, restarting, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, &gRestarting, 0,
                  sysctl_handle_int, "I", "1: that restart has been asked for");

bool shuttingDown() { return IOPMRootDomainGetWillShutdown() || get_system_inshutdown(); }

void after(thread_call_t call, uint32_t seconds) {
    uint64_t deadline;
    clock_interval_to_deadline(seconds, kSecondScale, &deadline);
    thread_call_enter_delayed(call, deadline);
}

void restart(thread_call_param_t, thread_call_param_t) {
    switch (gRestart.due(shuttingDown())) {
    case Act::Leave:
        IOLog("BaldurGpu: no restart: the system is shutting down already\n");
        return;
    case Act::Restart:
        break;
    default:
        return;
    }
    __atomic_store_n(&gRestarting, 1, __ATOMIC_RELEASE);
    IOLog("BaldurGpu: restarting now, %u s after %s\n", gDelay, gCause.after);
    // It returns only to a shutdown that got there first (EBUSY).
    const int error = reboot_kernel(RB_AUTOBOOT, gCause.message);
    IOLog("BaldurGpu: the restart was refused: %d\n", error);
}

void late(thread_call_param_t, thread_call_param_t) {
    if (!__atomic_load_n(&gRestartArmed, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&gLateSaid, true, __ATOMIC_RELEASE);
    IOLog("BaldurGpu: restart in %u s: %s %u s ago and has not ended well\n", gDelay - kRestLate, gCause.after, kRestLate);
}

// True when this call armed it.
bool arm(const Cause &cause, uint32_t seconds, bool quiet = false) {
    switch (gRestart.poisoned(shuttingDown())) {
    case Act::Arm:
        gCause = cause;
        gDelay = seconds;
        __atomic_store_n(&gRestartArmed, 1, __ATOMIC_RELEASE);
        after(gRestartCall, seconds);
        if (!quiet) IOLog("BaldurGpu: restart in %u s\n", seconds);
        else if (gLateCall) after(gLateCall, kRestLate);
        return true;
    case Act::Leave:
        IOLog("BaldurGpu: no restart: the system is shutting down already\n");
        return false;
    default:
        return false;
    }
}

unsigned (*gHold)(int, char *);
int gHeld;

int hangTest(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int held = __atomic_load_n(&gHeld, __ATOMIC_RELAXED);
    int error = SYSCTL_OUT(req, &held, sizeof held), pid = 0;
    if (error || !req->newptr) return error;
    if (req->newlen != sizeof pid) return EINVAL;
    if ((error = SYSCTL_IN(req, &pid, sizeof pid))) return error;
    char name[20]{};
    const unsigned connections = pid > 0 ? gHold(pid, name) : 0;
    if (!connections) return ESRCH;   // no program of that number has the GPU open
    __atomic_fetch_add(&gHeld, 1, __ATOMIC_RELAXED);
    IOLog("BaldurGpu: baldur-gpu-hang-test: the next submission of %s (%d) never ends\n", name, pid);
    return 0;
}
SYSCTL_OID_MANUAL(_kern_baldur_gpu, OID_AUTO, hang, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, hangTest, "I",
                  "TEST: hang the next submission of the process with this number (baldur-gpu-hang-test=1)");

void poisonTest(thread_call_param_t, thread_call_param_t) {
    IOLog("BaldurGpu: baldur-gpu-poison-test: poisoning a healthy ring\n");
    gPoison();
}
} // namespace

// BaldurGpuPlatform.cpp's poison hook, after its report: any thread, possibly with the ring's locks held.
void baldurGpuWatchPoisoned() { (void)arm(kPoisoned, gRestart.seconds()); }

// The device was given up without a poisoning: thread context, after GpuDevice::lose().
void baldurGpuWatchLost() { (void)arm(kLost, gRestart.seconds()); }

// Before the recovery's first write to the hardware. False: no restart stands behind it (none asked for, one armed already,
// a shutdown under way), and the recovery does not begin.
bool baldurGpuWatchAhead() {
    const uint32_t seconds = gRestart.seconds();
    return seconds && arm(kRecovery, seconds < kRecoveryLeast ? kRecoveryLeast : seconds);
}

// The same before the GPU goes off or comes back in the dark (baldur-gpu-dark-off), without a line before kRestLate.
bool baldurGpuWatchRest() {
    const uint32_t seconds = gRestart.seconds();
    return seconds && arm(kRest, seconds < kRecoveryLeast ? kRecoveryLeast : seconds, true);
}

// The GPU runs again. False: too late, the restart has begun. The caller then asks the ring and the device again: what
// happened to them while the restart was armed told nobody.
static bool takenBack() {
    // The call first: from the state's change on, a poisoning in another thread may enter it again.
    if (!thread_call_cancel(gRestartCall)) return false;
    __atomic_store_n(&gRestartArmed, 0, __ATOMIC_RELEASE);
    return gRestart.recovered();
}
bool baldurGpuWatchRested() {
    if (gLateCall) thread_call_cancel(gLateCall);
    if (!takenBack()) return false;
    if (__atomic_exchange_n(&gLateSaid, false, __ATOMIC_ACQ_REL)) IOLog("BaldurGpu: no restart: the GPU's way off or back has ended after all\n");
    return true;
}
bool baldurGpuWatchBack() {
    if (!takenBack()) return false;
    IOLog("BaldurGpu: no restart: the GPU runs again\n");
    return true;
}

// baldur-gpu-restart. True: there is a restart to arm.
static bool takeArgument() {
    uint64_t given = 0;
    PE_parse_boot_argn("baldur-gpu-restart", &given, sizeof given);
    const auto wanted = BaldurGpuWatch::restartSeconds(given);
    if (wanted.refused) {
        IOLog("BaldurGpu: baldur-gpu-restart is not %u to %u seconds: no restart after a poisoned ring\n",
              BaldurGpuWatch::kRestartLeast, BaldurGpuWatch::kRestartMost);
    }
    if (wanted.value) {
        gRestartCall = thread_call_allocate(restart, nullptr);
        gLateCall = thread_call_allocate(late, nullptr);   // without it only the line is missing
        if (gRestartCall) {
            gRestartSeconds = int(wanted.value);
            gRestart.start(wanted.value);
            return true;
        }
        IOLog("BaldurGpu: no thread call: no restart after a poisoned ring\n");
    }
    return false;
}

static void addControls() {
    baldurGpuSysctls();
    sysctl_register_oid(&sysctl__kern_baldur_gpu_restart);
    sysctl_register_oid(&sysctl__kern_baldur_gpu_restart_armed);
    sysctl_register_oid(&sysctl__kern_baldur_gpu_restarting);
}

// Once, when the start is over without a published GPU: thread context, the firmware loader's, so the Data volume is there.
void baldurGpuWatchNone() {
    uint32_t trial = 0, before = 0;
    const bool can = takeArgument();
    addControls();
    if (!can) return;
    PE_parse_boot_argn("baldur-trial", &trial, sizeof trial);
    // Written down before the restart is armed: one that nobody counts could go on for ever.
    const bool counted = trial != 1 && baldurGpuTriesRead(&before) &&
                         (before >= BaldurGpuWatch::kNoneMost || baldurGpuTriesWrite(before + 1));
    if (const char *stays = BaldurGpuWatch::noneStays(trial == 1, before, counted))
        IOLog("BaldurGpu: no GPU this boot, and no restart for it: %s\n", stays);
    else (void)arm(kNone, gRestart.seconds());
}

// Once, after the GPU is published. The hook is there before the publish, so a ring that is poisoned by now has told it already, to no
// effect: that one is armed here. poison poisons the ring through its own path, for the test.
void baldurGpuWatchStart(bool (*poisoned)(), void (*poison)()) {
    uint64_t test = 0;
    uint32_t trial = 0, before = 0;
    if (takeArgument() && poisoned()) baldurGpuWatchPoisoned();
    // What cannot be read is written anew, for the next start without a GPU to count from.
    if (gRestart.seconds() && (!baldurGpuTriesRead(&before) || before)) (void)baldurGpuTriesWrite(0);
    PE_parse_boot_argn("baldur-gpu-poison-test", &test, sizeof test);
    PE_parse_boot_argn("baldur-trial", &trial, sizeof trial);
    const auto asked = BaldurGpuWatch::testSeconds(test, trial == 1);
    if (asked.refused) {
        IOLog("BaldurGpu: baldur-gpu-poison-test needs %u to %u seconds and baldur-trial=1: ignored\n",
              BaldurGpuWatch::kTestLeast, BaldurGpuWatch::kTestMost);
    }
    if (asked.value) {
        gPoison = poison;
        gPoisonCall = thread_call_allocate(poisonTest, nullptr);
        if (gPoisonCall) {
            after(gPoisonCall, asked.value);
            IOLog("BaldurGpu: baldur-gpu-poison-test: the ring is poisoned in %u s\n", asked.value);
        } else IOLog("BaldurGpu: no thread call: no poison test\n");
    }
    addControls();
}

// After baldurGpuWatchStart, from the same thread: baldur-gpu-hang-test=1. hold arms the process's next submission and names
// it (GpuLegacy::holdNext).
void baldurGpuHangTest(bool recover, unsigned (*hold)(int, char *)) {
    uint32_t on = 0, trial = 0;
    if (!PE_parse_boot_argn("baldur-gpu-hang-test", &on, sizeof on) || !on) return;
    PE_parse_boot_argn("baldur-trial", &trial, sizeof trial);
    const char *needs = on == 1 ? BaldurGpuWatch::hangTestNeeds(trial == 1, recover) : "the value 1";
    if (needs) {
        IOLog("BaldurGpu: baldur-gpu-hang-test needs %s: ignored\n", needs);
        return;
    }
    gHold = hold;
    sysctl_register_oid(&sysctl__kern_baldur_gpu_hang);
    IOLog("BaldurGpu: baldur-gpu-hang-test: kern.baldur_gpu.hang takes a process\n");
}
