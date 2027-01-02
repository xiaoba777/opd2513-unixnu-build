// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Oryon V3 CPU Frequency Control via ARM SCMI Protocol 0x13
// over qcom,pdp0@0x19980000 + pdp-sram@81f08000 (verified from live.dts lines 131-271 & 13427-13514).
// Event-driven PELT/schedutil governor adapted from yzddmr6/onepluspad-2pro-macos (Sm8750Thermal).
//
// Hardware facts (live.dts):
//   - Cluster 0 (6x Oryon M cores cpu@0..500):   clocks = <pdp-scmi-perf 0> -> SCMI Perf Domain 0
//   - Cluster 1 (2x Oryon P cores cpu@10000..1): clocks = <pdp-scmi-perf 1> -> SCMI Perf Domain 1
//   - pdp-sram@81f08000: pdp_rx (scmi-shmem@0, 0x80 B) @ 0x81f08000, pdp_tx (scmi-shmem@100, 0x80 B) @ 0x81f08100
//   - qcom,pdp0@0x19980000: tx @ 0x19980000 (0x300), rx @ 0x17610000 (0x4c08), mboxes = <pdp0 0, pdp0 1>
//   - qcom-cpucp-mbox.c: APSS_CPUCP_TX_MBOX_CMD(ch) = 0x100 + ch * 8, +0x4 cmd word (0x104 for ch 0).
//
// Boot args:
//   cpufreq=1  read-only probe: query SCMI Base/Perf versions, domain OPP tables & current clocks
//   cpufreq=2  enable dual-cluster event-driven PELT/schedutil governor (optional cpufreq-cap=<MHz> ceiling)
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "IcelandCpuPolicy.h"

extern "C" {
volatile uint32_t iceland_thermal_unlock = 0u;
volatile uint32_t iceland_perf_mode = 1u; // 0=PowerSave, 1=Balanced, 2=Performance, 3=Extreme
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void iceland_cpufreq_probe(void);
void iceland_cpufreq_sleep(bool entering);
void iceland_input_boost(uint32_t ms);
void iceland_gpu_input_boost(uint32_t ms) __attribute__((weak_import));
void baldur_gpu_cpu_busy(bool busy) __attribute__((weak_import));
void baldur_gpu_cpu_flat(bool flat) __attribute__((weak_import));
void iceland_gpu_activity_notify(uint32_t busyPct);
int32_t iceland_soc_max_temp_deci(void);
int32_t iceland_cpu_temp_deci(unsigned domain);
uint32_t iceland_cpu_temp_checks(void);
int32_t iceland_battery_temp_deci(void) __attribute__((weak_import));
bool iceland_backlight_is_dark(void) __attribute__((weak_import));
extern volatile uint32_t iceland_pm_lpm __attribute__((weak_import));
void iceland_thermal_update_iopm(uint32_t warn, uint32_t cpuSpeedPct) __attribute__((weak_import));
void sched_perfcontrol_inherit_recommendation_from_tg(perfcontrol_class_t, boolean_t) __attribute__((weak_import));
void iceland_cpu_telemetry(uint32_t out[8]);
}

namespace {
using iceland_cpu_gov::FastRequest;
using iceland_cpu_gov::OppLevel;
using iceland_cpu_gov::OppTable;
using iceland_cpu_gov::SchedutilDomain;
using iceland_cpu_gov::ThreadLoad;
using iceland_cpu_gov::Tracker;

volatile uint64_t gBootBoostUntilAbs = 0;
volatile uint32_t gCpuDarkEnabled = 0u;
volatile uint64_t gBootCapUntilAbs   = 0;
volatile uint64_t gGpuLightUntilAbs  = 0;
volatile uint64_t gGpuHeavyUntilAbs  = 0;
volatile uint64_t gWakeCapUntilAbs   = 0;
volatile int32_t  gSocMaxTempDeci    = 450;
volatile uint32_t gBoostWait         = 0;
volatile uint32_t gCpuSleepLocked    = 0;
volatile uint32_t gCpuSleepParked    = 0;
volatile uint32_t gCpuWorkerReady    = 0;
volatile uint32_t gCpuLiveMHz[2]     = { 0u, 0u };
volatile uint32_t gCpuLiveMaxMHz[2]  = { 0u, 0u };
volatile uint32_t gCpuLiveUtilPct[2] = { 0u, 0u };
volatile int32_t  gCpuLiveTempDeci[2]= { -1000, -1000 };
volatile uint32_t gCpuTempChecks     = 0u;

// kern.iceland_cpu_adaptive: 1 steers Balanced by heat (CpuHeatBudget), 0 leaves
// it to the fixed trips as before. Root can switch it, so that both sides of a
// comparison are one boot. kern.iceland_cpu_heat says what it does now.
int gAdaptive = 1;
volatile uint32_t gBelowTouchFloor = 0u; // a ceiling for work alone is under what a touch gets
struct HeatReport { int32_t predicted, aim; uint32_t capMHz, creditMs, backgroundMHz; };
volatile HeatReport gHeatReport[2] = {};

int adaptiveSwitch(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int value = __atomic_load_n(&gAdaptive, __ATOMIC_RELAXED);
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (req->newlen != sizeof value) return EINVAL;
    if ((error = SYSCTL_IN(req, &value, sizeof value))) return error;
    if (value != 0 && value != 1) return EINVAL;
    __atomic_store_n(&gAdaptive, value, __ATOMIC_RELAXED);
    return 0; // the worker's next look
}

int readHeat(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char text[224];
    int length = 0;
    for (unsigned d = 0; d < 2u; ++d) {
        const volatile HeatReport &r = gHeatReport[d];
        length += snprintf(text + length, sizeof text - size_t(length),
                           "%sd%u predicted=%d aim=%d cap=%u credit=%u background=%u",
                           d ? " | " : "", d, r.predicted, r.aim, r.capMHz, r.creditMs, r.backgroundMHz);
        if (length < 0 || size_t(length) >= sizeof text) return ENOMEM;
    }
    return SYSCTL_OUT(req, text, size_t(length) + 1u);
}

SYSCTL_OID_MANUAL(_kern, OID_AUTO, iceland_cpu_adaptive, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
                  adaptiveSwitch, "I", "1: Balanced CPU ceilings follow heat and load, 0: fixed trips alone");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, iceland_cpu_heat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
                  readHeat, "A", "Each CPU domain's heat budget: tenths of a degree C, MHz, ms");

uint64_t absFromMs(uint64_t ms) {
    uint64_t ticks = 0;
    nanoseconds_to_absolutetime(ms * NSEC_PER_MSEC, &ticks);
    return ticks;
}

uint64_t nowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

constexpr uint64_t kPdpSramBase   = 0x81f08000ULL;
constexpr uint64_t kPdpSramSize   = 0x1000ULL;     // covers 0x81f08000 (rx) and 0x81f08100 (tx)
constexpr uint32_t kPdpTxShmemOff = 0x100u;        // pdp_tx = 0x81f08100 (0x80 B)
constexpr uint64_t kPdpTxMboxBase = 0x19980000ULL; // qcom,pdp0 tx doorbell
constexpr uint64_t kPdpTxMboxSize = 0x1000ULL;
constexpr uint32_t kTxMboxCmd0Off = 0x100u;        // APSS_CPUCP_TX_MBOX_CMD(0)
constexpr uint32_t kTxMboxCmdWord = 0x104u;        // + APSS_CPUCP_MBOX_CMD_OFF (0x4)

// SM8850P PDP fast-channel LEVEL_SET registers (channel 3 cmd + doorbell 0xf)
constexpr uint64_t kFcPageBase[2] = { 0x19980000ULL, 0x1a980000ULL };
constexpr uint32_t kFcCmdOff      = 0x118u;
constexpr uint32_t kFcDbOff       = 0x11cu;
constexpr uint32_t kFcDbSet       = 0xfu;

