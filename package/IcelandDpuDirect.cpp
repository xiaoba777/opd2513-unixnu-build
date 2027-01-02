// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8850P (OPD2513 / iceland) DPU 13.0 zero-copy direct scanout via Display SMMU context bank.
// Adapted for IOKit linking on SM8850P / OPD2513.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "dp/iceland_dp_link.h"
#include "IcelandIdleRefreshPolicy.h"

extern "C" {
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void iceland_touch_sleep(bool asleep) __attribute__((weak_import));
void iceland_input_boost(uint32_t durationMs) __attribute__((weak_import));
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router) __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
uint64_t mach_continuous_time(void);
bool iceland_dpu_direct_start(uint64_t panel_pa, uint32_t width, uint32_t height, uint32_t stride);
int iceland_dpu_dfps_set(uint32_t hz);
void iceland_dpu_idle_refresh_input(void);
static void iceland_dpu_idle_refresh_init(void);
uint32_t iceland_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);
bool iceland_dpu_flip(uint32_t iova);
bool iceland_dpu_flushed(void);
bool iceland_dpu_faulted(void);
uint32_t iceland_dpu_panel_iova(void);
bool iceland_dpu_refresh_probe(void);
bool iceland_dpu_refresh(uint32_t *frame, uint64_t *since_ns, uint32_t *since_q16);
int iceland_dpu_vblank_register(void (*cb)(void *), void *ctx);
void iceland_dpu_vblank_arm(bool enable);
uint64_t iceland_dpu_vblank_last_abs(void);
void iceland_dpu_sleep(bool asleep);
void iceland_dpu_vblank_stat(char *out, uint32_t outSz);
void iceland_dpu_topo_stat(char *out, uint32_t outSz);
struct IcelandDpuOvReq {
    uint32_t iova;
    uint32_t stride;
    uint32_t src_x, src_y, dst_x, dst_y, width, height;
    uint8_t  opaque_rgb; // 0=BGRA8888 premulti, 1=BGRX8888 opaque
    uint8_t  reserved[3];
};
bool iceland_dpu_ov_ready(void);
uint32_t iceland_dpu_ov_max_layers(void);
uint32_t iceland_dpu_ov_map(unsigned slot, const uint64_t *pages, unsigned count);
bool iceland_dpu_ov_can_plan(const struct IcelandDpuOvReq *reqs, unsigned count);
bool iceland_dpu_ov_stage_scene(const struct IcelandDpuOvReq *reqs, unsigned count);
bool iceland_dpu_ov_disable(bool flushNow);
bool iceland_dpu_ov_commit_only(void);
int iceland_dpu_ov_enable_get(void);
int iceland_dpu_ov_enable_set(int en);
void iceland_dpu_ov_stat(char *out, uint32_t outSz);
typedef int (*dpo_prep_t)(void *ctx, const struct iceland_dp_link *l, uint64_t *pages, uint32_t max, uint32_t *count);
typedef void (*dpo_plug_t)(void *ctx, int on);
uint32_t iceland_dpout_max_width(void);
void iceland_dpout_start(void);
int iceland_dpout_register(void *ctx, dpo_prep_t prep, dpo_plug_t plug);
int iceland_dpout_set_mode(uint32_t index);
void iceland_dpu_dpout_quiesce(void);
uint32_t iceland_dpout_direct_map(uint32_t slot, IOMemoryDescriptor *memory, uint64_t bytes);
bool iceland_dpout_direct_flip(uint32_t iova, uint32_t stride);
bool iceland_dpout_flushed(void);
}

namespace {
constexpr uint64_t kMdssPa     = 0x09800000ULL;
constexpr uint64_t kMdssSize   = 0x001c9000ULL;
constexpr uint32_t kCtl0Flush  = 0x20018u;
constexpr uint32_t kFlushBits  = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 18) | (1u << 17); // VIG0..3, CTL
constexpr uint32_t kRecAddr    = 0x4cu;
constexpr uint32_t kRecMetaAddr = 0x54u;
constexpr uint32_t kRecStride  = 0x5cu;
constexpr uint32_t kRecStride1 = 0x60u;
constexpr uint32_t kRecFmt     = 0x00u;
constexpr uint32_t kRecUnpack  = 0x04u;
constexpr uint32_t kRecOpMode  = 0x08u;
constexpr uint32_t kRecUbwcCtl = 0x90u;
constexpr uint32_t kRecUbwcErr = 0xd0u;
constexpr uint32_t kRecSize    = 0x14u;
constexpr uint32_t kRecXy      = 0x18u;
constexpr uint32_t kRec0[4]    = { 0x2d000u, 0x36000u, 0x3f000u, 0x48000u };

// DPU 13.0 MDSS global UBWC control registers (verified from OPD2513 msm_drm.ko sde_hw_reset_ubwc).
constexpr uint32_t kMdssUbwcStatic = 0x144u;

// 3392x2400 BGRA8 / XB24 UBWC layout (identical in sde_format_get_plane_sizes & ubwc_a740.cpp).
constexpr uint32_t kUbwcPixelPitch = 13568u;
constexpr uint32_t kUbwcFlagPitch  = 256u;
constexpr uint32_t kUbwcYstride0   = kUbwcPixelPitch | (kUbwcFlagPitch << 16); // 0x01003500
constexpr uint32_t kUbwcMetaBytes  = 0x26000u;   // align(256 * align(2400/4, 16), 4096) = 155,648 B
constexpr uint32_t kUbwcPixelBytes = 32563200u;  // 13568 * 2400 = 31.055 MiB
constexpr uint32_t kUbwcTotalBytes = kUbwcMetaBytes + kUbwcPixelBytes; // 32,718,848 B (7988 pages <= 32 MiB slot)
constexpr uint32_t kUbwcFmtXb24    = 0x800237ffu; // SDE_FETCH_UBWC | XB24 (alpha disabled)
constexpr uint32_t kUbwcUnpackAb24 = 0x03010002u; // msm_drm.ko AB24/XB24 unpack
constexpr uint32_t kUbwcCtrlRgb32  = 0xc0000000u; // REC0+0x90 for UBWC >= 5.0 flag=0x4
constexpr uint32_t kUbwcCompsMax    = 8u;
constexpr uint32_t kUbwcPages       = kUbwcTotalBytes / 0x1000u; // 7988

volatile uint32_t gUbwcTestBusy = 0;

struct UbwcComp {
    uint64_t linPa0, linPaLast;
    IOMemoryDescriptor *md;
    uint64_t *pages;
    uint32_t count;
    uint32_t gen;
};
IOLock *gUbwcLock = nullptr;
UbwcComp gUbwcComps[kUbwcCompsMax] = {};
uint32_t gUbwcNextGen = 1u;

constexpr uint64_t kSmmuPa     = 0x15000000ULL;
constexpr uint32_t kDisplaySid = 0x800u;
constexpr uint32_t kFsrFault   = 0x1feu | (1u << 30) | (1u << 31);
constexpr uint32_t kSctlrOn    = (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | (1u << 0);
constexpr uint32_t kTcr32Bit   = (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u;
constexpr uint32_t kTcrLpae    = (1u << 31) | (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8);
constexpr uint32_t kTcr2_40Bit = 2u | (7u << 15);
constexpr uint32_t kMair0      = 0x44u | (0xffu << 8) | (0x04u << 16) | (0xf4u << 24);
constexpr uint32_t kAsid       = 0x2du;
constexpr uint32_t kSlotBase   = 0x80000000u;
constexpr uint32_t kSlotBytes  = 32u << 20;
constexpr uint32_t kSlots      = 4u;
constexpr uint32_t kDpoIova    = kSlotBase + kSlots * kSlotBytes; // 0x88000000 (2 x 32 MiB DP-out window)
constexpr uint32_t kDpoHalf    = 32u << 20;
constexpr uint32_t kDpoL3      = (2u * kDpoHalf) >> 21;           // 32 L3 tables = 64 MiB
// Extra Layers 1..3 (Stages 6..8, dynamic DMA1..DMA5 pool) zero-copy IOVA window:
// 9 x 32 MiB (3 slots/layer) @ 0x8C000000..0x9DFFFFFF
constexpr uint32_t kOvMaxLayers = 3u;
constexpr uint32_t kOvMaxPipes  = 5u;
constexpr uint32_t kOvSlots     = 9u;
constexpr uint32_t kOvSlotBytes = 32u << 20;
constexpr uint32_t kOvIovaBase  = kDpoIova + 2u * kDpoHalf;        // 0x8C000000
constexpr uint32_t kOvL3        = (kOvSlots * kOvSlotBytes) >> 21; // 144 L3 tables = 288 MiB
constexpr uint32_t kOvStage0Off = 0x40u + 6u * 0x30u;              // LM0..LM3 Stage 6 (Stages 6,7,8 step 0x30)
constexpr uint32_t kOvLmFlush   = (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9); // LM0..LM3
constexpr uint32_t kVigPipeMask = 0x000f0000u;                     // VIG0..3 CTL FETCH/PIPE_ACTIVE bits
// DMA1..DMA5 (DMA1..4 CORE GDSC, DMA5 INT2 GDSC; zero conflict with DP-out DMA0 on CTL_1/LM_4)
constexpr uint32_t kOvDmaBase[kOvMaxPipes]  = { 0x0a1000u, 0x0aa000u, 0x0b3000u, 0x0bc000u, 0x0c5000u };
constexpr uint32_t kOvDmaFetch[kOvMaxPipes] = { 1u << 1,   1u << 2,   1u << 3,   1u << 4,   1u << 5   };
constexpr uint32_t kOvDmaFlush[kOvMaxPipes] = { 1u << 12,  1u << 24,  1u << 25,  1u << 13,  1u << 14  };
constexpr uint32_t kOvDmaSel[kOvMaxPipes]   = { 0x01u,     0x02u,     0x03u,     0x04u,     0x05u     };

static void dpoKill(int how);

inline uint64_t leafEntry(uint64_t pa) {
    return (pa & 0xfffffffff000ULL) | 3ULL | (1ULL << 10) | (2ULL << 8) | (3ULL << 6) | (1ULL << 11) | (3ULL << 53);
}

struct MapWin { IOMemoryMap *map = nullptr; uintptr_t va = 0; };

bool mapMmio(MapWin &w, uint64_t pa, uint64_t sz) {
    IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
    w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
    return w.va != 0;
}

inline uint32_t rd(uintptr_t b, uint32_t o) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + o);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
inline void wr(uintptr_t b, uint32_t o, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(b + o) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

void cleanRange(uintptr_t va, size_t size) {
    for (uintptr_t l = va & ~63ULL; l < va + size; l += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(l) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

struct DpuState {
    MapWin mdss, gr0, gr1, cb, cb0, dispCc, gccDispAhb;
    IOBufferMemoryDescriptor *ptBuf = nullptr;
    uintptr_t ptVa = 0;
    uint64_t ptPa = 0;
    uint32_t bank = 0, panel = 0, stride = 0, height = 0, flushMask = kFlushBits;
    uint32_t panelL3 = 0, dpL3 = 0, ovL3 = 0, faults = 0;
    // Extra Layers 1..3 (dynamic DMA1..DMA5 pool + LM0..LM3 Stages 6..8) hardware state
    bool ovReady = false, ovActive = false, ovSaved = false;
    uint32_t ovPipeCount = 4u, ovMaxLayers = 1u;
    uint32_t ovActiveLayerMask = 0u; // bit e (0..2) = Layer(e+1) active on Stage(6+e)
    uint8_t ovCurOpaque[kOvMaxLayers] = {};
    uint32_t ovCurSel[kOvMaxLayers][2] = {};
    volatile uint32_t ovEnabled = 1u;
    uint32_t ovActiveMask = 0u;      // bit p (0..4) = DMA(p+1) active
    uint32_t ovClkForced = 0u;       // bit p = SSPP_CMN_CLK_CTRL forced on
    uint32_t ovSavedClk[kOvMaxPipes] = {};
    uint32_t ovSavedLm[4][kOvMaxLayers][3] = {};
    uint32_t ovPendingFlush = 0u;    // extra CTL_0_FLUSH bits staged for next commit
    uint32_t ovLastFlush = 0u;       // extra CTL_0_FLUSH bits currently awaiting hardware latch
    uint32_t ovRetireClkMask = 0u;
    uint32_t ovCurDstX = 0u, ovCurDstY = 0u, ovCurW = 0u, ovCurH = 0u;
    uint64_t ovStages = 0ULL, ovOnlyCommits = 0ULL, ovDisables = 0ULL, ovMaps = 0ULL;
    bool live = false, va64 = false, tried = false;
    bool ubwcWs = false, ubwcActive = false, ubwcErr = false;
    uint32_t ubwcFlips = 0, ubwcErrs = 0, ubwcRegs = 0;
    uint32_t ubwcOp = 0x0001u, ubwcLastIova = 0, ubwcSame = 0, ubwcDelayUs = 0, ubwcSameErr = 0;
    bool ubwcRevPipes = false, ubwcLastSame = false;
    uint32_t ubwcLastErr[4] = {};
    uint32_t linFmt[4] = {}, linUnpack[4] = {}, linOp[4] = {}, linMeta[4] = {}, linStr0[4] = {}, linStr1[4] = {}, linUctl[4] = {};
    uint32_t found[8] = {};
    uint32_t ufs[4] = {};
    // Read-only boot topology census for Phase B multi-layer planning (zero MMIO writes).
    uint32_t topoCtlTop = 0, topoIntfAct = 0, topoFetchAct = 0, topoPipeAct = 0, topoLayerAct = 0;
    uint32_t topoInt2Gdsc = 0;
    uint32_t topoLmSize[4] = {}, topoLmBg[4] = {}, topoLmUsed[4] = {}, topoLmSrc[4] = {};
    uint32_t topoVigOutSize[4] = {}, topoVigOutXy[4] = {};
    bool topoValid = false;
} gDpu;

// SM8850P (Kaanapali) MDSS clock/GDSC & GICv3 SPI 83 (INTID 115) VBlank IRQ state.
constexpr uint64_t kGccDispAhbPage  = 0x00124000ULL; // 16 KiB aligned; GCC_DISP_AHB_CBCR @ +0x3004 (0x00127004)
constexpr uint32_t kGccDispAhbOff   = 0x3004u;
constexpr uint64_t kDispCcPage      = 0x09ba0000ULL; // 16 KiB aligned; DISPCC base @ +0x2000 (0x09ba2000)
constexpr uint32_t kDispCcBaseOff   = 0x2000u;
constexpr uint32_t kDispCcMdpOff    = kDispCcBaseOff + 0x8010u;
constexpr uint32_t kDispCcAhbOff    = kDispCcBaseOff + 0x80c4u;
constexpr uint32_t kDispCcGdscOff   = kDispCcBaseOff + 0x9000u;
constexpr uint32_t kDispCcInt2Off   = kDispCcBaseOff + 0xb000u;
constexpr uint32_t kMdssIntid       = 32u + 83u;     // GICv3 SPI 83 -> INTID 115
constexpr uint32_t kMdssHwIntrSt    = 0x000010u;
constexpr uint32_t kMdpIntr2En      = 0x001008u;
constexpr uint32_t kMdpIntr2St      = 0x00100cu;
constexpr uint32_t kMdpIntr2Clr     = 0x00102cu;
constexpr uint32_t kMdpIntrEn       = 0x001010u;
constexpr uint32_t kMdpIntrSt       = 0x001014u;
constexpr uint32_t kMdpIntrClr      = 0x001018u;
constexpr uint32_t kMdpHistEn       = 0x00101cu;
constexpr uint32_t kMdpHistSt       = 0x001020u;
constexpr uint32_t kMdpHistClr      = 0x001024u;
constexpr uint32_t kIrqIntf1Ur      = 1u << 26;
constexpr uint32_t kIrqIntf1Vsync   = 1u << 27;
constexpr uint32_t kIrqIntf2Ur      = 1u << 28;
constexpr uint32_t kVblankStormMax  = 64u;
constexpr uint32_t kVblankHoldVbls  = 4u;

struct VblankIrqState {
    IOLock *lock = nullptr;
    thread_call_t disarmCall = nullptr;
    uint32_t attachState = 0; // 0=idle, 1=initing, 2=ready, 3=failed
    volatile uint32_t asleep = 0;
    volatile uint32_t isrActive = 0;
    volatile uint32_t wanted = 0;
    volatile uint32_t holdVbls = 0;
    volatile uint32_t stormTripped = 0;
    bool intf1Armed = false;
    void (*volatile cb)(void *) = nullptr;
    void *volatile ctx = nullptr;
    uint64_t ticksPerSec = 24000000ULL;
    volatile uint64_t lastAbs = 0;
    volatile uint64_t count = 0;
    volatile uint32_t dtLastUs = 0, dtMinUs = 0, dtMaxUs = 0, dtSamples = 0;
    volatile uint32_t spuriousTotal = 0, spuriousStreak = 0;
    volatile uint32_t panelUr[2] = {};
    uint32_t attachRb = 0;
    uint64_t attachRouter = 0;
} gVb;

static bool mdssClocksAlive() {
    if (__atomic_load_n(&gVb.asleep, __ATOMIC_ACQUIRE) != 0u) return false;
    const uintptr_t gcc = __atomic_load_n(&gDpu.gccDispAhb.va, __ATOMIC_ACQUIRE);
    if (gcc) {
        const uint32_t disp = rd(gcc, kGccDispAhbOff);
        if ((disp & (1u << 31)) != 0u && (disp & 3u) != 3u) return false;
    }
    const uintptr_t cc = __atomic_load_n(&gDpu.dispCc.va, __ATOMIC_ACQUIRE);
    if (!cc) return gDpu.mdss.va != 0;
    const uint32_t gdsc = rd(cc, kDispCcGdscOff);
    const uint32_t ahb  = rd(cc, kDispCcAhbOff);
    const uint32_t mdp  = rd(cc, kDispCcMdpOff);
    return (gdsc & (1u << 31)) != 0u && ((ahb | mdp) & (1u << 31)) == 0u;
}

inline uint64_t *ptTable(uint32_t n) {
    return reinterpret_cast<uint64_t *>(gDpu.ptVa + (uintptr_t)n * 0x1000u);
}
inline uint64_t ptTablePa(uint32_t n) {
    return gDpu.ptPa + (uint64_t)n * 0x1000ULL;
}

// SM8850P QSMMU-v500: strictly CB_TLBIASID (0x610) + CB_TLBSYNC (0x7F0)=1. NEVER CB_TLBIALL (0x618)!
void tlbAll() {
    if (!gDpu.cb.va || !mdssClocksAlive()) return;
    wr(gDpu.cb.va, 0x610u, kAsid);
    wr(gDpu.cb.va, 0x7f0u, 1u);
    for (int i = 0; i < 1000 && (rd(gDpu.cb.va, 0x7f4u) & 1u); ++i) IODelay(10);
}

void ubwcRestoreLinearLocked() {
    const uintptr_t m = gDpu.mdss.va;
    for (unsigned p = 0; p < 4u; ++p) {
        const uint32_t r = kRec0[p];
        wr(m, r + kRecUbwcErr,  0x80000000u);
        wr(m, r + kRecFmt,      gDpu.linFmt[p]);
        wr(m, r + kRecUnpack,   gDpu.linUnpack[p]);
        wr(m, r + kRecOpMode,   gDpu.linOp[p]);
        wr(m, r + kRecUbwcCtl,  gDpu.linUctl[p]);
        wr(m, r + kRecStride,   gDpu.linStr0[p]);
        wr(m, r + kRecStride1,  gDpu.linStr1[p]);
        wr(m, r + kRecMetaAddr, gDpu.linMeta[p]);
        wr(m, r + kRecXy,       p * (3392u / 4u));
    }
    gDpu.ubwcActive = false;
}

bool pipesToPanel(bool wait) {
    if (gDpu.ovActive || gDpu.ovActiveMask) (void)iceland_dpu_ov_disable(false);
    if (gDpu.ubwcActive) ubwcRestoreLinearLocked();
    for (unsigned p = 0; p < 4u; ++p) wr(gDpu.mdss.va, kRec0[p] + kRecAddr, gDpu.panel);
    const uint32_t fl = gDpu.flushMask | gDpu.ovPendingFlush;
    gDpu.ovPendingFlush = 0u;
    wr(gDpu.mdss.va, kCtl0Flush, fl);
    for (int i = 0; wait && i < 100; ++i) {
        if ((rd(gDpu.mdss.va, kCtl0Flush) & fl) == 0u) return true;
        IODelay(500);
    }
    return (rd(gDpu.mdss.va, kCtl0Flush) & fl) == 0u;
}

void bankBack() {
    wr(gDpu.cb.va, 0x0u, gDpu.found[6]);
    tlbAll();
    wr(gDpu.cb.va, 0x58u, rd(gDpu.cb.va, 0x58u));
    wr(gDpu.cb.va, 0x20u, gDpu.found[1]);
    wr(gDpu.cb.va, 0x24u, gDpu.found[2]);
    wr(gDpu.cb.va, 0x30u, gDpu.found[3]);
    wr(gDpu.cb.va, 0x38u, gDpu.found[4]);
    wr(gDpu.cb.va, 0x3cu, gDpu.found[5]);
    if (gDpu.va64) wr(gDpu.cb.va, 0x10u, gDpu.found[0]);
}
void ubwcLogSnapshot(const char *) {}

void ubwcStaticSelfTest(uint32_t) {}

extern "C" int iceland_dpu_ubwc_live_test(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, char *, uint32_t) {
    return -1;
}

static bool ubwcExtractPages(IOMemoryDescriptor *md, uint32_t bytes, uint64_t *pages, uint32_t maxPages, uint32_t *outCount) {
    uint32_t n = 0;
    for (IOByteCount off = 0; off < bytes && n < maxPages; ) {
        IOByteCount segLen = 0;
        const addr64_t pa = md->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & 0xfffULL) || !segLen) return false;
        for (IOByteCount at = 0; at < segLen && off + at < bytes && n < maxPages; at += 0x1000u) {
            pages[n++] = pa + at;
        }
        off += segLen;
    }
    *outCount = n;
    return n == maxPages;
}

extern "C" int iceland_dpu_ubwc_reg(uint64_t lin_va, uint32_t lin_sz, uint64_t comp_va, uint32_t comp_sz) {
    if (!gDpu.live || !gDpu.ubwcWs || !gUbwcLock) return -1;
    if (!lin_va || (lin_va & 0xfffULL) || lin_sz < kUbwcPixelBytes) return -2;
    IOMemoryDescriptor *lmd = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(lin_va), kUbwcPixelBytes, kIODirectionOut, current_task());
    if (!lmd || lmd->prepare() != kIOReturnSuccess) {
        if (lmd) lmd->release();
        return -3;
    }
    IOByteCount sl0 = 0, sll = 0;
    const uint64_t pa0 = lmd->getPhysicalSegment(0, &sl0, kIOMemoryMapperNone);
    const uint64_t paLast = lmd->getPhysicalSegment(kUbwcPixelBytes - 0x1000u, &sll, kIOMemoryMapperNone);
    lmd->complete();
    lmd->release();
    if (!pa0 || !paLast || (pa0 & 0xfffULL) || (paLast & 0xfffULL)) return -4;

    if (!comp_va) {
        IOMemoryDescriptor *oldMd = nullptr;
        uint64_t *oldPages = nullptr;
        IOLockLock(gUbwcLock);
        for (unsigned i = 0; i < kUbwcCompsMax; ++i) {
            if (gUbwcComps[i].md && gUbwcComps[i].linPa0 == pa0 && gUbwcComps[i].linPaLast == paLast) {
                oldMd = gUbwcComps[i].md;
                oldPages = gUbwcComps[i].pages;
                gUbwcComps[i] = {};
                gUbwcNextGen++;
                if (gDpu.ubwcRegs) gDpu.ubwcRegs--;
                break;
            }
        }
        IOLockUnlock(gUbwcLock);
        if (oldMd) {
            IOSleep(25); // Let in-flight DPU VSync frames retire before unpinning.
            oldMd->complete();
            oldMd->release();
        }
        if (oldPages) IOFree(oldPages, kUbwcPages * sizeof(uint64_t));
        return 0;
    }

    if ((comp_va & 0xfffULL) || comp_sz < kUbwcTotalBytes) return -5;
    IOMemoryDescriptor *cmd = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(comp_va), kUbwcTotalBytes, kIODirectionOut, current_task());
    uint64_t *pages = static_cast<uint64_t *>(IOMalloc(kUbwcPages * sizeof(uint64_t)));
    uint32_t count = 0;
    if (!cmd || !pages || cmd->prepare() != kIOReturnSuccess ||
        !ubwcExtractPages(cmd, kUbwcTotalBytes, pages, kUbwcPages, &count)) {
        if (cmd) { cmd->complete(); cmd->release(); }
        if (pages) IOFree(pages, kUbwcPages * sizeof(uint64_t));
        return -6;
    }
    // Ensure CPU-written 0x1F UBWC flag plane is flushed from D-cache to DRAM for DPU 13.0.
    if (IOMemoryMap *cm = cmd->map(kIOMapAnywhere | kIOMapCopybackCache)) {
        if (uintptr_t kva = static_cast<uintptr_t>(cm->getVirtualAddress())) {
            cleanRange(kva, kUbwcMetaBytes);
        }
        cm->release();
    }

    IOMemoryDescriptor *oldMd = nullptr;
    uint64_t *oldPages = nullptr;
    int slot = -1;
    IOLockLock(gUbwcLock);
    for (unsigned i = 0; i < kUbwcCompsMax; ++i) {
        if (gUbwcComps[i].md && gUbwcComps[i].linPa0 == pa0 && gUbwcComps[i].linPaLast == paLast) {
            slot = (int)i; break;
        }
        if (slot < 0 && !gUbwcComps[i].md) slot = (int)i;
    }
    if (slot >= 0) {
        oldMd = gUbwcComps[slot].md;
        oldPages = gUbwcComps[slot].pages;
        if (!oldMd) gDpu.ubwcRegs++;
        gUbwcComps[slot] = { pa0, paLast, cmd, pages, count, ++gUbwcNextGen };
    }
    IOLockUnlock(gUbwcLock);
    if (slot < 0) {
        cmd->complete(); cmd->release();
        IOFree(pages, kUbwcPages * sizeof(uint64_t));
        return -7;
    }
    if (oldMd) { IOSleep(25); oldMd->complete(); oldMd->release(); }
    if (oldPages) IOFree(oldPages, kUbwcPages * sizeof(uint64_t));
    iceland_power_log("iu: reg s=%d g=%u n=%u\n", slot, gUbwcNextGen, gDpu.ubwcRegs);
    return 0;
}

