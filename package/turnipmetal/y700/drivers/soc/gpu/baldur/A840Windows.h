// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../Sm8750Gpu/adreno830/A830Regs.h"
#include "BaldurGpuBoard.h"
#include "A840HwInit.h"

// Address arithmetic only. baldur_gpu.extract(abl.dtb) reports a 0x68000-byte
// GMU resource overlapping GPUCC, CX and the SMMU. Never map that whole span.
// Only the A8xx register numbers below are shared with the 830.
struct A840Windows {
    static constexpr uint64_t gpuBase = BaldurGpuBoard::gpuBase, gmuBase = BaldurGpuBoard::gmuBase;
    static constexpr uint64_t rsccBase = BaldurGpuBoard::rsccBase, gpuccBase = BaldurGpuBoard::gpuccBase;

    enum Kind { Invalid, Itcm, Dtcm, GmuCx, GmuAo, Rscc, Gbif, Gx };
    // Byte offsets use gmuBase, except Rscc (rsccBase), Gbif and Gx (gpuBase).
    struct Address { Kind kind; uint32_t offset; uint64_t physical; };

    // Of them a start of the CP writes these (A840CpStart).
    static constexpr bool gbifCp(uint32_t dw) {
        return dw == A8XX_GBIF_HALT || dw == A8XX_GBIF_SCACHE_CNTL0 || dw == A8XX_GBIF_SCACHE_CNTL1;
    }
    static constexpr bool gbif(uint32_t dw, Address &out) {
        if (dw != A8XX_GBIF_CX_CONFIG && !gbifCp(dw) && dw != A8XX_GBIF_HALT_ACK &&
            (dw < A8XX_GBIF_QSB_SIDE0 || dw > A8XX_GBIF_QSB_SIDE3))
            return false;
        out = {Gbif, 4 * dw, gpuBase + 4 * dw};
        return true;
    }