// SM8850P CPU TSENS TM blocks: tsens1 (0x0c22a000, 12 sensors -> dom0), tsens3 (0x0c22c000, 4 sensors -> dom1)
constexpr uint64_t kTsensBase[2]  = { 0x0c22a000ULL, 0x0c22c000ULL };
constexpr uint32_t kTsensCount[2] = { 12u, 4u };

constexpr uint8_t kProtoBase = 0x10u;
constexpr uint8_t kProtoPerf = 0x13u;

constexpr uint8_t kMsgVersion         = 0x00u;
constexpr uint8_t kMsgAttributes      = 0x01u;
constexpr uint8_t kPerfDomainAttrs    = 0x03u;
constexpr uint8_t kPerfDescribeLevels = 0x04u;
constexpr uint8_t kPerfLevelSet       = 0x07u;
constexpr uint8_t kPerfLevelGet       = 0x08u;

struct Win { IOMemoryMap *map = nullptr; uintptr_t va = 0; };

bool mapWin(Win &w, uint64_t base, uint64_t size) {
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
    return w.va != 0;
}

inline uint32_t rd32(uintptr_t addr) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(addr);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

inline void wr32(uintptr_t addr, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(addr) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

struct ScmiCtx {
    Win sram, txMbox;
    uint32_t token = 1;
    bool use64Doorbell = false;
};

int scmiXfer(ScmiCtx &ctx, uint8_t proto, uint8_t msgId,
             const uint32_t *txWords, unsigned txCount,
             uint32_t *rxWords, unsigned maxRxWords, unsigned *outRxWords) {
    if (outRxWords) *outRxWords = 0;
    uintptr_t sh = ctx.sram.va + kPdpTxShmemOff;
    uint32_t st = rd32(sh + 0x04);
    if (st == 0xffffffffu) return -19;
    for (unsigned t = 0; t < 200 && !(st & 1u); ++t) {
        IODelay(100);
        st = rd32(sh + 0x04);
    }
    if (!(st & 1u)) return -110;

    uint32_t tok = (ctx.token++) & 0x3ffu;
    uint32_t hdr = (tok << 18) | ((uint32_t)proto << 10) | (uint32_t)msgId;

    wr32(sh + 0x10, 0u);
    wr32(sh + 0x14, 4u + txCount * 4u);
    wr32(sh + 0x18, hdr);
    for (unsigned i = 0; i < txCount; ++i) {
        wr32(sh + 0x1c + i * 4u, txWords[i]);
    }
    wr32(sh + 0x04, 0u);

    if (ctx.use64Doorbell) {
        wr32(ctx.txMbox.va + kTxMboxCmd0Off, 1u);
    }
    wr32(ctx.txMbox.va + kTxMboxCmdWord, 1u);

    bool done = false;
    for (unsigned t = 0; t < 500; ++t) {
        st = rd32(sh + 0x04);
        if (st & 1u) { done = true; break; }
        IODelay(100);
    }
    if (!done) return -110;
    if (st & 2u) return -5;

    uint32_t rlen = rd32(sh + 0x14);
    if (rlen < 8u || rlen > 0x64u || (rlen & 3u)) return -22;
    unsigned words = (rlen - 4u) / 4u;
    uint32_t status = rd32(sh + 0x1c);
    if (words - 1 > maxRxWords) return -22;
    if (outRxWords) *outRxWords = words - 1;
    for (unsigned i = 1; i < words && (i - 1) < maxRxWords; ++i) {
        rxWords[i - 1] = rd32(sh + 0x1c + i * 4u);
    }
    return (int32_t)status;
}

// ============================================================================
// Event-driven PELT / schedutil state shared with XNU sched_perfcontrol
// ============================================================================
Tracker gTracker;

struct SchedState {
    OppTable domains[2]{};
    uintptr_t fcBaseVa[2]{};
    uint32_t fcSetReady[2]{};
    int8_t coreDomain[Tracker::kCores]{};
    uint64_t domainMask[2]{};
    uint32_t maxKhz[2]{};
    uint32_t curKhz[2]{};
    uint32_t backgroundKhz[2]{}; // what Utility/Background work alone may ask for, 0: anything
    SchedutilDomain sched[2]{};
    IOSimpleLock *fcLock[2]{};
    uint64_t levelChanges[2]{};
    uint64_t cswUpdates[2]{};
    uint64_t inputBoostDurationAbs = 0;
    uint64_t inputBoosts = 0;
    uint32_t callbackState = 0; // bit 0 admits callbacks, upper bits count active entrants
    uint32_t fastSwitchReady = 0;
} gSched;

constexpr uint32_t kOpen = 1u;
constexpr uint32_t kUser = 2u;

struct CallbackScope {
    const bool admitted = (__atomic_fetch_add(&gSched.callbackState, kUser, __ATOMIC_ACQUIRE) & kOpen) != 0;
    ~CallbackScope() { __atomic_fetch_sub(&gSched.callbackState, kUser, __ATOMIC_RELEASE); }
    bool accepts(uint64_t timestamp) const {
        return admitted && timestamp > gTracker.base;
    }
};

struct FcGuard {
    IOSimpleLock *lock;
    IOInterruptState state;
    explicit FcGuard(IOSimpleLock *l) : lock(l), state(IOSimpleLockLockDisableInterrupt(l)) {}
    ~FcGuard() { IOSimpleLockUnlockEnableInterrupt(lock, state); }
    FcGuard(const FcGuard &) = delete;
    FcGuard &operator=(const FcGuard &) = delete;
};

inline bool fcSetLevelRaw(unsigned d, uint32_t perfVal) {
    if (d >= 2u) return false;
    const uintptr_t va = __atomic_load_n(&gSched.fcBaseVa[d], __ATOMIC_ACQUIRE);
    if (!va) return false;
    wr32(va + kFcCmdOff, perfVal);
    wr32(va + kFcDbOff, kFcDbSet);
    return true;
}

inline int commitFastLocked(unsigned d, uint32_t target, FastRequest req) {
    auto &dom = gSched.domains[d];
    auto &ds = gSched.sched[d];
    if (!dom.count || !__atomic_load_n(&gSched.fcSetReady[d], __ATOMIC_ACQUIRE)) return -1;
    target = ds.clampLevel(target);
    const uint32_t current = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
    if ((req == FastRequest::RiseOnly && target <= current) ||
        (req == FastRequest::Demand && target == current)) {
        return -1;
    }
    const uint64_t nowAbs = mach_absolute_time();
    const bool rising = target > current;
    if (req != FastRequest::Clamp && !ds.shouldUpdate(nowAbs, rising)) return -1;
    if (!fcSetLevelRaw(d, dom.levels[target].perfVal)) return -1;
    const uint64_t doneAbs = mach_absolute_time();
    __atomic_store_n(&ds.lastUpdate, doneAbs, __ATOMIC_RELEASE);
    __atomic_store_n(&ds.nextLevel, target, __ATOMIC_RELEASE);
    const uint32_t khz = dom.levels[target].khz;
    __atomic_store_n(&gSched.curKhz[d], khz, __ATOMIC_RELEASE);
    __atomic_store_n(&gCpuLiveMHz[d], khz / 1000u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gSched.levelChanges[d], 1u, __ATOMIC_RELAXED);
    return static_cast<int>(target);
}

inline uint32_t currentMode() {
    const uint32_t mode = __atomic_load_n(&iceland_perf_mode, __ATOMIC_RELAXED);
    const bool lpm = (&iceland_pm_lpm && __atomic_load_n(&iceland_pm_lpm, __ATOMIC_RELAXED));
    return iceland_cpu_gov::effectiveMode(mode, lpm);
}

inline uint32_t computeExtraFloorKhz(unsigned d, uint64_t nowAbs, uint32_t perfMode, uint32_t capKhz) {
    uint32_t floor = 0u;
    const bool bootBoost = (nowAbs < __atomic_load_n(&gBootBoostUntilAbs, __ATOMIC_ACQUIRE));
    const bool gpuLight  = (nowAbs < __atomic_load_n(&gGpuLightUntilAbs, __ATOMIC_ACQUIRE));
    const bool gpuHeavy  = (nowAbs < __atomic_load_n(&gGpuHeavyUntilAbs, __ATOMIC_ACQUIRE));
    const bool lpmActive = perfMode == 0u;

    if (bootBoost && perfMode < 2u) {
        const uint32_t bf = d ? 1230000u : 1380000u;
        if (bf > floor) floor = bf;
    } else if (perfMode >= 3u && d == 1u) {
        floor = capKhz;
    }
    if (gpuHeavy) {
        uint32_t gf = 0u;
        if (perfMode >= 2u) gf = d ? 3400000u : 3000000u;
        else if (!lpmActive) gf = d ? 2700000u : 2500000u;
        if (gf > floor) floor = gf;
    } else if (gpuLight) {
        uint32_t lf = 0u;
        if (lpmActive) lf = d ? 800000u : 1200000u;
        else if (perfMode >= 2u) lf = d ? 1500000u : 2000000u;
        else lf = d ? 1500000u : 1480000u;
        if (lf > floor) floor = lf;
    }
    return floor > capKhz ? capKhz : floor;
}

ThreadLoad *threadLoad(struct perfcontrol_thread_data *thread) {
    return thread && thread->perfctl_class != PERFCONTROL_CLASS_IDLE
               ? static_cast<ThreadLoad *>(thread->perfctl_state)
               : nullptr;
}

bool interactiveFloorEligible(const struct perfcontrol_thread_data *thread) {
    return thread &&
           thread->perfctl_class != PERFCONTROL_CLASS_IDLE &&
           thread->perfctl_class != PERFCONTROL_CLASS_BACKGROUND &&
           thread->perfctl_class != PERFCONTROL_CLASS_UTILITY;
}

void updateFrequency(perfcontrol_event event, uint32_t cpu, uint64_t timestamp,
                     ThreadLoad *off, ThreadLoad *on, bool floorEligible, uint64_t onWait) {
    const int8_t d = cpu < Tracker::kCores ? gSched.coreDomain[cpu] : -1;
    const uint32_t curKhz = d >= 0 ? __atomic_load_n(&gSched.curKhz[d], __ATOMIC_RELAXED) : 0u;
    const uint32_t maxKhz = d >= 0 ? gSched.maxKhz[d] : 0u;
    const bool quantum = (event == QUANTUM_EXPIRY);
    if (!quantum) {
        gTracker.contextSwitch(cpu, timestamp, off, on, curKhz, maxKhz, floorEligible, onWait);
    }
    if (d < 0 || !gSched.domains[d].count ||
        !__atomic_load_n(&gSched.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&gSched.fcSetReady[d], __ATOMIC_ACQUIRE) ||
        !gSched.fcLock[d]) {
        return;
    }
    const unsigned domIdx = static_cast<unsigned>(d);
    auto &ds = gSched.sched[domIdx];
    const uint64_t nowAbs = mach_absolute_time();
    if (!ds.shouldUpdate(nowAbs, true)) return;

    const auto &dom = gSched.domains[domIdx];
    const uint32_t perfMode = currentMode();
    const uint32_t capIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
    const uint32_t capKhz = capIdx < dom.count ? dom.levels[capIdx].khz : maxKhz;
    const uint32_t extraFloor = computeExtraFloorKhz(domIdx, nowAbs, perfMode, capKhz);
    const uint32_t reqKhz = gTracker.domainDemandKhz(gSched.domainMask[domIdx], timestamp,
                                                     curKhz, maxKhz, capKhz, domIdx, perfMode, extraFloor,
                                                     __atomic_load_n(&gSched.backgroundKhz[domIdx], __ATOMIC_RELAXED));
    const uint32_t target = ds.clampLevel(iceland_cpu_gov::slowestAtLeast(dom, reqKhz));
    const uint32_t curTarget = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
    if (target == curTarget || (quantum && target < curTarget)) return;
    const bool rising = target > curTarget;
    if (!ds.shouldUpdate(nowAbs, rising)) return;

    const FastRequest req = quantum ? FastRequest::RiseOnly : FastRequest::Demand;
    if (quantum) {
        if (!IOSimpleLockTryLock(gSched.fcLock[domIdx])) return;
        if ((__atomic_load_n(&gSched.callbackState, __ATOMIC_RELAXED) & kOpen) &&
            __atomic_load_n(&gSched.fastSwitchReady, __ATOMIC_ACQUIRE)) {
            (void)commitFastLocked(domIdx, target, req);
        }
        IOSimpleLockUnlock(gSched.fcLock[domIdx]);
    } else {
        FcGuard guard(gSched.fcLock[domIdx]);
        if ((__atomic_load_n(&gSched.callbackState, __ATOMIC_RELAXED) & kOpen) &&
            __atomic_load_n(&gSched.fastSwitchReady, __ATOMIC_ACQUIRE)) {
            if (commitFastLocked(domIdx, target, req) >= 0) {
                __atomic_fetch_add(&gSched.cswUpdates[domIdx], 1u, __ATOMIC_RELAXED);
            }
        }
    }
}

void contextSwitch(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t,
                   struct perfcontrol_thread_data *offcore, struct perfcontrol_thread_data *oncore,
                   struct perfcontrol_cpu_counters *, uint64_t *) {
    CallbackScope scope;
    if (!scope.accepts(timestamp)) return;
    updateFrequency(event, cpu, timestamp, threadLoad(offcore), threadLoad(oncore),
                    interactiveFloorEligible(oncore), oncore ? oncore->scheduling_latency_at_same_basepri : 0ULL);
}

void stateUpdate(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t,
                 struct perfcontrol_thread_data *thread, uint64_t *) {
    CallbackScope scope;
    if (!scope.accepts(timestamp)) return;
    if (event == QUANTUM_EXPIRY && threadLoad(thread)) {
        updateFrequency(event, cpu, timestamp, nullptr, nullptr, false, 0ULL);
    }
}

void raiseToBoost(uint64_t nowAbs) {
    const uint32_t perfMode = currentMode();
    for (unsigned d = 0; d < 2u; ++d) {
        const auto &dom = gSched.domains[d];
        if (!dom.count || !__atomic_load_n(&gSched.fcSetReady[d], __ATOMIC_ACQUIRE) || !gSched.fcLock[d]) continue;
        auto &ds = gSched.sched[d];
        const uint32_t wantKhz = iceland_cpu_gov::boostTargetKhz(d, perfMode, gSched.maxKhz[d]);
        const uint32_t target = ds.clampLevel(iceland_cpu_gov::slowestAtLeast(dom, wantKhz));
        if (target <= __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)) continue;
        if (!ds.shouldUpdate(nowAbs)) continue;
        FcGuard guard(gSched.fcLock[d]);
        if ((__atomic_load_n(&gSched.callbackState, __ATOMIC_RELAXED) & kOpen) &&
            __atomic_load_n(&gSched.fastSwitchReady, __ATOMIC_ACQUIRE)) {
            (void)commitFastLocked(d, target, FastRequest::RiseOnly);
        }
    }
}