extern "C" bool iceland_dpu_ubwc_ws_on(void) {
    return gDpu.live && gDpu.ubwcWs && !gDpu.ubwcErr;
}

extern "C" uint32_t iceland_dpu_ubwc_gen(uint64_t pa0, uint64_t paLast) {
    if (!gDpu.live || !gDpu.ubwcWs || gDpu.ubwcErr || !gUbwcLock) return 0u;
    uint32_t gen = 0u;
    IOLockLock(gUbwcLock);
    for (unsigned i = 0; i < kUbwcCompsMax; ++i) {
        if (gUbwcComps[i].md && gUbwcComps[i].linPa0 == pa0 && gUbwcComps[i].linPaLast == paLast) {
            gen = gUbwcComps[i].gen; break;
        }
    }
    IOLockUnlock(gUbwcLock);
    return gen;
}

extern "C" uint32_t iceland_dpu_ubwc_map(unsigned slot, uint64_t pa0, uint64_t paLast,
                                         uint32_t *outGen, uint64_t *outPa) {
    if (!gDpu.live || !gDpu.ubwcWs || gDpu.ubwcErr || !gUbwcLock || slot >= kSlots) return 0u;
    if (__atomic_load_n(&gUbwcTestBusy, __ATOMIC_ACQUIRE) != 0u && slot == kSlots - 1u) return 0u;
    uint32_t iova = 0u;
    IOLockLock(gUbwcLock);
    for (unsigned i = 0; i < kUbwcCompsMax; ++i) {
        if (gUbwcComps[i].md && gUbwcComps[i].linPa0 == pa0 && gUbwcComps[i].linPaLast == paLast) {
            iova = iceland_dpu_map(slot, gUbwcComps[i].pages, gUbwcComps[i].count);
            if (iova) {
                if (outGen) *outGen = gUbwcComps[i].gen;
                if (outPa && gUbwcComps[i].count) {
                    outPa[0] = gUbwcComps[i].pages[0];
                    outPa[1] = gUbwcComps[i].pages[gUbwcComps[i].count / 2u];
                    outPa[2] = gUbwcComps[i].pages[gUbwcComps[i].count - 1u];
                }
            }
            break;
        }
    }
    IOLockUnlock(gUbwcLock);
    return iova;
}

extern "C" void iceland_dpu_ubwc_set_op(uint32_t op) {
    if (op & 0x40000000u) {
        gDpu.ubwcDelayUs = op & 0xfffu; // 0..4095 us pre-flush delay diagnostic
        return;
    }
    gDpu.ubwcOp = (op & 0xffffu) | 1u;
    gDpu.ubwcRevPipes = (op & 0x80000000u) != 0u;
    if (gDpu.live && gDpu.ubwcActive) {
        const uintptr_t m = gDpu.mdss.va;
        for (unsigned p = 0; p < 4u; ++p) {
            const uint32_t r = kRec0[p];
            const uint32_t xp = gDpu.ubwcRevPipes ? (3u - p) : p;
            wr(m, r + kRecOpMode, gDpu.linOp[p] | gDpu.ubwcOp);
            wr(m, r + kRecXy, xp * (3392u / 4u));
        }
        wr(m, kCtl0Flush, gDpu.flushMask);
    }
}

extern "C" void iceland_dpu_ubwc_stat(char *out, uint32_t outSz) {
    if (!out || !outSz) return;
    const uintptr_t m = gDpu.mdss.va;
    const uint32_t s = m ? rd(m, kMdssUbwcStatic) : 0u;
    const uint32_t o0 = m ? rd(m, kRec0[0] + kRecOpMode) : 0u;
    snprintf(out, outSz, "ws=%u act=%u e=%u/%u/%u si=%u reg=%u fl=%u s=%x o=%x d=%u le=%x/%x/%x/%x",
             gDpu.ubwcWs ? 1u : 0u, gDpu.ubwcActive ? 1u : 0u,
             gDpu.ubwcErr ? 1u : 0u, gDpu.ubwcErrs, gDpu.ubwcSameErr, gDpu.ubwcSame,
             gDpu.ubwcRegs, gDpu.ubwcFlips, s, o0, gDpu.ubwcDelayUs,
             gDpu.ubwcLastErr[0], gDpu.ubwcLastErr[1], gDpu.ubwcLastErr[2], gDpu.ubwcLastErr[3]);
}
}  // namespace

