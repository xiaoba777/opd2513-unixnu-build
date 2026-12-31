// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Controller.h"
#include "A840CpPages.h"
#include "A830Zap.h"
#include "A840HwInit.h"
#include "../Sm8750Gpu/adreno830/A830Rings.h"

// The first CP start, run once inside A840Controller::withCp with CB0
// already routed to A840GpuSpace's pages (upstream's GPU context,
// A840Translation::gpuProgrammer). Each step refuses when a page it uses
// is missing.
//   1 the aperture at 0, both GBIF halts cleared and read back
//     (a8xx_gpu.c:636-644), then with Init::Minimal only the per-pipe APRIV
//     (BR 0x6F, BV/AQE0/AQE1/DDE_BR/DDE_BV 0x0F, LPAC skipped), which y38
//     and the A830 share (A830Cp.cpp:229-236); with Init::Full the rest of
//     y38's hw_init before adreno_hw_init, in its order (a8xx_gpu.c:646-
//     750): SECVID TSB 0, the busy mask, both GC_GMEM_RANGE_MINs (64 MiB),
//     the four UCHE trap and write-through bases (a6xx_gpu.c:2777, the
//     A830's address), RBBM and slice perfctr enables, CP_PERFCTR_CP_SEL 0,
//     UBWC (ubwc() below, a8xx_gpu.c:274-360), the bicubic weights,
//     UCHE_CLIENT_PF, the non-context table pipe by pipe, the hang
//     detector, the XOCLK_0 busy counter, CP protection (54 global entries, the last span on BR and
//     BV), BR's GMEM save/restore, per pipe APRIV with the CP interrupt and
//     fault masks, then the CP global and RBBM_INT_0 masks (A840HwInit.h)
//   2 the upstream NativeAdrenoRing and A830Cp, unchanged: SQE base, ring
//     and read pointer shadows, SQE start, THREAD_CONTROL and CP_ME_INIT,
//     then the idle check (RPTR == WPTR in register and shadow, RBBM idle)
//   3 on a CP failure the stall dump (both pipes' SQE PCs, A830Cp::stall)
// Then, once and in the same interval, leaveSecure (Y700.md step 3, second
// round; y38 a8xx_gpu.c:786-800 and a6xx_gpu.c:1129-1141):
//   4 CP_MEM_WRITE of one scratch word while the CP is still secure, read
//     back by the CPU after the ring went idle
//   5 the ZAP through the upstream A830Zap, unchanged: MDT checks, the
//     metadata page, PAS_INIT_IMAGE, PAS_MEM_SETUP, the segment into the
//     board's region, PAS_AUTH_AND_RESET (PAS 13)
//   6 A830Cp::exitSecure: CP_SET_SECURE_MODE 0, then the idle check;
//     only after an authenticated ZAP (without one it would be y38's
//     -ENODEV branch, a SECVID_TRUST_CNTL write this board must not make)
//   7 a second CP_MEM_WRITE, now non-secure, read back the same way
//   8 with Init::Full, RB_GC_GMEM_PROTECT on BR again (y38's next write,
//     a8xx_gpu.c:816-821), then the aperture back at 0
// Then, once and in the same interval, submitIb (Y700.md step 4, first
// round; pandora level 12 and the kernel timestamp of NativeAdrenoRing):
//   9 the IB page: one CP_MEM_WRITE of ibWord to the result page, whose
//     word the CPU first sets to the complement
//  10 NativeAdrenoRing::submit, unchanged: CP_INDIRECT_BUFFER {ib, 4 dwords}
//     and CP_WAIT_MEM_WRITES, then its 7-word timestamp fence
//     (CP_SCRATCH_GLOBAL[2], CP_EVENT_WRITE7 CACHE_CLEAN to memptrs + 4)
//  11 passed() polls the memptrs fence with the CP io's
//     clock, 100 us sleeps, the 4.9 idle budget; on a timeout the stall dump
//  12 BR's and BV's CP_IB1_BASE, REM_SIZE and INIT_SIZE through A830Cp's
//     pipe access, recorded only (pandora's level 12: BR 0x400000 0 4, BV
//     0), then the result word, read whatever the wait returned
// Then, once and in the same interval, fill (Y700.md step 4, third round;
// pandora level 13 and the upstream V9c pass, A830SelfTest::blitWords):
//  13 every word of the target page set to the complement of fillWord, then
//     in the 2D IB page blitWords' stream with this board's CCU carve-out
//     (board.toml, BaldurGpuBoard::ccuSysmem): the CCU into sysmem mode,
//     the 2D engine filling fillBytes of the target with fillWord as
//     R32_UINT (one row), CCU_CLEAN_COLOR. Two changes to it:
//     - its first packet, CP_THREAD_CONTROL(SYNC_THREADS | BR), becomes
//       Turnip's own in-IB form, BR | CONCURRENT_BIN_DISABLE
//       (tu7_set_thread_br_patchpoint). Upstream submits the stream inline
//       in the ring, where BV meets the sync point; BV does not enter an IB
//       here (its IB1 base stays 0 after submitIb, round 23), so inside one
//       BR waits for it forever (round 24: BR stopped in the IB with all of
//       it fetched, slices idle, RBBM_HANG_DETECT);
//     - a breadcrumb before the first packet and after each one:
//       CP_MEM_WRITE of crumbWord + i to the result page at crumbBase + i,
//       then CP_WAIT_MEM_WRITES (round 21: that reaches memory with no
//       cache clean). The CPU clears them first; how many landed names the
//       packet a stalled CP stopped at.
//  14 NativeAdrenoRing::submit: CP_INDIRECT_BUFFER {2D IB, its length},
//     then the timestamp fence, whose CACHE_CLEAN writes the UCHE back
//  15 the wait as in 11, then BR's IB1 REM_SIZE and INIT_SIZE, then the
//     breadcrumbs (every one must have landed), then every word of the
//     target: the filled ones must hold fillWord, the guard after them
//     (guardWords) still the complement
// Then readConfig, a record only (step 4 second round): what the CPU reads
// back of the protection, GMEM, UBWC and interrupt state.
// Last, begin(): with a second ring (two(), baldur-gpu-rings=2) y38's
// a8xx_preempt_start, after which the CP can be asked to change rings
// (A830Rings). Its half of hw_init is in step 2: the SMMU aperture
// (adreno_gpu.c:670-676) and CP_CONTEXT_SWITCH_SMMU_INFO (a8xx_preempt.c:
// 126). With one ring none of that happens.
// Deliberately not here: A830Cp::hwInit (A830 values and tables), y38's
// IFPC counter (XOCLK_1; only XOCLK_0 measures busy ticks here),
// RBBM_INT_CLEAR_CMD before the mask (y38 writes none;
// A830Cp does), the AQE, IFPC handoff and a CP halt
// (HWCG is gateClocks, below). With Init::Full the GPU's interrupt line
// (GIC 332) can assert. Startup stays polled until publishGpu attaches
// the line. The memory stays held afterwards.
class A840CpStart final {
public:
    enum class Step : uint8_t { None, Refused, Halt, Apriv, HwInit, Ring, Attach, Microcode, Start, Cp, Done, Aperture };
    enum class Init : uint8_t { Minimal, Full };
    struct Result {
        Step step;
        IOReturn rc;
        Init init;
        uint16_t writes;   // Init::Full: register writes of step 1 after the halts (the aperture's not counted)
        uint32_t halt[2];  // GBIF_HALT, RBBM_GBIF_HALT read back after the clears
        uint32_t fence;    // the write index CP_ME_INIT ended at
        bool dumped;       // stall() holds a complete dump
    };
    // y38 a8xx_set_ubwc_config with Linux ubwc.h's helpers, for one encoder
    // version (UBWC 3.0-6.0), its swizzle-disable flags and highest bank bit.
    struct Ubwc { uint32_t gras, rbCcu, rbCmp, sp, tpl1; };
    static constexpr Ubwc ubwc(uint32_t version, uint32_t flags, uint32_t bankBit) {
        const uint32_t l2 = flags & 1, l3 = flags >> 1 & 1;  // level 2/3 swizzle disabled
        const uint32_t yuv = version == 0x60000000, lossless = version >= 0x40000000 && version < 0x50000000;
        const uint32_t fp16 = version < 0x40030000, rgb565 = version >= 0x40000000, amsbc = 1;
        const uint32_t tag = version >= 0x60000000 ? 5 : version >= 0x50000000 ? 4 : version >= 0x40030000 ? 3 :
                             version >= 0x40000000 ? 2 : 1;
        const uint32_t hbb = bankBit - 13, hi = hbb >> 2, lo = hbb & 3, uavflagprdInv = 2;
        return {hbb << 5 | l3 << 4 | l2 << 3, yuv << 6 | l3 << 5 | l2 << 4 | hi << 3 | lo << 1,
                tag << 15 | yuv << 6 | lossless << 4 | fp16 << 3 | rgb565 << 2 | amsbc << 1,
                l3 << 13 | l2 << 12 | hi << 10 | uavflagprdInv << 4 | lo << 1, l3 << 7 | l2 << 6 | hi << 4 | lo << 1};
    }
    // The same encoder as NativeAdrenoAbiDeviceInfo describes it to Mesa:
    // swizzle levels (bit0 1, bit1 2, bit2 3: levels 2 and 3 unless a flag
    // disables them; level 1 is UBWC 1.0 only, Linux ubwc.h), 8-channel
    // macrotiling from UBWC 3.1 (Mesa fd_dev_info), and the major version.
    struct DeviceUbwc { uint32_t swizzle, macrotile, major; };
    static constexpr DeviceUbwc deviceUbwc(uint32_t version, uint32_t flags) {
        return {(flags & 1 ? 0u : 2u) | (flags & 2 ? 0u : 4u), version >= 0x30010000, version >> 28};
    }
    A840CpStart() = default;
    A840CpStart(const A840CpStart &) = delete;
    A840CpStart &operator=(const A840CpStart &) = delete;

