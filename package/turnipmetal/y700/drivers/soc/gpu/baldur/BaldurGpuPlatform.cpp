// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840Handoff.h"
#include "A840Platform.h"
#include "A840Completion.h"
#include "A840CpStart.h"
#include "A830Clock.h"
#include "../GpuFrame.h"
#include "../VendorFirmware.h"
#include "A840TurnipAccelerator.h"
#include "GpuUserClient.h"
#include "board/Sm8750Gpu.h"
#include "A840ProbeReport.h"
#include "../../../common/include/Sm8750QmpLock.h"
#define SM8750_SCM_LOCK_KERNEL
#include "../../../common/include/Sm8750ScmLock.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>   // max_mem
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <stdarg.h>
#include "BaldurGpuCoherence.h"
#include "BaldurGpuCore.h"
#include "BaldurGpuPeers.h"
#include "BaldurGpuRing.h"
#include "BaldurGpuWatch.h"

extern "C" void opd2513_log_putc(char c) __attribute__((weak_import));
static void baldurPlatRawLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void baldurPlatRawLog(const char *fmt, ...) {
    if (!opd2513_log_putc) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    for (int index = 0; index < n && buf[index]; ++index) opd2513_log_putc(buf[index]);
    if (size_t(n) >= sizeof(buf)) opd2513_log_putc('\n');
}

// BaldurGpuWatch.cpp
void baldurGpuWatchStart(bool (*poisoned)(), void (*poison)());
void baldurGpuWatchNone();
void baldurGpuWatchPoisoned();
void baldurGpuWatchLost();
bool baldurGpuWatchAhead();
bool baldurGpuWatchBack();
bool baldurGpuWatchRest();
bool baldurGpuWatchRested();
void baldurGpuHangTest(bool recover, unsigned (*hold)(int, char *));
void baldurGpuTraceStart();   // BaldurGpuHooks.cpp

// BaldurGpuCoherence.cpp
IOReturn baldurGpuCoherence(GpuSpace &space, unsigned outputBits, BaldurGpuCoherenceEnv &env);
void baldurGpuCoherenceAfter(const char *what);

// BaldurGpuIdle.cpp
bool baldurGpuIdleEnter();
void baldurGpuIdlePlaced();

// The XNU provider of A840Platform for one staged session, run in steps by
// baldur-gpu-platform=N (absent: nothing here runs):
//   0  A840Handoff's evidence and the ownership tokens, nothing written
//   1  prepare: the AOSS link and the ACD message to the AOP
//   2  powerUp: the GPUCC CX sequence and the one GPU_INIT_REGS SCM call
//   3  launch: the GMU's SMMU bank, the DRV-2 vote, the GMU's IRQs, CM3
//   4  one GX interval that only reads kGxProbe (A840Controller::probeCore):
//      the cold CP/RBBM state hw_init will write, before anything writes it
//   5 to 9 were the CP start's steps on page tables of this driver's own (Y700.md steps 3 and 4, rounds 20 to 27); 10 does all
//      of them, and they are refused
//  10  instead of 4's probe, the CP start in that one interval, on
//      upstream's GPU context (A840GpuSpace: CB0 for the GPU streams):
//      A840CpStart with y38's full hw_init, the SQE and CP_ME_INIT, then
//      leaveSecure (a secure CP_MEM_WRITE, the ZAP (PAS 13) into
//      board.toml's zap region, CP_SET_SECURE_MODE 0, a non-secure one),
//      submitIb (one CP_MEM_WRITE from an indirect buffer, completed by the
//      upstream kernel timestamp), fill (the 2D engine fills a page through
//      the CCU in sysmem mode, and the CPU reads every word back) and a
//      readback of the configuration. The memory stays allocated for the
//      boot and the platform retains at stop: the SQE may still fetch
//      through CB0.
//  11  as 10: the context has the 512 GiB of upstream's core in either
//  12  11 with the interval held past its work, then the publish
//      (Y700.md step 4, P3b): upstream's GPU core (../Sm8750Gpu/core) on the CP's ring, and
//      NativeAdrenoGpu registered (GpuPublish). The ring's health
//      is "baldur-gpu-ring" on BaldurGpu from then on,
//      published or refused (BaldurGpuRing.h)
//  13  12, then machdep.baldur_gpu_probe (A840ProbeReport.h) for the
//      userland probe the loader runs after GpuPublished (Y700.md step 4,
//      P4a): its connection, BO, submission and readback, as records 105-119
// Each step needs the one before it and its own evidence; a refused step
// leaves the platform where A840Platform put it (stopped or retained).
//
// What this kernel holds instead of a Linux driver core:
//   - ownership: no other module of this collection maps the GPU, its
//     SMMU, GPUCC, the AOSS message RAM, the IPCC or the DRV-2, and this
//     kernel keeps off RPMh (sm8750-rpmh=0) (boards/baldur/modules.toml);
//     A840Handoff checks that the firmware left them unused.
//   - the DRV-2's completion IRQ (INTID 37): attached here, one handler per
//     INTID, so a second owner's attach fails (drivers/common/irq/
//     Sm8750Irq.h), then masked. A840Rsc polls. armcpu_spi_attach enables
//     the line, so the handler can run only between the two calls. The
//     line is level (TCS IRQ_STATUS & IRQ_ENABLE): only a DRV-2
//     transaction raises it, A840Handoff's Apps verdict found no status
//     left set, and nothing else in this collection sends one (it has no
//     camera, video, Wi-Fi or A830 driver; Dwc3's and Sm8750Bluetooth's
//     baldur builds vote through the kernel, which sm8750-rpmh=0 keeps off
//     RPMh, and which with sm8750-rpmh=1 on SM8850 only reads the DRV-2
//     unless sm8850-rpmh-w allows its transfers). A firing there is
//     another sender, a real conflict: it latches a fault. The kernel's
//     transfers under sm8850-rpmh-w are not one: they hold the DRV-2 lock
//     word while the line can be high, the attach below holds it too, and
//     from the mask on the line cannot fire (A840Platform::bandwidth waits
//     for the word as well). Not run on the tablet with a kernel transfer.
//   - GCC_APCS_CLOCK_BRANCH_ENA_VOTE: sm8750_gcc_vote_owner, the lock word
//     its read-modify-writes share (Sm8750Dwc3's SharedWords.cpp), held only
//     around each store of that word (A840CxIo::write, two in a session: the
//     GPLL0 divider vote taken and dropped), 50 ms at most to get it, as the
//     other drivers take it. Until round 126 it was held from the load to the
//     end of the session, which refused every later writer: Sm8750Wifi's
//     level 3 when its ladder starts after the GPU (round 126, "GCC vote lock
//     held by 0x41383430"), Sm8750Bluetooth's QUP2 vote the same way.
//   - the SCM channel: a mutex of this driver's and, inside it, the word
//     every driver's secure calls share (sm8750_scm_owner, Sm8750ScmLock.h:
//     BaldurAdsp's PAS calls take it too). The ZAP's PAS 13 sequence holds
//     the word across its three calls, as erhai's adreno830_board_scm_hold;
//     without wait/wake Sm8750Scm polls GET_WQ_CTX.
//   - bandwidth: A840Handoff::ceiling stands for every other APSS client.
// A fault latches: every lease reads as lost from then on, which A840Platform
// turns into stop or retain.
extern "C" {
IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
IOReturn armcpu_spi_set_enabled(uint32_t, bool);
extern volatile uint32_t sm8750_rpmh_drv2_owner;   // the DRV-2's transaction lock word (A840Platform.cpp, the kernel)
extern volatile uint32_t sm8750_qmp_owner;         // the AOSS QMP mailbox's (Sm8750QmpLock.h, the kernel)
extern volatile uint32_t sm8750_gcc_vote_owner;
extern uint64_t gPhysBase, gPhysSize;
bool arm_vm_outside_range(unsigned int index, uint64_t *base, uint64_t *end);
int proc_selfpid(void);
}

namespace {
// The parts of baldur-gpu-irq, baldur-gpu-active, baldur-gpu-recover and baldur-gpu-rings in force (BaldurGpuWatch.h parts()): the boot
// arguments' answer, once, before the first mapping; irq, recover and rings are taken back if the line is refused.
BaldurGpuWatch::Parts gParts;
A840Completion *completion;   // null: the ring's fences are polled, as without baldur-gpu-irq=1
GpuDevice gDevice;             // upstream's core; it lives for the boot, as everything it was started with
BaldurGpuBanks gBanks;

const char *errorNames(uint32_t bits) {
    const bool hang = bits & A8XX_RBBM_INT_0_HANG_DETECT, cp = bits & A8XX_RBBM_INT_0_CP_HW_ERROR;
    return hang && cp ? "hang detect and CP hardware error" : hang ? "hang detect" : cp ? "CP hardware error" : "none";
}

// The device is given up without a fault of the ring, thread context: to the programs the same end, and the same restart.
void lose(uint32_t reason) {
    if (completion) completion->stop();
    gDevice.lose();
    static uint32_t said;
    const uint32_t errors = completion ? completion->seen() : 0;
    if (!__atomic_exchange_n(&said, 1u, __ATOMIC_ACQ_REL)) {
        IOLog("BaldurGpu: device lost: reason %u, the interrupt's errors %#x (%s)\n", reason, errors, errorNames(errors));
        baldurPlatRawLog("[baldur-err] device lost reason=%u err=0x%x\n", reason, errors);
    }
    baldurGpuWatchLost();
}
} // namespace
BaldurGpuGate baldurGpuGate;

bool baldurGpuIdleHang();
namespace {
// The hang hook, interrupt context. The line is there before the worker (publishGpu, then cpStart): an error in between waits
// for errorsJudged() to hand it over.
bool workerSettled;   // atomic
bool hangTold() {
    if (baldurGpuIdleHang()) return true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   // after the completion's hang bit, as errorsJudged() reads them
    return !__atomic_load_n(&workerSettled, __ATOMIC_SEQ_CST);
}

// Once, when it is known whether a worker judges the errors (watched). Without one an error is a loss, also an earlier one.
void errorsJudged(bool watched) {
    __atomic_store_n(&workerSettled, true, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!completion->hangPending()) return;
    if (watched) (void)baldurGpuIdleHang();
    else lose(A830ReasonHang);
}
} // namespace
IOReturn A840Completion::bind(A840Platform &p, A830Rings &rings) {
    const auto *regs = p.maps_.registers();
    if (!regs || !p.cpHeld()) return kIOReturnNotReady;
    const Hooks hooks{&p, [](void *owner) {
        auto &platform = *static_cast<A840Platform *>(owner);
        return platform.state() == A840Platform::State::Running &&
               platform.held(A840Controller::Arena::Gpu) && platform.healthy();
    }, [] { gDevice.completed(); }, [] { gDevice.retired(); }, lose, hangTold};
    return start(*regs, hooks, rings, a830IrqArmCpu(), BaldurGpuBoard::gpuIrq);
}