extern "C" bool iceland_dpu_direct_start(uint64_t panel_pa, uint32_t width, uint32_t height, uint32_t stride) {
    uint32_t on = 0;
    if (!PE_parse_boot_argn("dpu-direct", &on, sizeof on) || on != 1u || gDpu.live || gDpu.tried) return false;
    gDpu.tried = true;
    if (panel_pa != 0xfc800000ULL || width != 3392u || height != 2400u || stride != 13568u) {
        iceland_power_log("icedpu: panel mismatch (%#llx %ux%u stride=%u): off\n",
                          (unsigned long long)panel_pa, width, height, stride);
        return false;
    }
    if (!mapMmio(gDpu.mdss, kMdssPa, kMdssSize) || !mapMmio(gDpu.gr0, kSmmuPa, 0x1000ULL)) {
        iceland_power_log("icedpu: REFUSED: MDSS/SMMU map failed\n");
        return false;
    }
    gDpu.panel = (uint32_t)panel_pa;
    gDpu.stride = stride;
    gDpu.height = height;
    gDpu.flushMask = kFlushBits;

    for (unsigned p = 0; p < 4u; ++p) {
        const uint32_t r = kRec0[p];
        if (rd(gDpu.mdss.va, r + kRecAddr) != gDpu.panel ||
            (rd(gDpu.mdss.va, r + kRecStride) & 0xffffu) != stride ||
            rd(gDpu.mdss.va, r + kRecSize) != ((height << 16) | (width / 4u)) ||
            rd(gDpu.mdss.va, r + kRecXy) != p * (width / 4u)) {
            iceland_power_log("icedpu: REFUSED: VIG%u mismatch (addr=%08x stride=%08x)\n",
                              p, rd(gDpu.mdss.va, r + kRecAddr), rd(gDpu.mdss.va, r + kRecStride));
            return false;
        }
    }

    const uint32_t id0 = rd(gDpu.gr0.va, 0x20u);
    const uint32_t id1 = rd(gDpu.gr0.va, 0x24u);
    const uint32_t nsmr = id0 & 0xffu;
    const uint32_t ncb = id1 & 0xffu;
    const uint32_t page = (id1 & (1u << 31)) ? 0x10000u : 0x1000u;
    const uint32_t numpage = 1u << (((id1 >> 28) & 7u) + 1u);

    uint32_t smrN = ~0u, s2cr = 0;
    for (uint32_t i = 0; i < nsmr && i < 128u; ++i) {
        const uint32_t smr = rd(gDpu.gr0.va, 0x800u + 4u * i);
        if ((smr >> 31) && (((kDisplaySid ^ smr) & ~(smr >> 16) & 0x7fffu) == 0u)) {
            if (smrN != ~0u) {
                iceland_power_log("icedpu: REFUSED: multiple SMRs (%u, %u)\n", smrN, i);
                return false;
            }
            smrN = i;
            s2cr = rd(gDpu.gr0.va, 0xc00u + 4u * i);
        }
    }
    if (smrN == ~0u || ((s2cr >> 16) & 3u) != 0u || (s2cr & 0xffu) >= ncb) {
        iceland_power_log("icedpu: REFUSED: no display route (SMR=%d S2CR=%08x)\n", (int)smrN, s2cr);
        return false;
    }
    gDpu.bank = s2cr & 0xffu;
    if (!mapMmio(gDpu.gr1, kSmmuPa + page, 0x1000ULL) ||
        !mapMmio(gDpu.cb, kSmmuPa + (uint64_t)(numpage + gDpu.bank) * page, 0x1000ULL)) {
        iceland_power_log("icedpu: REFUSED: bank %u map failed\n", gDpu.bank);
        return false;
    }
    const uint32_t s2cr0 = rd(gDpu.gr0.va, 0xc00u);
    if (((s2cr0 >> 16) & 3u) == 0u && (s2cr0 & 0xffu) < ncb && (s2cr0 & 0xffu) != gDpu.bank) {
        (void)mapMmio(gDpu.cb0, kSmmuPa + (uint64_t)(numpage + (s2cr0 & 0xffu)) * page, 0x1000ULL);
    }

    const uint32_t cbar = rd(gDpu.gr1.va, 4u * gDpu.bank);
    gDpu.va64 = (rd(gDpu.gr1.va, 0x800u + 4u * gDpu.bank) & 1u) != 0u;
    gDpu.found[0] = rd(gDpu.cb.va, 0x10u);
    gDpu.found[1] = rd(gDpu.cb.va, 0x20u);
    gDpu.found[2] = rd(gDpu.cb.va, 0x24u);
    gDpu.found[3] = rd(gDpu.cb.va, 0x30u);
    gDpu.found[4] = rd(gDpu.cb.va, 0x38u);
    gDpu.found[5] = rd(gDpu.cb.va, 0x3cu);
    gDpu.found[6] = rd(gDpu.cb.va, 0x00u);
    gDpu.found[7] = rd(gDpu.cb.va, 0x04u);

    if (((cbar >> 16) & 3u) != 1u || (gDpu.found[6] & 1u)) {
        iceland_power_log("icedpu: REFUSED: bank %u not stage1-off (CBAR=%08x SCTLR=%08x)\n",
                          gDpu.bank, cbar, gDpu.found[6]);
        return false;
    }

    const uint64_t panelBytes = (uint64_t)stride * height;
    gDpu.panelL3 = (uint32_t)((((gDpu.panel & 0x1fffffu) + panelBytes) + 0x1fffffu) >> 21);
    const uint32_t slotL3 = kSlots * (kSlotBytes >> 21);
    uint32_t dpoBits = 0;
    gDpu.dpL3 = (PE_parse_boot_argn("icedp_out", &dpoBits, sizeof dpoBits) && dpoBits != 0u) ? kDpoL3 : 0u;
    uint32_t dpuLayersArg = 4u;
    (void)PE_parse_boot_argn("dpu-layers", &dpuLayersArg, sizeof dpuLayersArg);
    if (dpuLayersArg > 4u) dpuLayersArg = 4u;
    gDpu.ovL3 = (dpuLayersArg >= 2u) ? kOvL3 : 0u;
    const uint32_t nPages = 3u + slotL3 + gDpu.dpL3 + gDpu.panelL3 + gDpu.ovL3;
    const size_t totalBytes = (size_t)nPages * 0x1000u;

    gDpu.ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | static_cast<IOOptionBits>(kIODirectionInOut),
        totalBytes, 0x000000fffffff000ULL & ~static_cast<uint64_t>(PAGE_MASK));
    if (!gDpu.ptBuf || gDpu.ptBuf->prepare() != kIOReturnSuccess) {
        iceland_power_log("icedpu: pt %u\n", nPages);
        return false;
    }
    IOByteCount segLen = 0;
    gDpu.ptPa = gDpu.ptBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    gDpu.ptVa = reinterpret_cast<uintptr_t>(gDpu.ptBuf->getBytesNoCopy());
    if (!gDpu.ptPa || !gDpu.ptVa || segLen < totalBytes) {
        iceland_power_log("icedpu: seg %llu<%zu\n", (unsigned long long)segLen, totalBytes);
        return false;
    }
    memset(reinterpret_cast<void *>(gDpu.ptVa), 0, totalBytes);

    ptTable(0)[kSlotBase >> 30] = ptTablePa(1) | 3ULL;
    ptTable(0)[gDpu.panel >> 30] = ptTablePa(2) | 3ULL;
    for (uint32_t k = 0; k < slotL3; ++k) {
        ptTable(1)[((kSlotBase >> 21) & 0x1ffu) + k] = ptTablePa(3u + k) | 3ULL;
    }
    for (uint32_t k = 0; k < gDpu.dpL3; ++k) {
        ptTable(1)[((kDpoIova >> 21) & 0x1ffu) + k] = ptTablePa(3u + slotL3 + k) | 3ULL;
    }
    for (uint32_t k = 0; k < gDpu.ovL3; ++k) {
        ptTable(1)[((kOvIovaBase >> 21) & 0x1ffu) + k] = ptTablePa(3u + slotL3 + gDpu.dpL3 + gDpu.panelL3 + k) | 3ULL;
    }
    for (uint32_t k = 0; k < gDpu.panelL3; ++k) {
        ptTable(2)[((gDpu.panel >> 21) & 0x1ffu) + k] = ptTablePa(3u + slotL3 + gDpu.dpL3 + k) | 3ULL;
    }
    {
        uint64_t *l3 = ptTable(3u + slotL3 + gDpu.dpL3);
        const uint32_t first = (gDpu.panel >> 12) & 0x1ffu;
        for (uint64_t off = 0; off < panelBytes; off += 0x1000ULL) {
            l3[first + (off >> 12)] = leafEntry(gDpu.panel + off);
        }
    }
    cleanRange(gDpu.ptVa, totalBytes);

    gDpu.ufs[0] = rd(gDpu.gr0.va, 0x800u);
    gDpu.ufs[1] = rd(gDpu.gr0.va, 0xc00u);
    gDpu.ufs[2] = gDpu.cb0.va ? rd(gDpu.cb0.va, 0x00u) : 0u;
    gDpu.ufs[3] = gDpu.cb0.va ? rd(gDpu.cb0.va, 0x20u) : 0u;
    if (gDpu.ufs[0] == 0xffffffffu || gDpu.ufs[1] == 0xffffffffu) {
        iceland_power_log("icedpu: REFUSED: UFS census all-ones\n");
        return false;
    }

    if (gDpu.va64) wr(gDpu.cb.va, 0x10u, kTcr2_40Bit);
    wr(gDpu.cb.va, 0x20u, (uint32_t)gDpu.ptPa);
    wr(gDpu.cb.va, 0x24u, (uint32_t)(gDpu.ptPa >> 32) | (kAsid << 16));
    wr(gDpu.cb.va, 0x30u, gDpu.va64 ? kTcr32Bit : kTcrLpae);
    wr(gDpu.cb.va, 0x38u, kMair0);
    wr(gDpu.cb.va, 0x3cu, 0u);
    tlbAll();
    wr(gDpu.cb.va, 0x58u, rd(gDpu.cb.va, 0x58u));

    const uint32_t frame0 = rd(gDpu.mdss.va, 0x18f0acu);
    wr(gDpu.cb.va, 0x00u, kSctlrOn);
    gDpu.live = true;

    for (int i = 0; i < 100; ++i) {
        IOSleep(1);
        if (rd(gDpu.cb.va, 0x58u) & kFsrFault) break;
    }
    const uint32_t fsr = rd(gDpu.cb.va, 0x58u);
    const uint32_t frame1 = rd(gDpu.mdss.va, 0x18f0acu);
    if ((fsr & kFsrFault) || frame1 == frame0) {
        iceland_power_log("icedpu: fault %08x %08x%08x f=%u->%u\n",
                          fsr, rd(gDpu.cb.va, 0x64u), rd(gDpu.cb.va, 0x60u), frame0, frame1);
        gDpu.live = false;
        bankBack();
        return false;
    }

    iceland_power_log("icedpu: ON cb=%u smr=%u %ux32M@%x f=%u->%u\n",
                      gDpu.bank, smrN, kSlots, kSlotBase, frame0, frame1);
    (void)mapMmio(gDpu.dispCc, kDispCcPage, 0x10000ULL);
    (void)mapMmio(gDpu.gccDispAhb, kGccDispAhbPage, 0x4000ULL);
    // Read-only boot topology census (CTL_0, LM0..LM3, VIG0..3, INT2 GDSC) for Phase B multi-layer.
    {
        const uintptr_t m = gDpu.mdss.va;
        gDpu.topoCtlTop   = rd(m, 0x20014u);
        gDpu.topoIntfAct  = rd(m, 0x200f4u);
        gDpu.topoFetchAct = rd(m, 0x200fcu);
        gDpu.topoPipeAct  = rd(m, 0x2012cu);
        gDpu.topoLayerAct = rd(m, 0x20130u);
        gDpu.topoInt2Gdsc = gDpu.dispCc.va ? rd(gDpu.dispCc.va, kDispCcInt2Off) : 0u;
        for (unsigned i = 0; i < 4u; ++i) {
            const uint32_t lm = 0x104000u + i * 0x8000u;
            gDpu.topoLmSize[i] = rd(m, lm + 0x04u);
            gDpu.topoLmBg[i]   = rd(m, lm + 0x14u);
            uint32_t used = 0u, src = 0xc0c0u;
            for (unsigned j = 0; j < 11u; ++j) {
                const uint32_t s = rd(m, lm + 0x44u + j * 0x30u);
                if (s != 0xc0c0u) { used |= (1u << j); src = s; }
            }
            gDpu.topoLmUsed[i] = used;
            gDpu.topoLmSrc[i]  = src;
            gDpu.topoVigOutSize[i] = rd(m, kRec0[i] + 0x1cu);
            gDpu.topoVigOutXy[i]   = rd(m, kRec0[i] + 0x20u);
        }
        gDpu.topoValid = true;
        // Verify exact OPD2513 4-LM dual-pair topology (VIG0..3 on Stage 5, LM0..LM3, Stages 6..8 free)
        // before marking hardware 4-layer dynamic DMA1..DMA5 pool ready.
        if (gDpu.ovL3 > 0u &&
            gDpu.topoPipeAct == kVigPipeMask && gDpu.topoFetchAct == kVigPipeMask &&
            gDpu.topoLayerAct == 0xfu &&
            gDpu.topoLmUsed[0] == 0x20u && gDpu.topoLmUsed[1] == 0x20u &&
            gDpu.topoLmUsed[2] == 0x20u && gDpu.topoLmUsed[3] == 0x20u &&
            gDpu.topoLmSrc[0] == 0x4140u && gDpu.topoLmSrc[1] == 0x4140u &&
            gDpu.topoLmSrc[2] == 0x4342u && gDpu.topoLmSrc[3] == 0x4342u) {
            const bool dma5Ok = ((gDpu.topoInt2Gdsc & (1u << 31)) != 0u) &&
                                (rd(m, kOvDmaBase[4]) != 0xffffffffu);
            gDpu.ovPipeCount = dma5Ok ? 5u : 4u;
            gDpu.ovMaxLayers = dpuLayersArg;
            gDpu.ovReady = true;
        }
    }
    for (unsigned p = 0; p < 4u; ++p) {
        const uint32_t r = kRec0[p];
        gDpu.linFmt[p]    = rd(gDpu.mdss.va, r + kRecFmt);
        gDpu.linUnpack[p] = rd(gDpu.mdss.va, r + kRecUnpack);
        gDpu.linOp[p]     = rd(gDpu.mdss.va, r + kRecOpMode);
        gDpu.linMeta[p]   = rd(gDpu.mdss.va, r + kRecMetaAddr);
        gDpu.linStr0[p]   = rd(gDpu.mdss.va, r + kRecStride);
        gDpu.linStr1[p]   = rd(gDpu.mdss.va, r + kRecStride1);
        gDpu.linUctl[p]   = rd(gDpu.mdss.va, r + kRecUbwcCtl);
    }
    uint32_t wsOn = 0;
    if (PE_parse_boot_argn("dpu-ubwc-ws", &wsOn, sizeof wsOn) && wsOn == 1u) {
        gUbwcLock = IOLockAlloc();
        gDpu.ubwcWs = (gUbwcLock != nullptr);
    }
    ubwcLogSnapshot("boot");
    uint32_t ubwcMode = 0;
    if (PE_parse_boot_argn("dpu-ubwc", &ubwcMode, sizeof ubwcMode) && ubwcMode != 0u) {
        ubwcStaticSelfTest(ubwcMode);
    }
    uint32_t dfpsHz = 0;
    if (PE_parse_boot_argn("dpu-dfps", &dfpsHz, sizeof dfpsHz) && dfpsHz == 144u) {
        (void)iceland_dpu_dfps_set(144u);
    }
    iceland_dpu_idle_refresh_init();
    return gDpu.live;
}

namespace {
constexpr uint32_t kIntfDsi0Off = 0x18f000u; // INTF_1 (DSI_0)
constexpr uint32_t kIntfDsi1Off = 0x190000u; // INTF_2 (DSI_1)
constexpr uint64_t kDsi0Pa      = 0x09ac0000ULL;
constexpr uint64_t kDsi1Pa      = 0x09ac3000ULL;
constexpr uint64_t kDsiSize     = 0x1000ULL;
constexpr uint32_t kDsiVidActH  = 0x024u;
constexpr uint32_t kDsiVidActV  = 0x028u;
constexpr uint32_t kDsiVidTotal = 0x02cu;
constexpr uint32_t kDsiVidHsync = 0x030u;
constexpr uint32_t kDsiVidVsync = 0x038u;
constexpr uint32_t kDsiTimingDb = 0x1e8u;

struct DfpsSaved {
    uint32_t intf[2][12];
    uint32_t intfCfg[2], intfPf[2];
    uint32_t dsi[2][6];
    uint32_t hactive, vactive;
    uint32_t vtotal120, htotal120;
    uint32_t curHz;
    bool valid;
};

struct DfpsState {
    MapWin dsi[2];
    DfpsSaved saved;
    bool mapped, failed;
} gDfps = {};
static volatile uint32_t gDfpsVtotal = 0;
static IOLock *gDfpsLock = nullptr;
static thread_call_t gIdleRefreshCall = nullptr;
static iceland_idle_refresh::IdleRefreshPolicy gIdleRefresh = {};
static volatile uint32_t gIdleRefreshEnabled = 0u;
static uint32_t gIdleRefreshSwitches = 0u;
static uint32_t gDfpsBaseHz = 120u;

// Only called from the non-reentrant idle worker, never from a flip or ISR.
static uint64_t readHidIdleUs() {
    static IOService *inputService = nullptr;
    if (!inputService) {
        OSDictionary *matching = IOService::serviceMatching("IOHIDSystem");
        if (!matching) return 0;
        inputService = IOService::copyMatchingService(matching);
        matching->release();
        if (!inputService) return 0;
    }
    OSObject *property = inputService->copyProperty("HIDIdleTime");
    if (!property) return 0;
    uint64_t idleUs = 0;
    if (OSNumber *number = OSDynamicCast(OSNumber, property)) {
        idleUs = number->unsigned64BitValue() / 1000ULL;
    } else if (OSSerialize *serialized = OSSerialize::withCapacity(256)) {
        if (property->serialize(serialized)) idleUs = iceland_idle_refresh::parseHidIdleUs(serialized->text());
        serialized->release();
    }
    property->release();
    return idleUs;
}

static uint64_t idleRefreshNowUs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

static void idleRefreshSchedule(uint32_t delayMs) {
    if (!gIdleRefreshCall || !__atomic_load_n(&gIdleRefreshEnabled, __ATOMIC_ACQUIRE)) return;
    if (delayMs == 0u) {
        thread_call_enter(gIdleRefreshCall);
        return;
    }
    uint64_t deadline = 0;
    clock_interval_to_deadline(delayMs, NSEC_PER_MSEC, &deadline);
    thread_call_enter_delayed(gIdleRefreshCall, deadline);
}

static constexpr uint32_t dfpsIOff(int i) { return i ? kIntfDsi1Off : kIntfDsi0Off; }
static constexpr uint32_t dfpsIReg(int r) {
    return (r == 0) ? 0x08u : (r == 1) ? 0x0cu : (r == 2) ? 0x14u : (r == 3) ? 0x1cu :
           (r == 4) ? 0x24u : (r == 5) ? 0x2cu : (r == 6) ? 0x34u : (r == 7) ? 0x3cu :
           (r == 8) ? 0x40u : (r == 9) ? 0x44u : (r == 10) ? 0x48u : 0x4cu;
}
static constexpr uint32_t dfpsDReg(int r) {
    return (r == 0) ? kDsiVidActH : (r == 1) ? kDsiVidActV : (r == 2) ? kDsiVidTotal :
           (r == 3) ? kDsiVidHsync : (r == 4) ? kDsiVidVsync : kDsiTimingDb;
}

static bool dfpsEnsureMap() {
    if (gDfps.mapped) return true;
    if (gDfps.failed || !gDpu.live) return false;
    if (!mapMmio(gDfps.dsi[0], kDsi0Pa, kDsiSize) || !mapMmio(gDfps.dsi[1], kDsi1Pa, kDsiSize)) {
        gDfps.failed = true;
        return false;
    }
    const uintptr_t m = gDpu.mdss.va;
    for (int i = 0; i < 2; ++i) {
        const uint32_t io = dfpsIOff(i);
        gDfps.saved.intfCfg[i] = rd(m, io + 0x04u);
        gDfps.saved.intfPf[i]  = rd(m, io + 0x170u);
        for (int r = 0; r < 12; ++r) gDfps.saved.intf[i][r] = rd(m, io + dfpsIReg(r));
        for (int r = 0; r < 6; ++r)  gDfps.saved.dsi[i][r]  = rd(gDfps.dsi[i].va, dfpsDReg(r));
    }
    const uint32_t h0 = gDfps.saved.dsi[0][0]; // ACTIVE_H: (end<<16)|start
    const uint32_t v0 = gDfps.saved.dsi[0][1]; // ACTIVE_V: (end<<16)|start
    gDfps.saved.hactive = (h0 >> 16) - (h0 & 0xffffu);
    gDfps.saved.vactive = (v0 >> 16) - (v0 & 0xffffu);
    gDfps.saved.htotal120 = (gDfps.saved.intf[0][0] >> 16);
    gDfps.saved.vtotal120 = gDfps.saved.htotal120 ? (gDfps.saved.intf[0][1] / gDfps.saved.htotal120) : 0u;
    if (!gDfpsLock) gDfpsLock = IOLockAlloc();
    __atomic_store_n(&gDfps.saved.curHz, 120u, __ATOMIC_RELEASE);
    gDfps.saved.valid = true;
    gDfps.mapped = true;
    return true;
}

static bool dfpsWaitLineWindow(uint32_t minLine, uint32_t maxLine) {
    const uintptr_t b = gDpu.mdss.va + kIntfDsi0Off;
    for (int i = 0; i < 4000; ++i) {
        const uint32_t ln = rd(b, 0x0b0u) & 0xffffu;
        if (ln >= minLine && ln <= maxLine) return true;
        IODelay(10);
    }
    return false;
}

static void dfpsWriteTiming(uint32_t hact, uint32_t hpw, uint32_t hbp, uint32_t hfp,
                            uint32_t vact, uint32_t vpw, uint32_t vbp, uint32_t vfp,
                            bool restoreRaw, uint32_t mode) {
    const uintptr_t m = gDpu.mdss.va;
    (void)dfpsWaitLineWindow(200u, 1800u);

    for (int i = 0; i < 2; ++i) wr(gDfps.dsi[i].va, kDsiTimingDb, 1u);
    if (restoreRaw && gDfps.saved.valid) {
        for (int i = 0; i < 2; ++i) {
            const uint32_t io = dfpsIOff(i);
            for (int r = 0; r < 12; ++r) wr(m, io + dfpsIReg(r), gDfps.saved.intf[i][r]);
            wr(m, io + 0x170u, gDfps.saved.intfPf[i]);
            wr(m, io + 0x04u,  gDfps.saved.intfCfg[i]);
            for (int r = 0; r < 5; ++r)  wr(gDfps.dsi[i].va, dfpsDReg(r), gDfps.saved.dsi[i][r]);
        }
    } else {
        const uint32_t hStart = hpw + hbp, hEnd = hStart + hact, hTotal = hEnd + hfp;
        const uint32_t vStart = vpw + vbp, vEnd = vStart + vact, vTotal = vEnd + vfp;
        const uint32_t iHsync   = (hTotal << 16) | hpw;
        const uint32_t iVperiod = vTotal * hTotal;
        const uint32_t iVpulse  = vpw * hTotal;
        const uint32_t iDvStart = vStart * hTotal;
        const uint32_t iDvEnd   = (vEnd * hTotal) - 1u;
        const uint32_t iDhctl   = ((hEnd - 1u) << 16) | hStart;
        const uint32_t pfStart  = iVperiod - (hTotal - 1u);
        const uint32_t dActH  = (hEnd << 16) | hStart;
        const uint32_t dActV  = (vEnd << 16) | vStart;
        const uint32_t dTotal = ((vTotal - 1u) << 16) | (hTotal - 1u);
        const uint32_t dHsync = (hpw << 16);
        const uint32_t dVsync = (vpw << 16);
        for (int i = 0; i < 2; ++i) {
            const uint32_t io = dfpsIOff(i);
            wr(m, io + 0x08u, iHsync);
            wr(m, io + 0x0cu, iVperiod);
            wr(m, io + 0x14u, iVpulse);
            wr(m, io + 0x1cu, iDvStart);
            wr(m, io + 0x24u, iDvEnd);
            if (gDfps.saved.intf[0][5]) wr(m, io + 0x2cu, iDvStart);
            if (gDfps.saved.intf[0][6]) wr(m, io + 0x34u, iDvEnd);
            wr(m, io + 0x3cu, iDhctl);
            if (gDfps.saved.intf[0][8]) wr(m, io + 0x40u, iDhctl);
            wr(m, io + 0x170u, pfStart);
            wr(m, io + 0x04u, (mode & 8u) ? (gDfps.saved.intfCfg[i] & 0x7fffffffu) : gDfps.saved.intfCfg[i]);
            const uintptr_t dv = gDfps.dsi[i].va;
            wr(dv, kDsiVidActH,  dActH);
            wr(dv, kDsiVidActV,  dActV);
            wr(dv, kDsiVidTotal, dTotal);
            wr(dv, kDsiVidHsync, dHsync);
            wr(dv, kDsiVidVsync, dVsync);
        }
    }
    if (mode & 1u) {
        // Match dsi_ctrl_hw_cmn_set_video_timing tail: write +0x1e4 = 1 before releasing TIMING_DB.
        for (int i = 0; i < 2; ++i) wr(gDfps.dsi[i].va, 0x1e4u, 1u);
    }
    for (int i = 0; i < 2; ++i) wr(gDfps.dsi[i].va, kDsiTimingDb, 0u);
    if (mode == 0u || (mode & 2u)) {
        // Match sde_hw_ctl_trigger_flush_v1: flush INTF_1|INTF_2 via CTL_0 + 0x110 and bit 31 of CTL_FLUSH.
        wr(m, 0x20110u, 0x6u);
        wr(m, kCtl0Flush, gDpu.flushMask | 0x80000000u);
    }
}
}  // namespace