    // GX registers. A840Controller lets them through only inside an A840Gx
    // interval that saw GFX_PWR_CLK_STATUS[1:0] clear (A830Regs.h:504).
    // Reads: the cold-state probe's list plus what A830Cp's start, idle
    // check and stall dump read (A830Cp.cpp:318-330,331-344,420-447), the
    // per-pipe IB1 state after A840CpStart::submitIb, and every register
    // hw_init writes and y38's power-up lists (plain configuration, none read-to-clear).
    // Nothing secure: RBBM_SECVID_TRUST_CNTL (0xf400) lies inside the high
    // span but stays out of both lists (A830Regs.h:144).
    // Two spans, since one would cover GBIF (0x3c00-0x3c46, its own page and
    // mapping) and RSCC (rscc_gpu_offset): the low one from
    // RBBM_GBIF_CLIENT_QOS_CNTL through UCHE_CCHE_LPAC_GMEM_RANGE_MIN_HI, the
    // high one from GRAS_TSEFE_DBG_ECO_CNTL through RBBM_SECVID_TSB_CNTL.
    static constexpr uint32_t cpIb1InitSize = 0x00903u; // Mesa a6xx.xml REG_A8XX_CP_IB1_INIT_SIZE
    static constexpr uint32_t gxFirst = 0x00008u, gxLast = A840HwInit::lpacGmemHi;
    static_assert(gxLast / 1024 == A8XX_UCHE_CCHE_GC_GMEM_RANGE_MIN_HI / 1024);
    static constexpr uint32_t gxHighFirst = 0x08600u, gxHighLast = A8XX_RBBM_SECVID_TSB_CNTL;
    static_assert((4ull * (gxLast + 1) + 4095) / 4096 * 4096 <= 4ull * A8XX_GBIF_CX_CONFIG);
    static_assert(4ull * gxHighFirst / 4096 * 4096 >= (4ull * A8XX_GBIF_HALT_ACK + 4096) / 4096 * 4096 &&
                  4ull * (gxHighLast + 1) <= rsccBase - gpuBase);
    static constexpr bool span(uint32_t dw) {
        return (dw >= gxFirst && dw <= gxLast) || (dw >= gxHighFirst && dw <= gxHighLast);
    }
    // The registers y38 hw_init writes (a8xx_gpu.c:621-848) other than
    // through the GMU and GBIF: the halt, SECVID TSB, the UCHE and GMEM
    // ranges, the counters, UBWC, the bicubic weights, the non-context
    // table, the hang detector, CP protection, the per-pipe APRIV and
    // interrupt masks, the global masks (A840HwInit.h, A840CpStart).
    static constexpr bool hwInit(uint32_t dw) {
        switch (dw) {
        case A8XX_RBBM_GBIF_HALT: case A8XX_RBBM_SECVID_TSB_CNTL: case A8XX_RBBM_SECVID_TSB_TRUSTED_BASE:
        case A8XX_RBBM_SECVID_TSB_TRUSTED_BASE_HI: case A8XX_RBBM_SECVID_TSB_TRUSTED_SIZE:
        case A8XX_RBBM_PERFCTR_GPU_BUSY_MASKED:
        case A8XX_UCHE_CCHE_GC_GMEM_RANGE_MIN: case A8XX_UCHE_CCHE_GC_GMEM_RANGE_MIN_HI:
        case A8XX_SP_HLSQ_GC_GMEM_RANGE_MIN: case A8XX_SP_HLSQ_GC_GMEM_RANGE_MIN_HI:
        case A8XX_UCHE_TRAP_BASE: case A8XX_UCHE_TRAP_BASE_HI: case A8XX_UCHE_WRITE_THRU_BASE:
        case A8XX_UCHE_WRITE_THRU_BASE_HI: case A8XX_UCHE_CCHE_TRAP_BASE: case A8XX_UCHE_CCHE_TRAP_BASE_HI:
        case A8XX_UCHE_CCHE_WRITE_THRU_BASE: case A8XX_UCHE_CCHE_WRITE_THRU_BASE_HI:
        case A8XX_RBBM_PERFCTR_CNTL: case A8XX_RBBM_SLICE_PERFCTR_CNTL: case A8XX_CP_PERFCTR_CP_SEL(0):
        case A8XX_GRAS_NC_MODE_CNTL: case A8XX_RB_CCU_NC_MODE_CNTL: case A8XX_RB_CMP_NC_MODE_CNTL:
        case A8XX_SP_NC_MODE_CNTL: case A8XX_TPL1_NC_MODE_CNTL: case A8XX_UCHE_CLIENT_PF:
        case A8XX_RBBM_INTERFACE_HANG_INT_CNTL: case A8XX_RBBM_SLICE_INTERFACE_HANG_INT_CNTL:
        case A8XX_CP_PROTECT_CNTL_PIPE: case A8XX_CP_PROTECT_PIPE(15):
        case A8XX_RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE: case A8XX_CP_APRIV_CNTL_PIPE:
        case A8XX_CP_INTERRUPT_STATUS_MASK_PIPE: case A8XX_CP_HW_FAULT_STATUS_MASK_PIPE:
        case A8XX_CP_INTERRUPT_STATUS_MASK_GLOBAL: case A8XX_RBBM_INT_0_MASK:
            return true;
        }
        if (dw >= A8XX_TPL1_BICUBIC_WEIGHTS_TABLE(0) &&
            dw < A8XX_TPL1_BICUBIC_WEIGHTS_TABLE(sizeof A840HwInit::bicubic / 4)) return true;
        if (dw >= A8XX_CP_PROTECT_GLOBAL(0) &&
            dw < A8XX_CP_PROTECT_GLOBAL(sizeof A840HwInit::protect / 4)) return true;
        for (const auto &r : A840HwInit::nonctxt)
            if (r.offset == dw) return true;
        return false;
    }
    // Read-only where not already programmed by hwInit. Never include these in cp()'s write set.
    static constexpr bool restoreRead(uint32_t dw) {
        for (auto r : A840HwInit::ifpc) if (dw == r) return true;
        for (auto r : A840HwInit::pwrup) if (dw == r) return true;
        for (auto r : A840HwInit::dynamic) if (dw == r.offset) return true;
        return false;
    }
    static constexpr bool gx(uint32_t dw, Address &out) {
        bool known = false;
        switch (dw) {
        case A8XX_RBBM_GBIF_HALT: case A8XX_RBBM_STATUS: case A8XX_RBBM_STATUS1:
        case A8XX_RBBM_INT_0_STATUS: case A8XX_RBBM_CLOCK_CNTL_GLOBAL: case A8XX_CP_RB_CNTL:
        case A8XX_RBBM_CGC_GLOBAL_LOAD_CMD: case A8XX_RBBM_CGC_P2S_TRIG_CMD: case A8XX_RBBM_CGC_P2S_STATUS:
        case A8XX_CP_RB_RPTR: case A8XX_CP_RB_WPTR: case A8XX_CP_SQE_CNTL:
        case A8XX_CP_APERTURE_CNTL_HOST: case A8XX_CP_INTERRUPT_STATUS_GLOBAL:
        case A8XX_CP_RB_BASE: case A8XX_CP_RB_BASE + 1: case A8XX_CP_RB_RPTR_ADDR: case A8XX_CP_RB_RPTR_ADDR + 1:
        case A8XX_CP_RB_RPTR_ADDR_BV: case A8XX_CP_RB_RPTR_ADDR_BV + 1: case A8XX_CP_RB_RPTR_BV:
        case A8XX_CP_SQE_INSTR_BASE: case A8XX_CP_SQE_INSTR_BASE + 1: case A8XX_CP_CP2GMU_STATUS:
        case A8XX_CP_RL_ERROR_DETAILS_0: case A8XX_CP_RL_ERROR_DETAILS_1: case A8XX_CP_APRIV_CNTL_PIPE:
        case A8XX_CP_PROTECT_STATUS_PIPE: case A8XX_CP_HW_FAULT_STATUS_PIPE: case A8XX_CP_INTERRUPT_STATUS_PIPE:
        case A8XX_CP_PIPE_STATUS_PIPE: case A8XX_CP_SQE_STATUS_PIPE: case A8XX_CP_SQE_STAT_ADDR_PIPE:
        case A8XX_CP_SQE_STAT_DATA_PIPE: case A8XX_CP_IB1_BASE: case A8XX_CP_IB1_BASE_HI:
        case A8XX_CP_IB1_REM_SIZE: case cpIb1InitSize:
            known = true;
        }
        if (!span(dw) || !(known || contextSwitch(dw) || hwInit(dw) || restoreRead(dw))) return false;
        out = {Gx, 4 * dw, gpuBase + 4 * dw};
        return true;
    }
    // The GX writes of the first CP start (A840CpStart): hw_init above,
    // then A830Cp's microcode base, ring registers, SQE start, fenced WPTR
    // and the dump's SQE_STAT index. The AQE base stays out: only the SQE
    // is loaded. A840Controller allows them only inside withCp.
    static constexpr bool cp(uint32_t dw) {
        switch (dw) {
        case A8XX_CP_APERTURE_CNTL_HOST:
        case A8XX_CP_SQE_INSTR_BASE: case A8XX_CP_SQE_INSTR_BASE + 1:
        case A8XX_CP_RB_BASE: case A8XX_CP_RB_BASE + 1: case A8XX_CP_RB_CNTL:
        case A8XX_CP_RB_RPTR_ADDR: case A8XX_CP_RB_RPTR_ADDR + 1:
        case A8XX_CP_RB_RPTR_ADDR_BV: case A8XX_CP_RB_RPTR_ADDR_BV + 1:
        case A8XX_CP_SQE_CNTL: case A8XX_CP_RB_WPTR: case A8XX_CP_SQE_STAT_ADDR_PIPE:
        // y38 a8xx_set_hwcg, the end of hw_init (A840CpStart::gateClocks)
        case A8XX_RBBM_CLOCK_CNTL_GLOBAL: case A8XX_RBBM_CGC_GLOBAL_LOAD_CMD: case A8XX_RBBM_CGC_P2S_TRIG_CMD:
            return true;
        }
        return hwInit(dw) || contextSwitch(dw);
    }
    // baldur-gpu-rings=2, y38 a8xx_preempt.c: CP_CONTEXT_SWITCH_CNTL, SMMU_INFO and PRIV_NON_SECURE_RESTORE_ADDR, five words in a row. The
    // GMU's half of a switch is A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE.
    static constexpr uint32_t switchWords = 5;
    static_assert(A8XX_CP_CONTEXT_SWITCH_SMMU_INFO == A8XX_CP_CONTEXT_SWITCH_CNTL + 1 &&
                  A8XX_CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR == A8XX_CP_CONTEXT_SWITCH_CNTL + 3);
    static constexpr bool contextSwitch(uint32_t dw) {
        return dw >= A8XX_CP_CONTEXT_SWITCH_CNTL && dw < A8XX_CP_CONTEXT_SWITCH_CNTL + switchWords;
    }
    // The GMU's own clock gating registers a8xx_set_hwcg writes beside those.
    static constexpr bool cgc(uint32_t dw) {
        return dw == A8XX_GMUAO_CGC_MODE_CNTL || dw == A8XX_GMUAO_CGC_DELAY_CNTL || dw == A8XX_GMUAO_CGC_HYST_CNTL;
    }

