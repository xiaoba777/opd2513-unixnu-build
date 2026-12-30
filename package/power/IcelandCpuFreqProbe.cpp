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
#include "IcelandCpuGovernor.h"

extern "C" {
volatile uint32_t iceland_thermal_unlock = 0u;
volatile uint32_t iceland_perf_mode = 1u; // 0=PowerSave, 1=Balanced, 2=Performance, 3=Extreme
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void iceland_cpufreq_probe(void);
void iceland_cpufreq_sleep(bool entering);
void iceland_input_boost(uint32_t ms);
void iceland_gpu_input_boost(uint32_t ms) __attribute__((weak_import));
void iceland_gpu_activity_notify(uint32_t busyPct);
int32_t iceland_soc_max_temp_deci(void);
int32_t iceland_cpu_temp_deci(unsigned domain);
uint32_t iceland_cpu_temp_checks(void);
int32_t iceland_battery_temp_deci(void) __attribute__((weak_import));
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
constexpr int32_t  kHotDeci       = 980;
constexpr int32_t  kCoolDeci      = 930;
constexpr int32_t  kTooHotDeci    = 1010;
constexpr int32_t  kEmergDeci     = 1040;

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
    if (rlen < 8u || rlen > 0x64u) return -22;
    unsigned words = (rlen - 4u) / 4u;
    uint32_t status = rd32(sh + 0x1c);
    if (outRxWords) *outRxWords = words > 1 ? words - 1 : 0;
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
    if (req != FastRequest::Clamp && !ds.shouldUpdate(nowAbs)) return -1;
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

inline uint32_t computeExtraFloorKhz(unsigned d, uint64_t nowAbs, uint32_t perfMode, bool sysLpm, uint32_t capKhz) {
    uint32_t floor = 0u;
    const bool bootBoost = (nowAbs < __atomic_load_n(&gBootBoostUntilAbs, __ATOMIC_ACQUIRE));
    const bool gpuLight  = (nowAbs < __atomic_load_n(&gGpuLightUntilAbs, __ATOMIC_ACQUIRE));
    const bool gpuHeavy  = (nowAbs < __atomic_load_n(&gGpuHeavyUntilAbs, __ATOMIC_ACQUIRE));
    const bool lpmActive = !bootBoost && (perfMode == 0u || (perfMode == 1u && sysLpm));

    if (bootBoost && perfMode < 2u) {
        const uint32_t bf = d ? 1230000u : 1380000u;
        if (bf > floor) floor = bf;
    } else if (perfMode >= 3u && d == 1u) {
        floor = capKhz;
    }
    if (gpuHeavy) {
        uint32_t gf = 0u;
        if (perfMode >= 2u) gf = d ? 3400000u : 3000000u;
        else if (!lpmActive) gf = d ? 2200000u : 2100000u;
        if (gf > floor) floor = gf;
    } else if (gpuLight) {
        uint32_t lf = 0u;
        if (lpmActive) lf = d ? 800000u : 1200000u;
        else if (perfMode >= 2u) lf = d ? 1500000u : 2000000u;
        else lf = d ? 1000000u : 1200000u;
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
    if (!ds.shouldUpdate(nowAbs)) return;

    const auto &dom = gSched.domains[domIdx];
    const uint32_t perfMode = __atomic_load_n(&iceland_perf_mode, __ATOMIC_RELAXED);
    const bool sysLpm = (&iceland_pm_lpm != nullptr &&
                         __atomic_load_n(&iceland_pm_lpm, __ATOMIC_RELAXED) != 0u);
    const uint32_t capIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
    const uint32_t capKhz = capIdx < dom.count ? dom.levels[capIdx].khz : maxKhz;
    const uint32_t extraFloor = computeExtraFloorKhz(domIdx, nowAbs, perfMode, sysLpm, capKhz);
    const uint32_t reqKhz = gTracker.domainDemandKhz(gSched.domainMask[domIdx], timestamp,
                                                     curKhz, maxKhz, capKhz, domIdx, perfMode, extraFloor);
    const uint32_t target = ds.clampLevel(iceland_cpu_gov::slowestAtLeast(dom, reqKhz));
    const uint32_t curTarget = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
    if (target == curTarget || (quantum && target < curTarget)) return;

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
    const uint32_t perfMode = __atomic_load_n(&iceland_perf_mode, __ATOMIC_RELAXED);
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

    for (unsigned d = 0; d < scanDomains; ++d) {
        uint32_t domArg = d;
        char domName[17] = {};
        uint32_t domFlags = 0, domSustainedKHz = 0, domSustainedPerf = 0, domMult = 0;
        if (scmiXfer(ctx, kProtoPerf, kPerfDomainAttrs, &domArg, 1, rx, 20, &rxN) == 0 && rxN >= 5) {
            domFlags = rx[0];
            domSustainedKHz = rx[2];
            domSustainedPerf = rx[3];
            memcpy(domName, &rx[4], 16);
            domName[16] = 0;
            if (rxN >= 9) domMult = rx[8];
        }

        uint32_t curLevel = 0;
        if (scmiXfer(ctx, kProtoPerf, kPerfLevelGet, &domArg, 1, rx, 20, &rxN) == 0 && rxN >= 1) {
            curLevel = rx[0];
        }

        OppTable &dom = gSched.domains[d];
        dom = {};
        dom.rateLimitUs = 1000u;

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
            const unsigned stride = (descN >= 1u + numRet * 5u) ? 5u : ((descN >= 1u + numRet * 3u) ? 3u : 0u);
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
                const uint32_t rawPerf = descRx[base + 0u];
                const uint32_t latUs = descRx[base + 2u] & 0xffffu;
                const uint32_t indFreq = (stride >= 5u) ? descRx[base + 3u] : 0u;
                const uint32_t lvlIdx = (stride >= 5u) ? descRx[base + 4u] : 0u;
                uint32_t pVal = rawPerf;
                uint64_t fKHz = 0;
                if (stride >= 5u && domSustainedPerf && rawPerf > (domSustainedPerf + 24u) &&
                    lvlIdx <= (domSustainedPerf + 24u)) {
                    // SM8850P PDP-SCMI v4.0 puts kHz in word 0/3 and level_index (0..max) in word 4.
                    pVal = lvlIdx;
                    if (indFreq > 0u) {
                        fKHz = domMult ? ((uint64_t)indFreq * domMult) / 1000ULL : (uint64_t)indFreq;
                    } else {
                        fKHz = rawPerf;
                    }
                } else {
                    if (pVal == 0u || (domSustainedPerf && pVal > (domSustainedPerf + 24u))) continue;
                    if (indFreq > 0u) {
                        fKHz = domMult ? ((uint64_t)indFreq * domMult) / 1000ULL : (uint64_t)indFreq;
                    } else if (domSustainedPerf && domSustainedKHz) {
                        fKHz = ((uint64_t)pVal * domSustainedKHz) / domSustainedPerf;
                    } else {
                        fKHz = pVal > 10000u ? (uint64_t)pVal : ((uint64_t)pVal * 1000ULL);
                    }
                }
                if (pVal > maxOppPerf) maxOppPerf = pVal;
                if (fKHz > maxOppKHz) maxOppKHz = static_cast<uint32_t>(fKHz);

                bool dup = false;
                for (uint32_t j = 0; j < dom.count; ++j) {
                    if (dom.levels[j].perfVal == pVal) { dup = true; break; }
                }
                if (!dup && dom.count < iceland_cpu_gov::kMaxOpps) {
                    dom.levels[dom.count++] = { pVal, static_cast<uint32_t>(fKHz), latUs };
                }
            }
            totalOpps += numRet;
            nextIdx += numRet;
            if (numRem == 0u) break;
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

        // Fallback linear OPP table if firmware returned fewer than 2 descriptors
        if (dom.count < 2u && maxOppPerf >= 1u && maxOppKHz > 0u) {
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

        // Map current perf level into sorted OPP table index
        uint32_t curIdx = 0u;
        for (uint32_t i = 0; i < dom.count; ++i) {
            if (dom.levels[i].perfVal == curLevel) { curIdx = i; break; }
            if (dom.levels[i].perfVal < curLevel) curIdx = i;
        }
        domCurIdx[d] = curIdx;

        const uint32_t capKhz = dom.count ? dom.levels[bootCapIdx[d]].khz : gSched.maxKhz[d];
        iceland_power_log("[cpufreq] dom%u '%s' flags=0x%x opps=%u(tbl=%u) sust=%uMHz(%u) hwmax=%uMHz(%u) mult=%u cur=%u(%uMHz) cap=%u(%uMHz)\n",
                          d, domName, domFlags, totalOpps, dom.count, domSustainedKHz / 1000u, domSustainedPerf,
                          gSched.maxKhz[d] / 1000u, maxOppPerf, domMult,
                          curLevel, (dom.count ? dom.levels[curIdx].khz / 1000u : 0u),
                          (dom.count ? dom.levels[bootCapIdx[d]].perfVal : 0u), capKhz / 1000u);

        if (mode >= 2u && dom.count >= 2u) {
            uint32_t initIdx = iceland_cpu_gov::slowestAtLeast(dom, 2000000u);
            if (initIdx > bootCapIdx[d]) initIdx = bootCapIdx[d];
            const uint32_t probePerf = dom.levels[initIdx].perfVal;
            bool usedFc = fcSetLevelRaw(d, probePerf);
            int setRc = 0;
            if (!usedFc) {
                uint32_t setArgs[2] = { d, probePerf };
                setRc = scmiXfer(ctx, kProtoPerf, kPerfLevelSet, setArgs, 2, rx, 20, &rxN);
            }
            IOSleep(20);
            uint32_t afterLevel = 0;
            (void)scmiXfer(ctx, kProtoPerf, kPerfLevelGet, &domArg, 1, rx, 20, &rxN);
            if (rxN >= 1) afterLevel = rx[0];
            uint32_t afterIdx = initIdx;
            if (afterLevel) {
                for (uint32_t i = 0; i < dom.count; ++i) {
                    if (dom.levels[i].perfVal == afterLevel) { afterIdx = i; break; }
                }
            }
            domCurIdx[d] = afterIdx;
            iceland_power_log("[cpufreq] dom%u %s=%u(%uMHz) rc=%d -> now=%u(%uMHz) t=%d.%dC\n",
                              d, usedFc ? "fc_set" : "set", probePerf, dom.levels[initIdx].khz / 1000u, setRc,
                              afterLevel, dom.levels[afterIdx].khz / 1000u,
                              readDomainTempDeci(d) / 10, (readDomainTempDeci(d) < 0 ? -readDomainTempDeci(d) : readDomainTempDeci(d)) % 10);
        }
    }

    if (mode >= 2u && (tsensWin[0].va || tsensWin[1].va) &&
        (gSched.domains[0].count >= 2u || gSched.domains[1].count >= 2u)) {
        for (unsigned d = 0; d < 2u; ++d) {
            if (!gSched.fcLock[d]) gSched.fcLock[d] = IOSimpleLockAlloc();
            const auto &dom = gSched.domains[d];
            if (!dom.count) continue;
            gSched.sched[d].rateLimitAbs = absFromMs(4ULL);
            __atomic_store_n(&gSched.sched[d].nextLevel, domCurIdx[d], __ATOMIC_RELEASE);
            __atomic_store_n(&gSched.sched[d].maxLevel, bootCapIdx[d], __ATOMIC_RELEASE);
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

        // 10 s moderate boot floor + 60 s cool boot cap (2.4 GHz perf/W knee)
        const uint64_t bootAbs = mach_absolute_time();
        __atomic_store_n(&gBootBoostUntilAbs, bootAbs + absFromMs(10000ULL), __ATOMIC_RELEASE);
        __atomic_store_n(&gBootCapUntilAbs,   bootAbs + absFromMs(60000ULL), __ATOMIC_RELEASE);

        if (gSched.fcLock[0] && gSched.fcLock[1]) {
            registerPerfcontrol();
            if (&sched_perfcontrol_inherit_recommendation_from_tg) {
                // Keep Utility and Background thread groups on Cluster 0 (6x Oryon M).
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

        uint32_t thermalCapIdx[2] = { bootCapIdx[0], bootCapIdx[1] };
        uint32_t balFloorIdx[2] = {};
        uint32_t perfFloorIdx[2] = {};
        uint32_t balSevereFloorIdx[2] = {};
        uint32_t perfSevereFloorIdx[2] = {};
        uint32_t emergMinIdx[2] = {};
        uint32_t battEmergMinIdx[2] = {};
        uint32_t balCapIdx[2] = {};
        uint32_t lpmCapIdx[2] = {};
        uint32_t boot60sCapIdx[2] = {};
        uint32_t wakeCapBalIdx[2] = {};
        uint32_t wakeCapLpmIdx[2] = {};

        for (unsigned d = 0; d < scanDomains; ++d) {
            const auto &dom = gSched.domains[d];
            if (!dom.count) continue;
            auto clampBoot = [&](uint32_t khz) -> uint32_t {
                uint32_t idx = iceland_cpu_gov::fastestAtMost(dom, khz);
                return idx > bootCapIdx[d] ? bootCapIdx[d] : idx;
            };
            balFloorIdx[d]        = clampBoot(d ? 2200000u : 1950000u);
            perfFloorIdx[d]       = clampBoot(d ? 2800000u : 2400000u);
            balSevereFloorIdx[d]  = clampBoot(d ? 1650000u : 1500000u);
            perfSevereFloorIdx[d] = clampBoot(d ? 2200000u : 1950000u);
            emergMinIdx[d]        = clampBoot(d ? 1200000u : 1100000u);
            battEmergMinIdx[d]    = clampBoot(1200000u);
            balCapIdx[d]          = clampBoot(d ? iceland_cpu_gov::kBalancedCapDom1Khz : iceland_cpu_gov::kBalancedCapDom0Khz);
            lpmCapIdx[d]          = clampBoot(d ? iceland_cpu_gov::kLowPowerCapDom1Khz : iceland_cpu_gov::kLowPowerCapKhz);
            boot60sCapIdx[d]      = clampBoot(2200000u);
            wakeCapBalIdx[d]      = clampBoot(2100000u);
            wakeCapLpmIdx[d]      = clampBoot(1600000u);
        }

        bool throttled[2] = { false, false };
        uint64_t hotHoldUntilNs[2] = { 0, 0 };
        uint64_t lastThermalUpNs = 0;
        uint64_t lastLogNs = 0;
        __atomic_store_n(&gCpuWorkerReady, 1u, __ATOMIC_RELEASE);

        // 200 ms thermal guard, ceiling enforcement, and telemetry loop (csw handles scaling).
        for (;;) {
            if (__atomic_load_n(&gCpuSleepLocked, __ATOMIC_ACQUIRE) != 0u) {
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
            clock_interval_to_deadline(200, NSEC_PER_MSEC, &deadline);
            (void)assert_wait_deadline(event_t(&gBoostWait), THREAD_UNINT, deadline);
            thread_block(THREAD_CONTINUE_NULL);

            if (__atomic_load_n(&gCpuSleepLocked, __ATOMIC_ACQUIRE) != 0u) continue;

            const uint64_t nowAbs = mach_absolute_time();
            const uint64_t tNs = nowNs();
            const bool allowClimb = (lastThermalUpNs == 0 || (tNs - lastThermalUpNs) >= 500000000ULL);
            if (allowClimb) lastThermalUpNs = tNs;

            // Update domain utilization telemetry from PELT tracker snapshots
            for (unsigned d = 0; d < scanDomains; ++d) {
                uint32_t peakSlot = 0u;
                for (uint64_t m = gSched.domainMask[d]; m; m &= m - 1) {
                    const unsigned cpu = unsigned(__builtin_ctzll(m));
                    const uint32_t s = gTracker.sample(cpu, nowAbs);
                    if (s > peakSlot) peakSlot = s;
                }
                uint32_t pct = (peakSlot * 100u) / iceland_cpu_gov::kSlotOne;
                if (pct > 100u) pct = 100u;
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
            const uint32_t pMode = __atomic_load_n(&iceland_perf_mode, __ATOMIC_RELAXED);
            const bool sysLpm = (&iceland_pm_lpm != nullptr &&
                                 __atomic_load_n(&iceland_pm_lpm, __ATOMIC_RELAXED) != 0u);
            const bool bootBoost = (nowAbs < __atomic_load_n(&gBootBoostUntilAbs, __ATOMIC_ACQUIRE));
            const bool bootCap   = (nowAbs < __atomic_load_n(&gBootCapUntilAbs, __ATOMIC_ACQUIRE));
            const bool wakeQuiet = (nowAbs < __atomic_load_n(&gWakeCapUntilAbs, __ATOMIC_ACQUIRE));
            const bool gpuHeavy  = (nowAbs < __atomic_load_n(&gGpuHeavyUntilAbs, __ATOMIC_ACQUIRE));
            const bool lpmActive = !bootBoost && (pMode == 0u || (pMode == 1u && sysLpm));
            const bool perfHigh  = (pMode == 2u);
            const bool perfMax   = (pMode >= 3u);

            int32_t effEmerg  = 900;
            int32_t effTooHot = 830;
            int32_t effHot    = 760;
            int32_t effCool   = 700;
            const bool usePerfFloors = (thUnlock || pMode >= 2u);
            if (thUnlock || pMode >= 3u) {
                effEmerg = 1040; effTooHot = 1010; effHot = 960; effCool = 910;
            } else if (pMode == 2u) {
                effEmerg = 990; effTooHot = 930; effHot = 860; effCool = 800;
            } else if (pMode == 0u) {
                effEmerg = 860; effTooHot = 780; effHot = 700; effCool = 640;
            }

            for (unsigned d = 0; d < scanDomains; ++d) {
                const auto &dom = gSched.domains[d];
                if (!dom.count) continue;
                const uint32_t modeFloor       = usePerfFloors ? perfFloorIdx[d]       : balFloorIdx[d];
                const uint32_t modeSevereFloor = usePerfFloors ? perfSevereFloorIdx[d] : balSevereFloorIdx[d];
                if (temp[d] > -1000) {
                    uint32_t cap = thermalCapIdx[d];
                    const bool holdActive = (tNs < hotHoldUntilNs[d]);
                    if (battT >= 435) {
                        hotHoldUntilNs[d] = tNs + 4000000000ULL;
                        if (cap > battEmergMinIdx[d]) cap = battEmergMinIdx[d];
                    } else if (temp[d] >= effEmerg) {
                        hotHoldUntilNs[d] = tNs + ((thUnlock || pMode >= 3u) ? 500000000ULL : 2000000000ULL);
                        if (cap > emergMinIdx[d]) {
                            const uint32_t stepDown = (thUnlock || pMode >= 3u) ? 2u : 4u;
                            cap = (cap > emergMinIdx[d] + stepDown) ? (cap - stepDown) : emergMinIdx[d];
                        }
                    } else if (temp[d] >= effTooHot || battT >= 415) {
                        hotHoldUntilNs[d] = tNs + ((thUnlock || pMode >= 3u) ? 500000000ULL : 1000000000ULL);
                        if (cap > modeSevereFloor) {
                            const uint32_t stepDown = (thUnlock || pMode >= 3u) ? 1u : 2u;
                            cap = (cap > modeSevereFloor + stepDown) ? (cap - stepDown) : modeSevereFloor;
                        } else if (allowClimb && cap < modeSevereFloor) {
                            cap = (cap + 1u <= modeSevereFloor) ? (cap + 1u) : modeSevereFloor;
                        }
                    } else if (temp[d] >= effHot || battT >= 395) {
                        if (cap > modeFloor) {
                            cap = (cap > modeFloor + 1u) ? (cap - 1u) : modeFloor;
                        } else if (allowClimb && cap < modeFloor) {
                            cap = (cap + 1u <= modeFloor) ? (cap + 1u) : modeFloor;
                        }
                    } else if (allowClimb && temp[d] <= effCool && battT < 390 && cap < bootCapIdx[d]) {
                        const uint32_t maxRecov = holdActive ? modeFloor : bootCapIdx[d];
                        const uint32_t climbStep = (thUnlock || pMode >= 3u) ? 4u : 2u;
                        if (cap < maxRecov) {
                            cap = (cap + climbStep <= maxRecov) ? (cap + climbStep) : maxRecov;
                        }
                    } else if (allowClimb && cap < modeFloor && battT < 415) {
                        const uint32_t climbStep = (thUnlock || pMode >= 3u) ? 4u : 2u;
                        cap = (cap + climbStep <= modeFloor) ? (cap + climbStep) : modeFloor;
                    }
                    if (cap != thermalCapIdx[d]) {
                        thermalCapIdx[d] = cap;
                        const bool nowThrot = (cap < bootCapIdx[d]);
                        if (nowThrot != throttled[d] || temp[d] >= effTooHot) {
                            throttled[d] = nowThrot;
                            iceland_power_log("[cpufreq] thermal dom%u t=%d.%dC -> cap=%u(%uMHz)\n",
                                              d, temp[d] / 10, (temp[d] < 0 ? -temp[d] : temp[d]) % 10,
                                              dom.levels[cap].perfVal, dom.levels[cap].khz / 1000u);
                        }
                    }
                }

                uint32_t effCap = thermalCapIdx[d];
                if (lpmActive && lpmCapIdx[d] < effCap) effCap = lpmCapIdx[d];
                if (!thUnlock && !lpmActive && !perfHigh && !perfMax && balCapIdx[d] < effCap) effCap = balCapIdx[d];
                if (wakeQuiet && !bootBoost && !gpuHeavy && !perfHigh && !perfMax) {
                    const uint32_t wCap = lpmActive ? wakeCapLpmIdx[d] : wakeCapBalIdx[d];
                    if (wCap < effCap) effCap = wCap;
                }
                if (bootCap && !perfHigh && !perfMax && boot60sCapIdx[d] < effCap) effCap = boot60sCapIdx[d];
                if (effCap > bootCapIdx[d]) effCap = bootCapIdx[d];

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
                if (maxT >= effEmerg || battT >= 445) warn = 10u;
                else if (maxT >= effTooHot || battT >= 425) warn = 5u;
                uint32_t minPct = 100u;
                for (unsigned d = 0; d < scanDomains; ++d) {
                    if (!bootCapIdx[d]) continue;
                    uint32_t p = (thermalCapIdx[d] * 100u + bootCapIdx[d] / 2u) / bootCapIdx[d];
                    if (p < minPct) minPct = p;
                }
                iceland_thermal_update_iopm(warn, minPct);
            }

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
    const uint32_t clampedMs = ms < 200u ? 200u : (ms > 400u ? 400u : ms);
    const uint64_t nowAbs = mach_absolute_time();
    if (__atomic_load_n(&gSched.fastSwitchReady, __ATOMIC_ACQUIRE) != 0u) {
        CallbackScope scope;
        if (scope.admitted) {
            gTracker.boostInput(nowAbs, absFromMs(clampedMs));
            __atomic_fetch_add(&gSched.inputBoosts, 1u, __ATOMIC_RELAXED);
            raiseToBoost(nowAbs);
        }
    }
    if (&iceland_gpu_input_boost) {
        iceland_gpu_input_boost(ms > 200u ? 200u : ms);
    }
}

extern "C" void iceland_gpu_activity_notify(uint32_t busyPct) {
    if (__atomic_load_n(&gCpuSleepLocked, __ATOMIC_ACQUIRE) != 0u) return;
    const uint64_t nowAbs = mach_absolute_time();
    if (busyPct >= 55u) {
        const uint64_t until = nowAbs + absFromMs(220ULL);
        uint64_t prev = __atomic_load_n(&gGpuHeavyUntilAbs, __ATOMIC_RELAXED);
        if (until > prev) {
            __atomic_store_n(&gGpuHeavyUntilAbs, until, __ATOMIC_RELEASE);
            if (nowAbs >= prev) thread_wakeup(event_t(&gBoostWait));
        }
    } else if (busyPct >= 25u) {
        const uint64_t until = nowAbs + absFromMs(180ULL);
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