static bool dfpsWriteVtotalSeamlessLocked(uint32_t fromHz, uint32_t toHz) {
    if (!gDpu.live || !gDfps.saved.valid || !mdssClocksAlive()) return false;
    const uint32_t fromV = iceland_idle_refresh::vtotalForHz(fromHz);
    const uint32_t toV   = iceland_idle_refresh::vtotalForHz(toHz);
    if (!fromV || !toV || gDfps.saved.vtotal120 != iceland_idle_refresh::kVtotal120 ||
        gDfps.saved.vactive != 2400u) return false;
    const uintptr_t m = gDpu.mdss.va;
    constexpr uint32_t bothInterfaces = (1u << 1) | (1u << 2);
    if ((rd(m, 0x200f4u) & bothInterfaces) != bothInterfaces) return false;
    if (!dfpsWaitLineWindow(200u, 1800u)) return false;
    for (int i = 0; i < 2; ++i) {
        const uint32_t io = dfpsIOff(i);
        const uint32_t intfCfg = rd(m, io + 0x04u);
        const uint32_t htot = rd(m, io + 0x08u) >> 16;
        if (htot != gDfps.saved.htotal120) return false;
        const uint32_t vper = rd(m, io + 0x0cu);
        const uint32_t pf = rd(m, io + 0x170u);
        const uint32_t dsiTotal = rd(gDfps.dsi[i].va, kDsiVidTotal);
        const char *why = iceland_idle_refresh::validateSeamlessVtotal(
            fromV, toV, htot, vper, dsiTotal, pf, (intfCfg & 0x80000000u) != 0u);
        if (why) {
            static unsigned rejectedTimings = 0;
            if (++rejectedTimings <= 8u) {
                iceland_power_log("dfps-idle: skip %u->%u intf%d (%s)\n", fromHz, toHz, i, why);
            }
            return false;
        }
    }
    // Only adjust the front porch. Keep the validated fetch and leave pipe
    // flush ownership with the display submission path.
    for (int i = 0; i < 2; ++i) wr(gDfps.dsi[i].va, kDsiTimingDb, 1u);
    for (int i = 0; i < 2; ++i) {
        const uint32_t io = dfpsIOff(i);
        const uint32_t htot = gDfps.saved.htotal120;
        wr(m, io + 0x0cu, toV * htot);
        wr(gDfps.dsi[i].va, kDsiVidTotal, (htot - 1u) | ((toV - 1u) << 16));
    }
    for (int i = 0; i < 2; ++i) wr(gDfps.dsi[i].va, kDsiTimingDb, 0u);
    wr(m, 0x20110u, bothInterfaces);
    wr(m, kCtl0Flush, 0x80000000u);
    __atomic_store_n(&gDfpsVtotal, toV, __ATOMIC_RELEASE);
    __atomic_store_n(&gDfps.saved.curHz, toHz, __ATOMIC_RELEASE);
    gIdleRefresh.setActiveHz(toHz);
    if (++gIdleRefreshSwitches <= 8u) {
        iceland_power_log("dfps-idle: %u->%uHz (#%u)\n", fromHz, toHz, gIdleRefreshSwitches);
    }
    return true;
}

static void idleRefreshWork(thread_call_param_t, thread_call_param_t) {
    if (!__atomic_load_n(&gIdleRefreshEnabled, __ATOMIC_ACQUIRE) || !gDfps.mapped || !gDfpsLock) return;
    if (__atomic_load_n(&gVb.asleep, __ATOMIC_ACQUIRE) != 0u) return;
    const uint64_t hidIdleUs = readHidIdleUs();
    // Stay off the flip path and outside the timing lock for CPU/GPU votes.
    if (&iceland_input_boost && gIdleRefresh.shouldBoostScroll(idleRefreshNowUs(), hidIdleUs))
        iceland_input_boost(250u);
    IOLockLock(gDfpsLock);
    if (__atomic_load_n(&gVb.asleep, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gIdleRefresh.asleep, __ATOMIC_ACQUIRE) || gDfpsBaseHz != 120u || !gDpu.live) {
        IOLockUnlock(gDfpsLock);
        return;
    }
    const uint32_t cur = __atomic_load_n(&gDfps.saved.curHz, __ATOMIC_ACQUIRE);
    const uint32_t want = gIdleRefresh.desiredHz(idleRefreshNowUs(), hidIdleUs);
    if (cur != want) {
        (void)dfpsWriteVtotalSeamlessLocked(cur, want);
    }
    // A new flip checks HID immediately; retain a fallback for input without a flip.
    const uint32_t active = __atomic_load_n(&gDfps.saved.curHz, __ATOMIC_ACQUIRE);
    idleRefreshSchedule(active == 60u ? 100u : 1000u);
    // A finger or burst may have arrived while the panel was switching down.
    if (active == 60u && want == 60u && gIdleRefresh.desiredHz(idleRefreshNowUs(), hidIdleUs) == 120u)
        idleRefreshSchedule(0u);
    IOLockUnlock(gDfpsLock);
}

extern "C" void iceland_dpu_idle_refresh_input(void) {
    if (!__atomic_load_n(&gIdleRefreshEnabled, __ATOMIC_ACQUIRE)) return;
    if (gIdleRefresh.onInput(idleRefreshNowUs())) {
        idleRefreshSchedule(0u);
    }
}