namespace {
using Area = A840Mappings::Area;
constexpr uint32_t kGccTag = 0x41383430; // A840
// What the tablet's Linux (y38) asks of ebi and of qns_llcc with the display on and nothing running, read from
// /sys/kernel/debug/interconnect/interconnect_summary on 2026-12-18: averages 3728793 (the display) + 1000000 (USB)
// kBps, and the drivers' largest peak 2500000 (USB; PCIe 1969000, the display 800000). Its two bandwidth monitors
// (310b3400.pmu, 310b7400.pmu) add peaks that follow the traffic, up to 16896000 while a shell ran; nothing here
// measures traffic, so the GPU's low row stands for "nothing running" (BaldurGpuIdle.cpp, baldur-gpu-idle-host=1).
constexpr uint32_t kIdleAvgKbps = 4728793, kIdlePeakKbps = 2500000;
// The same with the display's engines stopped (baldur-gpu-dark-bw=1). Linux takes the display out entirely: DPU
// runtime suspend sets its paths to 0/0 (dpu_kms.c:1476-1488), MDSS disable its own (msm_mdss.c:295-305). What stays:
//   - USB, 240000 avg and 700000 peak: Linux 6.12 dwc3-qcom.c:48-49,264-269 votes these for a controller whose
//     maximum speed is high speed, which this one is (Sm8750Dwc3 Dwc3Gadget.h:181 DCFG_SPEED_HS). The 1000000 and
//     2500000 above are its SuperSpeed pair, taken because abl.dts names no maximum-speed for usb@a600000; 2500000 is
//     what holds the DDR at 1353 MHz (MC0 y 1886 over 547 MHz's 1651).
//   - the CPUs' bandwidth monitors at rest, 2188000 peak (kaanapali.dtsi:7441-7445 cpu_bwmon_opp_table opp-0,
//     547 MHz), the largest; PCIe's peak 1969000 with no average (6.12 pcie-qcom.c:1485-1487) falls under it.
//     BaldurCpu's busy answer takes the vote to the ceiling, as the monitors' higher rows would.
constexpr uint32_t kDarkAvgKbps = 240000, kDarkPeakKbps = 2188000;
// Both without the USB controller, while it rests (baldur-usb-rest with baldur-gpu-usb-bw). Its averages go; what the peaks
// become is the largest of the rest.
//   dark    1 takes USB's 240000 out. The peak is the monitors', as before, so the DDR stays where it is
//   lit     only with 2: the display's average alone, and for USB's SuperSpeed peak the monitors' 2188000, which puts the DDR
//           at 547 MHz with the display scanning. Linux's words with its controller suspended have no other peak (votes-usb-asleep of
//           2026-12-24: MC0 y 1486 asleep, the PCIe's), but its monitors raise it with the traffic and nothing here does but
//           BaldurCpu's busy answer
constexpr uint32_t kIdleNoUsbAvgKbps = kIdleAvgKbps - 1000000, kDarkNoUsbAvgKbps = 1;
// baldur-gpu-need=1: the full vote while the GPU or the video core works and neither the CPUs, the camera nor a monitor want more. The
// ceiling holds the DDR at 5333 MHz whoever asked; with it a film cost 1.0 to 1.4 W more (T64P, 24 Dec 2026, backlight 1609: HEVC 4K60
// 6.02 W against 4.65, H.264 1080p30 5.20 against 4.15, no underrun either way). The peak is the second row of Linux's
// cpu_bwmon_opp_table (kaanapali.dtsi), 1353 MHz; the GMU's own vote for its row comes on top (461 MHz: 1555, 826 MHz: 4224). The
// averages are the lit idle demand's and as much again for a film's frames written and read; at this peak they decide nothing.
constexpr uint32_t kWorkAvgKbps = 2 * kIdleAvgKbps, kWorkPeakKbps = 5414400;
bool gUsbRests;     // Sm8750Dwc3's word
bool gWorkOthers;   // the full vote is kWork*, not the ceiling
bool gIdleOthers;   // icc.others answers the idle demand, not the ceiling
bool gDarkOthers;   // and the display's engines are stopped: the idle demand without the display
// The secure calls' word, sm8750_scm_owner (Sm8750ScmLock.h; on this board Sm8750Dwc3's SharedWords.cpp defines it): the
// DSP's owner makes its PAS calls under the same word, so the two never meet in the secure world. It nests.
SM8750_SCM_KERNEL_LOCK(gScmShared, kGccTag, "BaldurGpu");

struct Handoff {
    unsigned level = 0;
    uint32_t verdict = 0;
    bool gcc = false, spi = false, ceiling = false, frozen = false;
    uint32_t fault = 0;
    IOLock *scm = nullptr;
    A840IccClients others{}, idle{}, dark{};   // the ceiling, y38's idle demand when floor, kDark* when darkFloor
    bool floor = false, darkFloor = false;
    A840IccClients idleNoUsb{}, darkNoUsb{};   // baldur-gpu-usb-bw: 1 the second, 2 both
    bool idleUsb = false, darkUsb = false;
    A840IccClients work{};   // kWork* when workFloor
    bool workFloor = false;
    A840Translation::Route route{};

    bool failed() const { return __atomic_load_n(&fault, __ATOMIC_ACQUIRE) != 0; }
    bool has(uint32_t v) const { return (verdict & v) == v; }
};
Handoff gHandoff;
// One staged session per boot. A840Platform keeps the provider's context
// pointers for its whole life, and a retained session is never freed.
bool gUsed;

struct DeviceRead {
    bool read(uint32_t pa, uint32_t &value) {
        IODeviceMemory *memory = IODeviceMemory::withRange(pa & ~4095u, 4096);
        if (!memory) return false;
        IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
        memory->release();
        if (!map) return false;
        const auto va = map->getVirtualAddress();
        if (va) {
            value = *reinterpret_cast<volatile uint32_t *>(va + (pa & 4095));
            __builtin_arm_dsb(0xf);
        }
        map->release();
        return va != 0;
    }
};

// Primary interrupt context. Mask the line again; nothing else to do.
void drv2Irq(void *context) {
    auto &h = *static_cast<Handoff *>(context);
    __atomic_store_n(&h.fault, 1u, __ATOMIC_RELEASE);
    (void)armcpu_spi_set_enabled(BaldurGpuBoard::appsRscIrq, false);
}

bool viewsHeld(void *context, Area area) {
    const auto &h = *static_cast<Handoff *>(context);
    if (h.failed()) return false;
    switch (area) {
    case Area::Mailbox: return h.level >= 1 && h.has(A840Handoff::Mailbox);
    case Area::Clocks: return h.level >= 2 && h.gcc && h.has(A840Handoff::Cold);
    case Area::Registers:
    case Area::Smmu: return h.level >= 3 && h.gcc && h.has(A840Handoff::Cold);
    case Area::Apps: return h.level >= 3 && h.spi && h.has(A840Handoff::Apps);
    default: return false; // the command DB is the catalog's own lease
    }
}

bool same(const A840Translation::Route &a, const A840Translation::Route &b) {
    for (unsigned i = 0; i < 3; ++i) if (a.slot[i] != b.slot[i]) return false;
    for (unsigned i = 0; i < 2; ++i) if (a.bank[i] != b.bank[i] || a.irq[i] != b.irq[i]) return false;
    return a.reservedSlots == b.reservedSlots && a.reservedBanks == b.reservedBanks && a.asid == b.asid &&
           a.actlr == b.actlr && a.ram.base == b.ram.base && a.ram.bytes == b.ram.bytes;
}

uint64_t nowUs(void *) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

void sleepUs(void *, uint32_t us) {
    if (us < 1000) IODelay(us);
    else IOSleep((us + 999) / 1000);
}

A840Platform::Provider provider(Handoff &h) {
    A840Platform::Provider p{};
    p.views = {&h, viewsHeld};
    p.faulted = [](void *c) { return static_cast<Handoff *>(c)->failed(); };
    p.smmu.owner = &h;
    p.smmu.held = [](void *c, const A840Translation::Route &route) {
        const auto &h = *static_cast<Handoff *>(c);
        return !h.failed() && h.level >= 3 && h.gcc && same(route, h.route);
    };
    // The GMU's stream is the only one routed; the platform stops it.
    p.smmu.quiet = [](void *c) { return !static_cast<Handoff *>(c)->failed(); };
    p.clocks.context = &h;
    p.clocks.held = [](void *c) {
        const auto &h = *static_cast<Handoff *>(c);
        return !h.failed() && h.level >= 2 && h.gcc;
    };
    p.clocks.delay = [](void *c, uint32_t us) {
        if (static_cast<Handoff *>(c)->failed()) return false;
        // Register settles (up to 500 us) spin. A millisecond or more is A840Platform::transact waiting for the
        // DRV-2 word, in thread context and before its transaction: that one sleeps, up to 200 times.
        if (us < 1000) IODelay(us);
        else IOSleep((us + 999) / 1000);
        return true;
    };
    // ErhaiTouch's protocol, as Sm8750WcnRails.h has it: 10 us steps, 50 ms at most. The other holders keep the
    // word for one read-modify-write.
    p.clocks.shared = [](void *, bool take) {
        uint32_t expected = kGccTag;
        if (!take) {
            return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, false, __ATOMIC_RELEASE,
                                               __ATOMIC_RELAXED);
        }
        for (unsigned step = 0; step <= 5000; ++step) {
            expected = 0;
            if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kGccTag, false, __ATOMIC_ACQUIRE,
                                            __ATOMIC_RELAXED)) return true;
            IODelay(10);
        }
        IOLog("BaldurGpu: GCC vote lock held by %#x for 50 ms: the vote word is left alone\n", expected);
        return false;
    };
    p.scm.cookie = &h;
    p.scm.smc = Sm8750ScmSmcInstruction;
    p.scm.now_us = nowUs;
    p.scm.sleep_us = sleepUs;
    p.scm.lock = [](void *c) {
        IOLockLock(static_cast<Handoff *>(c)->scm);
        sm8750_scm_kernel_take(&gScmShared);
    };
    p.scm.unlock = [](void *c) {
        sm8750_scm_kernel_give(&gScmShared);
        IOLockUnlock(static_cast<Handoff *>(c)->scm);
    };
    p.scmHeld = [](void *c) {
        const auto &h = *static_cast<Handoff *>(c);
        return !h.failed() && h.level >= 2;
    };
    p.icc.owner = &h;
    p.icc.held = [](void *c, uint32_t interrupt) {
        const auto &h = *static_cast<Handoff *>(c);
        return !h.failed() && h.level >= 3 && h.spi && interrupt == BaldurGpuBoard::appsRscIrq;
    };
    p.icc.others = [](void *c, A840IccClients &out) {
        const auto &h = *static_cast<Handoff *>(c);
        if (!h.ceiling || h.frozen) return false;
        if (!gIdleOthers || !h.floor) out = gWorkOthers && h.workFloor ? h.work : h.others;
        else if (gDarkOthers && h.darkFloor) out = gUsbRests && h.darkUsb ? h.darkNoUsb : h.dark;
        else out = gUsbRests && h.idleUsb ? h.idleNoUsb : h.idle;
        return true;
    };
    p.icc.publish = [](void *c, const A840HostBandwidth *, bool uncertain) {
        // The ceiling stays whether the GPU's client is there or not; only
        // an uncertain transaction changes what this provider allows.
        if (uncertain) static_cast<Handoff *>(c)->frozen = true;
    };
    return p;
}