    // Once. Returns the first failure; result().step names the stage.
    // Set before run(): Init::Full also starts the GMU's busy counter (baldur-gpu-busy=1). y38 stops it before the GMU sleeps "so
    // the GMU does not stay busy"; this GPU never sleeps once published, so what the counter costs in the dark is not known.
    bool busyCounter = false;
    // Set before run(): the number of the GPU's slice of the system cache for its traffic to carry (baldur-gpu-cache=1), 0 for none.
    uint32_t cacheSlice = 0;
    // scm: as leaveSecure's, for the second ring alone.
    IOReturn run(const A840Controller::CpIo &, const A840CpPages::Pages &, const A830CpSmmu &, Init = Init::Minimal,
                 Sm8750Scm *scm = nullptr);
    const Result &result() const { return result_; }
    // Before run(): the second ring and what a switch needs, from upstream's GPU context with its TTBR0 on that context bank. The CP
    // writes the bank's TTBR0 itself in a switch, through an aperture that only the secure world opens. Where it does not, run() goes on
    // with one ring: aperture() says why, rings().count() what became of it.
    void two(const NativeAdrenoGpuBuffer (&buffers)[GpuBufferCount], uint64_t ttbr0, unsigned bank);
    Sm8750ScmStatus aperture() const { return aperture_; }
    // After everything else that a start does. Nothing with one ring.
    IOReturn begin();