static void iceland_dpu_idle_refresh_init(void) {
    uint32_t idleHz = 0;
    if (PE_parse_boot_argn("iceland-idle-hz", &idleHz, sizeof idleHz) && idleHz == 60u) {
        if (dfpsEnsureMap() && gDfpsLock) {
            gIdleRefreshCall = thread_call_allocate_with_options(
                idleRefreshWork, nullptr, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
            if (gIdleRefreshCall) {
                const uint32_t cur = __atomic_load_n(&gDfps.saved.curHz, __ATOMIC_ACQUIRE);
                gDfpsBaseHz = cur;
                gIdleRefresh.configure(60u, cur);
                __atomic_store_n(&gIdleRefreshEnabled, 1u, __ATOMIC_RELEASE);
                if (cur == 120u) idleRefreshSchedule(2000u);
                iceland_power_log("dfps-idle: enabled target=60Hz base=%uHz\n", cur);
            }
        }
    }
}

extern "C" void iceland_dpu_dfps_stat(char *out, uint32_t outSz) {
    if (!out || !outSz) return;
    if (!dfpsEnsureMap()) {
        snprintf(out, outSz, "dfps=0");
        return;
    }
    const uintptr_t m = gDpu.mdss.va;
    const uint32_t f0 = rd(m, kIntfDsi0Off + 0xacu);
    const uint32_t f1_0 = rd(m, kIntfDsi1Off + 0xacu);
    IOSleep(200);
    const uint32_t f1 = rd(m, kIntfDsi0Off + 0xacu);
    const uint32_t f1_1 = rd(m, kIntfDsi1Off + 0xacu);
    const uint32_t i0 = kIntfDsi0Off, i1 = kIntfDsi1Off;
    const uint32_t h0 = rd(m, i0 + 0x08u), vp0 = rd(m, i0 + 0x0cu);
    const uint32_t htot = h0 >> 16, vtot = htot ? vp0 / htot : 0u;
    const uintptr_t d0v = gDfps.dsi[0].va, d1v = gDfps.dsi[1].va;
    snprintf(out, outSz,
             "c=%u f=%u/%u e=%x/%x hv=%ux%u pf=%x,%x,%x d=%x,%x,%x,%x,%x|%x,%x,%x,%x",
             gDfps.saved.curHz, f1 - f0, f1_1 - f1_0,
             rd(m, i0), rd(m, i1), htot, vtot,
             rd(m, i0 + 0x04u), rd(m, i0 + 0x60u), rd(m, i0 + 0x170u),
             rd(d0v, 0x04u), rd(d0v, 0x10u), rd(d0v, kDsiVidActH), rd(d0v, kDsiVidActV), rd(d0v, kDsiVidTotal),
             rd(d1v, 0x04u), rd(d1v, kDsiVidActH), rd(d1v, kDsiVidActV), rd(d1v, kDsiVidTotal));
}

extern "C" int iceland_dpu_dfps_set(uint32_t hz) {
    if (!dfpsEnsureMap()) return -1;
    const uint32_t mode = (hz >> 16) & 0xffu;
    hz &= 0xfffu;
    if (hz == 0u) return 0;
    const uint32_t hact = gDfps.saved.hactive;
    const uint32_t vact = gDfps.saved.vactive;
    if (hact < 400u || hact > 2000u || vact != 2400u) return -3;
    if (hz != 60u && hz != 90u && hz != 120u && hz != 144u) return -2;
    if (gDfpsLock) IOLockLock(gDfpsLock);
    gDfpsBaseHz = hz;
    gIdleRefresh.setBaseHz(hz);
    if (hz == gDfps.saved.curHz && mode == 0u) {
        if (gDfpsLock) IOLockUnlock(gDfpsLock);
        if (hz == 120u && __atomic_load_n(&gIdleRefreshEnabled, __ATOMIC_ACQUIRE)) idleRefreshSchedule(1000u);
        return 0;
    }
    const bool tddiReload = (hz != gDfps.saved.curHz);
    if (tddiReload && iceland_touch_sleep) iceland_touch_sleep(true);
    // Factory XN251_P_D_A0024 DFPS timings (qcom,dsi-supported-dfps-list).
    if (hz == 120u) {
        dfpsWriteTiming(hact, 32u, 52u, 50u, vact, 2u, 272u, 26u, true, mode);
        __atomic_store_n(&gDfpsVtotal, gDfps.saved.vtotal120, __ATOMIC_RELEASE);
    } else if (hz == 144u) {
        dfpsWriteTiming(hact, 16u, 20u, 32u, vact, 2u, 52u, 26u, false, mode);
        __atomic_store_n(&gDfpsVtotal, 2480u, __ATOMIC_RELEASE);
    } else if (hz == 90u) {
        dfpsWriteTiming(hact, 80u, 160u, 210u, vact, 2u, 52u, 26u, false, mode);
        __atomic_store_n(&gDfpsVtotal, 2480u, __ATOMIC_RELEASE);
    } else {
        dfpsWriteTiming(hact, 32u, 52u, 50u, vact, 2u, 272u, 2726u, false, mode);
        __atomic_store_n(&gDfpsVtotal, 5400u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gDfps.saved.curHz, hz, __ATOMIC_RELEASE);
    if (gDfpsLock) IOLockUnlock(gDfpsLock);
    if (tddiReload && iceland_touch_sleep) iceland_touch_sleep(false);
    if (hz == 120u && __atomic_load_n(&gIdleRefreshEnabled, __ATOMIC_ACQUIRE)) {
        idleRefreshSchedule(1000u);
    } else if (gIdleRefreshCall) {
        (void)thread_call_cancel(gIdleRefreshCall);
    }
    iceland_power_log("dfps=%u\n", hz);
    return 0;
}

extern "C" uint32_t iceland_dpu_dfps_hz(void) {
    return __atomic_load_n(&gDfps.saved.curHz, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t iceland_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) {
    if (!gDpu.live || slot >= kSlots || count == 0u || count > (kSlotBytes / 0x1000u)) return 0u;
    if (__atomic_load_n(&gUbwcTestBusy, __ATOMIC_ACQUIRE) != 0u && slot == kSlots - 1u) return 0u;
    uint64_t *l3 = ptTable(3u + slot * (kSlotBytes >> 21));
    for (unsigned i = 0; i < kSlotBytes / 0x1000u; ++i) {
        l3[i] = (i < count) ? leafEntry(pages[i]) : 0ULL;
    }
    cleanRange(reinterpret_cast<uintptr_t>(l3), (kSlotBytes / 0x1000u) * 8u);
    tlbAll();
    return kSlotBase + slot * kSlotBytes;
}

extern "C" bool iceland_dpu_faulted(void) {
    if (!gDpu.live) return true;
    if (!mdssClocksAlive()) return false;
    const uint32_t fsr = rd(gDpu.cb.va, 0x58u);
    if (!(fsr & kFsrFault)) return false;
    gDpu.faults++;
    iceland_power_log("icedpu: smmu#%u %08x %08x%08x\n",
                      gDpu.faults, fsr, rd(gDpu.cb.va, 0x64u), rd(gDpu.cb.va, 0x60u));
    gDpu.live = false;
    dpoKill(1);
    (void)pipesToPanel(true);
    bankBack();
    return true;
}

extern "C" bool iceland_dpu_flip_ubwc(uint32_t iova) {
    if (!gDpu.live) return false;
    if (!mdssClocksAlive()) return true;
    if (iceland_dpu_faulted()) return false;
    if (gDpu.ubwcErr) return false;
    if (__atomic_load_n(&gUbwcTestBusy, __ATOMIC_ACQUIRE) != 0u) return true;
    const uintptr_t m = gDpu.mdss.va;
    if (!gDpu.ubwcActive) {
        for (unsigned p = 0; p < 4u; ++p) {
            const uint32_t r = kRec0[p];
            wr(m, r + kRecUbwcErr,  0x80000000u);
            wr(m, r + kRecFmt,      kUbwcFmtXb24);
            wr(m, r + kRecUnpack,   kUbwcUnpackAb24);
            wr(m, r + kRecOpMode,   gDpu.linOp[p] | gDpu.ubwcOp);
            wr(m, r + kRecXy,       (gDpu.ubwcRevPipes ? (3u - p) : p) * (3392u / 4u));
            wr(m, r + kRecUbwcCtl,  kUbwcCtrlRgb32);
            wr(m, r + kRecStride,   kUbwcYstride0);
            wr(m, r + kRecStride1,  0u);
        }
        gDpu.ubwcActive = true;
    }
    gDpu.ubwcLastSame = (iova == gDpu.ubwcLastIova);
    if (gDpu.ubwcLastSame) gDpu.ubwcSame++;
    gDpu.ubwcLastIova = iova;
    if (gDpu.ubwcDelayUs) IODelay(gDpu.ubwcDelayUs);
    for (unsigned p = 0; p < 4u; ++p) {
        const uint32_t r = kRec0[p];
        wr(m, r + kRecMetaAddr, iova);
        wr(m, r + kRecAddr,     iova + kUbwcMetaBytes);
    }
    const uint32_t ovFl = gDpu.ovPendingFlush;
    gDpu.ovPendingFlush = 0u;
    gDpu.ovLastFlush = ovFl;
    wr(m, kCtl0Flush, gDpu.flushMask | ovFl);
    gDpu.ubwcFlips++;
    if (__atomic_load_n(&gIdleRefreshEnabled, __ATOMIC_ACQUIRE) && gIdleRefresh.onFlip(idleRefreshNowUs())) {
        idleRefreshSchedule(0u);
    }
    return true;
}

extern "C" bool iceland_dpu_flip(uint32_t iova) {
    if (!gDpu.live) return false;
    if (!mdssClocksAlive()) return true;
    if (iceland_dpu_faulted()) return false;
    if (__atomic_load_n(&gUbwcTestBusy, __ATOMIC_ACQUIRE) != 0u) return true;
    if (gDpu.ubwcActive) ubwcRestoreLinearLocked();
    for (unsigned p = 0; p < 4u; ++p) wr(gDpu.mdss.va, kRec0[p] + kRecAddr, iova);
    const uint32_t ovFl = gDpu.ovPendingFlush;
    gDpu.ovPendingFlush = 0u;
    gDpu.ovLastFlush = ovFl;
    wr(gDpu.mdss.va, kCtl0Flush, gDpu.flushMask | ovFl);
    if (__atomic_load_n(&gIdleRefreshEnabled, __ATOMIC_ACQUIRE) && gIdleRefresh.onFlip(idleRefreshNowUs())) {
        idleRefreshSchedule(0u);
    }
    return true;
}

extern "C" bool iceland_dpu_flushed(void) {
    if (!gDpu.live || !mdssClocksAlive()) return true;
    const uint32_t mask = gDpu.flushMask | gDpu.ovLastFlush;
    if ((rd(gDpu.mdss.va, kCtl0Flush) & mask) != 0u) return false;
    gDpu.ovLastFlush = 0u;
    if (gDpu.ovRetireClkMask != 0u) {
        const uint32_t ret = gDpu.ovRetireClkMask;
        gDpu.ovRetireClkMask = 0u;
        for (unsigned p = 0; p < kOvMaxPipes; ++p) {
            if ((ret & (1u << p)) && (gDpu.ovClkForced & (1u << p))) {
                wr(gDpu.mdss.va, kOvDmaBase[p], gDpu.ovSavedClk[p]);
                gDpu.ovClkForced &= ~(1u << p);
            }
        }
    }
    if (gDpu.ubwcActive) {
        uint32_t e0 = rd(gDpu.mdss.va, kRec0[0] + kRecUbwcErr);
        uint32_t e1 = rd(gDpu.mdss.va, kRec0[1] + kRecUbwcErr);
        uint32_t e2 = rd(gDpu.mdss.va, kRec0[2] + kRecUbwcErr);
        uint32_t e3 = rd(gDpu.mdss.va, kRec0[3] + kRecUbwcErr);
        if (e0 | e1 | e2 | e3) {
            gDpu.ubwcErrs++;
            if (gDpu.ubwcLastSame) gDpu.ubwcSameErr++;
            gDpu.ubwcLastErr[0] = e0; gDpu.ubwcLastErr[1] = e1;
            gDpu.ubwcLastErr[2] = e2; gDpu.ubwcLastErr[3] = e3;
            for (unsigned p = 0; p < 4u; ++p) wr(gDpu.mdss.va, kRec0[p] + kRecUbwcErr, 0x80000000u);
            if (gDpu.ubwcErrs <= 8u) {
                iceland_power_log("iu: e#%u f=%u %x/%x/%x/%x\n", gDpu.ubwcErrs, gDpu.ubwcFlips, e0, e1, e2, e3);
            }
        }
    }
    return true;
}

extern "C" uint32_t iceland_dpu_panel_iova(void) {
    return gDpu.panel;
}

namespace {
constexpr uint32_t kIntf1Off     = 0x18e000u;
constexpr uint32_t kIntfCount    = 2u;
constexpr uint32_t kIntfStep     = 0x1000u;
constexpr uint32_t kIntfEngine   = 0x000u;
constexpr uint32_t kIntfHsync    = 0x008u;
constexpr uint32_t kIntfVperiod  = 0x00cu;
constexpr uint32_t kIntfFrames   = 0x0acu;
constexpr uint32_t kIntfLines    = 0x0b0u;
constexpr uint32_t kTearEn       = 0x284u;
constexpr uint32_t kTearVsync    = 0x288u;
constexpr uint32_t kTearInit     = 0x294u;
constexpr uint32_t kTearRdptr    = 0x298u;
constexpr uint32_t kTearAutoref  = 0x2b4u;

struct DpuRefreshState {
    MapWin intf;
    uint32_t frames = ~0u;
    uint32_t tear = ~0u;
    uint32_t lineTicks = 0, init = 0;
    uint32_t video = ~0u, vtotal = 0;
    bool probed = false, ok = false;
} gRr;
}  // namespace

extern "C" bool iceland_dpu_refresh_probe(void) {
    if (gRr.probed) return gRr.ok;
    gRr.probed = true;
    uint32_t lock = 0;
    if (!PE_parse_boot_argn("vsync-lock", &lock, sizeof lock) || lock == 0u) return false;
    if (!mapMmio(gRr.intf, kMdssPa + kIntf1Off, kIntfCount * kIntfStep)) {
        iceland_power_log("icedpu: rr map fail\n");
        return false;
    }
    uint32_t f0[kIntfCount], l0[kIntfCount], v0[kIntfCount];
    for (unsigned i = 0; i < kIntfCount; ++i) {
        f0[i] = rd(gRr.intf.va, i * kIntfStep + kIntfFrames);
        l0[i] = rd(gRr.intf.va, i * kIntfStep + kTearRdptr);
        v0[i] = rd(gRr.intf.va, i * kIntfStep + kIntfLines);
    }
    IOSleep(25);
    gRr.frames = ~0u;
    gRr.video = ~0u;
    gRr.tear = ~0u;
    for (unsigned i = 0; i < kIntfCount; ++i) {
        const uintptr_t b = gRr.intf.va + (uintptr_t)i * kIntfStep;
        const uint32_t en = rd(b, kTearEn), cfg = rd(b, kTearVsync), init = rd(b, kTearInit), ptr = rd(b, kTearRdptr);
        const uint32_t f1 = rd(b, kIntfFrames), engine = rd(b, kIntfEngine), hsync = rd(b, kIntfHsync), vper = rd(b, kIntfVperiod);
        const uint32_t line = rd(b, kIntfLines), htotal = hsync >> 16, vtotal = htotal ? vper / htotal : 0u;
        iceland_power_log("icedpu: rr i%u %u->%u %x %ux%u %u->%u %x,%x,%x->%x,%x\n",
                          i + 1u, f0[i], f1, engine, htotal, vtotal, v0[i], line, en, cfg, l0[i], ptr, rd(b, kTearAutoref));
        if (f1 == 0xffffffffu || en == 0xffffffffu || engine == 0xffffffffu) continue;
        if (gRr.frames == ~0u && f1 != f0[i]) gRr.frames = i * kIntfStep;
        if (gRr.video == ~0u && (engine & 1u) && vtotal >= 1000u && vtotal <= 16384u && line != v0[i]) {
            gRr.video = i * kIntfStep;
            gRr.vtotal = vtotal;
        }
        if (gRr.tear == ~0u && (en & 1u) && (cfg & (1u << 19)) && (cfg & 0xffffu) != 0u && ptr != l0[i]) {
            gRr.tear = i * kIntfStep;
            gRr.lineTicks = cfg & 0xffffu;
            gRr.init = init & 0xffffu;
        }
    }
    gRr.ok = (gRr.frames != ~0u);
    iceland_power_log("icedpu: refresh lock: %s, %s\n",
                      !gRr.ok ? "OFF (no frame counter)" : (gRr.frames ? "intf2" : "intf1"),
                      !gRr.ok ? "-" : (gRr.video != ~0u ? "video line phase" : (gRr.tear != ~0u ? "tear rdptr phase" : "period only")));
    return gRr.ok;
}

extern "C" bool iceland_dpu_refresh(uint32_t *frame, uint64_t *since_ns, uint32_t *since_q16) {
    *since_ns = ~0ULL;
    *since_q16 = ~0u;
    if (!gRr.ok || !mdssClocksAlive()) return false;
    if (gRr.video != ~0u) {
        const uint32_t line = rd(gRr.intf.va, gRr.video + kIntfLines);
        const uint32_t vt = __atomic_load_n(&gDfpsVtotal, __ATOMIC_ACQUIRE);
        const uint32_t vtot = vt ? vt : gRr.vtotal;
        if (line < vtot) *since_q16 = static_cast<uint32_t>((static_cast<uint64_t>(line) << 16) / vtot);
    } else if (gRr.tear != ~0u) {
        const uint32_t ptr = rd(gRr.intf.va, gRr.tear + kTearRdptr) & 0xffffu;
        const uint64_t ns = static_cast<uint64_t>((ptr - gRr.init) & 0xffffu) * gRr.lineTicks * 625ULL / 12ULL;
        if (ns < 20000000ULL) *since_ns = ns;
    }
    *frame = rd(gRr.intf.va, gRr.frames + kIntfFrames);
    return true;
}

// ---- SM8850P DPU 13.0 Hardware VBlank IRQ (GICv3 SPI 83 / INTID 115, INTF_1 BIT(27)) ----
namespace {
void sanitizeMdssIrqs(uintptr_t m) {
    const uint32_t initHw = rd(m, kMdssHwIntrSt);
    wr(m, kMdpIntrEn, 0u);
    wr(m, kMdpIntr2En, 0u);
    wr(m, kMdpHistEn, 0u);
    for (uint32_t i = 0; i < 4u; ++i) {
        wr(m, 0x18e000u + i * 0x1000u + 0x1c0u, 0u);
    }
    wr(m, 0x18f800u, 0u);
    wr(m, 0x190800u, 0u);

    wr(m, kMdpIntrClr, 0xffffffffu);
    wr(m, kMdpIntr2Clr, 0xffffffffu);
    wr(m, kMdpHistClr, 0xffffffffu);
    for (uint32_t i = 0; i < 4u; ++i) {
        wr(m, 0x18e000u + i * 0x1000u + 0x1c8u, 0xffffffffu);
    }
    wr(m, 0x18f808u, 0xffffffffu);
    wr(m, 0x190808u, 0xffffffffu);

    // Clear any stray DSI0/DSI1 interrupts left latched by UEFI/ABL on shared level-high SPI 83.
    const uint64_t dsiPa[2] = { kDsi0Pa, kDsi1Pa };
    for (unsigned i = 0; i < 2u; ++i) {
        if ((initHw & (1u << (4u + i))) != 0u) {
            MapWin dw = {};
            if (mapMmio(dw, dsiPa[i], kDsiSize)) {
                wr(dw.va, 0x10cu, 0xffffffffu);
                wr(dw.va, 0x110u, 0x51115501u);
                wr(dw.va, 0x110u, 0u);
                if (dw.map) dw.map->release();
            }
        }
    }
}

void updateVblankIrqMaskLocked() {
    if (!gDpu.mdss.va || __atomic_load_n(&gVb.attachState, __ATOMIC_ACQUIRE) != 2u) return;
    uint32_t mask = 0u;
    if (__atomic_load_n(&gVb.asleep, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&gVb.stormTripped, __ATOMIC_ACQUIRE) == 0u &&
        (__atomic_load_n(&gVb.wanted, __ATOMIC_ACQUIRE) != 0u ||
         __atomic_load_n(&gVb.holdVbls, __ATOMIC_ACQUIRE) != 0u)) {
        mask = kIrqIntf1Vsync;
    }
    if (mask == 0u && armcpu_spi_mask) {
        (void)armcpu_spi_mask(kMdssIntid, true);
    }
    if (!mdssClocksAlive()) {
        if (mask == 0u) gVb.intf1Armed = false;
        return;
    }
    const uint32_t cur = rd(gDpu.mdss.va, kMdpIntrEn);
    const uint32_t added = mask & ~cur;
    if (added != 0u) {
        wr(gDpu.mdss.va, kMdpIntrClr, added);
    }
    wr(gDpu.mdss.va, kMdpIntrEn, mask);
    gVb.intf1Armed = (mask & kIrqIntf1Vsync) != 0u;
    if (mask != 0u && armcpu_spi_mask) {
        (void)armcpu_spi_mask(kMdssIntid, false);
    }
}

void vblankDisarmWorker(thread_call_param_t, thread_call_param_t) {
    if (!gVb.lock || __atomic_load_n(&gVb.attachState, __ATOMIC_ACQUIRE) != 2u) return;
    IOLockLock(gVb.lock);
    updateVblankIrqMaskLocked();
    IOLockUnlock(gVb.lock);
}

// Primary GICv3 SPI 83 (INTID 115) video-mode VSync ISR: O(1), zero locks, zero allocs, zero logging.
void icelandMdssVblankIsr(void *) {
    __atomic_fetch_add(&gVb.isrActive, 1u, __ATOMIC_ACQ_REL);
    const uintptr_t m = gDpu.mdss.va;
    const bool asleep = __atomic_load_n(&gVb.asleep, __ATOMIC_ACQUIRE) != 0u;
    const bool tripped = __atomic_load_n(&gVb.stormTripped, __ATOMIC_ACQUIRE) != 0u;
    if (!m || asleep || tripped || !mdssClocksAlive()) {
        if (armcpu_spi_mask) (void)armcpu_spi_mask(kMdssIntid, true);
        if (m && !asleep && tripped && mdssClocksAlive()) wr(m, kMdpIntrEn, 0u);
        __atomic_fetch_sub(&gVb.isrActive, 1u, __ATOMIC_RELEASE);
        return;
    }

    const uint32_t en = rd(m, kMdpIntrEn);
    const uint32_t st = rd(m, kMdpIntrSt);
    const uint32_t handled = st & en;
    if (__builtin_expect((st & (kIrqIntf1Ur | kIrqIntf2Ur)) != 0u, 0)) {
        if (st & kIrqIntf1Ur) __atomic_fetch_add(&gVb.panelUr[0], 1u, __ATOMIC_RELAXED);
        if (st & kIrqIntf2Ur) __atomic_fetch_add(&gVb.panelUr[1], 1u, __ATOMIC_RELAXED);
    }
    if (handled != 0u) {
        // The masked panel underrun bits are sticky too. Count each observed
        // assertion once, not on every subsequent VSYNC. Leave other bits alone.
        wr(m, kMdpIntrClr, handled | (st & (kIrqIntf1Ur | kIrqIntf2Ur)));
        const uint64_t now = mach_absolute_time();
        __atomic_store_n(&gVb.spuriousStreak, 0u, __ATOMIC_RELAXED);
        if ((handled & kIrqIntf1Vsync) != 0u) {
            const uint64_t prev = __atomic_load_n(&gVb.lastAbs, __ATOMIC_RELAXED);
            if (prev && now > prev) {
                const uint64_t dtUs64 = ((now - prev) * 1000000ULL) / gVb.ticksPerSec;
                if (dtUs64 < 50000ULL) {
                    const uint32_t dtUs = static_cast<uint32_t>(dtUs64);
                    const uint32_t nSamp = gVb.dtSamples;
                    gVb.dtLastUs = dtUs;
                    if (nSamp == 0u || dtUs < gVb.dtMinUs) gVb.dtMinUs = dtUs;
                    if (nSamp == 0u || dtUs > gVb.dtMaxUs) gVb.dtMaxUs = dtUs;
                    gVb.dtSamples = nSamp + 1u;
                }
            }
            __atomic_store_n(&gVb.lastAbs, now, __ATOMIC_RELEASE);
            __atomic_fetch_add(&gVb.count, 1ULL, __ATOMIC_RELAXED);
            void (*cb)(void *) = __atomic_load_n(&gVb.cb, __ATOMIC_ACQUIRE);
            if (cb && __atomic_load_n(&gVb.wanted, __ATOMIC_ACQUIRE) != 0u) {
                cb(__atomic_load_n(&gVb.ctx, __ATOMIC_ACQUIRE));
            } else {
                uint32_t hold = __atomic_load_n(&gVb.holdVbls, __ATOMIC_ACQUIRE);
                while (hold > 0u) {
                    if (__atomic_compare_exchange_n(&gVb.holdVbls, &hold, hold - 1u,
                                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                        if (hold == 1u && gVb.disarmCall &&
                            __atomic_load_n(&gVb.wanted, __ATOMIC_ACQUIRE) == 0u) {
                            (void)thread_call_enter(gVb.disarmCall);
                        }
                        break;
                    }
                }
            }
        }
    } else {
        if (st & (kIrqIntf1Ur | kIrqIntf2Ur)) wr(m, kMdpIntrClr, st & (kIrqIntf1Ur | kIrqIntf2Ur));
        const uint32_t st2 = rd(m, kMdpIntr2St);
        if (st2 != 0u) wr(m, kMdpIntr2Clr, st2);
        const uint32_t sth = rd(m, kMdpHistSt);
        if (sth != 0u) wr(m, kMdpHistClr, sth);
        __atomic_fetch_add(&gVb.spuriousTotal, 1u, __ATOMIC_RELAXED);
        const uint32_t streak = __atomic_add_fetch(&gVb.spuriousStreak, 1u, __ATOMIC_RELAXED);
        if (streak >= kVblankStormMax) {
            __atomic_store_n(&gVb.stormTripped, 1u, __ATOMIC_RELEASE);
            wr(m, kMdpIntrEn, 0u);
            wr(m, kMdpIntrClr, 0xffffffffu);
            if (armcpu_spi_mask) (void)armcpu_spi_mask(kMdssIntid, true);
        }
    }
    __atomic_fetch_sub(&gVb.isrActive, 1u, __ATOMIC_RELEASE);
}

bool ensureVblankIrqAttached() {
    for (;;) {
        const uint32_t st = __atomic_load_n(&gVb.attachState, __ATOMIC_ACQUIRE);
        if (st == 2u) return true;
        if (st == 3u) return false;
        if (st == 0u) {
            uint32_t exp = 0u;
            if (__atomic_compare_exchange_n(&gVb.attachState, &exp, 1u, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                break;
            }
        }
        IODelay(50);
    }
    uint32_t hwVb = 1u;
    (void)PE_parse_boot_argn("dpu-hw-vblank", &hwVb, sizeof hwVb);
    if (hwVb == 0u || !armcpu_spi_attach || !mapMmio(gDpu.mdss, kMdssPa, kMdssSize)) {
        __atomic_store_n(&gVb.attachState, 3u, __ATOMIC_RELEASE);
        return false;
    }
    (void)mapMmio(gDpu.dispCc, kDispCcPage, 0x10000ULL);
    (void)mapMmio(gDpu.gccDispAhb, kGccDispAhbPage, 0x4000ULL);
    if (!gVb.lock) gVb.lock = IOLockAlloc();
    if (!gVb.lock) {
        __atomic_store_n(&gVb.attachState, 3u, __ATOMIC_RELEASE);
        return false;
    }
    if (!gVb.disarmCall) gVb.disarmCall = thread_call_allocate(&vblankDisarmWorker, nullptr);
    uint64_t freq = 0ULL;
    nanoseconds_to_absolutetime(1000000000ULL, &freq);
    gVb.ticksPerSec = freq ? freq : 24000000ULL;

    if (mdssClocksAlive()) {
        sanitizeMdssIrqs(gDpu.mdss.va);
    }
    uint32_t rb = 0u;
    uint64_t router = 0ULL;
    const IOReturn rc = armcpu_spi_attach(kMdssIntid, false, &icelandMdssVblankIsr, nullptr, &rb, &router);
    if (rc != kIOReturnSuccess) {
        iceland_power_log("icedpu: spi%u fail %x\n", kMdssIntid, (unsigned)rc);
        __atomic_store_n(&gVb.attachState, 3u, __ATOMIC_RELEASE);
        return false;
    }
    gVb.attachRb = rb;
    gVb.attachRouter = router;
    __atomic_store_n(&gVb.attachState, 2u, __ATOMIC_RELEASE);
    IOLockLock(gVb.lock);
    updateVblankIrqMaskLocked();
    IOLockUnlock(gVb.lock);
    iceland_power_log("icedpu: vb%u rb=%x rt=%llx\n",
                      kMdssIntid, rb, (unsigned long long)router);
    return true;
}
}  // namespace

extern "C" int iceland_dpu_vblank_register(void (*cb)(void *), void *ctx) {
    if (!ensureVblankIrqAttached()) return -1;
    __atomic_store_n(&gVb.ctx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gVb.cb, cb, __ATOMIC_RELEASE);
    return 0;
}

extern "C" void iceland_dpu_vblank_arm(bool enable) {
    if (!ensureVblankIrqAttached() || !gVb.lock) return;
    const uint32_t want = enable ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&gVb.wanted, want, __ATOMIC_ACQ_REL);
    if (want != 0u) {
        __atomic_store_n(&gVb.holdVbls, kVblankHoldVbls, __ATOMIC_RELEASE);
        if (!gVb.intf1Armed || prev == 0u) {
            IOLockLock(gVb.lock);
            updateVblankIrqMaskLocked();
            IOLockUnlock(gVb.lock);
        }
    } else if (prev != 0u) {
        if (!gVb.disarmCall || __atomic_load_n(&gVb.asleep, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_store_n(&gVb.holdVbls, 0u, __ATOMIC_RELEASE);
            IOLockLock(gVb.lock);
            updateVblankIrqMaskLocked();
            IOLockUnlock(gVb.lock);
        } else {
            // Hold INTF1_VSYNC unmasked for 4 idle VBlanks to avoid per-frame GIC churn.
            __atomic_store_n(&gVb.holdVbls, kVblankHoldVbls, __ATOMIC_RELEASE);
        }
    }
}

extern "C" uint64_t iceland_dpu_vblank_last_abs(void) {
    if (__atomic_load_n(&gVb.asleep, __ATOMIC_ACQUIRE) != 0u) return 0ULL;
    return __atomic_load_n(&gVb.lastAbs, __ATOMIC_ACQUIRE);
}

extern "C" void iceland_dpu_sleep(bool asleep) {
    const uint32_t v = asleep ? 1u : 0u;
    if (asleep && __atomic_load_n(&gIdleRefreshEnabled, __ATOMIC_ACQUIRE) && gDfpsLock) {
        gIdleRefresh.setAsleep(true);
        if (gIdleRefreshCall) (void)thread_call_cancel(gIdleRefreshCall);
        IOLockLock(gDfpsLock);
        if (gDfpsBaseHz == 120u && __atomic_load_n(&gDfps.saved.curHz, __ATOMIC_ACQUIRE) == 60u) {
            (void)dfpsWriteVtotalSeamlessLocked(60u, 120u);
        }
        IOLockUnlock(gDfpsLock);
    }
    const uint32_t prev = __atomic_exchange_n(&gVb.asleep, v, __ATOMIC_ACQ_REL);
    if (prev == v) return;
    if (!asleep && __atomic_load_n(&gIdleRefreshEnabled, __ATOMIC_ACQUIRE)) {
        gIdleRefresh.setAsleep(false);
        gIdleRefresh.onInput(idleRefreshNowUs());
        idleRefreshSchedule(0u);
    }
    if (gVb.lock && __atomic_load_n(&gVb.attachState, __ATOMIC_ACQUIRE) == 2u) {
        IOLockLock(gVb.lock);
        if (asleep) {
            __atomic_store_n(&gVb.holdVbls, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gVb.lastAbs, 0ULL, __ATOMIC_RELEASE);
            if (armcpu_spi_mask) (void)armcpu_spi_mask(kMdssIntid, true);
            if (gDpu.mdss.va) wr(gDpu.mdss.va, kMdpIntrEn, 0u);
            gVb.intf1Armed = false;
        } else {
            updateVblankIrqMaskLocked();
        }
        IOLockUnlock(gVb.lock);
        if (asleep) {
            for (int i = 0; i < 200 && __atomic_load_n(&gVb.isrActive, __ATOMIC_ACQUIRE) != 0u; ++i) {
                IODelay(10);
            }
        }
    }
}

extern "C" void iceland_dpu_vblank_stat(char *out, uint32_t outSz) {
    if (!out || !outSz) return;
    snprintf(out, outSz,
             "st=%u arm=%u w=%u slp=%u cnt=%llu dt=%u/%u/%uus(%u) spur=%u storm=%u ur=%u/%u rb=%x",
             __atomic_load_n(&gVb.attachState, __ATOMIC_ACQUIRE),
             gVb.intf1Armed ? 1u : 0u,
             __atomic_load_n(&gVb.wanted, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gVb.asleep, __ATOMIC_ACQUIRE),
             (unsigned long long)__atomic_load_n(&gVb.count, __ATOMIC_RELAXED),
             gVb.dtLastUs, gVb.dtMinUs, gVb.dtMaxUs, gVb.dtSamples,
             __atomic_load_n(&gVb.spuriousTotal, __ATOMIC_RELAXED),
             __atomic_load_n(&gVb.stormTripped, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gVb.panelUr[0], __ATOMIC_RELAXED),
             __atomic_load_n(&gVb.panelUr[1], __ATOMIC_RELAXED),
             gVb.attachRb);
}

extern "C" void iceland_dpu_topo_stat(char *out, uint32_t outSz) {
    if (!out || !outSz) return;
    if (!gDpu.topoValid) {
        snprintf(out, outSz, "topo=0");
        return;
    }
    snprintf(out, outSz,
             "ctl=t:%x,i:%x,f:%x,p:%x,l:%x int2=%x "
             "lm0=%x/%x/%x/%x lm1=%x/%x/%x/%x lm2=%x/%x/%x/%x lm3=%x/%x/%x/%x "
             "vxy=%x,%x,%x,%x vsz=%x,%x,%x,%x",
             gDpu.topoCtlTop, gDpu.topoIntfAct, gDpu.topoFetchAct, gDpu.topoPipeAct, gDpu.topoLayerAct,
             gDpu.topoInt2Gdsc,
             gDpu.topoLmSize[0], gDpu.topoLmBg[0], gDpu.topoLmUsed[0], gDpu.topoLmSrc[0],
             gDpu.topoLmSize[1], gDpu.topoLmBg[1], gDpu.topoLmUsed[1], gDpu.topoLmSrc[1],
             gDpu.topoLmSize[2], gDpu.topoLmBg[2], gDpu.topoLmUsed[2], gDpu.topoLmSrc[2],
             gDpu.topoLmSize[3], gDpu.topoLmBg[3], gDpu.topoLmUsed[3], gDpu.topoLmSrc[3],
             gDpu.topoVigOutXy[0], gDpu.topoVigOutXy[1], gDpu.topoVigOutXy[2], gDpu.topoVigOutXy[3],
             gDpu.topoVigOutSize[0], gDpu.topoVigOutSize[1], gDpu.topoVigOutSize[2], gDpu.topoVigOutSize[3]);
}

// ---- SM8850P DPU 13.0 Dynamic-Pooled 4-Layer Zero-Copy (DMA1..DMA5 + LM0..LM3 Stages 6..8) ----
namespace {
struct OvSlice {
    uint8_t pipe; // 0..4 (DMA1..5), 0xff = unused
    uint32_t sz, srcXy, dstXy;
};
struct OvScenePlan {
    OvSlice sl[kOvMaxLayers][4];
    uint32_t sel[kOvMaxLayers][2]; // [stage 0..2][0=LM0+1, 1=LM2+3]
    uint8_t opaque[kOvMaxLayers];
    uint32_t activeLayerMask;      // 3-bit mask: bit e = Layer(e+1) active
    uint32_t pipeMask;             // 5-bit mask: bit p = DMA(p+1) used
    uint32_t fetchBits;
    uint32_t dmaFlush;
    uint32_t topX, topY, topW, topH;
};

bool ovEnsureClk(unsigned p) {
    if (p >= gDpu.ovPipeCount || p >= kOvMaxPipes) return false;
    if ((gDpu.ovClkForced & (1u << p)) != 0u) return true;
    const uintptr_t m = gDpu.mdss.va;
    const uint32_t cur = rd(m, kOvDmaBase[p]);
    if (cur == 0xffffffffu) return false;
    gDpu.ovSavedClk[p] = cur;
    if ((cur & 1u) == 0u) {
        wr(m, kOvDmaBase[p], cur | 1u);
        gDpu.ovClkForced |= (1u << p);
    }
    return true;
}

void ovSaveStagesOnce() {
    if (gDpu.ovSaved) return;
    const uintptr_t m = gDpu.mdss.va;
    for (unsigned i = 0; i < 4u; ++i) {
        for (unsigned e = 0; e < kOvMaxLayers; ++e) {
            const uint32_t st = 0x104000u + i * 0x8000u + kOvStage0Off + e * 0x30u;
            for (unsigned k = 0; k < 3u; ++k) gDpu.ovSavedLm[i][e][k] = rd(m, st + k * 4u);
        }
    }
    gDpu.ovSaved = true;
}

bool ovPlanScene(const struct IcelandDpuOvReq *reqs, unsigned count, bool requireIova, OvScenePlan &plan) {
    plan = {};
    for (unsigned e = 0; e < kOvMaxLayers; ++e) {
        plan.sel[e][0] = 0xc0c0u;
        plan.sel[e][1] = 0xc0c0u;
        for (unsigned lm = 0; lm < 4u; ++lm) plan.sl[e][lm].pipe = 0xffu;
    }
    if (!gDpu.ovReady || count > kOvMaxLayers || (count > 0u && !reqs)) return false;

    uint8_t lmHit[kOvMaxLayers][4] = {};
    uint32_t usedPipes = 0u;
    const unsigned nPipes = gDpu.ovPipeCount <= kOvMaxPipes ? gDpu.ovPipeCount : kOvMaxPipes;

    // Pass 1: validate geometry & compute LM intersections; assign natural-affinity pipes (pipe == lm) first.
    for (unsigned e = 0; e < count; ++e) {
        const auto &r = reqs[e];
        if (r.width == 0u && r.height == 0u) continue;
        if (!r.width || !r.height || r.width > 3392u || r.height > 2400u ||
            r.dst_x > 3392u - r.width || r.dst_y > 2400u - r.height ||
            !r.stride || r.stride > 0xffffu || (r.stride & 3u) != 0u ||
            (uint64_t)r.src_x + r.width > r.stride / 4u) return false;
        if (requireIova && (r.iova < kOvIovaBase || r.iova >= kOvIovaBase + kOvSlots * kOvSlotBytes)) return false;

        const uint32_t endX = r.dst_x + r.width;
        bool any = false;
        for (unsigned lm = 0; lm < 4u; ++lm) {
            const uint32_t left = lm * 848u, right = left + 848u;
            const uint32_t x1 = r.dst_x > left ? r.dst_x : left;
            const uint32_t x2 = endX < right ? endX : right;
            if (x2 <= x1) continue;
            const uint32_t pairBase = (lm < 2u) ? 0u : 1696u;
            plan.sl[e][lm].sz    = (r.height << 16) | (x2 - x1);
            plan.sl[e][lm].srcXy = (r.src_y << 16) | (r.src_x + x1 - r.dst_x);
            plan.sl[e][lm].dstXy = (r.dst_y << 16) | (x1 - pairBase);
            lmHit[e][lm] = 1u;
            if (lm < nPipes && (usedPipes & (1u << lm)) == 0u) {
                plan.sl[e][lm].pipe = (uint8_t)lm;
                usedPipes |= (1u << lm);
            }
            any = true;
        }
        if (!any) return false;
        plan.activeLayerMask |= (1u << e);
        plan.opaque[e] = r.opaque_rgb ? 1u : 0u;
        plan.topX = r.dst_x; plan.topY = r.dst_y; plan.topW = r.width; plan.topH = r.height;
    }

    // Pass 2: assign remaining LM slices from any free pipe in DMA1..DMA5 pool.
    for (unsigned e = 0; e < count; ++e) {
        for (unsigned lm = 0; lm < 4u; ++lm) {
            if (!lmHit[e][lm] || plan.sl[e][lm].pipe != 0xffu) continue;
            uint8_t pick = 0xffu;
            for (unsigned p = 0; p < nPipes; ++p) {
                if ((usedPipes & (1u << p)) == 0u) { pick = (uint8_t)p; break; }
            }
            if (pick == 0xffu) return false; // exceeds dynamic DMA pool budget
            plan.sl[e][lm].pipe = pick;
            usedPipes |= (1u << pick);
        }
    }

    // Pass 3: build LM pair selectors (LM0+1, LM2+3) and CTL active/flush bitmasks.
    for (unsigned e = 0; e < count; ++e) {
        if ((plan.activeLayerMask & (1u << e)) == 0u) continue;
        for (unsigned pair = 0; pair < 2u; ++pair) {
            const uint8_t pL = plan.sl[e][pair * 2u].pipe;
            const uint8_t pR = plan.sl[e][pair * 2u + 1u].pipe;
            if (pL != 0xffu && pR != 0xffu) {
                plan.sel[e][pair] = ((uint32_t)kOvDmaSel[pR] << 8) | kOvDmaSel[pL];
            } else if (pL != 0xffu) {
                plan.sel[e][pair] = 0xc000u | kOvDmaSel[pL];
            } else if (pR != 0xffu) {
                plan.sel[e][pair] = 0xc000u | kOvDmaSel[pR];
            } else {
                plan.sel[e][pair] = 0xc0c0u;
            }
        }
        for (unsigned lm = 0; lm < 4u; ++lm) {
            const uint8_t p = plan.sl[e][lm].pipe;
            if (p == 0xffu) continue;
            plan.pipeMask  |= (1u << p);
            plan.fetchBits |= kOvDmaFetch[p];
            plan.dmaFlush  |= kOvDmaFlush[p];
        }
    }
    return true;
}
}  // namespace

extern "C" bool iceland_dpu_ov_ready(void) {
    return gDpu.live && gDpu.ovReady && gDpu.ovL3 > 0u;
}

extern "C" uint32_t iceland_dpu_ov_max_layers(void) {
    return iceland_dpu_ov_ready() ? gDpu.ovMaxLayers : 1u;
}

extern "C" uint32_t iceland_dpu_ov_map(unsigned slot, const uint64_t *pages, unsigned count) {
    if (!iceland_dpu_ov_ready() || slot >= kOvSlots || !pages || count == 0u ||
        count > (kOvSlotBytes / 0x1000u)) return 0u;
    const uint32_t slotL3 = kSlots * (kSlotBytes >> 21);
    const uint32_t basePage = 3u + slotL3 + gDpu.dpL3 + gDpu.panelL3 + slot * (kOvSlotBytes >> 21);
    uint64_t *l3 = ptTable(basePage);
    for (unsigned i = 0; i < kOvSlotBytes / 0x1000u; ++i) {
        l3[i] = (i < count) ? leafEntry(pages[i]) : 0ULL;
    }
    cleanRange(reinterpret_cast<uintptr_t>(l3), (kOvSlotBytes / 0x1000u) * 8u);
    tlbAll();
    gDpu.ovMaps++;
    return kOvIovaBase + slot * kOvSlotBytes;
}

extern "C" bool iceland_dpu_ov_can_plan(const struct IcelandDpuOvReq *reqs, unsigned count) {
    OvScenePlan plan;
    return ovPlanScene(reqs, count, false, plan);
}

extern "C" bool iceland_dpu_ov_stage_scene(const struct IcelandDpuOvReq *reqs, unsigned count) {
    if (!iceland_dpu_ov_ready() || !mdssClocksAlive()) return false;
    OvScenePlan plan;
    if (!ovPlanScene(reqs, count, true, plan)) return false;
    if (plan.activeLayerMask == 0u) {
        return iceland_dpu_ov_disable(false);
    }

    const uintptr_t m = gDpu.mdss.va;
    ovSaveStagesOnce();

    for (unsigned p = 0; p < kOvMaxPipes; ++p) {
        if ((plan.pipeMask & (1u << p)) && !ovEnsureClk(p)) return false;
    }

    for (unsigned e = 0; e < count; ++e) {
        if ((plan.activeLayerMask & (1u << e)) == 0u) continue;
        const auto &r = reqs[e];
        const uint32_t fmt = r.opaque_rgb ? 0x000236ffu : 0x000237ffu;
        for (unsigned lm = 0; lm < 4u; ++lm) {
            const uint8_t p = plan.sl[e][lm].pipe;
            if (p == 0xffu) continue;
            const uint32_t sb = kOvDmaBase[p];
            const uint32_t r0 = sb + 0x1000u;
            const uint32_t vig = kRec0[lm] - 0x1000u;
            wr(m, sb + 0x10u, 0u);
            for (uint32_t q = 0x28u; q <= 0x38u; q += 4u) {
                wr(m, sb + q, rd(m, vig + q));
            }
            wr(m, r0 + 0x00u, fmt);
            wr(m, r0 + 0x04u, 0x03020001u); // BGRA unpack
            wr(m, r0 + 0x08u, 0x80000000u); // PE_OVERRIDE
            wr(m, r0 + 0x14u, plan.sl[e][lm].sz);
            wr(m, r0 + 0x18u, plan.sl[e][lm].srcXy);
            wr(m, r0 + 0x1cu, plan.sl[e][lm].sz);
            wr(m, r0 + 0x20u, plan.sl[e][lm].dstXy);
            wr(m, r0 + 0x24u, 0u);
            wr(m, r0 + 0x28u, 0u);
            wr(m, r0 + 0x40u, 0u);
            wr(m, r0 + 0x44u, 0u);
            wr(m, r0 + 0x4cu, r.iova);
            wr(m, r0 + 0x50u, 0u);
            wr(m, r0 + 0x54u, 0u);
            wr(m, r0 + 0x58u, 0u);
            wr(m, r0 + 0x5cu, r.stride);
            wr(m, r0 + 0x60u, 0u);
            wr(m, r0 + 0x78u, rd(m, kRec0[lm] + 0x78u));
        }
    }

    bool routeChanged = (!gDpu.ovActive) || (plan.pipeMask != gDpu.ovActiveMask) ||
                        (plan.activeLayerMask != gDpu.ovActiveLayerMask);
    for (unsigned e = 0; !routeChanged && e < kOvMaxLayers; ++e) {
        if (plan.sel[e][0] != gDpu.ovCurSel[e][0] ||
            plan.sel[e][1] != gDpu.ovCurSel[e][1] ||
            plan.opaque[e] != gDpu.ovCurOpaque[e]) routeChanged = true;
    }

    const uint32_t retired = gDpu.ovActiveMask & ~plan.pipeMask;
    if (retired != 0u) gDpu.ovRetireClkMask |= retired;
    gDpu.ovRetireClkMask &= ~plan.pipeMask;

    uint32_t dmaFlush = plan.dmaFlush;
    if (routeChanged) {
        for (unsigned e = 0; e < kOvMaxLayers; ++e) {
            const uint32_t blendOp = plan.opaque[e] ? 0x40000100u : 0x40000600u;
            for (unsigned i = 0; i < 4u; ++i) {
                const uint32_t st = 0x104000u + i * 0x8000u + kOvStage0Off + e * 0x30u;
                const uint32_t sel = plan.sel[e][i < 2u ? 0u : 1u];
                if (sel != 0xc0c0u) {
                    wr(m, st + 0x00u, blendOp);
                    wr(m, st + 0x04u, sel);
                    wr(m, st + 0x08u, 0x03ff0000u);
                } else {
                    for (unsigned k = 0; k < 3u; ++k) wr(m, st + k * 4u, gDpu.ovSavedLm[i][e][k]);
                }
            }
            gDpu.ovCurSel[e][0] = plan.sel[e][0];
            gDpu.ovCurSel[e][1] = plan.sel[e][1];
            gDpu.ovCurOpaque[e] = plan.opaque[e];
        }
        const uint32_t pipes = kVigPipeMask | plan.fetchBits;
        wr(m, 0x200fcu, pipes); // CTL_0 FETCH_ACTIVE
        wr(m, 0x2012cu, pipes); // CTL_0 PIPE_ACTIVE
        dmaFlush |= kOvLmFlush | (1u << 17);
    }

    gDpu.ovActive = true;
    gDpu.ovActiveMask = plan.pipeMask;
    gDpu.ovActiveLayerMask = plan.activeLayerMask;
    gDpu.ovPendingFlush = dmaFlush;
    gDpu.ovCurDstX = plan.topX;
    gDpu.ovCurDstY = plan.topY;
    gDpu.ovCurW = plan.topW;
    gDpu.ovCurH = plan.topH;
    gDpu.ovStages++;
    return true;
}

extern "C" bool iceland_dpu_ov_disable(bool flushNow) {
    if (!gDpu.ovActive && !gDpu.ovActiveMask && !gDpu.ovPendingFlush) return true;
    const uint32_t prev = gDpu.ovActiveMask;
    gDpu.ovActive = false;
    gDpu.ovActiveMask = 0u;
    gDpu.ovActiveLayerMask = 0u;
    gDpu.ovCurW = 0u;
    gDpu.ovCurH = 0u;
    for (unsigned e = 0; e < kOvMaxLayers; ++e) {
        gDpu.ovCurSel[e][0] = 0xc0c0u;
        gDpu.ovCurSel[e][1] = 0xc0c0u;
        gDpu.ovCurOpaque[e] = 0u;
    }
    if (prev != 0u) gDpu.ovRetireClkMask |= prev;
    if (!gDpu.live || !mdssClocksAlive()) {
        gDpu.ovPendingFlush = 0u;
        return true;
    }
    const uintptr_t m = gDpu.mdss.va;
    if (gDpu.ovSaved) {
        for (unsigned i = 0; i < 4u; ++i) {
            for (unsigned e = 0; e < kOvMaxLayers; ++e) {
                const uint32_t st = 0x104000u + i * 0x8000u + kOvStage0Off + e * 0x30u;
                for (unsigned k = 0; k < 3u; ++k) wr(m, st + k * 4u, gDpu.ovSavedLm[i][e][k]);
            }
        }
    }
    wr(m, 0x200fcu, kVigPipeMask);
    wr(m, 0x2012cu, kVigPipeMask);
    const uint32_t fl = kOvLmFlush | (1u << 17);
    gDpu.ovDisables++;
    if (flushNow) {
        gDpu.ovPendingFlush = 0u;
        gDpu.ovLastFlush = fl;
        wr(m, kCtl0Flush, fl);
    } else {
        gDpu.ovPendingFlush = fl;
    }
    return true;
}

extern "C" bool iceland_dpu_ov_commit_only(void) {
    if (!gDpu.live || !mdssClocksAlive()) return true;
    if (iceland_dpu_faulted()) return false;
    const uint32_t fl = gDpu.ovPendingFlush;
    gDpu.ovPendingFlush = 0u;
    if (!fl) return true;
    gDpu.ovLastFlush = fl;
    wr(gDpu.mdss.va, kCtl0Flush, fl);
    gDpu.ovOnlyCommits++;
    if (__atomic_load_n(&gIdleRefreshEnabled, __ATOMIC_ACQUIRE) && gIdleRefresh.onFlip(idleRefreshNowUs())) {
        idleRefreshSchedule(0u);
    }
    return true;
}

extern "C" int iceland_dpu_ov_enable_get(void) {
    return (int)__atomic_load_n(&gDpu.ovEnabled, __ATOMIC_ACQUIRE);
}

extern "C" int iceland_dpu_ov_enable_set(int en) {
    if (en != 0 && en != 1) return -1;
    __atomic_store_n(&gDpu.ovEnabled, (uint32_t)en, __ATOMIC_RELEASE);
    if (en == 0) {
        (void)iceland_dpu_ov_disable(true);
        for (int i = 0; i < 16 && !iceland_dpu_flushed(); ++i) IOSleep(1);
    }
    return 0;
}

extern "C" void iceland_dpu_ov_stat(char *out, uint32_t outSz) {
    if (!out || !outSz) return;
    snprintf(out, outSz,
             "rdy=%u/%up en=%u act=%x mask=%x clk=%x maps=%llu stg=%llu only=%llu dis=%llu top=%u,%u+%ux%u",
             gDpu.ovReady ? gDpu.ovMaxLayers : 0u, gDpu.ovPipeCount,
             __atomic_load_n(&gDpu.ovEnabled, __ATOMIC_ACQUIRE),
             gDpu.ovActiveLayerMask, gDpu.ovActiveMask, gDpu.ovClkForced,
             (unsigned long long)gDpu.ovMaps,
             (unsigned long long)gDpu.ovStages,
             (unsigned long long)gDpu.ovOnlyCommits,
             (unsigned long long)gDpu.ovDisables,
             gDpu.ovCurDstX, gDpu.ovCurDstY, gDpu.ovCurW, gDpu.ovCurH);
}

// ---- SM8850P DPU 13.0 DP-out second scanout pipe (DMA0 -> LM_4 -> PP_4 -> INTF_0 on CTL_1) ----
namespace {
constexpr uint32_t kDpoTopStatus = 0x1014u;
constexpr uint32_t kDpoTopClear  = 0x1018u;
constexpr uint32_t kDpoUnder     = (1u << 24);
constexpr uint32_t kDpoIntf0     = 0x18e000u;
constexpr uint32_t kDpoVig0      = 0x2c000u;
constexpr uint32_t kDpoMaxW      = 2560u;
constexpr uint32_t kDpoJournal   = 112u;
constexpr uint32_t kDpoPages     = 8192u;

inline uint32_t dpoCtl(uint32_t n) { return 0x20000u + n * 0x1000u; }
inline uint32_t dpoDma(uint32_t n) { return 0x98000u + n * 0x9000u; }
inline uint32_t dpoLm(uint32_t n)  { return 0x104000u + n * 0x8000u; }

constexpr uint8_t kDpoDmaFlush[4] = { 11u, 12u, 24u, 25u };
constexpr uint8_t kDpoLmFlush[8]  = { 6u, 7u, 8u, 9u, 10u, 20u, 21u, 27u };

struct DpoState {
    uint32_t bits = 0, pipe = 0, lm = 4u;
    bool tested = false;
    IOLock *mtx = nullptr;
    struct iceland_dp_link l = {}, n = {};
    volatile uint32_t hw = 0, killed = 0, plugged = 0;
    uint32_t seq = 0, failedSeq = 0, half = 0, lastFrame = 0, under = 0, flipFrame = 0;
    uint64_t onAt = 0, testUntil = 0, sayAt = 0;
    uint32_t jn = 0, jo[kDpoJournal] = {}, jv[kDpoJournal] = {};
    IOBufferMemoryDescriptor *testBuf = nullptr;
    uint64_t *pages = nullptr;
    uint32_t census[13] = {};
    void *ctx = nullptr;
    dpo_prep_t prep = nullptr;
    dpo_plug_t plug = nullptr;
};

DpoState *gDpo = nullptr;

struct DpoTiming {
    uint32_t hsync, vper, vpw, dhctl, dvs, dve, avs, ave, pol, cfg2, ddhctl, fetch;
};

void dpoComputeTiming(const struct iceland_dp_mode *m, uint32_t wide, DpoTiming *t) {
    uint32_t w = m->hdisplay, hfp = m->hfp, hsw = m->hsync, hbp = m->hbp;
    uint32_t h = m->vdisplay, vfp = m->vfp, vsw = m->vsync, vbp = m->vbp;
    if (wide) {
        hbp += hfp; hfp = 0;
        vbp += vfp; vfp = 0;
        w >>= 1; hbp >>= 1; hsw >>= 1;
    }
    const uint32_t hper = hsw + hbp + w + hfp;
    const uint32_t vper = vsw + vbp + h + vfp;
    const uint32_t hs = hbp + hsw;
    const uint32_t dvs = (vsw + vbp) * hper + hsw + hbp;
    const uint32_t dve = (vper - vfp) * hper - 1u - hfp;

    t->hsync  = (hper << 16) | hsw;
    t->vper   = vper * hper;
    t->vpw    = vsw * hper;
    t->dhctl  = ((hs + w - 1u) << 16) | hs;
    t->dvs    = t->avs = dvs;
    t->dve    = dve;
    t->ave    = dvs + h * hper - 1u;
    t->pol    = ((uint32_t)m->vsync_neg << 1) | m->hsync_neg;
    t->cfg2   = (1u << 4) | (wide ? 1u : 0u);
    t->ddhctl = ((hs + w - 1u) << 16) | hs;
    t->fetch  = 0u;
    if (vbp + vsw < 24u) {
        const uint32_t need = 24u - (vbp + vsw);
        const uint32_t lines = vfp < need ? vfp : need;
        t->fetch = lines ? (vper - lines) * hper + 1u : 0u;
    }
}

inline uint32_t dpoFlushBits() {
    return (1u << kDpoDmaFlush[gDpo->pipe]) | (1u << kDpoLmFlush[gDpo->lm]) | (1u << 17) | (1u << 31);
}

void dpoWrite(uint32_t off, uint32_t v) {
    DpoState *o = gDpo;
    const uint32_t was = rd(gDpu.mdss.va, off);
    uint32_t i = 0;
    for (; i < o->jn && o->jo[i] != off; ++i) {}
    if (i == o->jn) {
        if (o->jn == kDpoJournal) {
            iceland_power_log("icedpo: journal full: %05x not written\n", off);
            return;
        }
        o->jo[i] = off;
        o->jv[i] = was;
        o->jn++;
    }
    wr(gDpu.mdss.va, off, v);
}

void dpoUndo(bool verbose) {
    DpoState *o = gDpo;
    uint32_t bad = 0, n = o->jn;
    for (uint32_t i = o->jn; i-- > 0;) {
        wr(gDpu.mdss.va, o->jo[i], o->jv[i]);
        if (rd(gDpu.mdss.va, o->jo[i]) != o->jv[i]) {
            bad++;
        }
    }
    o->jn = 0;
    wr(gDpu.mdss.va, dpoCtl(1) + 0x110u, 1u);
    wr(gDpu.mdss.va, dpoCtl(1) + 0x18u, dpoFlushBits());
    if (verbose) {
        iceland_power_log("icedpo: undo: %u words restored (%u readback diff); ctl1 flushed\n", n, bad);
    }
}

uint32_t dpoMap(uint32_t half, const uint64_t *pages, uint32_t count) {
    if (!gDpu.live || gDpu.dpL3 == 0u || count > kDpoHalf / 0x1000u) return 0u;
    const uint32_t slotL3 = kSlots * (kSlotBytes >> 21);
    uint64_t *l3 = ptTable(3u + slotL3) + half * (kDpoHalf / 0x1000u);
    for (uint32_t i = 0; i < kDpoHalf / 0x1000u; ++i) {
        l3[i] = (i < count && pages) ? leafEntry(pages[i]) : 0ULL;
    }
    cleanRange(reinterpret_cast<uintptr_t>(l3), (kDpoHalf / 0x1000u) * 8u);
    tlbAll();
    return kDpoIova + half * kDpoHalf;
}

void dpoCensus(const char *when, bool compare) {
    static constexpr uint32_t kOff[13] = {
        0x20014u, 0x200f4u, 0x20130u, 0x2012cu, 0x200fcu,
        0x104004u, 0x10c004u, 0x114004u, 0x11c004u,
        0x18f000u, 0x190000u, 0x18f25cu, 0x19025cu
    };
    uint32_t v[13];
    bool same = true;
    for (uint32_t i = 0; i < 13u; ++i) {
        v[i] = rd(gDpu.mdss.va, kOff[i]);
        same = same && (v[i] == gDpo->census[i]);
    }
    iceland_power_log("icedpo: panel %s: ctl0 top=%08x intf=%x layer=%x pipe=%x fetch=%x; intf1/2 en=%x/%x%s\n",
                      when, v[0], v[1], v[2], v[3], v[4], v[9], v[10],
                      !compare ? "" : same ? " (unchanged)" : " (CHANGED)");
    if (!compare) memcpy(gDpo->census, v, sizeof(v));
}

bool dpoBusy() {
    DpoState *o = gDpo;
    for (uint32_t c = 0; c < 6u; ++c) {
        const uint32_t b = dpoCtl(c);
        const uint32_t intf  = rd(gDpu.mdss.va, b + 0xf4u);
        const uint32_t layer = rd(gDpu.mdss.va, b + 0x130u);
        const uint32_t pipe  = rd(gDpu.mdss.va, b + 0x12cu);
        const uint32_t fetch = rd(gDpu.mdss.va, b + 0xfcu);
        if (intf == ~0u || (intf & 1u) || (layer & (1u << o->lm)) ||
            ((pipe | fetch) & (1u << o->pipe)) ||
            (c == 1u && (intf | layer | pipe | fetch) != 0u)) {
            iceland_power_log("icedpo: REFUSED: ctl%u intf=%x layer=%x pipe=%x fetch=%x (need INTF_0, LM_%u, DMA%u, ctl1 idle)\n",
                              c, intf, layer, pipe, fetch, o->lm, o->pipe);
            return true;
        }
    }
    if (rd(gDpu.mdss.va, kDpoIntf0) & 1u) {
        iceland_power_log("icedpo: REFUSED: INTF_0 timing engine already running\n");
        return true;
    }
    return false;
}

void dpoFreeTest() {
    DpoState *o = gDpo;
    if (o->testBuf) {
        (void)dpoMap(0, nullptr, 0);
        o->testBuf->complete();
        o->testBuf->release();
        o->testBuf = nullptr;
    }
}

uint32_t dpoPattern(uint32_t w, uint32_t h) {
    static constexpr uint32_t kBars[8] = {
        0xffffffffu, 0xffffff00u, 0xff00ffffu, 0xff00ff00u,
        0xffff00ffu, 0xffff0000u, 0xff0000ffu, 0xff000000u
    };
    DpoState *o = gDpo;
    const uint64_t bytes = (uint64_t)w * h * 4ULL;
    const size_t allocBytes = static_cast<size_t>((bytes + 0xfffULL) & ~0xfffULL);
    dpoFreeTest();
    o->testBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut, allocBytes, 0x1000u);
    if (!o->testBuf || o->testBuf->prepare() != kIOReturnSuccess) {
        if (o->testBuf) { o->testBuf->release(); o->testBuf = nullptr; }
        return 0u;
    }
    uint32_t *px = reinterpret_cast<uint32_t *>(o->testBuf->getBytesNoCopy());
    if (!px) { dpoFreeTest(); return 0u; }
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t g = x * 255u / (w > 1u ? w - 1u : 1u);
            px[(uint64_t)y * w + x] = (x < 8u || y < 8u || x >= w - 8u || y >= h - 8u) ? 0xffffffffu :
                (y < (h * 3u) / 4u) ? kBars[(x * 8u) / w] : (0xff000000u | (g << 16) | (g << 8) | g);
        }
    }
    cleanRange(reinterpret_cast<uintptr_t>(px), static_cast<size_t>(bytes));
    uint32_t n = 0;
    for (uint64_t off = 0; off < bytes && n < kDpoPages; off += 0x1000ULL) {
        IOByteCount segLen = 0;
        const uint64_t pa = o->testBuf->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
        if (!pa) { dpoFreeTest(); return 0u; }
        o->pages[n++] = pa;
    }
    return n;
}

bool dpoStart(uint32_t half, uint32_t count) {
    DpoState *o = gDpo;
    const struct iceland_dp_mode *m = &o->l.modes[o->l.chosen];
    const uint32_t w = m->hdisplay, h = m->vdisplay;
    const uint32_t size = (h << 16) | w;
    const uint32_t sb = dpoDma(o->pipe), r0 = sb + 0x1000u, lm = dpoLm(o->lm), c1 = dpoCtl(1), in = kDpoIntf0;
    DpoTiming t = {};

    if (w > kDpoMaxW || (uint64_t)w * h * 4ULL > kDpoHalf || m->interlaced || count < ((uint64_t)w * h * 4ULL) / 0x1000ULL) {
        iceland_power_log("icedpo: REFUSED: %ux%u%s (max %u wide, <= 32 MiB; %u pages)\n",
                          w, h, m->interlaced ? "i" : "", kDpoMaxW, count);
        return false;
    }
    dpoComputeTiming(m, o->l.wide_bus, &t);
    iceland_power_log("icedpo: start %ux%u@%u.%03u %ukHz%s DMA%u->LM_%u->PP_%u->INTF_0 CTL_1 (%s @ 0x%x)\n",
                      w, h, m->vrefresh_mhz / 1000u, m->vrefresh_mhz % 1000u, m->pclk_khz,
                      o->l.wide_bus ? " wide" : "", o->pipe, o->lm, o->lm,
                      half ? "desktop" : "pattern", kDpoIova + half * kDpoHalf);
    if (!gDpu.live || gDpu.dpL3 == 0u) {
        iceland_power_log("icedpo: REFUSED: display SMMU bank not live (need dpu-direct=1 and icedp_out)\n");
        return false;
    }
    if (dpoBusy()) return false;
    dpoCensus("before", false);

    const uint32_t iova = dpoMap(half, o->pages, count);
    if (iova == 0u) return false;

    // SSPP DMA<n> REC0
    dpoWrite(sb + 0x10u, 0u);
    for (uint32_t q = 0x28u; q <= 0x38u; q += 4u) {
        dpoWrite(sb + q, rd(gDpu.mdss.va, kDpoVig0 + q));
    }
    dpoWrite(r0 + 0x00u, 0x000236ffu); // XRGB8888
    dpoWrite(r0 + 0x04u, 0x03020001u); // BGRA unpack
    dpoWrite(r0 + 0x08u, 0x80000000u); // PE_OVERRIDE
    dpoWrite(r0 + 0x14u, size);
    dpoWrite(r0 + 0x18u, 0u);
    dpoWrite(r0 + 0x1cu, size);
    dpoWrite(r0 + 0x20u, 0u);
    dpoWrite(r0 + 0x24u, 0u);
    dpoWrite(r0 + 0x28u, 0u);
    dpoWrite(r0 + 0x40u, 0u);
    dpoWrite(r0 + 0x44u, 0u);
    dpoWrite(r0 + 0x4cu, iova);
    dpoWrite(r0 + 0x50u, 0u);
    dpoWrite(r0 + 0x54u, 0u);
    dpoWrite(r0 + 0x58u, 0u);
    dpoWrite(r0 + 0x5cu, w * 4u);
    dpoWrite(r0 + 0x60u, 0u);
    dpoWrite(r0 + 0x78u, rd(gDpu.mdss.va, kRec0[0] + 0x78u));

    // LM_4..7 stage 0
    dpoWrite(lm + 0x00u, rd(gDpu.mdss.va, lm) & ~(1u << 31));
    dpoWrite(lm + 0x04u, size);
    dpoWrite(lm + 0x14u, 0xc0c0u);
    dpoWrite(lm + 0x1cu, 0u);
    dpoWrite(lm + 0x20u, 0u);
    dpoWrite(lm + 0x40u, 0x100u);
    dpoWrite(lm + 0x44u, 0xc000u | o->pipe);
    dpoWrite(lm + 0x48u, 0x03ff0000u);
    for (uint32_t s = 1u; s <= 10u; ++s) {
        if (rd(gDpu.mdss.va, lm + 0x44u + s * 0x30u) != 0xc0c0u) {
            dpoWrite(lm + 0x44u + s * 0x30u, 0xc0c0u);
        }
    }

    // INTF_0 timing engine + PINGPONG mux
    dpoWrite(in + 0x08u, t.hsync);
    dpoWrite(in + 0x0cu, t.vper);
    dpoWrite(in + 0x14u, t.vpw);
    dpoWrite(in + 0x3cu, t.dhctl);
    dpoWrite(in + 0x1cu, t.dvs);
    dpoWrite(in + 0x24u, t.dve);
    dpoWrite(in + 0x40u, t.dhctl);
    dpoWrite(in + 0x2cu, t.avs);
    dpoWrite(in + 0x34u, t.ave);
    dpoWrite(in + 0x44u, 0u);
    dpoWrite(in + 0x48u, 0xffu);
    dpoWrite(in + 0x4cu, 0u);
    dpoWrite(in + 0x50u, t.pol);
    dpoWrite(in + 0xa8u, 3u);
    if (t.fetch) dpoWrite(in + 0x170u, t.fetch);
    dpoWrite(in + 0x04u, (rd(gDpu.mdss.va, in + 0x04u) & ~(1u << 31)) | (1u << 29) | (1u << 30) | (t.fetch ? (1u << 31) : 0u));
    dpoWrite(in + 0x90u, 0x213fu);
    dpoWrite(in + 0x60u, t.cfg2);
    dpoWrite(in + 0x64u, t.ddhctl);
    dpoWrite(in + 0x68u, 0u);
    dpoWrite(in + 0x25cu, (rd(gDpu.mdss.va, in + 0x25cu) & ~0xfu) | o->lm);

    // CTL_1 flush + INTF_0 enable
    dpoWrite(c1 + 0x14u, 0xfu << 28);
    dpoWrite(c1 + 0xf4u, 1u);
    dpoWrite(c1 + 0xfcu, 1u << o->pipe);
    dpoWrite(c1 + 0x12cu, 1u << o->pipe);
    dpoWrite(c1 + 0x130u, 1u << o->lm);
    wr(gDpu.mdss.va, c1 + 0x110u, 1u);
    wr(gDpu.mdss.va, c1 + 0x18u, dpoFlushBits());

    const uint32_t f0 = rd(gDpu.mdss.va, in + 0xacu);
    wr(gDpu.mdss.va, in, 1u);
    o->hw = 1u;
    o->half = half;
    o->onAt = mach_absolute_time();
    o->sayAt = 0ULL;
    iceland_dp_stream(true);

    uint32_t ms = 0;
    for (; ms < 100u && (rd(gDpu.mdss.va, c1 + 0x18u) & dpoFlushBits()); ++ms) IOSleep(1);
    iceland_power_log("icedpo: ON flush=%08x (%ums) frames=%u->%u top=%08x fsr=%08x\n",
                      rd(gDpu.mdss.va, c1 + 0x18u), ms, f0, rd(gDpu.mdss.va, in + 0xacu),
                      rd(gDpu.mdss.va, kDpoTopStatus), rd(gDpu.cb.va, 0x58u));
    dpoCensus("after start", true);
    return true;
}

bool dpoFlip(uint32_t half, uint32_t count) {
    DpoState *o = gDpo;
    const uint32_t bit = 1u << kDpoDmaFlush[o->pipe];
    const uint32_t c1 = dpoCtl(1);
    const uint32_t iova = dpoMap(half, o->pages, count);
    if (iova == 0u) return false;
    dpoWrite(dpoDma(o->pipe) + 0x1000u + 0x4cu, iova);
    wr(gDpu.mdss.va, c1 + 0x18u, bit);
    uint32_t ms = 0;
    for (; ms < 100u && (rd(gDpu.mdss.va, c1 + 0x18u) & bit); ++ms) IOSleep(1);
    iceland_power_log("icedpo: flip -> 0x%x %s (%ums)\n", iova,
                      (rd(gDpu.mdss.va, c1 + 0x18u) & bit) ? "NOT latched" : "latched", ms);
    o->half = half;
    return true;
}

void dpoOff(bool quiet) {
    DpoState *o = gDpo;
    if (!o || !o->hw) return;
    o->hw = 0u;
    if (!quiet) iceland_dp_stream(false);
    const uint32_t f0 = rd(gDpu.mdss.va, kDpoIntf0 + 0xacu);
    wr(gDpu.mdss.va, kDpoIntf0, 0u);
    for (int i = 0; i < 60 && rd(gDpu.mdss.va, kDpoIntf0 + 0xacu) == f0; ++i) IODelay(1000);
    dpoUndo(!quiet);
    (void)dpoMap(0, nullptr, 0);
    (void)dpoMap(1, nullptr, 0);
    if (!quiet) dpoCensus("after undo", true);
}

static void dpoKill(int how) {
    DpoState *o = gDpo;
    if (!o) return;
    if (how == 2) {
        IOLockLock(o->mtx);
        if (o->plugged && o->plug) {
            o->plug(o->ctx, 0);
            o->plugged = 0u;
        }
        dpoOff(false);
        o->killed = 1u;
        IOLockUnlock(o->mtx);
        return;
    }
    if (o->hw) {
        wr(gDpu.mdss.va, kDpoIntf0, 0u);
        if (how == 1) dpoOff(true);
    }
    if (how == 1) o->killed = 1u;
}

void dpoWatch() {
    DpoState *o = gDpo;
    const uint64_t now = mach_absolute_time();
    uint64_t ns = 0;
    if (!o->hw || now < o->sayAt) return;
    absolutetime_to_nanoseconds(now - o->onAt, &ns);
    const uint32_t s = static_cast<uint32_t>(ns / 1000000000ULL);
    const uint32_t f = rd(gDpu.mdss.va, kDpoIntf0 + 0xacu);
    const uint32_t top = rd(gDpu.mdss.va, kDpoTopStatus);
    const uint32_t iintr = rd(gDpu.mdss.va, kDpoIntf0 + 0x1c0u);
    const bool underSeen = ((top & kDpoUnder) != 0u) || ((iintr & 1u) != 0u);
    iceland_power_log("icedpo: %us frames=%u(+%u) line=%u ctl1_flush=%08x iintr=%08x under=%s fsr=%08x\n",
                      s, f, f - o->lastFrame, rd(gDpu.mdss.va, kDpoIntf0 + 0xb0u),
                      rd(gDpu.mdss.va, dpoCtl(1) + 0x18u), iintr,
                      underSeen ? "SEEN" : "no", rd(gDpu.cb.va, 0x58u));
    if (top & kDpoUnder) {
        wr(gDpu.mdss.va, kDpoTopClear, kDpoUnder);
        o->under++;
    }
    if (iintr & 1u) {
        wr(gDpu.mdss.va, kDpoIntf0 + 0x1c8u, 1u);
        o->under++;
    }
    o->lastFrame = f;
    nanoseconds_to_absolutetime(s < 10u ? 1000000000ULL : s < 60u ? 10000000000ULL : 60000000000ULL, &ns);
    o->sayAt = now + ns;
}

bool dpoDisplay(bool start) {
    DpoState *o = gDpo;
    uint32_t count = 0;
    if (!o->prep || o->prep(o->ctx, &o->l, o->pages, kDpoPages, &count) != 0 || count == 0u) {
        iceland_power_log("icedpo: second display refused mode %u\n", o->l.chosen);
        return false;
    }
    if (!(start ? dpoStart(1, count) : dpoFlip(1, count))) return false;
    if (o->plug) o->plug(o->ctx, 1);
    o->plugged = 1u;
    iceland_power_log("icedpo: second display hot-plug 1\n");
    return true;
}

void dpoThread(void *, wait_result_t) {
    DpoState *o = gDpo;
    for (;;) {
        IOSleep(100);
        (void)iceland_dp_get_link(&o->n);
        const bool want = o->n.up && o->n.n_modes && o->n.n_modes <= ICELAND_DP_MODES && o->n.chosen < o->n.n_modes;
        const uint64_t now = mach_absolute_time();
        IOLockLock(o->mtx);
        if (o->killed) {
            if (o->plugged && o->plug) { o->plug(o->ctx, 0); o->plugged = 0u; }
            dpoOff(false);
            dpoFreeTest();
            IOLockUnlock(o->mtx);
            iceland_power_log("icedpo: stopped for this boot\n");
            thread_terminate(current_thread());
            return;
        }
        if (o->hw && (!want || o->n.seq != o->seq || !gDpu.live)) {
            iceland_power_log("icedpo: link %s (seq %u->%u): unplug & stop\n",
                              want ? "changed" : "down", o->seq, o->n.seq);
            if (o->plugged && o->plug) { o->plug(o->ctx, 0); o->plugged = 0u; }
            dpoOff(false);
            dpoFreeTest();
        }
        if (!o->hw && want && o->n.seq != o->failedSeq) {
            bool ok = false, tried = true;
            memcpy(&o->l, &o->n, sizeof(o->l));
            o->seq = o->l.seq;
            iceland_power_log("icedpo: link seq=%u %ux%ukHz max_pclk=%ukHz wide=%u modes=%u chosen=%u\n",
                              o->l.seq, o->l.lanes, o->l.rate_khz, o->l.max_pclk_khz,
                              o->l.wide_bus, o->l.n_modes, o->l.chosen);
            if ((o->bits & 2u) && !o->tested) {
                const struct iceland_dp_mode *m = &o->l.modes[o->l.chosen];
                const uint32_t n = dpoPattern(m->hdisplay, m->vdisplay);
                o->tested = true;
                ok = (n != 0u) && dpoStart(0, n);
                uint64_t dt = 0;
                nanoseconds_to_absolutetime((o->bits & 1u) ? 10000000000ULL : 0ULL, &dt);
                o->testUntil = (o->bits & 1u) ? (now + dt) : UINT64_MAX;
            } else if ((o->bits & 1u) && o->prep) {
                ok = dpoDisplay(true);
            } else {
                tried = false;
            }
            if (!ok && tried) {
                dpoFreeTest();
                o->failedSeq = o->seq;
                iceland_power_log("icedpo: start failed; waiting for next link change\n");
            }
        }
        if (o->hw && o->half == 0u && (o->bits & 1u) && o->prep && now >= o->testUntil) {
            if (!dpoDisplay(false)) o->testUntil = UINT64_MAX;
            else dpoFreeTest();
        }
        dpoWatch();
        IOLockUnlock(o->mtx);
    }
}
}  // namespace

extern "C" uint32_t iceland_dpout_max_width(void) {
    return kDpoMaxW;
}

extern "C" void iceland_dpout_start(void) {
    uint32_t bits = 0, pipe = 0, lm = 4u;
    if (gDpo != nullptr || !PE_parse_boot_argn("icedp_out", &bits, sizeof(bits)) || bits == 0u) return;
    (void)PE_parse_boot_argn("icedp_out_pipe", &pipe, sizeof(pipe));
    (void)PE_parse_boot_argn("icedp_out_lm", &lm, sizeof(lm));
    if ((bits & 3u) == 0u || pipe > 3u || lm < 4u || lm > 7u) {
        iceland_power_log("icedpo: invalid args bits=%u pipe=%u lm=%u\n", bits, pipe, lm);
        return;
    }
    DpoState *o = static_cast<DpoState *>(IOMalloc(sizeof(DpoState)));
    if (!o) return;
    memset(o, 0, sizeof(*o));
    o->pages = static_cast<uint64_t *>(IOMalloc(kDpoPages * sizeof(uint64_t)));
    o->mtx = IOLockAlloc();
    if (!o->pages || !o->mtx) {
        iceland_power_log("icedpo: OOM\n");
        return;
    }
    memset(o->pages, 0, kDpoPages * sizeof(uint64_t));
    o->bits = bits & 3u;
    o->pipe = pipe;
    o->lm = lm;
    gDpo = o;
    iceland_power_log("icedpo: armed icedp_out=%u DMA%u->LM_%u->PP_%u->INTF_0 CTL_1 window=0x%x (2x32MiB)\n",
                      o->bits, pipe, lm, lm, kDpoIova);
    thread_t th = nullptr;
    if (kernel_thread_start(dpoThread, nullptr, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    }
}

extern "C" int iceland_dpout_register(void *ctx, dpo_prep_t prep, dpo_plug_t plug) {
    if (gDpo == nullptr) iceland_dpout_start();
    if (gDpo == nullptr || !(gDpo->bits & 1u)) return -1;
    IOLockLock(gDpo->mtx);
    gDpo->ctx = ctx;
    gDpo->prep = prep;
    gDpo->plug = plug;
    IOLockUnlock(gDpo->mtx);
    return 0;
}

extern "C" int iceland_dpout_set_mode(uint32_t index) {
    const int r = gDpo ? iceland_dp_set_mode(index) : -1;
    iceland_power_log("icedpo: set_mode(%u) -> %d\n", index, r);
    return r;
}

extern "C" void iceland_dpu_dpout_quiesce(void) {
    dpoKill(2);
}

extern "C" uint32_t iceland_dpout_direct_map(uint32_t slot, IOMemoryDescriptor *memory, uint64_t bytes) {
    static constexpr uint32_t kDpoDirSlots = 4u;
    static constexpr uint32_t kDpoDirPages = 2048u; // 8 MiB per slot inside Half 0 (4 * 8 MiB = 32 MiB exact; covers 1920x1080 = 7.91 MiB)
    if (!gDpo || !gDpu.live || gDpu.dpL3 == 0u || slot >= kDpoDirSlots) return 0u;
    const uint32_t slotL3 = kSlots * (kSlotBytes >> 21);
    uint64_t *l3 = ptTable(3u + slotL3) + slot * kDpoDirPages;
    if (!memory) {
        for (uint32_t i = 0; i < kDpoDirPages; ++i) l3[i] = 0ULL;
        cleanRange(reinterpret_cast<uintptr_t>(l3), kDpoDirPages * 8u);
        tlbAll();
        return 0u;
    }
    const uint32_t need = static_cast<uint32_t>((bytes + 0xfffULL) >> 12);
    if (!gDpo->hw || need == 0u || need > kDpoDirPages) return 0u;
    uint32_t n = 0;
    for (IOByteCount off = 0; off < bytes && n < need; ) {
        IOByteCount segLen = 0;
        const addr64_t pa = memory->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & 0xfffULL) || !segLen) return 0u;
        for (IOByteCount at = 0; at < segLen && off + at < bytes && n < need; at += 0x1000u) {
            l3[n++] = leafEntry(pa + at);
        }
        off += segLen;
    }
    if (n < need) return 0u;
    for (uint32_t i = n; i < kDpoDirPages; ++i) l3[i] = 0ULL;
    cleanRange(reinterpret_cast<uintptr_t>(l3), kDpoDirPages * 8u);
    tlbAll();
    return kDpoIova + slot * (kDpoDirPages * 0x1000u);
}

extern "C" bool iceland_dpout_direct_flip(uint32_t iova, uint32_t stride) {
    DpoState *o = gDpo;
    if (!o || !o->hw || !gDpu.live) return false;
    if (iova == 0u) {
        const struct iceland_dp_mode *m = &o->l.modes[o->l.chosen];
        iova = kDpoIova + kDpoHalf;
        stride = m->hdisplay * 4u;
    }
    if (stride == 0u) return false;
    const uint32_t r0 = dpoDma(o->pipe) + 0x1000u;
    const uint32_t bit = (1u << kDpoDmaFlush[o->pipe]) | (1u << 17);
    o->flipFrame = rd(gDpu.mdss.va, kDpoIntf0 + 0xacu);
    wr(gDpu.mdss.va, r0 + 0x4cu, iova);
    wr(gDpu.mdss.va, r0 + 0x5cu, stride);
    wr(gDpu.mdss.va, dpoCtl(1) + 0x18u, bit);
    return true;
}

extern "C" bool iceland_dpout_flushed(void) {
    DpoState *o = gDpo;
    if (!o || !o->hw || !gDpu.live) return true;
    const uint32_t bit = (1u << kDpoDmaFlush[o->pipe]) | (1u << 17);
    if ((rd(gDpu.mdss.va, dpoCtl(1) + 0x18u) & bit) != 0u) return false;
    return rd(gDpu.mdss.va, kDpoIntf0 + 0xacu) != o->flipFrame;
}