struct sched_perfcontrol_callbacks gCallbacks;

void registerPerfcontrol() {
    gCallbacks = {};
    gCallbacks.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_5;
    gCallbacks.csw = contextSwitch;
    gCallbacks.state_update = stateUpdate;
    __atomic_fetch_or(&gSched.callbackState, kOpen, __ATOMIC_RELEASE);
    sched_perfcontrol_register_callbacks(&gCallbacks, sizeof(ThreadLoad));
}

void cpufreqWorker(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    unsigned capMHz = 0;
    (void)PE_parse_boot_argn("cpufreq-cap", &capMHz, sizeof capMHz);
    IOSleep(1200);

    ScmiCtx ctx;
    if (!mapWin(ctx.sram, kPdpSramBase, kPdpSramSize) ||
        !mapWin(ctx.txMbox, kPdpTxMboxBase, kPdpTxMboxSize)) {
        iceland_power_log("[cpufreq] MMIO map failed\n");
        thread_terminate(current_thread());
        return;
    }

    const uint32_t initSt = rd32(ctx.sram.va + kPdpTxShmemOff + 0x04);
    iceland_power_log("[cpufreq] SM8850P PDP-SCMI probe mode=%u cap=%uMHz shmem_st=0x%08x\n",
                      mode, capMHz, initSt);

    uint32_t rx[20] = {};
    unsigned rxN = 0;
    int rc = scmiXfer(ctx, kProtoBase, kMsgVersion, nullptr, 0, rx, 20, &rxN);
    if (rc == -110) {
        ctx.use64Doorbell = true;
        iceland_power_log("[cpufreq] PDP-SCMI base version timeout on +0x104 (st=0x%08x), retrying 64b doorbell\n",
                          rd32(ctx.sram.va + kPdpTxShmemOff + 0x04));
        wr32(ctx.sram.va + kPdpTxShmemOff + 0x04, 1u);
        rc = scmiXfer(ctx, kProtoBase, kMsgVersion, nullptr, 0, rx, 20, &rxN);
    }
    if (rc != 0) {
        iceland_power_log("[cpufreq] PDP-SCMI BASE_VERSION failed rc=%d (st=0x%08x)\n",
                          rc, rd32(ctx.sram.va + kPdpTxShmemOff + 0x04));
        thread_terminate(current_thread());
        return;
    }
    const uint32_t baseVer = rxN >= 1 ? rx[0] : 0;

    uint32_t perfVer = 0, perfAttr = 0;
    rc = scmiXfer(ctx, kProtoPerf, kMsgVersion, nullptr, 0, rx, 20, &rxN);
    if (rc == 0 && rxN >= 1) perfVer = rx[0];
    rc = scmiXfer(ctx, kProtoPerf, kMsgAttributes, nullptr, 0, rx, 20, &rxN);
    if (rc == 0 && rxN >= 1) perfAttr = rx[0];
    const unsigned numDomains = perfAttr & 0xffffu;
    iceland_power_log("[cpufreq] PDP-SCMI ready base=0x%x perf=0x%x domains=%u (attr=0x%08x)\n",
                      baseVer, perfVer, numDomains, perfAttr);

    Win fcWin[2], tsensWin[2];
    fcWin[0].va = ctx.txMbox.va;
    (void)mapWin(fcWin[1], kFcPageBase[1], 0x1000ULL);
    (void)mapWin(tsensWin[0], kTsensBase[0], 0x1000ULL);
    (void)mapWin(tsensWin[1], kTsensBase[1], 0x1000ULL);

    for (unsigned d = 0; d < 2u; ++d) {
        __atomic_store_n(&gSched.fcBaseVa[d], fcWin[d].va, __ATOMIC_RELEASE);
        __atomic_store_n(&gSched.fcSetReady[d], fcWin[d].va != 0 ? 1u : 0u, __ATOMIC_RELEASE);
    }

    auto readDomainTempDeci = [&](unsigned d) -> int32_t {
        if (d >= 2u || !tsensWin[d].va) return -1000;
        int32_t hottest = -1000;
        for (uint32_t i = 0; i < kTsensCount[d]; ++i) {
            uint32_t v = rd32(tsensWin[d].va + 0xa0u + 4u * i);
            if (!(v & (1u << 21))) continue;
            int32_t deci = (int32_t)((v & 0xfffu) << 20) >> 20;
            if (deci > hottest) hottest = deci;
        }
        return hottest;
    };

    uint32_t bootCapIdx[2] = { 0u, 0u };
    uint32_t domCurIdx[2]  = { 0u, 0u };
    const unsigned scanDomains = numDomains > 2u ? 2u : numDomains;

    iceland_cpu_gov::CpuCaps caps[2] = {};
    for (unsigned d = 0; d < scanDomains; ++d) {
        uint32_t domArg = d;
        char domName[17] = {};
        uint32_t domFlags = 0, domSustainedKHz = 0, domSustainedPerf = 0, domMult = 0;
        if (scmiXfer(ctx, kProtoPerf, kPerfDomainAttrs, &domArg, 1, rx, 20, &rxN) == 0 && rxN >= 5) {
            domFlags = rx[0];
            domSustainedKHz = rx[2];
            domSustainedPerf = rx[3];
            if (rxN >= 8) memcpy(domName, &rx[4], 16);
            domName[16] = 0;
            if (rxN >= 9) domMult = rx[8];
        }

        const int curRc = scmiXfer(ctx, kProtoPerf, kPerfLevelGet, &domArg, 1, rx, 20, &rxN);
        const unsigned curWords = rxN;
        const uint32_t curLevel = (!curRc && curWords) ? rx[0] : 0u;
        OppTable &dom = gSched.domains[d];
        dom = {};
        bool extended = false, complete = false;
        uint32_t maxOppPerf = domSustainedPerf;
        uint32_t maxOppKHz  = domSustainedKHz;
        uint32_t totalOpps  = 0u;
        uint32_t nextIdx    = 0u;

        for (unsigned page = 0; page < 32u; ++page) {
            uint32_t descArgs[2] = { d, nextIdx };
            uint32_t descRx[24] = {};
            unsigned descN = 0;
            if (scmiXfer(ctx, kProtoPerf, kPerfDescribeLevels, descArgs, 2, descRx, 24, &descN) != 0 || descN < 4) {
                break;
            }
            const uint32_t numRet = descRx[0] & 0xfffu;
            const uint32_t numRem = (descRx[0] >> 16) & 0xffffu;
            if (numRet == 0u) break;
            const unsigned stride = iceland_cpu_gov::descriptorStride(descN, numRet);
            if (stride == 5) extended = true;
            if (page == 0u && descN >= 6u) {
                iceland_power_log("[cpufreq] dom%u desc0 n=%u num=0x%x stride=%u w=(%u,%u,%u,%u,%u | %u,%u,%u,%u,%u)\n",
                                  d, descN, descRx[0], stride,
                                  descRx[1], descRx[2], descRx[3], descRx[4], descRx[5],
                                  descN > 6 ? descRx[6] : 0u, descN > 7 ? descRx[7] : 0u,
                                  descN > 8 ? descRx[8] : 0u, descN > 9 ? descRx[9] : 0u,
                                  descN > 10 ? descRx[10] : 0u);
            }
            if (stride == 0u) break;
            for (uint32_t k = 0; k < numRet; ++k) {
                const uint32_t base = 1u + k * stride;
                OppLevel opp;
                if (!iceland_cpu_gov::decodeOpp(&descRx[base], stride, domSustainedPerf,
                                                domSustainedKHz, domMult, opp)) continue;
                if (opp.perfVal > maxOppPerf) maxOppPerf = opp.perfVal;
                if (opp.khz > maxOppKHz) maxOppKHz = opp.khz;
                bool dup = false;
                for (uint32_t j = 0; j < dom.count; ++j) {
                    if (dom.levels[j].perfVal == opp.perfVal) { dup = true; break; }
                }
                if (!dup && dom.count < iceland_cpu_gov::kMaxOpps) {
                    dom.levels[dom.count++] = opp;
                }
            }
            totalOpps += numRet;
            nextIdx += numRet;
            if (numRem == 0u) {
                complete = true;
                break;
            }
        }

        const bool indexedProtocol = extended || (perfVer >> 16) >= 4u;
        if (indexedProtocol && (!complete || dom.count < 2)) {
            iceland_power_log("[cpufreq] dom%u incomplete SCMI table, skipping frequency control\n", d);
            dom.count = 0;
            __atomic_store_n(&gSched.fcSetReady[d], 0u, __ATOMIC_RELEASE);
            continue;
        }

        // Insertion sort ascending by frequency (tie-break by perfVal)
        for (uint32_t i = 1; i < dom.count; ++i) {
            OppLevel key = dom.levels[i];
            uint32_t j = i;
            while (j > 0 && (dom.levels[j - 1].khz > key.khz ||
                             (dom.levels[j - 1].khz == key.khz && dom.levels[j - 1].perfVal > key.perfVal))) {
                dom.levels[j] = dom.levels[j - 1];
                --j;
            }
            dom.levels[j] = key;
        }

        // Retain legacy fallback only. Never synthesize fast-channel IDs for indexed v4.
        if (!indexedProtocol && dom.count < 2u && maxOppPerf >= 1u && maxOppKHz > 0u) {
            dom.count = 0u;
            const uint32_t step = (maxOppPerf > iceland_cpu_gov::kMaxOpps) ? ((maxOppPerf + iceland_cpu_gov::kMaxOpps - 1u) / iceland_cpu_gov::kMaxOpps) : 1u;
            for (uint32_t pv = 1u; pv <= maxOppPerf && dom.count < iceland_cpu_gov::kMaxOpps; pv += step) {
                const uint32_t khz = static_cast<uint32_t>(((uint64_t)pv * maxOppKHz) / maxOppPerf);
                dom.levels[dom.count++] = { pv, khz, 1000u };
            }
            if (dom.count && dom.levels[dom.count - 1u].perfVal != maxOppPerf && dom.count < iceland_cpu_gov::kMaxOpps) {
                dom.levels[dom.count++] = { maxOppPerf, maxOppKHz, 1000u };
            }
        }

        // Hardware max kHz is NEVER distorted by cpufreq-cap!
        gSched.maxKhz[d] = dom.count ? dom.levels[dom.count - 1u].khz : maxOppKHz;
        bootCapIdx[d] = dom.count
                            ? (capMHz ? iceland_cpu_gov::fastestAtMost(dom, capMHz * 1000u) : (dom.count - 1u))
                            : 0u;

        uint32_t curIdx = 0;
        const bool curKnown = iceland_cpu_gov::readLevel(dom, curRc, curWords, curLevel, curIdx);
        domCurIdx[d] = curIdx;

        const uint32_t capKhz = dom.count ? dom.levels[bootCapIdx[d]].khz : gSched.maxKhz[d];
        iceland_power_log("[cpufreq] dom%u '%s' flags=0x%x opps=%u(tbl=%u) sust=%uMHz(%u) hwmax=%uMHz(%u) mult=%u cur=%u(%uMHz) cap=%u(%uMHz)\n",
                          d, domName, domFlags, totalOpps, dom.count, domSustainedKHz / 1000u, domSustainedPerf,
                          gSched.maxKhz[d] / 1000u, maxOppPerf, domMult,
                          curLevel, (curKnown ? dom.levels[curIdx].khz / 1000u : 0u),
                          (dom.count ? dom.levels[bootCapIdx[d]].perfVal : 0u), capKhz / 1000u);

        if (dom.count) caps[d].init(dom, d, bootCapIdx[d]);
        if (mode >= 2u && dom.count >= 2u) {
            uint32_t initIdx = iceland_cpu_gov::slowestAtLeast(dom, 2000000u);
            initIdx = caps[d].effective(initIdx < bootCapIdx[d] ? initIdx : bootCapIdx[d],
                                        currentMode(), true, false);
            const uint32_t probePerf = dom.levels[initIdx].perfVal;
            bool usedFc = fcSetLevelRaw(d, probePerf);
            int setRc = 0;
            if (!usedFc) {
                uint32_t setArgs[2] = { d, probePerf };
                setRc = scmiXfer(ctx, kProtoPerf, kPerfLevelSet, setArgs, 2, rx, 20, &rxN);
            }
            IOSleep(20);
            const int getRc = scmiXfer(ctx, kProtoPerf, kPerfLevelGet, &domArg, 1, rx, 20, &rxN);
            const uint32_t afterLevel = (!getRc && rxN) ? rx[0] : 0u;
            uint32_t afterIdx = setRc == 0 ? initIdx : curIdx;
            const bool known = iceland_cpu_gov::readLevel(dom, getRc, rxN, afterLevel, afterIdx);
            domCurIdx[d] = afterIdx;
            iceland_power_log("[cpufreq] dom%u %s=%u(%uMHz) rc=%d -> read=%d known=%u level=%u(%uMHz) t=%d.%dC\n",
                              d, usedFc ? "fc_set" : "set", probePerf, dom.levels[initIdx].khz / 1000u, setRc,
                              getRc, known ? 1u : 0u, afterLevel, known ? dom.levels[afterIdx].khz / 1000u : 0u,
                              readDomainTempDeci(d) / 10, (readDomainTempDeci(d) < 0 ? -readDomainTempDeci(d) : readDomainTempDeci(d)) % 10);
        }
    }

    if (mode >= 2u && (tsensWin[0].va || tsensWin[1].va) &&
        (gSched.domains[0].count >= 2u || gSched.domains[1].count >= 2u)) {
        iceland_cpu_gov::CpuThermal thermal[2] = {};
        for (unsigned d = 0; d < 2u; ++d) {
            if (!gSched.fcLock[d]) gSched.fcLock[d] = IOSimpleLockAlloc();
            const auto &dom = gSched.domains[d];
            if (!dom.count) continue;
            gSched.sched[d].rateLimitAbs = absFromMs(iceland_cpu_gov::kUpRateLimitMs);
            gSched.sched[d].downRateLimitAbs = absFromMs(iceland_cpu_gov::kDownRateLimitBalMs);
            __atomic_store_n(&gSched.sched[d].nextLevel, domCurIdx[d], __ATOMIC_RELEASE);
            thermal[d].level = bootCapIdx[d];
            const uint32_t initial = caps[d].effective(bootCapIdx[d], currentMode(), true, false);
            __atomic_store_n(&gSched.sched[d].maxLevel, initial, __ATOMIC_RELEASE);
            __atomic_store_n(&gSched.curKhz[d], dom.levels[domCurIdx[d]].khz, __ATOMIC_RELEASE);
            __atomic_store_n(&gCpuLiveMaxMHz[d], gSched.maxKhz[d] / 1000u, __ATOMIC_RELEASE);
            __atomic_store_n(&gCpuLiveMHz[d], dom.levels[domCurIdx[d]].khz / 1000u, __ATOMIC_RELEASE);
        }

        // Core topology: CPU 0..5 -> Cluster 0 (6x Oryon M), CPU 6..7 -> Cluster 1 (2x Oryon P)
        for (unsigned cpu = 0; cpu < Tracker::kCores; ++cpu) gSched.coreDomain[cpu] = -1;
        for (unsigned cpu = 0; cpu < 6u; ++cpu) gSched.coreDomain[cpu] = 0;
        for (unsigned cpu = 6; cpu < 8u; ++cpu) gSched.coreDomain[cpu] = 1;
        gSched.domainMask[0] = 0x3full;
        gSched.domainMask[1] = 0xc0ull;
        nanoseconds_to_absolutetime(32ull * NSEC_PER_MSEC, &gTracker.halfLife);
        gTracker.base = mach_absolute_time();
        gSched.inputBoostDurationAbs = absFromMs(iceland_cpu_gov::kInputBoostDurationMs);

        // 10 s moderate boot floor + 60 s quiet boot cap (2.2 GHz)
        const uint64_t bootAbs = mach_absolute_time();
        __atomic_store_n(&gBootBoostUntilAbs, bootAbs + absFromMs(10000ULL), __ATOMIC_RELEASE);
        __atomic_store_n(&gBootCapUntilAbs,   bootAbs + absFromMs(60000ULL), __ATOMIC_RELEASE);

        if (gSched.fcLock[0] && gSched.fcLock[1]) {
            registerPerfcontrol();
            if (&sched_perfcontrol_inherit_recommendation_from_tg) {
                // Let Utility/Background use the scheduler default instead of inheriting a group override.
                sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_UTILITY, FALSE);
                sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_BACKGROUND, FALSE);
            }
            __atomic_store_n(&gSched.fastSwitchReady, 1u, __ATOMIC_RELEASE);
            iceland_power_log("[cpufreq] PELT/schedutil active (halfLife=32ms d0_hwmax=%uMHz d1_hwmax=%uMHz d0_cap=%uMHz d1_cap=%uMHz)\n",
                              gSched.maxKhz[0] / 1000u, gSched.maxKhz[1] / 1000u,
                              gSched.domains[0].count ? gSched.domains[0].levels[bootCapIdx[0]].khz / 1000u : 0u,
                              gSched.domains[1].count ? gSched.domains[1].levels[bootCapIdx[1]].khz / 1000u : 0u);
        } else {
            iceland_power_log("[cpufreq] fcLock alloc failed; running thermal monitor only\n");
        }

        uint32_t idleMsArg = iceland_cpu_gov::CpuMonitorIdleBackoff::kDefaultLongMs;
        (void)PE_parse_boot_argn("iceland-cpu-idle-ms", &idleMsArg, sizeof idleMsArg);
        iceland_cpu_gov::CpuMonitorIdleBackoff idleBackoff;
        idleBackoff.longMs = iceland_cpu_gov::CpuMonitorIdleBackoff::clamp(idleMsArg);

        uint32_t cpuDarkArg = 0u;
        (void)PE_parse_boot_argn("iceland-cpu-dark", &cpuDarkArg, sizeof cpuDarkArg);
        const bool cpuDarkEnabled = (cpuDarkArg == 1u);
        __atomic_store_n(&gCpuDarkEnabled, cpuDarkEnabled ? 1u : 0u, __ATOMIC_RELEASE);
        iceland_cpu_gov::CpuDarkCapPolicy darkCap;
        uint32_t darkCapIdx[2] = { bootCapIdx[0], bootCapIdx[1] };
        for (unsigned d = 0; d < scanDomains; ++d) {
            const auto &dom = gSched.domains[d];
            if (!dom.count) continue;
            const uint32_t idx = iceland_cpu_gov::fastestAtMost(
                dom, d ? iceland_cpu_gov::CpuDarkCapPolicy::kDarkDom1Khz
                       : iceland_cpu_gov::CpuDarkCapPolicy::kDarkDom0Khz);
            darkCapIdx[d] = idx < bootCapIdx[d] ? idx : bootCapIdx[d];
        }
        iceland_power_log("[cpufreq] monitor idle_ms=%u dark_cap=%u\n",
                          idleBackoff.longMs ? idleBackoff.longMs : iceland_cpu_gov::CpuMonitorIdleBackoff::kNormalMs,
                          cpuDarkEnabled ? 1u : 0u);

        bool throttled[2] = {};
        iceland_cpu_gov::CpuHeatBudget budget[2] = {};
        bool budgetLimits[2] = {};
        sysctl_register_oid(&sysctl__kern_iceland_cpu_adaptive);
        sysctl_register_oid(&sysctl__kern_iceland_cpu_heat);
        iceland_cpu_gov::CpuBandwidthPolicy bwPolicy{};
        bool lastBwBusy = false;
        bool lastBwFlat = false;
        uint64_t lastThermalUpNs = 0;
        uint64_t lastLogNs = 0;
        uint64_t lastLoopNs = nowNs();
        uint32_t pollMs = iceland_cpu_gov::CpuMonitorIdleBackoff::kNormalMs;
        __atomic_store_n(&gCpuWorkerReady, 1u, __ATOMIC_RELEASE);

        // Adaptive 200 ms..idle_ms thermal guard, ceiling enforcement, and telemetry loop (csw handles scaling).
        for (;;) {
            if (__atomic_load_n(&gCpuSleepLocked, __ATOMIC_ACQUIRE) != 0u) {
                bwPolicy.reset();
                if (lastBwFlat) {
                    lastBwFlat = false;
                    if (&baldur_gpu_cpu_flat) baldur_gpu_cpu_flat(false);
                }
                if (lastBwBusy) {
                    lastBwBusy = false;
                    if (&baldur_gpu_cpu_busy) baldur_gpu_cpu_busy(false);
                }
                for (unsigned d = 0; d < scanDomains; ++d) {
                    if (!gSched.domains[d].count || !gSched.fcLock[d]) continue;
                    FcGuard guard(gSched.fcLock[d]);
                    (void)commitFastLocked(d, 0u, FastRequest::Clamp);
                }
                __atomic_store_n(&gCpuSleepParked, 1u, __ATOMIC_RELEASE);
                while (__atomic_load_n(&gCpuSleepLocked, __ATOMIC_ACQUIRE) != 0u) {
                    uint64_t sleepDl = 0;
                    clock_interval_to_deadline(200, NSEC_PER_MSEC, &sleepDl);
                    (void)assert_wait_deadline(event_t(&gBoostWait), THREAD_UNINT, sleepDl);
                    thread_block(THREAD_CONTINUE_NULL);
                }
                __atomic_store_n(&gCpuSleepParked, 0u, __ATOMIC_RELEASE);
                continue;
            }

            uint64_t deadline = 0;
            clock_interval_to_deadline(pollMs, NSEC_PER_MSEC, &deadline);
            (void)assert_wait_deadline(event_t(&gBoostWait), THREAD_UNINT, deadline);
            thread_block(THREAD_CONTINUE_NULL);

            if (__atomic_load_n(&gCpuSleepLocked, __ATOMIC_ACQUIRE) != 0u) continue;

            const uint64_t nowAbs = mach_absolute_time();
            const uint64_t tNs = nowNs();
            const uint64_t rawDtMs = tNs > lastLoopNs ? (tNs - lastLoopNs) / 1000000ULL : 0ULL;
            const uint32_t dtMs = rawDtMs > 10000ULL ? 10000u : static_cast<uint32_t>(rawDtMs);
            lastLoopNs = tNs;
            const bool allowClimb = (lastThermalUpNs == 0 || (tNs - lastThermalUpNs) >= 500000000ULL);
            if (allowClimb) lastThermalUpNs = tNs;

            // Update domain utilization telemetry from PELT tracker snapshots
            uint32_t peakUtilPct = 0u;
            uint32_t totalUtilPct = 0u;
            for (unsigned d = 0; d < scanDomains; ++d) {
                uint32_t peakSlot = 0u;
                for (uint64_t m = gSched.domainMask[d]; m; m &= m - 1) {
                    const unsigned cpu = unsigned(__builtin_ctzll(m));
                    const uint32_t s = gTracker.sample(cpu, nowAbs);
                    if (s > peakSlot) peakSlot = s;
                    uint32_t corePct = (s * 100u) / iceland_cpu_gov::kSlotOne;
                    if (corePct > 100u) corePct = 100u;
                    totalUtilPct += corePct;
                }
                uint32_t pct = (peakSlot * 100u) / iceland_cpu_gov::kSlotOne;
                if (pct > 100u) pct = 100u;
                if (pct > peakUtilPct) peakUtilPct = pct;
                __atomic_store_n(&gCpuLiveUtilPct[d], pct, __ATOMIC_RELEASE);
            }

            int32_t temp[2] = { readDomainTempDeci(0), readDomainTempDeci(1) };
            const int32_t battT = (&iceland_battery_temp_deci) ? iceland_battery_temp_deci() : 250;
            if (temp[0] > -1000) __atomic_store_n(&gCpuLiveTempDeci[0], temp[0], __ATOMIC_RELEASE);
            if (temp[1] > -1000) __atomic_store_n(&gCpuLiveTempDeci[1], temp[1], __ATOMIC_RELEASE);
            const int32_t maxT = (temp[0] > temp[1]) ? temp[0] : temp[1];
            if (maxT > -1000) __atomic_store_n(&gSocMaxTempDeci, maxT, __ATOMIC_RELEASE);
            __atomic_fetch_add(&gCpuTempChecks, 1u, __ATOMIC_RELEASE);

            const bool thUnlock = (__atomic_load_n(&iceland_thermal_unlock, __ATOMIC_RELAXED) != 0u);
            const uint32_t pMode = currentMode();
            const bool bootBoost = (nowAbs < __atomic_load_n(&gBootBoostUntilAbs, __ATOMIC_ACQUIRE));
            const bool bootCap   = (nowAbs < __atomic_load_n(&gBootCapUntilAbs, __ATOMIC_ACQUIRE));
            const bool wakeQuiet = (nowAbs < __atomic_load_n(&gWakeCapUntilAbs, __ATOMIC_ACQUIRE));
            const bool gpuHeavy  = (nowAbs < __atomic_load_n(&gGpuHeavyUntilAbs, __ATOMIC_ACQUIRE));
            const bool gpuLight  = (nowAbs < __atomic_load_n(&gGpuLightUntilAbs, __ATOMIC_ACQUIRE));
            const bool inputActive = (nowAbs < __atomic_load_n(&gTracker.inputBoostUntilAbs, __ATOMIC_ACQUIRE));
            const bool isDark = (&iceland_backlight_is_dark && iceland_backlight_is_dark());
            bwPolicy.update(isDark, peakUtilPct, totalUtilPct, dtMs);
            if (bwPolicy.busy != lastBwBusy) {
                lastBwBusy = bwPolicy.busy;
                if (&baldur_gpu_cpu_busy) baldur_gpu_cpu_busy(lastBwBusy);
            }
            if (bwPolicy.flat != lastBwFlat) {
                lastBwFlat = bwPolicy.flat;
                if (&baldur_gpu_cpu_flat) baldur_gpu_cpu_flat(lastBwFlat);
            }
            const bool darkCapHeld = cpuDarkEnabled && !inputActive && darkCap.hold(isDark, peakUtilPct, dtMs);
            const auto limits = iceland_cpu_gov::cpuLimits(pMode, thUnlock);
            const bool adaptive = pMode == 1u && !thUnlock && __atomic_load_n(&gAdaptive, __ATOMIC_RELAXED) != 0;
            // Somebody waits for the boot as for a touch.
            const bool interactive = inputActive || gpuHeavy || gpuLight || bootCap;

            for (unsigned d = 0; d < scanDomains; ++d) {
                const auto &dom = gSched.domains[d];
                if (!dom.count) continue;
                __atomic_store_n(&gSched.sched[d].downRateLimitAbs,
                                 absFromMs(pMode == 0u ? iceland_cpu_gov::kDownRateLimitLpmMs
                                                       : iceland_cpu_gov::kDownRateLimitBalMs),
                                 __ATOMIC_RELEASE);
                thermal[d].sample(caps[d], pMode, thUnlock, temp[d], battT, tNs, allowClimb);
                const uint32_t cap = thermal[d].level;
                const bool nowThrot = cap < bootCapIdx[d];
                if (nowThrot != throttled[d]) {
                    throttled[d] = nowThrot;
                    iceland_power_log("[cpufreq] thermal dom%u die=%d batt=%d -> cap=%u(%uMHz)\n",
                                      d, temp[d], battT, dom.levels[cap].perfVal, dom.levels[cap].khz / 1000u);
                }

                uint32_t effCap = caps[d].effective(cap, pMode, bootCap,
                                                    wakeQuiet && !bootBoost && !gpuHeavy);
                budgetLimits[d] = false;
                if (adaptive) {
                    const uint32_t modeKhz = dom.levels[caps[d].balanced].khz;
                    const uint32_t heatKhz = budget[d].update(d, {temp[d], battT, interactive, modeKhz, dtMs});
                    const uint32_t heatIdx = iceland_cpu_gov::fastestAtMost(dom, heatKhz);
                    budgetLimits[d] = budget[d].limits(modeKhz);
                    if (heatIdx < effCap) effCap = heatIdx;
                } else {
                    budget[d].reset();
                }
                const uint32_t backgroundKhz = adaptive ? budget[d].backgroundKhz(d) : 0u;
                __atomic_store_n(&gSched.backgroundKhz[d], backgroundKhz, __ATOMIC_RELAXED);
                gHeatReport[d].predicted = budget[d].predicted;
                gHeatReport[d].aim = budget[d].aim;
                gHeatReport[d].capMHz = budget[d].capKhz / 1000u;
                gHeatReport[d].creditMs = budget[d].creditMs;
                gHeatReport[d].backgroundMHz = backgroundKhz / 1000u;
                if (darkCapHeld && darkCapIdx[d] < effCap) effCap = darkCapIdx[d];
                __atomic_store_n(&gSched.sched[d].maxLevel, effCap, __ATOMIC_RELEASE);
                if (gSched.fcLock[d] && __atomic_load_n(&gSched.sched[d].nextLevel, __ATOMIC_RELAXED) > effCap) {
                    FcGuard guard(gSched.fcLock[d]);
                    if (__atomic_load_n(&gSched.sched[d].nextLevel, __ATOMIC_RELAXED) > effCap) {
                        (void)commitFastLocked(d, effCap, FastRequest::Clamp);
                    }
                }
            }

            if (&iceland_thermal_update_iopm != nullptr) {
                uint32_t warn = 0u;
                if (maxT >= limits.emergency || battT >= iceland_cpu_gov::kBatteryEmergency) warn = 10u;
                else if (maxT >= limits.severe || battT >= iceland_cpu_gov::kBatterySevere) warn = 5u;
                uint32_t minPct = 100u;
                for (unsigned d = 0; d < scanDomains; ++d) {
                    const auto &dom = gSched.domains[d];
                    if (!dom.count) continue;
                    const uint32_t mhz = dom.levels[bootCapIdx[d]].khz / 1000u;
                    if (!mhz) continue;
                    const uint32_t p = (dom.levels[thermal[d].level].khz / 1000u * 100u + mhz / 2u) / mhz;
                    if (p < minPct) minPct = p;
                }
                iceland_thermal_update_iopm(warn, minPct);
            }

            bool belowTouch = false;
            for (unsigned d = 0; d < scanDomains; ++d)
                belowTouch |= budgetLimits[d] && budget[d].capKhz < iceland_cpu_gov::CpuHeatBudget::floorKhz(d, true);
            __atomic_store_n(&gBelowTouchFloor, belowTouch ? 1u : 0u, __ATOMIC_RELEASE);

            bool allAtFloor = true;
            bool anyThrottled = false;
            for (unsigned d = 0; d < scanDomains; ++d) {
                if (!gSched.domains[d].count) continue;
                if (__atomic_load_n(&gSched.sched[d].nextLevel, __ATOMIC_RELAXED) != 0u) allAtFloor = false;
                if (throttled[d] || budgetLimits[d]) anyThrottled = true;
            }
            const bool boostActive = bootBoost || gpuHeavy || gpuLight || inputActive;
            pollMs = idleBackoff.next(allAtFloor, peakUtilPct, anyThrottled, boostActive, maxT, battT, dtMs);

            if ((tNs - lastLogNs) >= 30000000000ULL) {
                lastLogNs = tNs;
                const uint32_t d0Cap = gSched.domains[0].count ? gSched.domains[0].levels[__atomic_load_n(&gSched.sched[0].maxLevel, __ATOMIC_RELAXED)].khz / 1000u : 0u;
                const uint32_t d1Cap = gSched.domains[1].count ? gSched.domains[1].levels[__atomic_load_n(&gSched.sched[1].maxLevel, __ATOMIC_RELAXED)].khz / 1000u : 0u;
                iceland_power_log("[cpufreq] live d0=%u/%uMHz(%u%%,%d.%dC,chg=%llu) d1=%u/%uMHz(%u%%,%d.%dC,chg=%llu) boost=%llu\n",
                                  __atomic_load_n(&gCpuLiveMHz[0], __ATOMIC_RELAXED), d0Cap,
                                  __atomic_load_n(&gCpuLiveUtilPct[0], __ATOMIC_RELAXED),
                                  temp[0] / 10, (temp[0] < 0 ? -temp[0] : temp[0]) % 10,
                                  (unsigned long long)__atomic_load_n(&gSched.levelChanges[0], __ATOMIC_RELAXED),
                                  __atomic_load_n(&gCpuLiveMHz[1], __ATOMIC_RELAXED), d1Cap,
                                  __atomic_load_n(&gCpuLiveUtilPct[1], __ATOMIC_RELAXED),
                                  temp[1] / 10, (temp[1] < 0 ? -temp[1] : temp[1]) % 10,
                                  (unsigned long long)__atomic_load_n(&gSched.levelChanges[1], __ATOMIC_RELAXED),
                                  (unsigned long long)__atomic_load_n(&gSched.inputBoosts, __ATOMIC_RELAXED));
            }
        }
    }

    thread_terminate(current_thread());
}
}  // namespace