    // Steps 4-7 above, once, right after run() reached Done in the same
    // interval. scm is the platform's channel (A840Platform::withCp), zap
    // and length the pinned gen80200_zap.mbn, region and bytes board.toml's
    // zap window. Returns the first failure; secure().step names it.
    enum class Leave : uint8_t { None, Refused, SecureWrite, Zap, Exit, OpenWrite, Gmem, Done, Pwrup, Switching };
    struct Secure {
        Leave step;
        IOReturn rc;
        uint32_t seen[2];  // the scratch words after each write (the CPU's complement before it)
        bool dumped;       // stall() holds a complete dump of the step that failed
    };
    static constexpr uint32_t secureWord = 0xa8405ec0, openWord = 0xa840e0e0;
    IOReturn leaveSecure(const A840CpPages::Pages &, Sm8750Scm *scm, const A830ZapMemoryOps *,
                         const uint8_t *zap, size_t length, uint64_t region, uint64_t bytes);
    const Secure &secure() const { return secure_; }

    // Steps 9-12 above, once, right after leaveSecure reached Done in the
    // same interval. Returns the first failure; indirect().step names it.
    enum class Ib : uint8_t { None, Refused, Submit, Wait, Word, Registers, Done };
    struct Indirect {
        Ib step;
        IOReturn rc;
        uint8_t wait;        // 0: the fence came, 1: not in time
        bool dumped;         // stall() holds a complete dump of the wait
        uint32_t fence;      // the timestamp submit issued
        uint32_t observed;   // the memptrs fence the wait saw last
        uint32_t waited;     // microseconds from the submit to the wait's end
        uint32_t seen;       // the result word (the CPU's complement before it)
        uint32_t ib1[2][4];  // BR, BV: CP_IB1_BASE, its high word, REM_SIZE, INIT_SIZE
    };
    static constexpr uint32_t ibWord = 0xa8401b01;
    IOReturn submitIb(const A840CpPages::Pages &);
    const Indirect &indirect() const { return indirect_; }