// XNU's memory: its window and the DRAM it adopted outside it.
bool ram(uint64_t &base, uint64_t &bytes) {
    uint64_t lo = gPhysBase, hi = gPhysBase + gPhysSize, b = 0, e = 0;
    if (!gPhysSize || hi < lo) return false;
    for (unsigned i = 0; arm_vm_outside_range(i, &b, &e); ++i) {
        if (b >= e) continue;
        if (b < lo) lo = b;
        if (e > hi) hi = e;
    }
    base = lo & ~uint64_t(4095);
    bytes = ((hi + 4095) & ~uint64_t(4095)) - base;
    return true;
}

uint32_t diagnose(const A840Platform &p) {
    return uint32_t(p.state()) | uint32_t(p.boot().stage()) << 8 | uint32_t(p.translation().state()) << 16 |
           uint32_t(p.boot().hfiStep()) << 24;
}
// CB0's ASID for upstream's context (level 10): upstream refuses 0
// (NativeAdrenoSmmuContext.cpp:15) and the GMU's CB1 has 1 (A840Handoff::
// route); A840Translation refuses the GMU's.
constexpr unsigned kContextAsid = 2;

// Level 13's report (A840ProbeReport.h). DEV ONLY: registered once, after a
// publish, never unregistered (the PREP writer outlives it: BaldurGpu is
// never unloaded). A read returns the records taken; a write needs root
// (no CTLFLAG_ANYBODY) and exactly one Record. Only the probe writes, one
// record at a time, so the count needs no lock beyond being atomic.
void (*gProbeNote)(uint32_t, uint32_t, uint32_t);
uint32_t gProbeTaken;
struct sysctl_oid gProbeOid{};

int probeReport(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    uint32_t taken = __atomic_load_n(&gProbeTaken, __ATOMIC_RELAXED);
    int err = SYSCTL_OUT(req, &taken, sizeof taken);
    if (err || !req->newptr) return err;
    A840ProbeReport::Record r{};
    if (req->newlen != sizeof r) return EINVAL;
    if ((err = SYSCTL_IN(req, &r, sizeof r))) return err;
    taken = __atomic_fetch_add(&gProbeTaken, 1, __ATOMIC_RELAXED);
    if (!A840ProbeReport::accepts(r.step, taken)) return EINVAL;
    gProbeNote(r.step, r.value, r.detail);
    return 0;
}

void registerProbeReport(void (*note)(uint32_t, uint32_t, uint32_t)) {
    gProbeNote = note;
    gProbeOid.oid_parent = &sysctl__machdep_children;
    gProbeOid.oid_number = OID_AUTO;
    gProbeOid.oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gProbeOid.oid_name = "baldur_gpu_probe";
    gProbeOid.oid_handler = probeReport;
    gProbeOid.oid_fmt = "IU";
    gProbeOid.oid_descr = "DEV ONLY (baldur-gpu-platform=13): baldur-gpu-probe's {step, value, detail} as a PREP record";
    gProbeOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gProbeOid);
}

// The ring's watch, for "baldur-gpu-ring" and the console's report of a poisoning (BaldurGpuRing.h): set once, by
// publishGpu before its handoff and publish, and kept with its objects for the boot. found is ringFailed's.
struct RingWatch {
    A830Rings *rings;
    A840Platform *platform;
    A840CpStart *start;
    volatile uint64_t *clock;   // where the CP writes its counter for a830PairClocks
    uint64_t clockIova;
    const GpuSpace *space;
    BaldurGpuRing::Found found;
    uint32_t stalls;
};
RingWatch gRing;
bool gRingPublished;
static_assert(uint32_t(A840Platform::State::Running) == 9 && uint32_t(A840Platform::State::Retain) == 13,
              "BaldurGpuRing.h names these two values of platform-state");

BaldurGpuRing::Platform ringPlatform() {
    const A840Platform &p = *gRing.platform;
    return {uint32_t(p.state()), p.faultSources(), p.irq().aoStatus(), p.irq().fenceStatus(), p.irq().hfiStatus(),
            p.controllerFailed()};
}

unsigned ringItems(BaldurGpuRing::Item (&items)[BaldurGpuRing::kItems]) {
    return BaldurGpuRing::items(*gRing.rings, GpuStarted() != nullptr, gDevice.lost(), gRing.space->dead(),
                                __atomic_load_n(&gRing.stalls, __ATOMIC_RELAXED), ringPlatform(),
                                nowUs(nullptr) / 1000, gRing.found, items);
}

// GpuServices::ring_failed, in the thread whose submission or completion met it, no lock held, or the poison test: the device is
// given up, once.
void ringFailed(const char *reason) {
    static uint32_t told;
    if (__atomic_exchange_n(&told, 1u, __ATOMIC_ACQ_REL)) return;
    const auto &ring = (*gRing.rings)[gRing.rings->current()];
    const volatile uint32_t *memptrs = ring.memptrs();
    gRing.found = {reason, nowUs(nullptr) / 1000, proc_selfpid(), uint32_t(gRing.platform->state()),
                   gRing.platform->faultSources(), ring.lastSubmitted(), memptrs[A830_MEMPTRS_FENCE / 4],
                   memptrs[A830_MEMPTRS_RPTR / 4], ring.writeIndex()};
    if (completion) completion->stop();
    // Off this thread's stack, which a submission has already used.
    static BaldurGpuRing::Item items[BaldurGpuRing::kItems];
    static char line[BaldurGpuRing::kLineMax + 1];
    BaldurGpuRing::report(items, ringItems(items), line, [](void *, const char *text) {
        IOLog("%s\n", text);
        baldurPlatRawLog("[baldur-err] %s\n", text);
    }, nullptr);
    gDevice.lose();
    baldurGpuWatchPoisoned();
}

// OSSerializer: the dictionary as it is when the registry is read. A value it cannot make or cannot put fails the
// read: no dictionary goes out with a key missing.
bool serializeRing(void *, void *, OSSerialize *serializer) {
    BaldurGpuRing::Item items[BaldurGpuRing::kItems];
    const unsigned count = ringItems(items);
    OSDictionary *d = OSDictionary::withCapacity(count);
    if (!d) return false;
    bool ok = true;
    for (unsigned i = 0; ok && i < count; ++i) {
        if (items[i].text) {
            OSString *s = OSString::withCString(items[i].text);
            ok = s && d->setObject(items[i].key, s);
            if (s) s->release();
        } else {
            OSNumber *v = OSNumber::withNumber(items[i].number, 64);
            ok = v && d->setObject(items[i].key, v);
            if (v) v->release();
        }
    }
    if (completion) {
        auto add = [&](const char *key, uint64_t value) {
            OSNumber *v = OSNumber::withNumber(value, 64);
            ok = ok && v && d->setObject(key, v);
            if (v) v->release();
        };
        add("irq-enabled", completion->enabled());
        add("irq-entries", completion->entries());
        add("irq-fences", completion->signals());
        add("irq-errors", completion->seen());
        add("irq-alarms", completion->alarms());
        add("fence-repairs", completion->repairs());
        add("irq-restores", completion->restores());
    }
    ok = ok && d->serialize(serializer);
    d->release();
    return ok;
}

// The GPU's counter against the CPU's, with the ring idle and nobody else on it: before the publish, and after every start of the
// CP (baldurGpuRestartCp).
IOReturn pairClocks(A830ClockPair &pair) {
    const IOReturn rc = a830PairClocks((*gRing.rings)[A830Rings::High], gRing.clock, gRing.clockIova, GpuNsToAbs(10000000), GpuNow, &pair);
    if (rc) IOLog("BaldurGpu: the GPU's clock was not read (%#x)\n", rc);
    return rc;
}

// BaldurGpuPeers.h's M.
struct Machine {
    static GpuDevice &device() { return gDevice; }
    static A830Rings &rings() { return *gRing.rings; }
    static BaldurGpuGate &gate() { return baldurGpuGate; }
    static BaldurGpuBanks &banks() { return gBanks; }
    static A840Platform &platform() { return *gRing.platform; }
    static A840Completion *line() { return completion; }
    static bool enter() { return baldurGpuIdleEnter(); }
    static void placed() { baldurGpuIdlePlaced(); }
    static void ringFailed() { ::ringFailed(BaldurGpuRing::kRing); }
    static void lose(uint32_t reason) { ::lose(reason); }
    static void lost() { baldurGpuWatchLost(); }
    static void spaceGone() {
        IOLog("BaldurGpu: the GPU's address space has given itself up, a TLB flush or a page table went wrong: no job runs any more\n");
        baldurPlatRawLog("[baldur-err] address space gone\n");
        ::lose(A830ReasonSmmuFault);
    }
    static bool ahead() { return baldurGpuWatchAhead(); }
    static bool back() { return baldurGpuWatchBack(); }
    static bool rest() { return baldurGpuWatchRest(); }
    static bool rested() { return baldurGpuWatchRested(); }
    static bool oneMore() {
        static BaldurGpuWatch::Attempts attempts;
        return attempts.take(::nowUs(nullptr) / 1000);
    }
    static bool startCp() {
        return platform().restartCp([](void *, const A840Controller::CpIo &, const A830CpSmmu &, Sm8750Scm *scm) {
            return gRing.start->restart(scm) == kIOReturnSuccess;
        }, nullptr);
    }
    static IOReturn pairClocks(A830ClockPair &pair) { return ::pairClocks(pair); }
    static void launchBandwidth() { gIdleOthers = false; }
    static bool parkable() {
        uint32_t differs = 0;
        if (platform().parkable(differs)) return true;
        static bool said;
        if (!said) IOLog("BaldurGpu: dark: the GPU stays on: its SMMU bank is not as it was programmed (registers %#x)\n", differs);
        said = true;
        return false;
    }
    static bool slept() { return platform().slumbered() == A840Slumber::Step::Asleep; }
    static void times(BaldurGpuRestReport &r) {
        const auto &us = platform().powerOnUs();
        r.us[0] = us.cx;
        r.us[1] = us.smmu;
        r.us[2] = us.gmu;
        r.kept[0] = platform().kept().before;
        r.kept[1] = platform().kept().after;
    }
    static void diagnose(BaldurGpuRestReport &r, bool down) {
        r.diagnosis = ::diagnose(platform());
        if (!down) return;
        r.slumber = uint32_t(platform().slumbered());
        r.halt = uint32_t(platform().halted().step);
    }
    static uint64_t nowUs() { return ::nowUs(nullptr); }
    static void sleepMs(unsigned ms) { IOSleep(ms); }
    static void log(const char *line) {
        IOLog("BaldurGpu: %s\n", line);
        if (strncmp(line, "recovery:", 9) == 0) baldurPlatRawLog("[baldur-recovery] %s\n", line);
    }
};