extern "C" int32_t iceland_soc_max_temp_deci(void) {
    return __atomic_load_n(&gSocMaxTempDeci, __ATOMIC_ACQUIRE);
}

extern "C" int32_t iceland_cpu_temp_deci(unsigned domain) {
    if (domain >= 2u) return -1000;
    return __atomic_load_n(&gCpuLiveTempDeci[domain], __ATOMIC_ACQUIRE);
}

extern "C" uint32_t iceland_cpu_temp_checks(void) {
    return __atomic_load_n(&gCpuTempChecks, __ATOMIC_ACQUIRE);
}

extern "C" void iceland_cpu_telemetry(uint32_t out[8]) {
    if (!out) return;
    out[0] = __atomic_load_n(&gCpuLiveMHz[0], __ATOMIC_ACQUIRE);
    out[1] = __atomic_load_n(&gCpuLiveMaxMHz[0], __ATOMIC_ACQUIRE);
    out[2] = __atomic_load_n(&gCpuLiveUtilPct[0], __ATOMIC_ACQUIRE);
    out[3] = static_cast<uint32_t>(__atomic_load_n(&gCpuLiveTempDeci[0], __ATOMIC_ACQUIRE));
    out[4] = __atomic_load_n(&gCpuLiveMHz[1], __ATOMIC_ACQUIRE);
    out[5] = __atomic_load_n(&gCpuLiveMaxMHz[1], __ATOMIC_ACQUIRE);
    out[6] = __atomic_load_n(&gCpuLiveUtilPct[1], __ATOMIC_ACQUIRE);
    out[7] = static_cast<uint32_t>(__atomic_load_n(&gCpuLiveTempDeci[1], __ATOMIC_ACQUIRE));
}