    // Steps 13-15 above, once, right after submitIb reached Done in the same
    // interval. Returns the first failure; filled().step names it.
    enum class Pass : uint8_t { None, Refused, Stream, Submit, Wait, Trail, Pixels, Registers, Done };
    struct Fill {
        Pass step;
        IOReturn rc;
        uint8_t wait;       // 0: the fence came, 1: not in time
        bool dumped;        // stall() holds a complete dump of the wait
        uint16_t words;     // the 2D IB's length, breadcrumbs included
        uint16_t stream;    // blitWords' length
        uint8_t packets;    // its packets
        uint8_t crumbs;     // breadcrumbs that landed in order, of packets + 1
        uint32_t stuck;     // the header of the packet after the last one (0: none ran, or all)
        uint32_t fence;     // the timestamp submit issued
        uint32_t observed;  // the memptrs fence the wait saw last
        uint32_t waited;    // microseconds from the submit to the wait's end
        uint32_t ib1[2];    // BR's CP_IB1_REM_SIZE, INIT_SIZE after the wait
        uint16_t filled;    // filled words that hold fillWord, of fillWords
        uint16_t kept;      // guard words that still hold its complement, of guardWords
        uint16_t first;     // the first word that holds neither, or page / 4
        uint32_t value;     // what it holds (0 when none)
    };
    static constexpr uint32_t fillWord = 0xa8402d0f;
    static constexpr uint32_t pageWords = A840CpPages::page / 4, guardWords = 64;
    static constexpr uint32_t fillWords = pageWords - guardWords, fillBytes = 4 * fillWords;
    static_assert(fillBytes % 64 == 0 && fillWords <= 0x4000); // blitWords: whole 64-byte lines, one row
    static constexpr uint32_t crumbWord = 0xa840c000, crumbBase = 64, maxPackets = 32, streamWords = 64;
    static constexpr uint32_t crumbWords = 5; // CP_MEM_WRITE {lo, hi, value}, CP_WAIT_MEM_WRITES
    static_assert(crumbBase + maxPackets + 1 <= pageWords && (crumbWord & 0xff) == 0);
    static_assert(streamWords + crumbWords * (maxPackets + 1) <= pageWords && maxPackets < 255);
    IOReturn fill(const A840CpPages::Pages &);
    const Fill &filled() const { return fill_; }
    // y38 a8xx_set_hwcg(true), which hw_init runs last (a8xx_gpu.c:196-226,
    // 830): the GMU's clock gating mode (0: the a840 catalog entry sets no
    // gmu_cgc_mode), delay and hysteresis, then the CGC load with the clocks
    // forced on and its P2S transfer, read up to eleven times 1 us apart
    // (gpu_poll_timeout 1, 10, and its read after the deadline). Without
    // TXDONE y38 logs and returns: the clocks stay forced on, as before the
    // call, and the GPU works. Once, after run() reached Done in the same
    // interval. Until round 79 nothing here gated a GPU clock.
    enum class Gate : uint8_t { None, Refused, Mode, Load, Transfer, Unforce, Done };
    struct Hwcg {
        Gate step;
        IOReturn rc;
        uint32_t status;   // RBBM_CGC_P2S_STATUS as last read
        uint8_t reads;     // of it
    };
    static constexpr uint32_t cgcDelay = 0x110111, cgcHysteresis = 0x55555, cgcReads = 11;
    IOReturn gateClocks();
    const Hwcg &gated() const { return hwcg_; }
    // Once, after the steps above in the same interval, whichever of them
    // failed, as long as run() got past Refused: each register through
    // A830Cp's pipe access (the aperture back at 0), every one read even
    // after a failed read. Returns the first failure.
    struct Readback { uint8_t pipe; uint32_t reg; };
    static constexpr Readback readbacks[] = {
        {A8XX_PIPE_BR, A8XX_CP_PROTECT_CNTL_PIPE}, {A8XX_PIPE_NONE, A8XX_CP_PROTECT_GLOBAL(0)},
        {A8XX_PIPE_BR, A8XX_CP_PROTECT_PIPE(15)}, {A8XX_PIPE_BR, A8XX_RB_GC_GMEM_PROTECT},
        {A8XX_PIPE_BR, A8XX_RB_CMP_NC_MODE_CNTL}, {A8XX_PIPE_NONE, A8XX_SP_NC_MODE_CNTL},
        {A8XX_PIPE_NONE, A8XX_RBBM_INT_0_MASK}, {A8XX_PIPE_NONE, A8XX_RBBM_INT_0_STATUS},
        {A8XX_PIPE_BR, A8XX_CP_PROTECT_STATUS_PIPE}, {A8XX_PIPE_NONE, A8XX_CP_INTERRUPT_STATUS_GLOBAL},
        {A8XX_PIPE_BR, A8XX_CP_HW_FAULT_STATUS_PIPE}, {A8XX_PIPE_BR, A8XX_CP_INTERRUPT_STATUS_PIPE}};
    struct Config {
        IOReturn rc;
        bool read;  // readConfig ran
        uint32_t words[sizeof readbacks / sizeof readbacks[0]];
    };
    IOReturn readConfig();
    const Config &config() const { return config_; }

