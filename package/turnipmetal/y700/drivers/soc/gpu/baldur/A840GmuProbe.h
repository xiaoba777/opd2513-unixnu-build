// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include "A840Trace.h"
#include "BaldurGpuBoard.h"
#include "../Sm8750Gpu/adreno830/A830Regs.h"

// baldur-gpu-gmu=1: what A840CxProbe runs once A840Cx reports every CX
// clock running (M3c round 6 got there), before step 2 loads the GMU. All
// of it is in the CX domain A840Cx just powered; GX stays off.
//
//  - The GMU's status words y38 reads or writes on the way to CM3 start
//    (a6xx_gmu.c:1352-1395, 961-1087) and the cold/warm word in CX_MISC.
//  - ITCM and DTCM word 0: read, store a pattern, read, restore, read, and
//    only while CM3_SYSRESET reads 1 (round 6 did). That is the state y38
//    loads its TCM blocks in (a6xx_gmu.c:885-931 before 308-345).
//  - The always-on counter against CNTVCT_EL0 across a 10 ms wait, both
//    sampled before anything is traced. Round 6's pair had a console
//    record in between and proved only that the counter moves.
//  - The GPU SMMU (adreno smmu, power domain GPU_CC CX, clock HLOS1 vote,
//    abl.dtb iommu@3da0000) as this boot left it: global space 0, the
//    stream match and S2CR groups, global space 1 and each context bank's
//    translation and fault registers. Linux's probe and reset touch every
//    one of these pages on this board (arm-smmu.c). Reads only, never the
//    fault syndromes' write-to-clear.
//
// Record formats (A840Trace) on the A840CxProbe session, after its CX
// records: accesses as there; SMMU reads that return 0 are counted, not
// traced. Then {'TIME', AO ticks, CNTVCT ticks, CNTFRQ} and the summary
// {'SMMU', reads, zero reads, refused << 16 | untraced}.
namespace A840GmuProbe {
constexpr uint32_t timeMagic = 0x454d4954, smmuMagic = 0x554d4d53; // "TIME", "SMMU"
constexpr uint32_t pattern = 0x5aa5c33c, waitUs = 10000;
// At most this many nonzero SMMU words are traced (the console ring holds
// 232980 bytes, one record of two words takes 7 x 135 of them).
constexpr unsigned smmuTraced = 160;

constexpr uint32_t gmuPa(uint32_t dw) { return uint32_t(BaldurGpuBoard::gpuBase + 4ull * dw); }
constexpr uint32_t status[] = {
    A8XX_GMUCX_CM3_FW_INIT_RESULT, A8XX_GMUCX_CM3_BOOT_CONFIG, A8XX_GMUCX_CM3_CFG,
    A8XX_GMUCX_HFI_CTRL_STATUS, A8XX_GMUCX_GMU2HOST_INTR_INFO, A8XX_GMUCX_GMU2HOST_INTR_MASK,
    A8XX_GMUCX_RPMH_POWER_STATE, A8XX_GMUCX_CX_FAL_INTF, A8XX_GMUCX_CX_FALNEXT_INTF,
    A8XX_GMUAO_AO_HOST_INTERRUPT_STATUS, A8XX_GMUAO_AO_HOST_INTERRUPT_MASK, A8XX_GMUAO_RSCC_CONTROL_ACK,
    A8XX_GMUAO_GPU_CX_BUSY_STATUS, A8XX_GMUAO_AHB_FENCE_STATUS, A8XX_GMU_DTCM_CORE_FW_VERSION,
    A8XX_CX_MISC_TCM_RET_CNTL,
};
constexpr uint32_t tcm[] = {A8XX_GMU_CM3_ITCM_START, A8XX_GMU_CM3_DTCM_START};
static_assert(gmuPa(A8XX_GMU_CM3_ITCM_START) >= BaldurGpuBoard::gmuBase &&
              gmuPa(A8XX_GMUAO_AHB_FENCE_STATUS) < BaldurGpuBoard::gpuccBase &&
              gmuPa(A8XX_CX_MISC_TCM_RET_CNTL) >= BaldurGpuBoard::cxMiscBase &&
              gmuPa(A8XX_CX_MISC_TCM_RET_CNTL) < BaldurGpuBoard::cxMiscBase + BaldurGpuBoard::cxMiscBytes);

// Global space 0, only words y38's arm-smmu.c reads (arm-smmu.h:27-96):
// sCR0, sACR, IDR0-2, IDR7, sGFAR, sGFSR, sGFSYNR0-1, sTLBGSTATUS.
constexpr uint32_t gr0[] = {A830_SMMU_GR0_SCR0, A830_SMMU_GR0_SACR, A830_SMMU_GR0_IDR0, A830_SMMU_GR0_IDR1,
                            A830_SMMU_GR0_IDR2, 0x3c, 0x40, 0x44, A830_SMMU_GR0_SGFSR, 0x50, 0x54,
                            A830_SMMU_GR0_STLBGSTATUS};
constexpr uint32_t bank[] = {A830_SMMU_CB_SCTLR, A830_SMMU_CB_ACTLR, A830_SMMU_CB_TCR2, A830_SMMU_CB_TTBR0,
                             A830_SMMU_CB_TTBR0 + 4, A830_SMMU_CB_TTBR1, A830_SMMU_CB_TTBR1_HI, A830_SMMU_CB_TCR,
                             A830_SMMU_CB_CONTEXTIDR, A830_SMMU_CB_MAIR0, A830_SMMU_CB_MAIR1, A830_SMMU_CB_FSR,
                             A830_SMMU_CB_FAR, A830_SMMU_CB_FAR_HI, A830_SMMU_CB_FSYNR0};

// Io: A840CxProbe::Recorder (load, store, record, quiet). Raw: read,
// delay, uint64_t ticks() (CNTVCT_EL0) and uint32_t frequency()
// (CNTFRQ_EL0). Returns false if any access was refused.
template<class Io, class Raw> bool run(Io &io, Raw &raw) {
    bool ok = true;
    uint32_t v, reset = 0;
    for (auto dw : status) ok = io.load(gmuPa(dw), v) && ok;
    ok = io.load(gmuPa(A8XX_GMUCX_CM3_SYSRESET), reset) && ok;
    for (auto dw : tcm) {
        if (!(reset & 1)) break;
        uint32_t was = 0;
        const uint32_t pa = gmuPa(dw);
        if (!io.load(pa, was)) { ok = false; continue; }
        ok = io.store(pa, pattern) && io.load(pa, v) && io.store(pa, was) && io.load(pa, v) && ok;
    }

    // Untraced between the samples: four loads, one wait.
    uint32_t a = 0, b = 0;
    const uint32_t lo = gmuPa(A8XX_GMUCX_AO_COUNTER_LO);
    const uint64_t t0 = raw.ticks();
    const bool first = raw.read(lo, a);
    raw.delay(waitUs);
    const bool second = raw.read(lo, b);
    const uint64_t t1 = raw.ticks();
    ok = first && second && ok;
    io.record({timeMagic, first && second ? b - a : 0, uint32_t(t1 - t0), raw.frequency()});

    using namespace BaldurGpuBoard;
    uint32_t reads = 0, zeros = 0, refused = 0, untraced = 0, traced = 0;
    auto get = [&](uint32_t offset, uint32_t &word) {
        ++reads;
        const auto r = io.quiet(smmuBase + offset, word, traced < smmuTraced);
        if (r == Io::Refused) ++refused;
        else if (!word) ++zeros;
        else if (r == Io::Traced) ++traced;
        else ++untraced;
        return r != Io::Refused;
    };
    uint32_t id0 = 0, id1 = 0, word;
    for (auto offset : gr0) {
        get(offset, word);
        if (offset == A830_SMMU_GR0_IDR0) id0 = word;
        if (offset == A830_SMMU_GR0_IDR1) id1 = word;
    }
    const unsigned groups = A830_SMMU_IDR0_NUMSMRG(id0), banks = A830_SMMU_IDR1_NUMCB(id1);
    const unsigned pages = A830_SMMU_GLOBAL_PAGES(id1);
    // Only the geometry Linux reported (24 groups, 21 banks, 4 KiB pages)
    // and only pages inside the reg window.
    if (groups == streamGroups && banks == contextBanks && !(id1 & A830_SMMU_IDR1_PAGESIZE_64K) &&
        A830_SMMU_CB_OFF(pages, banks) <= smmuBytes) {
        for (unsigned i = 0; i < groups; ++i) get(A830_SMMU_GR0_SMR(i), word), get(A830_SMMU_GR0_S2CR(i), word);
        for (unsigned i = 0; i < banks; ++i)
            get(A830_SMMU_GR1_CBAR(i), word), get(A830_SMMU_GR1_CBFRSYNRA(i), word), get(A830_SMMU_GR1_CBA2R(i), word);
        for (unsigned i = 0; i < banks; ++i)
            for (auto offset : bank) get(A830_SMMU_CB_OFF(pages, i) + offset, word);
    } else ok = false;
    io.record({smmuMagic, reads, zeros, (refused << 16) | untraced});
    return ok && !refused;
}
}