// machdep.sm8750_gpu_memory, as erhai's Sm8750Gpu has it: what the GPU holds, for whom, and how long its calls take.
int readMemory(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    constexpr size_t most = 16384;
    if (req->newptr) return EPERM;
    char *text = IONewData(char, most);
    if (!text) return ENOMEM;
    const int error = SYSCTL_OUT(req, text, gDevice.describe(text, most) + 1);
    IODeleteData(text, char, most);
    return error;
}
struct sysctl_oid gMemoryOid{};
void registerMemory() {
    gMemoryOid.oid_parent = &sysctl__machdep_children;
    gMemoryOid.oid_number = OID_AUTO;
    gMemoryOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gMemoryOid.oid_name = "sm8750_gpu_memory";
    gMemoryOid.oid_handler = readMemory;
    gMemoryOid.oid_fmt = "A";
    gMemoryOid.oid_descr = "What the GPU holds wired, for whom, and how long its calls take";
    gMemoryOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gMemoryOid);
}

// Of the budget (sm8750_a830_memory_default, the RAM's three quarters) what only the render server may take, as erhai's.
constexpr uint64_t kRenderReserve = uint64_t(1536) << 20;

} // namespace

namespace {

// Level 12's publish, after upstream's stageMetal (Adreno830Start.cpp) and Sm8750GpuPublished.cpp.
// The info's UBWC fields describe the encoder A840CpStart programmed (board.toml's ubwc_version, ubwc_flags and
// highest_bank_bit) through A840CpStart::deviceUbwc. The OPD runtime accelerator is the sole GpuStart owner in this
// static route: it creates the AGXAccelerator service and keeps the space, the ring and the device for the boot;
// nothing here is ever freed. Records 103, 104.
IOReturn publishGpu(A840Platform &platform, A840GpuSpace &space, A840CpStart &start, unsigned &step) {
    namespace B = BaldurGpuBoard;
    baldurPlatRawLog("[baldur-pub] start\n");
    step = 1;
    if (!platform.cpHeld() || platform.state() != A840Platform::State::Running) return kIOReturnNotReady;
    auto &gpu = space.gpu();
    const auto pages = space.pages();
    const auto target = pages[A840CpPages::Target], blit = pages[A840CpPages::Blit], scratch = pages[A840CpPages::Scratch];
    if (!target.cpu || !blit.cpu || !scratch.cpu || !gBanks.init()) return kIOReturnNoMemory;
    GpuInfo info{};
    info.chip_id = B::gpuChipId;
    info.flags = GpuInfoCached;
    info.gmem_base = A830_GMEM_BASE;
    info.gmem_bytes = B::gmemBytes;
    info.uche_trap_base = A830_UCHE_TRAP_ADDR;
    info.highest_bank_bit = B::highestBankBit;
    constexpr A840CpStart::DeviceUbwc ubwc = A840CpStart::deviceUbwc(B::ubwcVersion, B::ubwcFlags);
    info.ubwc_swizzle = ubwc.swizzle;
    info.macrotile_mode = ubwc.macrotile;
    info.ubwc_version = ubwc.major;
    info.cores = 6;
    info.max_bo_bytes = GpuMemoryMaxBytes;
    info.budget_bytes = uint64_t(sm8750_a830_memory_default(max_mem)) << 20;
    // baldurGpuRing() hangs the ring's state on the loader service whatever becomes of the steps below; its published says which.
    constexpr size_t clockAt = A840CpPages::page - sizeof(uint64_t);   // past what the start used
    gRing = {&start.rings(), &platform, &start,
             reinterpret_cast<volatile uint64_t *>(reinterpret_cast<volatile uint8_t *>(scratch.cpu) + clockAt),
             scratch.iova + clockAt, &gpu.space(), {}, 0};
    step = 2;
    // Past the pass of A840CpStart::fill, whose buffer the page was: the coherence checks' indirect buffer, then the hang test's
    // with the word that nothing writes.
    constexpr unsigned at = A840CpPages::page / 8, hold = at + BaldurGpuCoherence::kIbWords, zero = hold + 16;
    static_assert(A840CpStart::streamWords + A840CpStart::crumbWords * (A840CpStart::maxPackets + 1) <= at &&
                  zero < A840CpPages::page / 4);
    struct Start { NativeAdrenoRing &ring; A840Platform &platform; } on{start.ring(), platform};
    BaldurGpuCoherenceEnv env{target.cpu, target.iova, blit.cpu + at, blit.iova + 4 * at, B::ccuSysmem, &on,
        [](void *p, const uint32_t *words, size_t count) -> IOReturn {
            auto &ring = static_cast<Start *>(p)->ring;
            uint32_t fence = 0;
            if (const IOReturn sent = ring.submit(words, count, &fence)) return sent;
            const uint64_t began = nowUs(nullptr);
            while (int32_t(__atomic_load_n(&ring.memptrs()[A830_MEMPTRS_FENCE / 4], __ATOMIC_ACQUIRE) - fence) < 0) {
                if (nowUs(nullptr) - began >= A830_T_CP_IDLE_US) return kIOReturnTimeout;
                IODelay(10);
            }
            return kIOReturnSuccess;
        },
        [](void *p, uint64_t &far) { return static_cast<Start *>(p)->platform.takeGpuFault(far); },
        kIOReturnSuccess};
    IOReturn rc = baldurGpuCoherence(gpu.space(), gpu.outputBits(), env);
    baldurGpuCoherenceAfter(rc ? "none this boot" : "published");
    if (rc) {
        IOLog("BaldurGpu: no GPU this boot: its caches and the CPUs' do not agree (%#x)\n", rc);
        baldurPlatRawLog("[baldur-pub] coherence fail rc=0x%x\n", unsigned(rc));
        return rc;
    }
    A830ClockPair clocks{};
    const bool paired = !pairClocks(clocks);
    // The restore page, startup submissions and all GX readbacks are
    // complete. Drop OOB before any client can reach the ring.
    if (gParts.irq) {
        // Refused (the kernel has no slot for the line, or it is not the level line asked for): the ring stays polled, as
        // without the argument. The object stays too, a handler may still name it.
        auto *line = new A840Completion;
        const IOReturn attached = line ? line->bind(platform, start.rings()) : kIOReturnNoMemory;
        if (!attached) completion = line;
        else {
            IOLog("BaldurGpu: the completion interrupt was refused (%#x): fences are polled%s\n", attached,
                  gParts.recover ? ", no recovery from a hang" : "");
            gParts.irq = gParts.recover = false;
            if (start.rings().count() > 1) IOLog("BaldurGpu: one ring: nothing would tell that the CP has changed to the other\n");
            start.rings().keepOne();
        }
    }
    if (!platform.handoff()) {
        baldurPlatRawLog("[baldur-pub] handoff fail\n");
        return kIOReturnIOError;
    }
    step = 3;
    gpu.setPower(gBanks.power());
    GpuDeviceConfig config{};
    config.rings = &start.rings();
    config.space = &gpu.space();
    config.power = baldurGpuPower<Machine>();
    config.info = info;
    config.output_bits = gpu.outputBits();
    config.render_reserve = kRenderReserve;
    rc = a840::A840TurnipAcceleratorPublish(&gDevice, config);
    baldurPlatRawLog("[baldur-pub] accel publish rc=0x%x\n", unsigned(rc));
    if (rc) {
        IOLog("BaldurGpu: OPD accelerator publish failed (%#x)\n", rc);
        if (completion) completion->stop();
        return rc;
    }
    if (paired) gDevice.setClock(clocks.gpu, clocks.cpu);
    registerMemory();
    step = 4;
    __atomic_store_n(&gRingPublished, true, __ATOMIC_RELEASE);
    baldurPlatRawLog("[baldur-pub] ok\n");
    return kIOReturnSuccess;
}

// Levels 10 to 12. Every object stays allocated for the boot once built:
// the translation holds the memory from the attach on. Upstream's GPU
// context (A840GpuSpace) has no teardown; its space is never freed.
// A830Zap's kernel memory keeps its
// metadata page after a failed PAS call (TZ may still hold it) and never
// maps the region outside the call.
} // namespace

// The core's side of the worker (BaldurGpuIdle.cpp), after the publish.
bool baldurGpuFences(uint32_t *submitted, uint32_t *retired) {
    // The completion first: work that is submitted in between is then outstanding, not completed before its time. A switch between the
    // rings is work too, on the side of what was submitted: when one begins beside a job that hangs, nothing has completed by that.
    *retired = gRing.rings->completed();
    *submitted = gRing.rings->submitted() + gRing.rings->switching();
    return !gDevice.lost();
}
void baldurGpuDrive() { gDevice.retired(); }
void baldurGpuTick() { baldurGpuHousekeep<Machine>(); }        // its lock not held
void baldurGpuCheckSpace() { baldurGpuWatchSpace<Machine>(); }   // the same
// Published before the worker is armed. A latched firmware fault can itself
// make canRecover() false, without invalidating the requested loss handling.
static bool watchFirmware;
void baldurGpuCheckCompletion() {
    if (__atomic_load_n(&watchFirmware, __ATOMIC_ACQUIRE)) {
        const auto &irq = gRing.platform->irq();
        completion->checkFirmware(irq.aoStatus(), irq.hfiStatus());
    }
    completion->check();
}
// BaldurGpu.cpp, after the steps below ran: the live "baldur-gpu-ring" on the service once publishGpu has set the
// watch, published or refused.
void baldurGpuRing(IOService *service) {
    if (!gRing.rings) return;
    if (OSSerializer *live = OSSerializer::forTarget(&gRing, serializeRing)) {
        service->setProperty("baldur-gpu-ring", live);
        live->release();
    }
}
// BaldurGpuIdle.cpp's call, after the publish, no lock held: work is outstanding and nothing completed for so many
// seconds. A poisoned ring has said what happened (ringFailed).
void baldurGpuStalled(uint32_t seconds) {
    if (baldurGpuRingsFailed<Machine>()) return;
    const uint32_t stalls = __atomic_add_fetch(&gRing.stalls, 1, __ATOMIC_RELAXED);
    char line[BaldurGpuRing::kLineMax + 1];
    BaldurGpuRing::stall(*gRing.rings, seconds, stalls, ringPlatform(), line);
    IOLog("%s\n", line);
}