    // After a physical reset with the submit gate shut, DMA stopped and
    // IRQs drained. The same controller, CB0 and retained mappings must
    // be live again under an exclusive CP hold. The owner keeps the gate
    // shut until IRQ restoration, or declares loss on error.
    IOReturn restart(Sm8750Scm *scm = nullptr);
    const A830Zap &zap() const { return zap_; }
    const A830Cp &cp() const { return cp_; }
    // The one every start begins with.
    const NativeAdrenoRing &ring() const { return rings_[A830Rings::High]; }
    NativeAdrenoRing &ring() { return rings_[A830Rings::High]; }
    // For the device and the published service (Y700.md step 4,
    // P3b): the rings started by run(), kept for the boot.
    A830Rings &rings() { return rings_; }

    static constexpr uint32_t pipes[] = {A8XX_PIPE_BR, A8XX_PIPE_BV, A8XX_PIPE_AQE0,
                                         A8XX_PIPE_AQE1, A8XX_PIPE_DDE_BR, A8XX_PIPE_DDE_BV};

private:
    IOReturn stop(Step step, IOReturn rc) {
        result_.step = step;
        result_.rc = rc;
        return rc;
    }
    IOReturn leave(Leave step, IOReturn rc) {
        secure_.step = step;
        secure_.rc = rc;
        return rc;
    }
    IOReturn submitted(Ib step, IOReturn rc) {
        indirect_.step = step;
        indirect_.rc = rc;
        return rc;
    }
    IOReturn pass(Pass step, IOReturn rc) {
        fill_.step = step;
        fill_.rc = rc;
        return rc;
    }
    IOReturn memWrite(const A840CpPages::Buffer &scratch, unsigned word, uint32_t value, uint32_t &seen);
    template<class Write, class Read, class Aperture> bool hwInit(Write &, Read &, Aperture &);
    // Keep the staging words off the kernel stack. CP_ME_INIT already knows the destination page.
    static constexpr unsigned triplets = [] {
        unsigned n = 0;
        for (const auto &r : A840HwInit::dynamic)
            for (unsigned p = A8XX_PIPE_BR; p <= A8XX_PIPE_DDE_BV; ++p) n += (r.pipes >> p) & 1u;
        return n;
    }();
    IOReturn program(const A840Controller::CpIo &, const A840CpPages::Pages &,
                     const A830CpSmmu *cold, Sm8750Scm *scm);
    IOReturn open(const A840CpPages::Buffer &scratch);
    A840CpPages::Pages retained_{};
    volatile uint32_t *restorePage_ = nullptr;
    uint32_t ifpcValues_[sizeof A840HwInit::ifpc / sizeof(uint32_t)];
    uint32_t pwrupValues_[sizeof A840HwInit::pwrup / sizeof(uint32_t)];
    uint32_t dynamicValues_[3 * triplets];
    IOReturn buildRestorePage();
    bool passed(uint32_t fence, uint32_t *observed);
    A830Rings rings_;
    NativeAdrenoGpuBuffer buffers_[GpuBufferCount]{};   // of these only the rings' and what a switch needs
    uint64_t ttbr0_ = 0;
    unsigned bank_ = 0;
    Sm8750ScmStatus aperture_ = Sm8750ScmOk;
    A830Cp cp_;
    A830Zap zap_;
    const A840Controller::CpIo *io_ = nullptr;
    Result result_{};
    Secure secure_{};
    Indirect indirect_{};
    Fill fill_{};
    Hwcg hwcg_{};
    Config config_{};
    bool used_ = false, left_ = false, submitted_ = false, filling_ = false;
};