extern "C" void iceland_cpufreq_sleep(bool entering) {
    if (!__atomic_load_n(&gCpuWorkerReady, __ATOMIC_ACQUIRE)) return;
    if (entering) {
        gTracker.clearInputBoost();
        __atomic_store_n(&gGpuLightUntilAbs, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&gGpuHeavyUntilAbs, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&gWakeCapUntilAbs, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&gCpuSleepParked, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gCpuSleepLocked, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSched.fastSwitchReady, 0u, __ATOMIC_RELEASE);
        thread_wakeup(event_t(&gBoostWait));
        for (unsigned w = 0u; w < 60u && __atomic_load_n(&gCpuSleepParked, __ATOMIC_ACQUIRE) == 0u; w += 2u) {
            IOSleep(2);
        }
        iceland_power_log("[cpufreq] sleep park -> d0=%uMHz d1=%uMHz (parked=%u)\n",
                          __atomic_load_n(&gCpuLiveMHz[0], __ATOMIC_ACQUIRE),
                          __atomic_load_n(&gCpuLiveMHz[1], __ATOMIC_ACQUIRE),
                          __atomic_load_n(&gCpuSleepParked, __ATOMIC_ACQUIRE));
    } else {
        gTracker.clearInputBoost();
        __atomic_store_n(&gGpuLightUntilAbs, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&gGpuHeavyUntilAbs, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&gWakeCapUntilAbs, mach_absolute_time() + absFromMs(5000ULL), __ATOMIC_RELEASE);
        __atomic_store_n(&gCpuSleepLocked, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gCpuSleepParked, 0u, __ATOMIC_RELEASE);
        if (gSched.fcLock[0] && gSched.fcLock[1]) {
            __atomic_store_n(&gSched.fastSwitchReady, 1u, __ATOMIC_RELEASE);
        }
        thread_wakeup(event_t(&gBoostWait));
    }
}