bool baldurGpuFaultMatches(uint32_t retired) { return completion->hangCurrent(retired); }

uint32_t baldurGpuHead() {
    const A830Rings &rings = *gRing.rings;
    return __atomic_load_n(&rings[rings.current()].memptrs()[A830_MEMPTRS_RPTR / 4], __ATOMIC_ACQUIRE);
}

// The display reporter runs independently of the GPU worker. Only sample shared
// memory and software counters here, even if the GPU is asleep or wedged.
extern "C" void baldur_gpu_log_progress(unsigned elapsedSeconds) {
    if (!__atomic_load_n(&gRingPublished, __ATOMIC_ACQUIRE)) return;
    uint32_t submitted = 0, retired = 0;
    const bool available = baldurGpuFences(&submitted, &retired);
    baldurPlatRawLog("[baldur-progress] t=%us ms=%llu submitted=%u retired=%u head=%u lost=%u "
                     "irq=%u entries=%llu signals=%u errors=0x%x stalls=%u\n",
                     elapsedSeconds, static_cast<unsigned long long>(nowUs(nullptr) / 1000),
                     submitted, retired, baldurGpuHead(), available ? 0u : 1u, completion ? 1u : 0u,
                     completion ? static_cast<unsigned long long>(completion->entries()) : 0ULL,
                     completion ? completion->signals() : 0u, completion ? completion->seen() : 0u,
                     __atomic_load_n(&gRing.stalls, __ATOMIC_RELAXED));
}

// BaldurGpuIdle's call, its lock held: the interrupt named an error and the work completed all the same. The line is
// opened again, some times; one that keeps naming errors stays masked, and the waits poll.
void baldurGpuErrorPassed() {
    constexpr unsigned kReopen = 8;
    static unsigned passed;
    if (!completion->hangPending()) return;
    const uint32_t bits = completion->errors();
    const bool open = completion->forgive(++passed <= kReopen);
    IOLog("BaldurGpu: the interrupt named an error (%#x, %s) and the work went on, time %u: the line is %s\n", bits,
          errorNames(bits), passed, open ? "open again" : "left masked");
}

namespace {
uint32_t completedFence() { return baldurGpuCompleted<Machine>(); }

bool recover(uint32_t retired) {
    BaldurGpuRecoveryPeer<Machine> peer;
    const uint64_t began = nowUs(nullptr);
    const auto o = BaldurGpuRecover::run(peer, retired);
    baldurPlatRawLog("[baldur-recovery] result=%s retired=%u replayed=%u elapsed_ms=%llu\n",
                     o.ok ? "resumed" : o.step, retired, o.replayed,
                     static_cast<unsigned long long>((nowUs(nullptr) - began) / 1000));
    if (!o.begun) {
        IOLog("BaldurGpu: no recovery from the hang: %s\n", o.step);
        return false;
    }
    const auto &h = gRing.platform->halted();
    IOLog("BaldurGpu: recovery from a hang %s%s after %llu ms: completed %u, %u jobs of others run again, platform %u\n",
          o.ok ? "done" : "failed at ", o.ok ? "" : o.step, static_cast<unsigned long long>((nowUs(nullptr) - began) / 1000),
          retired, o.replayed, unsigned(gRing.platform->state()));
    IOLog("BaldurGpu: its halt: step %u, GX status %#x then %#x, %s, CFG_GDSCR %#x\n", unsigned(h.step), h.before, h.after,
          h.wasOff ? "off by itself" : h.collapsed ? "turned off by its switch" : "not turned off", h.gdsc);
    return o.ok;
}
} // namespace

// BaldurGpuIdle's call, which owns the power policy lock: work is outstanding and does not complete (Hangcheck). told: the
// interrupt had named an error; else, with the recovery alone, nothing moved for much longer. True: the GPU runs again, on
// the start's row with the launch's bandwidth. Otherwise the device is lost and the restart follows.
bool baldurGpuHung(uint32_t retired, bool told) {
    if (baldurGpuRingsFailed<Machine>() || completedFence() != retired) {
        if (told) baldurGpuErrorPassed();
        return false;
    }
    char line[BaldurGpuRing::kLineMax + 1];
    BaldurGpuRing::stall(*gRing.rings, uint32_t((told ? BaldurGpuWatch::Hangcheck::kToldMs : BaldurGpuWatch::Hangcheck::kSilentMs) / 1000),
                         __atomic_load_n(&gRing.stalls, __ATOMIC_RELAXED), ringPlatform(), line);
    IOLog("%s\n", line);
    IOLog("BaldurGpu: the GPU hangs%s%s\n", told ? ", the interrupt named " : " without an error",
          told ? errorNames(completion->errors()) : "");
    baldurPlatRawLog("[baldur-err] hang told=%u err=0x%x\n", told ? 1u : 0u,
                     told && completion ? completion->errors() : 0u);
    if (gParts.recover && recover(retired)) return true;
    lose(A830ReasonHang);
    return false;
}

// BaldurGpuIdle's calls for baldur-gpu-dark-off, its lock held and its gate shut.
BaldurGpuRestResult baldurGpuRestDown(BaldurGpuRestReport &r) {
    BaldurGpuRestPeer<Machine> peer;
    return BaldurGpuRestSteps::down(peer, r);
}
bool baldurGpuRestUp(BaldurGpuRestReport &r) {
    BaldurGpuRestPeer<Machine> peer;
    gIdleOthers = false;   // the launch's bandwidth, as after a recovery
    return BaldurGpuRestSteps::up(peer, r);
}
// BaldurGpuIdle.cpp
bool baldurGpuIdleRest(BaldurGpuRestResult (*down)(BaldurGpuRestReport &), bool (*up)(BaldurGpuRestReport &));
void baldurGpuIdleStart(uint32_t high, IOReturn (*vote)(void *, uint32_t), bool (*host)(void *, bool),
                        bool (*canVote)(void *), bool (*gxPower)(void *, uint32_t &, uint32_t &),
                        bool (*busyTicks)(void *, uint64_t &), void *context);