    // Only the configuration words of counter 0, never the tick registers.
    static constexpr bool busyConfig(uint32_t dw) {
        return dw == A8XX_GMUAO_GPU_CX_BUSY_MASK || dw == A8XX_GMUCX_POWER_COUNTER_SELECT_XOCLK_0 ||
               dw == A8XX_GMUCX_POWER_COUNTER_ENABLE;
    }
    // GPU-relative dwords, including AO. See y38 a6xx_gmu.h:142-153 and
    // a6xx_gmu.c:2473-2503. Only the boot, status and shutdown subsets.
    static constexpr bool gmu(uint32_t dw, Address &out) {
        const uint64_t pa = gpuBase + 4ull * dw;
        if (pa < gmuBase || pa >= gpuccBase) return false;
        Kind kind = Invalid;
        if (dw >= A8XX_GMU_CM3_ITCM_START && dw < A8XX_GMU_CM3_ITCM_START + A8XX_GMU_TCM_DWORDS)
            kind = Itcm;
        else if (dw >= A8XX_GMU_CM3_DTCM_START && dw < A8XX_GMU_CM3_DTCM_START + A8XX_GMU_TCM_DWORDS)
            kind = Dtcm;
        else if (dw == A8XX_GMUCX_GFX_PWR_CLK_STATUS ||
                 dw == A8XX_GMUCX_RPMH_POWER_STATE || dw == A8XX_GMUCX_POWER_COUNTER_ENABLE ||
                 dw == A8XX_GMUCX_POWER_COUNTER_SELECT_XOCLK_0 ||
                 dw == A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0 || dw == A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0 ||
                 dw == A8XX_GMUCX_CX_FAL_INTF || dw == A8XX_GMUCX_CX_FALNEXT_INTF ||
                 dw == A8XX_GMUCX_CM3_SYSRESET || dw == A8XX_GMUCX_CM3_BOOT_CONFIG ||
                 dw == A8XX_GMUCX_CM3_FW_INIT_RESULT || dw == A8XX_GMUCX_CM3_CFG ||
                 dw == A8XX_GMUCX_GENERAL_8 || dw == A8XX_GMUCX_GENERAL_9 || dw == A8XX_GMUCX_GENERAL_10 ||
                 dw == A8XX_GMUCX_MRC_GBIF_QOS_CTRL || dw == A8XX_GMUCX_SYS_BUS_CONFIG ||
                 dw == A8XX_GMUCX_ICACHE_CONFIG || dw == A8XX_GMUCX_DCACHE_CONFIG ||
                 dw == A8XX_GMUCX_HFI_CTRL_STATUS || dw == A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE ||
                 (dw >= A8XX_GMUCX_HFI_QTBL_INFO && dw <= A8XX_GMUCX_HFI_CTRL_INIT) ||
                 (dw >= A8XX_GMUCX_GMU2HOST_INTR_CLR && dw <= A8XX_GMUCX_HOST2GMU_INTR_SET))
            kind = GmuCx;
        else if ((dw >= A8XX_GMUAO_AO_HOST_INTERRUPT_CLR && dw <= A8XX_GMUAO_RSCC_CONTROL_ACK) || cgc(dw) ||
                 dw == A8XX_GMUAO_GPU_CX_BUSY_STATUS || dw == A8XX_GMUAO_GPU_CX_BUSY_MASK ||
                 dw == A8XX_GMUAO_AHB_FENCE_CTRL || dw == A8XX_GMUAO_AHB_FENCE_RANGE_0 ||
                 dw == A8XX_GMUAO_AHB_FENCE_STATUS || dw == A8XX_GMUAO_RBBM_INT_UNMASKED_STATUS_SHADOW)
            kind = GmuAo;
        else return false;
        out = {kind, uint32_t(pa - gmuBase), pa};
        return true;
    }