extern "C" void iceland_input_boost(uint32_t ms) {
    if (__atomic_load_n(&gCpuSleepLocked, __ATOMIC_ACQUIRE) != 0u) return;
    const uint32_t clampedMs = ms < 200u ? 200u : (ms > 600u ? 600u : ms);
    const uint64_t nowAbs = mach_absolute_time();
    if (__atomic_load_n(&gSched.fastSwitchReady, __ATOMIC_ACQUIRE) != 0u) {
        CallbackScope scope;
        if (scope.admitted) {
            gTracker.boostInput(nowAbs, absFromMs(clampedMs));
            __atomic_fetch_add(&gSched.inputBoosts, 1u, __ATOMIC_RELAXED);
            raiseToBoost(nowAbs);
            if (__atomic_load_n(&gBelowTouchFloor, __ATOMIC_ACQUIRE) != 0u ||
                (__atomic_load_n(&gCpuDarkEnabled, __ATOMIC_RELAXED) != 0u &&
                 &iceland_backlight_is_dark && iceland_backlight_is_dark())) {
                thread_wakeup(event_t(&gBoostWait));
            }
        }
    }
    if (&iceland_gpu_input_boost) {
        const uint32_t mode = currentMode();
        const uint32_t gpuMs = (mode == 0u) ? (ms > 200u ? 200u : ms)
                             : (mode == 1u) ? (ms < 300u ? 300u : (ms > 450u ? 450u : ms))
                                            : (ms < 500u ? 500u : (ms > 600u ? 600u : ms));
        iceland_gpu_input_boost(gpuMs);
    }
}