void baldurGpuIdleDark(bool (*share)(void *, bool, bool));
void baldurGpuIdleUsbShare(void (*usb)(void *, bool));
void baldurGpuIdleNeed(bool (*work)(void *, bool work, bool send));
void baldurGpuIdleStorageStart();
bool baldurGpuIdleScale(uint32_t (*khz)(void *, uint32_t), bool (*counter)(void *, bool));
bool baldurGpuIdleWatch(bool silent);
bool baldurGpuIdleTop(uint32_t (*khz)(void *, uint32_t), bool (*arm)(), bool (*sample)(uint64_t *, uint64_t *));
void baldurGpuIdleFirmware();
namespace {
const char *cpStart(A840Platform &platform, void (*note)(uint32_t, uint32_t, uint32_t), unsigned level,
                    const A840Translation::Route &route) {
    const auto &sqe = gpuFirmware[NativeAdrenoFirmwareSqe];
    auto *space = new A840GpuSpace;
    auto *start = space ? new A840CpStart : nullptr;
    const IOReturn built = start ? kIOReturnSuccess : kIOReturnNoMemory;
    struct Cp {
        A840Platform &platform;
        A840CpStart &start;
        A840GpuSpace &space;
        A840Translation::Cb0 *cb0; // before run(), after it, after the last step
        bool gate;                 // unless baldur-gpu-hwcg=0
        unsigned bank;             // the context bank of space
    };
    A840Translation::Cb0 cb0[3]{};
    bool ok = false, published = false;
    const A840Platform::CpWork work = [](void *c, const A840Controller::CpIo &io, const A830CpSmmu &smmu,
                                         Sm8750Scm *scm) {
        auto &x = *static_cast<Cp *>(c);
        const auto pages = x.space.pages();
        x.cb0[0] = x.platform.translation().gpuSample();
        NativeAdrenoGpuBuffer buffers[GpuBufferCount];
        if (gParts.rings && !x.space.gpu().buffers(buffers)) x.start.two(buffers, x.space.gpu().ttbr0(), x.bank);
        bool good = !x.start.run(io, pages, smmu, A840CpStart::Init::Full, scm);
        x.cb0[1] = x.platform.translation().gpuSample();
        const auto &zap = gpuFirmware[NativeAdrenoFirmwareZap];
        if (good) {
            // The ZAP's three PAS calls as one hold: another driver's secure call does not come between them.
            sm8750_scm_kernel_take(&gScmShared);
            good = !x.start.leaveSecure(pages, scm, A830ZapKernelMemory(), zap.bytes, zap.length,
                                        BaldurGpuBoard::zapBase, BaldurGpuBoard::zapBytes);
            sm8750_scm_kernel_give(&gScmShared);
        }
        if (good) good = !x.start.submitIb(pages);
        if (good) good = !x.start.fill(pages);
        // y38 gates the clocks at the end of hw_init and goes on when the transfer does not finish (the clocks then
        // stay forced on, as they were): a record, never a refusal.
        if (good && x.gate) (void)x.start.gateClocks();
        if (good) good = !x.start.begin();
        (void)x.start.readConfig(); // a record, whichever step failed
        x.cb0[2] = x.platform.translation().gpuSample();
        return good;
    };
    if (!built) {
        // Round 79, ten idle minutes from a 35.0 C shell: 39.2 C with the clocks gated, 40.5 C in rounds 75 and 78
        // without. baldur-gpu-hwcg=0 leaves them ungated, as every round before it ran.
        uint32_t gate = 1;
        PE_parse_boot_argn("baldur-gpu-hwcg", &gate, sizeof gate);
        uint32_t busy = 0;
        PE_parse_boot_argn("baldur-gpu-busy", &busy, sizeof busy);
        start->busyCounter = busy == 1 || gParts.active;
        uint32_t cached = 0;
        PE_parse_boot_argn("baldur-gpu-cache", &cached, sizeof cached);
        start->cacheSlice = cached == 1 ? 9 : 0;   // kaanapali_data's LLCC_GPU
        Cp cp{platform, *start, *space, cb0, gate != 0, route.bank[0]};
        const NativeAdrenoGpuContextConfig config{.programmer = nullptr, .bank = route.bank[0], .asid = kContextAsid,
                                                  .slot = route.slot[0], .lpac_slot = route.slot[1],
                                                  .sid = uint16_t(BaldurGpuBoard::gpuSid), .lpac_sid = uint16_t(BaldurGpuBoard::lpacSid),
                                                  .pool_start = GpuPoolStart,
                                                  .record_bytes = gParts.rings ? A840CpPages::recordBytes : 0,
                                                  .low_record_iova = A840CpPages::lowRecordIova};
        ok = platform.withContext(*space, config, sqe.bytes, sqe.length, work, &cp, level >= 12);
        if (gParts.rings && start->rings().count() > 1) IOLog("BaldurGpu: two rings, the desktop's can interrupt the other\n");
        else if (gParts.rings) IOLog("BaldurGpu: one ring: the CP was not given the SMMU's aperture (%d)\n", int(start->aperture()));
    }
    const auto &boot = platform.boot();
    note(36, uint32_t(built ? built : space->report().rc),
         uint32_t(ok) | uint32_t(boot.gxState()) << 8 | uint32_t(boot.gxError()) << 16 |
             uint32_t(platform.translation().gpu()) << 24);
    if (!built) {
        const auto &sp = space->report();
        const auto &cx = sp.context;
        const auto &pr = cx.program;
        note(82, uint32_t(sp.step) | (cx.step & 0xff) << 8 | (cx.streams & 0xff) << 16, uint32_t(sp.rc));
        note(83, uint32_t(cx.status), cx.output_bits & 0xff);
        note(84, 0, sp.ranges);
        note(85, (pr.mismatch & 0xffff) | pr.step << 16, pr.writes);
        note(86, uint32_t(pr.want.tcr), uint32_t(pr.got.tcr));
        note(87, uint32_t(pr.got.ttbr1), uint32_t(pr.got.ttbr1 >> 32));
        note(88, pr.fsr, pr.actlr_read);
        for (unsigned i = 0; i < 3; ++i) {
            const auto &b = cb0[i];
            note(89 + 4 * i, b.sctlr, b.tcr);
            note(90 + 4 * i, b.fsr, uint32_t(b.read));
            note(91 + 4 * i, uint32_t(b.ttbr0), uint32_t(b.ttbr0 >> 32));
            note(92 + 4 * i, uint32_t(b.ttbr1), uint32_t(b.ttbr1 >> 32));
        }
        auto &gpu = space->gpu();
        note(101, uint32_t(GpuApertureBytes >> 30) | GpuInputBits << 16, uint32_t(gpu.space().rangeCount()));
        note(102, uint32_t(gpu.space().tableBytes() / GpuPageSize), 0);
        if (level >= 12) {
            unsigned step = 0;
            const IOReturn rc = ok ? publishGpu(platform, *space, *start, step) : kIOReturnNotReady;
            published = !rc;
            if (published) {
                baldurGpuWatchStart([] { return gDevice.lost(); }, [] { ringFailed(BaldurGpuRing::kTest); });
                baldurGpuTraceStart();
            }
            if (published)
                baldurGpuIdleStart(platform.boot().startup().bootLevel(),
                                   [](void *p, uint32_t row) { return static_cast<A840Platform *>(p)->vote(row); },
                                   [](void *p, bool full) {
                                       // The other clients at y38's idle demand while the GPU is on its low row,
                                       // at the ceiling before it rises (icc.others, read inside the transaction).
                                       // A refusal sent nothing (or retained the platform): the answer as before.
                                       const bool was = gIdleOthers;
                                       gIdleOthers = !full;
                                       const bool ok = static_cast<A840Platform *>(p)->hostBandwidth(full);
                                       if (!ok) gIdleOthers = was;
                                       return ok;
                                   },
                                   [](void *p) {
                                       const auto &gpu = *static_cast<A840Platform *>(p);
                                       return (gpu.state() == A840Platform::State::Running ||
                                               gpu.state() == A840Platform::State::Off) && !gpu.faultSources();
                                   },
                                   [](void *p, uint32_t &rpmh, uint32_t &pwrClk) {
                                       return static_cast<A840Platform *>(p)->gxPower(rpmh, pwrClk);
                                   },
                                   [](void *p, uint64_t &ticks) {
                                       return static_cast<A840Platform *>(p)->busyTicks(ticks);
                                   },
                                   &platform);
            if (published && gParts.active &&
                !baldurGpuIdleScale([](void *p, uint32_t row) {
                                        return static_cast<A840Platform *>(p)->boot().startup().activeKhz(row);
                                    }, [](void *p, bool on) { return static_cast<A840Platform *>(p)->busyCounter(on); }))
                IOLog("BaldurGpu: no idle worker: an active GPU stays on its start's row\n");
            if (published)
                (void)baldurGpuIdleTop([](void *p, uint32_t row) {
                                           return static_cast<A840Platform *>(p)->boot().startup().khz(row);
                                       }, nullptr, nullptr);
            __atomic_store_n(&watchFirmware, published && gParts.recover, __ATOMIC_RELEASE);
            if (published && gParts.recover) {
                if (const char *lacks = platform.cannotRecover()) {
                    IOLog("BaldurGpu: no recovery from a hang and no rest in the dark: %s\n", lacks);
                    baldurPlatRawLog("[baldur-recovery] unavailable=%s\n", lacks);
                    gParts.recover = false;
                }
            }
            if (published && completion) {
                const bool watched = baldurGpuIdleWatch(gParts.recover);
                baldurPlatRawLog("[baldur-recovery] watching=%u recovery=%u\n", watched ? 1u : 0u, gParts.recover ? 1u : 0u);
                if (watched && __atomic_load_n(&watchFirmware, __ATOMIC_ACQUIRE))
                    platform.watchFirmware(baldurGpuIdleFirmware);
                IOLog("BaldurGpu: the CP's interrupt %u ends the waits; its errors are %s%s\n",
                      unsigned(BaldurGpuBoard::gpuIrq), watched ? "judged for 2 s" : "a loss at once",
                      !watched ? ": no idle worker" : gParts.recover ? ", a hang is recovered from" : "");
                errorsJudged(watched);
            }
            if (published) baldurGpuHangTest(gParts.recover, [](int, char *) -> unsigned { return 0; });
            if (published && gHandoff.darkFloor)
                baldurGpuIdleDark([](void *p, bool dark, bool send) {
                    // Read inside the transaction (icc.others); the GPU's own demand stays.
                    gDarkOthers = dark;
                    return !send || static_cast<A840Platform *>(p)->hostAgain();
                });
            if (published && gHandoff.workFloor)
                baldurGpuIdleNeed([](void *p, bool work, bool send) {
                    // Both read inside the transaction. A refusal sent nothing: the answers as before.
                    auto &platform = *static_cast<A840Platform *>(p);
                    const bool was = gWorkOthers;
                    gWorkOthers = work;
                    platform.hostWork(work);
                    if (!send || platform.hostAgain()) return true;
                    gWorkOthers = was;
                    platform.hostWork(was);
                    return false;
                });
            if (published) baldurGpuIdleStorageStart();
            if (published && gHandoff.darkUsb) baldurGpuIdleUsbShare([](void *, bool resting) { gUsbRests = resting; });
            if (published && !baldurGpuIdleRest(gParts.recover ? baldurGpuRestDown : nullptr, baldurGpuRestUp))
                IOLog("BaldurGpu: baldur-gpu-dark-off needs baldur-gpu-recover=1 and baldur-gpu-dark-bw=1: the GPU stays on in "
                      "the dark\n");
            note(103, step | uint32_t(platform.cpHeld()) << 8 | uint32_t(platform.boot().gxState()) << 16 |
                          uint32_t(GpuStarted() != nullptr) << 24, uint32_t(rc));
            note(104, uint32_t(gpu.outputBits()), uint32_t(GpuApertureBytes >> 20));
            if (published && level >= 13) registerProbeReport(note);
        }
    }
    if (built) {
        // Never offered to the SMMU.
        delete space;
        return "PlatformRefused";
    }
    const auto &r = start->result();
    const auto &f = start->cp().failure();
    const auto &rec = start->cp().record();
    const auto &st = start->cp().stall();
    const auto &sticky = platform.sticky();
    note(37, uint32_t(r.step) | uint32_t(r.dumped) << 8 | (r.fence & 0xffff) << 16, uint32_t(r.rc));
    note(38, r.halt[0], r.halt[1]);
    note(39, uint32_t(f.step) | uint32_t(f.reason) << 16, uint32_t(f.reg));
    note(40, uint32_t(f.value), uint32_t(f.expect));
    note(41, rec.sqe_cntl_readback, rec.lpac_route);
    note(42, (rec.rptr_at_start & 0xffff) | rec.wptr_at_start << 16, rec.idle_us);
    note(43, st.pipe[0].sqe_stat[0], st.pipe[1].sqe_stat[0]);
    note(44, st.rbbm_status, st.int0_unmasked);
    note(45, (st.rptr & 0xffff) | st.shadow_rptr << 16, st.pipe[0].protect_status);
    note(46, st.pipe[0].hw_fault, st.pipe[0].interrupt);
    note(47, sticky.gfsr, sticky.fsr[0]);
    note(48, sticky.fsr[1], uint32_t(sticky.valid) | uint32_t(platform.faultSources()) << 8);
    note(49, diagnose(platform), rec.cx_busy_idle);
    const auto &l = start->secure();
    const auto &z = start->zap().report();
    A830ZapFailure zf{};
    start->zap().failure(&zf);
    auto cap = [](uint32_t v, uint32_t max) { return v > max ? max : v; };
    note(50, uint32_t(l.step) | uint32_t(l.dumped) << 8 | uint32_t(start->cp().secure()) << 9 |
             cap(rec.secure_exits, 255) << 16, uint32_t(l.rc));
    note(51, l.seen[0], l.seen[1]);
    note(52, uint32_t(z.step) | uint32_t(z.error) << 16, uint32_t(z.scm));
    note(53, z.fid, uint32_t(uint64_t(z.x0)));
    note(54, uint32_t(z.x1), uint32_t(z.x1 >> 32));
    note(55, cap(z.smcs, 0xffff) | cap(z.waitq, 255) << 16 | cap(z.interrupted, 255) << 24, z.elapsed_us);
    note(56, cap(z.busy, 255) | cap(z.loads, 255) << 8 | uint32_t(z.metadata_held) << 16 |
             cap(zf.reason, 255) << 24, z.span | z.metadata_bytes << 16);
    const auto &b = start->indirect();
    note(57, uint32_t(b.step) | uint32_t(b.wait) << 8 | uint32_t(b.dumped) << 16, uint32_t(b.rc));
    note(58, b.fence, b.observed);
    note(59, b.seen, b.waited);
    for (unsigned p = 0; p < 2; ++p) {
        note(60 + 2 * p, b.ib1[p][0], b.ib1[p][1]);
        note(61 + 2 * p, b.ib1[p][2], b.ib1[p][3]);
    }
    const auto &k = start->config();
    note(64, uint32_t(r.init) | uint32_t(k.read) << 8 | uint32_t(r.writes) << 16, uint32_t(k.rc));
    static_assert(sizeof k.words / 4 == 12);
    for (unsigned i = 0; i < 6; ++i) note(65 + i, k.words[2 * i], k.words[2 * i + 1]);
    const auto &d = start->filled();
    note(71, uint32_t(d.step) | uint32_t(d.wait) << 8 | uint32_t(d.dumped) << 16 | uint32_t(cap(d.words, 255)) << 24,
         uint32_t(d.rc));
    note(72, d.fence, d.observed);
    note(73, uint32_t(d.filled) | uint32_t(d.kept) << 16, d.waited);
    note(74, d.first, d.value);
    note(75, d.ib1[0], d.ib1[1]);
    note(76, uint32_t(d.crumbs) | uint32_t(d.packets) << 8 | uint32_t(d.stream) << 16, d.stuck);
    note(77, st.pipe[0].pipe_status, st.pipe[0].sqe_status);
    note(78, st.pipe[1].pipe_status, st.pipe[1].sqe_status);
    note(79, (st.bv_rptr & 0xffff) | st.shadow_bv_rptr << 16, st.rbbm_status1);
    note(80, st.pipe[0].sqe_stat[1], st.pipe[1].sqe_stat[1]);
    note(81, st.cp2gmu, st.global_status);
    const auto &g = start->gated();
    note(120, uint32_t(g.step) | uint32_t(g.reads) << 8 | (g.status & 0xffff) << 16, uint32_t(g.rc));
    if (level >= 12) return ok && published ? "GpuPublished" : "PlatformRefused";
    return ok ? "ContextFilled" : "PlatformRefused";
}
} // namespace