    // GMU firmware addresses, y38 a6xx_gmu.c:894-931. Require the entire
    // nonempty block to stay in one 16 KiB bank even where the PAs touch.
    static constexpr bool tcm(uint32_t iova, uint32_t bytes, Address &out) {
        constexpr uint32_t bank = 4 * A8XX_GMU_TCM_DWORDS, data = 0x10004000;
        if (!bytes || bytes > bank || ((iova | bytes) & 3)) return false;
        const bool dtcm = iova >= data;
        const uint32_t off = dtcm ? iova - data : iova;
        if (off > bank - bytes) return false;
        return gmu((dtcm ? A8XX_GMU_CM3_DTCM_START : A8XX_GMU_CM3_ITCM_START) + off / 4, out);
    }

    // Local dwords, y38 a6xx_gmu.h:188-199, a6xx_gmu.c:1112-1143,2495-2502.
    // The TCS0 constant already includes the A8xx +4 dword adjustment.
    static constexpr bool rscc(uint32_t dw, Address &out) {
        if (dw != A8XX_RSCC_RSC_STATUS0_DRV0 && dw != A8XX_RSCC_SEQ_BUSY_DRV0) {
            if (dw < A8XX_RSCC_TCS0_DRV0_STATUS || dw >= A8XX_RSCC_TCS_DRV0_STATUS(A8XX_RSCC_TCS_COUNT) ||
                (dw - A8XX_RSCC_TCS0_DRV0_STATUS) % A8XX_RSCC_TCS_STRIDE) return false;
        }
        // OPD's GMU node starts below the RSCC window, so don't use gmuBase
        // as the RSCC upper bound. The generated OPD board header carries the
        // RSCC window size; keep the full check on the actual window.
        if (!BaldurGpuBoard::rsccBytes || 4ull * dw + 4 > BaldurGpuBoard::rsccBytes) return false;
        out = {Rscc, 4 * dw, rsccBase + 4 * dw};
        return true;
    }
};