extern "C" void iceland_gpu_activity_notify(uint32_t busyPct) {
    if (__atomic_load_n(&gCpuSleepLocked, __ATOMIC_ACQUIRE) != 0u) return;
    const uint64_t nowAbs = mach_absolute_time();
    if (busyPct >= 50u) {
        const uint64_t until = nowAbs + absFromMs(320ULL);
        uint64_t prev = __atomic_load_n(&gGpuHeavyUntilAbs, __ATOMIC_RELAXED);
        if (until > prev) {
            __atomic_store_n(&gGpuHeavyUntilAbs, until, __ATOMIC_RELEASE);
            if (nowAbs >= prev) thread_wakeup(event_t(&gBoostWait));
        }
    } else if (busyPct >= 20u) {
        const uint64_t until = nowAbs + absFromMs(260ULL);
        uint64_t prev = __atomic_load_n(&gGpuLightUntilAbs, __ATOMIC_RELAXED);
        if (until > prev) {
            __atomic_store_n(&gGpuLightUntilAbs, until, __ATOMIC_RELEASE);
            if (nowAbs >= prev) thread_wakeup(event_t(&gBoostWait));
        }
    }
}

extern "C" void iceland_cpufreq_probe(void) {
    static bool started = false;
    if (started) return;
    unsigned mode = 0;
    if (!PE_parse_boot_argn("cpufreq", &mode, sizeof mode) || mode == 0u) return;
    started = true;
    thread_t th = nullptr;
    if (kernel_thread_start(cpufreqWorker, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)), &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