// Steps 8-27 of BaldurGpu's PREP records (tools/baldur-gpu-trace.py):
//   8  evidence: verdict (A840Handoff::Verdict), detail count | level << 16;
//      the registers themselves follow as their own session of HAND records
//   9  tokens: 1 GCC vote word, 2 DRV-2 IRQ, 4 ceiling, 8 route; detail the attach's IOReturn
//   10 prepare, 11 powerUp, 13 launch: IOReturn, detail diagnose()
//   12 GPU_INIT_REGS: x0 and the number of SMCs
//   14 a failed launch (A840Platform::Failure, taken before stop()): check | vote << 8 |
//      state << 16 | translation << 24; detail the cold boot's stage | firmware << 8 |
//      GMU << 16 | HFI step << 24 (A840ColdBoot)
//   15, 16 after 14, only when the fault IRQ latched a context or a global SMMU fault:
//      A840FaultIrq's captured bits, then FSR (15) or GFSR (16)
//   17, 18 after those, only when the GMU IRQ bind (check 12) refused: A840Irq::Failure's
//      step | line << 8 and a (17), then b (18)
//   19-27 instead, when the controller's launch (check 13) failed:
//      19 A830HfiFailure step | reason << 16, IOReturn; 20 its request header, value;
//      21 expect, F2H id; 22 F2H code, its first data word
//      23 A830HfiStats sent | acks << 8 | stale << 16 | timeouts << 24, malformed |
//         F2H errors << 8 | F2H debug << 16 | bit-23 sightings << 24 (each capped at 255)
//      24 the last GMU2HOST_INTR_INFO, A840Startup's status
//      25 A840Startup's last reply header and length
//      26 A840Irq's AO and fence status; 27 its HFI status, A840Platform::faultSources()
//   28 level 4 after a launch: probeCore's result | GX state << 8 | GX error << 16
//      (A840Gx), detail diagnose() afterwards
//   29-35 the kGxProbe values in order, two per record (35: the last and 0),
//      0xdeadbeef where no read completed
//   36-49 level 10 after a launch (A840CpStart, A830Cp's records):
//      36 A840GpuSpace::build's IOReturn, detail withContext's result | GX state << 8 |
//         GX error << 16 | A840Translation::Gpu << 24
//      37 A840CpStart::Step | stall dumped << 8 | fence << 16, its IOReturn
//      38 the GBIF_HALT and RBBM_GBIF_HALT read-backs after the clears
//      39 A830CpFailure step | reason << 16, its register's physical address
//      40 its value, expect (low words)
//      41 A830CpRecord SQE_CNTL read-back, the LPAC S2CR the route gate read
//      42 its RPTR | WPTR << 16 at startRing, idle_us
//      43 the SQE PCs (CP_SQE_STAT 0) of BR and BV, from the stall dump
//      44 the stall's RBBM_STATUS, unmasked interrupt shadow
//      45 its RPTR | memptrs RPTR << 16, BR's CP_PROTECT_STATUS
//      46 BR's CP_HW_FAULT_STATUS, CP_INTERRUPT_STATUS
//      47 A840Translation::Sticky sGFSR, CB0 FSR (read after the start)
//      48 the GMU bank's FSR, sticky valid | A840Platform::faultSources() << 8
//      49 diagnose() afterwards, the GMU's GPU_CX_BUSY_STATUS at the last idle
//      Records 41-46 stay 0 for steps the start never reached.
//      39-46 describe the last failure, idle and stall dump of the
//      whole interval, leaveSecure's included. submitIb waits on its
//      timestamp, not on CP idle: after a good IB 42 and 45 still hold
//      leaveSecure's last idle (RPTR 22), only its stall dump replaces 45.
//      Its outcome is 57-59.
//   50-56 after 36-49 (A840CpStart::leaveSecure, A830Zap's report):
//      50 Leave | stall dumped << 8 | A830Cp::secure() << 9 | secure exits << 16,
//         its IOReturn
//      51 the scratch words after the secure and the non-secure CP_MEM_WRITE
//         (0xa8405ec0, 0xa840e0e0; the complement or 0 where none ran)
//      52 A830ZapReport step | MDT error << 16, its Sm8750ScmStatus
//      53 the deciding SMC's function id, x0
//      54 its x1 low, high
//      55 SMCs | WAITQ resumes << 16 | INTERRUPTED resumes << 24, the PAS
//         calls' microseconds
//      56 EBUSY retries | loads << 8 | metadata held << 16 | A830ZapFailure
//         reason << 24, the span | metadata bytes << 16
//   57-63 after 50-56 (A840CpStart::submitIb):
//      57 Ib | NativeAdrenoRingFence of the wait << 8 | stall dumped << 16,
//         its IOReturn
//      58 the timestamp issued, the memptrs fence the wait saw last
//      59 the result word (0xa8401b01; its complement where the IB never
//         wrote), the wait's microseconds
//      60 BR's CP_IB1_BASE, its high word; 61 BR's REM_SIZE, INIT_SIZE
//      62, 63 the same for BV
//   64-70 after 57-63; its step 1 is the full hw_init (A840CpStart::
//      Init::Full) and 37 can name Step::HwInit, 50 Leave::Gmem:
//      64 Init | readConfig ran << 8 | hw_init's register writes << 16,
//         readConfig's IOReturn
//      65-70 A840CpStart::readbacks in order, two per record: BR's
//         CP_PROTECT_CNTL, CP_PROTECT_GLOBAL(0); BR's CP_PROTECT_PIPE(15),
//         BR's RB_GC_GMEM_PROTECT; BR's RB_CMP_NC_MODE_CNTL, SP_NC_MODE_CNTL;
//         RBBM_INT_0_MASK, RBBM_INT_0_STATUS; BR's CP_PROTECT_STATUS,
//         CP_INTERRUPT_STATUS_GLOBAL; BR's CP_HW_FAULT_STATUS,
//         CP_INTERRUPT_STATUS (0 where a read failed)
//   71-75 after 64-70 (A840CpStart::fill; readConfig ran after it):
//      71 Pass | NativeAdrenoRingFence of the wait << 8 | stall dumped << 16
//         | the 2D IB's words << 24, its IOReturn
//      72 the timestamp issued, the memptrs fence the wait saw last
//      73 filled words holding 0xa8402d0f (of 960) | guard words still
//         holding its complement << 16 (of 64), the wait's microseconds
//      74 the first word holding neither (1024: none), what it holds
//      75 BR's CP_IB1_REM_SIZE, INIT_SIZE after the wait
//      76 breadcrumbs landed in order | packets << 8 | blitWords' length
//         << 16, the header of the packet after the last one (0: none)
//      77-81 the rest of the stall dump in 43-48 (0 when no wait
//         stalled): BR's CP_PIPE_STATUS, CP_SQE_STATUS; BV's;
//         CP_RB_RPTR_BV | its memptrs shadow << 16, RBBM_STATUS1; BR's,
//         BV's CP_SQE_STAT[1]; CP_CP2GMU_STATUS, CP_INTERRUPT_STATUS_GLOBAL
//   82-102 upstream's GPU context (A840GpuSpace), right after 36:
//      82 A840GpuSpace::Step | NativeAdrenoGmuContextReport step << 8 |
//         streams << 16, build's IOReturn
//      83 the context report's status, output bits
//      84 0, the space's ranges with the test pages
//      85 its SMMU program report's mismatch | step << 16, writes
//      86 the TCR it wanted, the TCR it read back
//      87 the TTBR1 it read back, low and high (the guard page's table)
//      88 the FSR, the ACTLR it read back
//      89-100 A840Translation::gpuSample() before run(), after it and after
//         the last step, four records each: SCTLR, TCR; FSR, read; TTBR0
//         low, high; TTBR1 low, high (all 0 where the lease refused)
//      101 the aperture in GiB | its input bits << 16, the space's ranges
//      102 its table pages, 0
//   103-104 level 12, after 101-102 (publishGpu):
//      103 the step reached (1 checks, 2 the caches' and the clock's, 3 publish, 4
//         done) | held << 8 | A840Gx::State << 16 | service << 24,
//         its IOReturn
//      104 output bits, the aperture in MiB
//   105-119 level 13, from userland/baldur-gpu-probe after delivery
//      returns (see its main.c for each step's words)
//   120 after 81: A840CpStart::Gate | reads of
//      RBBM_CGC_P2S_STATUS << 8 | its low word << 16, gateClocks' IOReturn
//      (Gate::None: baldur-gpu-hwcg=0, or a step before it failed)
// Returns the service's stage, or null when baldur-gpu-platform is absent.
// Level 4's reads, all registers y38 a8xx_gpu.c hw_init sets: RBBM, then CP,
// then the CX side's GBIF halt and the GMU's own view of GX power and clocks.
static constexpr uint32_t kGxProbe[] = {
    A8XX_RBBM_STATUS, A8XX_RBBM_STATUS1, A8XX_RBBM_INT_0_STATUS, A8XX_RBBM_GBIF_HALT,
    A8XX_RBBM_CLOCK_CNTL_GLOBAL, A8XX_CP_SQE_CNTL, A8XX_CP_RB_CNTL, A8XX_CP_RB_RPTR,
    A8XX_CP_RB_WPTR, A8XX_CP_APERTURE_CNTL_HOST, A8XX_CP_INTERRUPT_STATUS_GLOBAL, A8XX_GBIF_HALT,
    A8XX_GMUCX_GFX_PWR_CLK_STATUS};
static_assert(sizeof kGxProbe / sizeof kGxProbe[0] == 13);

static const char *platformSteps(A840Platform &platform, const A840Catalog &catalog,
                                 void (*note)(uint32_t, uint32_t, uint32_t)) {
    unsigned level = 0;
    if (!PE_parse_boot_argn("baldur-gpu-platform", &level, sizeof level)) return nullptr;
    if (level > 13 || (level > 4 && level < 10) || gUsed) return "PlatformRefused";
    gUsed = true;
    BaldurGpuWatch::Asked asked;
    uint64_t restartAfter = 0;
    PE_parse_boot_argn("baldur-gpu-irq", &asked.irq, sizeof asked.irq);
    PE_parse_boot_argn("baldur-gpu-active", &asked.active, sizeof asked.active);
    PE_parse_boot_argn("baldur-gpu-recover", &asked.recover, sizeof asked.recover);
    PE_parse_boot_argn("baldur-gpu-rings", &asked.rings, sizeof asked.rings);
    PE_parse_boot_argn("baldur-gpu-idle", &asked.idleMs, sizeof asked.idleMs);
    PE_parse_boot_argn("baldur-gpu-restart", &restartAfter, sizeof restartAfter);
    asked.restart = BaldurGpuWatch::restartSeconds(restartAfter).value;
    gParts = BaldurGpuWatch::parts(asked);
    if (gParts.irqNeeds) IOLog("BaldurGpu: baldur-gpu-irq=1 needs %s: fences are polled\n", gParts.irqNeeds);
    if (gParts.activeNeeds) IOLog("BaldurGpu: baldur-gpu-active=1 needs %s: one row while the GPU works\n", gParts.activeNeeds);
    if (gParts.recoverNeeds) IOLog("BaldurGpu: baldur-gpu-recover=1 needs %s: no recovery from a hang\n", gParts.recoverNeeds);
    if (gParts.ringsNeeds) IOLog("BaldurGpu: baldur-gpu-rings=2 needs %s: one ring\n", gParts.ringsNeeds);
    // Two mappings more, and halt() and rest() no longer refuse.
    A840Controller::recovery = gParts.recover;
    A840Controller::switching = gParts.rings;
    auto &h = gHandoff;
    h.level = level;

    DeviceRead io;
    const auto evidence = A840Handoff::collect(io);
    h.verdict = evidence.verdict;
    const auto session = static_cast<uint32_t>(mach_absolute_time()) | 1;
    const unsigned records = A840Handoff::emit(evidence, session, [](const char *line) { IOLog("%s", line); });
    IOLog("BaldurGpu: handoff %08x %u records, verdict %x\n", session, records, evidence.verdict);
    note(8, evidence.verdict, evidence.count | level << 16);

    IOReturn attach = kIOReturnSuccess;
    uint64_t base = 0, bytes = 0;
    A840CommandDb db{};
    const auto *snapshot = catalog.snapshot();
    h.ceiling = snapshot && a840CommandDb(*snapshot, db) && A840Handoff::ceiling(db, h.others);
    h.floor = h.ceiling && A840Handoff::floor(db, kIdleAvgKbps, kIdlePeakKbps, h.idle);
    h.workFloor = h.floor && A840Handoff::floor(db, kWorkAvgKbps, kWorkPeakKbps, h.work);
    h.darkFloor = h.floor && A840Handoff::floor(db, kDarkAvgKbps, kDarkPeakKbps, h.dark);
    uint32_t usb = 0;
    if (!PE_parse_boot_argn("baldur-gpu-usb-bw", &usb, sizeof usb) || usb > 2) usb = 0;
    h.darkUsb = usb && h.darkFloor && A840Handoff::floor(db, kDarkNoUsbAvgKbps, kDarkPeakKbps, h.darkNoUsb);
    h.idleUsb = usb == 2 && h.darkUsb && A840Handoff::floor(db, kIdleNoUsbAvgKbps, kDarkPeakKbps, h.idleNoUsb);
    const bool routed = ram(base, bytes) && A840Handoff::route(base, bytes, h.route);
    if (level >= 1) h.scm = IOLockAlloc();
    // The clocks are this session's to start; the vote word's lock is taken per store (provider's clocks.shared).
    h.gcc = level >= 2 && h.has(A840Handoff::Cold);
    if (level >= 3 && h.has(A840Handoff::Apps) && h.ceiling && routed) {
        // The attach enables the line and the next call masks it. The kernel's own ACTIVE transfers (sm8850-rpmh-w)
        // hold the DRV-2 word from their trigger to their IRQ clear, the time the line is high: with the word held
        // here none can raise it between the two calls. One transaction is 100 ms at most; without the word in
        // 200 ms the line stays unattached and the platform is refused as when the attach fails.
        uint32_t readback = 0;
        bool word = false;
        for (unsigned ms = 0; ms <= 200 && !word; ++ms) {
            uint32_t expected = 0;
            word = __atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, kGccTag, false, __ATOMIC_ACQUIRE,
                                               __ATOMIC_RELAXED);
            if (!word) IOSleep(1);
        }
        if (word) {
            attach = armcpu_spi_attach(BaldurGpuBoard::appsRscIrq, false, drv2Irq, &h, &readback, nullptr);
            h.spi = attach == kIOReturnSuccess &&
                    armcpu_spi_set_enabled(BaldurGpuBoard::appsRscIrq, false) == kIOReturnSuccess;
            __atomic_store_n(&sm8750_rpmh_drv2_owner, 0u, __ATOMIC_RELEASE);
        }
    }
    note(9, uint32_t(h.gcc) | uint32_t(h.spi) << 1 | uint32_t(h.ceiling) << 2 | uint32_t(routed) << 3,
         uint32_t(attach));
    if (!level) return "PlatformEvidence";
    if (!h.scm) return "PlatformRefused";

    A840HostBandwidth demand{};
    // prepare() opens the AOSS QMP channel and sends its one message (A840Qmp::enable); nothing here uses the mailbox
    // again or closes it. The mailbox's word is held from before the handshake until the message is taken or
    // withdrawn (Sm8750QmpLock.h: the kernel's sm8850-ddr-sync and the DSP's owner send only on the open channel and
    // take the same word). At this point of the boot nobody else has reason to hold it; five waits without it and
    // the platform is refused as when prepare() fails, having touched nothing.
    uint32_t holder = 1;
    for (unsigned tries = 0; tries < 5 && holder; ++tries)
        holder = sm8750_qmp_lock_take(&sm8750_qmp_owner, Sm8750QmpTagA840, [](void *, uint32_t ms) { IOSleep(ms); }, nullptr);
    const bool prepared = !holder && platform.prepare(provider(h), catalog, demand);
    if (!holder) sm8750_qmp_lock_give(&sm8750_qmp_owner, Sm8750QmpTagA840);
    else {
        IOLog("BaldurGpu: the AOSS QMP mailbox stayed with %#x: no GPU this boot\n", holder);
        baldurPlatRawLog("[baldur-err] qmp holder=0x%x\n", holder);
    }
    note(10, prepared ? kIOReturnSuccess : kIOReturnNotReady, diagnose(platform));
    if (!prepared) return "PlatformRefused";
    if (level < 2) return "PlatformMailbox";

    IOReturn rc = platform.powerUp();
    note(11, rc, diagnose(platform));
    const auto &init = platform.initResult();
    note(12, uint32_t(init.x0), init.calls);
    if (rc) return "PlatformRefused";
    if (level < 3) return "PlatformClocks";

    rc = platform.launch(h.route);
    note(13, rc, diagnose(platform));
    if (!rc && level < 4) return "Running";
    if (!rc && level >= 10) return cpStart(platform, note, level, h.route);
    if (!rc) {
        constexpr unsigned n = sizeof kGxProbe / sizeof kGxProbe[0];
        uint32_t out[n + 1];
        for (auto &v : out) v = 0xdeadbeef;
        out[n] = 0;
        const bool ok = platform.probeCore(kGxProbe, n, out);
        const auto &boot = platform.boot();
        note(28, uint32_t(ok) | uint32_t(boot.gxState()) << 8 | uint32_t(boot.gxError()) << 16,
             diagnose(platform));
        for (unsigned i = 0; i < n; i += 2) note(29 + i / 2, out[i], out[i + 1]);
        return ok ? "Running" : "PlatformRefused";
    }
    const auto &f = platform.failure();
    const auto &boot = platform.boot();
    note(14, uint32_t(f.check) | uint32_t(f.vote) << 8 | uint32_t(f.state) << 16 | uint32_t(f.translation) << 24,
         uint32_t(boot.stage()) | uint32_t(boot.firmwareState()) << 8 | uint32_t(boot.gmuState()) << 16 |
             uint32_t(boot.hfiStep()) << 24);
    const auto faults = platform.faults();
    if (faults.captured & A840FaultIrq::Context) note(15, faults.captured, faults.fsr);
    if (faults.captured & A840FaultIrq::Global) note(16, faults.captured, faults.gfsr);
    const auto &irq = platform.irq();
    if (f.check == 12) {
        const auto &q = irq.failure();
        note(17, uint32_t(q.step) | uint32_t(q.line) << 8, q.a);
        note(18, q.b, 0);
    }
    if (f.check == 13) {
        const auto &hfi = platform.hfi();
        const auto &e = hfi.failure();
        const auto &s = hfi.stats();
        const auto &start = boot.startup();
        auto cap = [](uint32_t v) { return v > 255 ? 255u : v; };
        note(19, uint32_t(e.step) | uint32_t(e.reason) << 16, uint32_t(e.ior));
        note(20, e.hdr, e.value);
        note(21, e.expect, e.f2h_id);
        note(22, e.f2h_code, e.f2h_data[0]);
        note(23, cap(s.sent) | cap(s.acks) << 8 | cap(s.stale_acks) << 16 | cap(s.timeouts) << 24,
             cap(s.malformed) | cap(s.f2h_err) << 8 | cap(s.f2h_debug) << 16 | cap(s.info_bit23) << 24);
        note(24, s.last_info, start.status());
        note(25, start.reply(), start.replyDwords());
        note(26, irq.aoStatus(), irq.fenceStatus());
        note(27, irq.hfiStatus(), platform.faultSources());
    }
    return "PlatformRefused";
}

const char *baldurGpuPlatform(A840Platform &platform, const A840Catalog &catalog,
                              void (*note)(uint32_t, uint32_t, uint32_t)) {
    const bool first = !gUsed;
    const char *stage = platformSteps(platform, catalog, note);
    baldurPlatRawLog("[baldur-plat] level=%u stage=%s gpuStarted=%u\n",
                     gHandoff.level, stage ? stage : "(null)", GpuStarted() ? 1u : 0u);
    // A GPU was asked for and there is none, whichever step refused: the desktop is not there either.
    if (first && gHandoff.level >= 12 && !GpuStarted()) baldurGpuWatchNone();
    return stage;
}
