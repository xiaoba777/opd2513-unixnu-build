// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Memory.h"

// A840 cold-load boundary, y38 a6xx_gmu.c:990-1087,308-363,823-835.
// Call only after clocks, power, QMP, VM, firmware and HFI queue preparation.
// No mapped IO implementation here. The injected backend receives only
// checked addresses and must report failures, including poll timeouts.
class A840GmuInit {
public:
    enum class State { Idle, Layout, Config, Version, Reset, Cm3Wait, HfiInit, HfiWait, Barrier, Ready };
    State state() const { return state_; }
    uint32_t version() const { return version_; }
    uint32_t hfiIova() const { return hfiIova_; }

    template<class Io>
    bool start(Io &io, uint32_t pageBytes, uint64_t log, uint64_t hfi, uint32_t expectedCore = 0) {
        if (state_ != State::Idle) return false;
        state_ = State::Layout;
        A840Memory::Plan plan{};
        if (!A840Memory::plan(pageBytes, log, hfi, plan)) return false;
        hfiIova_ = plan.hfi.iova;
        state_ = State::Config;
        using W = A840Windows;
        W::Address addr{};
        const auto gmu = [&](uint32_t dw, uint32_t value) {
            return W::gmu(dw, addr) && io.write(addr, value);
        };
        const auto gbif = [&](uint32_t dw, uint32_t value) {
            return W::gbif(dw, addr) && io.write(addr, value);
        };
        if (!gmu(A8XX_GMUCX_CM3_FW_INIT_RESULT, 0) ||
            !gmu(A8XX_GMUCX_CM3_BOOT_CONFIG, A830_GMU_CM3_BOOT_CONFIG_VALUE) ||
            !gmu(A8XX_GMUCX_HFI_QTBL_ADDR, hfiIova_) || !gmu(A8XX_GMUCX_HFI_QTBL_INFO, 1) ||
            !gmu(A8XX_GMUAO_AHB_FENCE_RANGE_0, A830_AHB_FENCE_RANGE_VALUE) ||
            !gmu(A8XX_GMUCX_CM3_CFG, A830_GMU_CM3_CFG_VALUE) ||
            !gmu(A8XX_GMUCX_GENERAL_10, BaldurGpuBoard::gmuChipId) ||
            !gmu(A8XX_GMUCX_GENERAL_8, plan.logConfig())) return false;
        for (unsigned i = 0; i < 4; ++i)
            if (!gbif(A8XX_GBIF_QSB_SIDE(i), A830_GBIF_QSB_SIDE_VALUE)) return false;
        // First the last catalog entry, then the common A8xx setting.
        if (!gbif(A8XX_GBIF_CX_CONFIG, A830_GBIF_CX_CONFIG_VALUE) ||
            !gbif(A8XX_GBIF_CX_CONFIG, A830_GBIF_CX_CONFIG_VALUE) ||
            !gmu(A8XX_GMUCX_MRC_GBIF_QOS_CTRL, 0x33) ||
            !gmu(A8XX_GMUCX_SYS_BUS_CONFIG, 1) || !gmu(A8XX_GMUCX_ICACHE_CONFIG, 1) ||
            !gmu(A8XX_GMUCX_DCACHE_CONFIG, 1)) return false;
        state_ = State::Version;
        if (!W::gmu(A8XX_GMU_DTCM_CORE_FW_VERSION, addr) || !io.read(addr, version_) ||
            version_ <= 0x20010004 || version_ == 0xffffffffu ||
            (expectedCore && version_ != expectedCore)) return false;
        state_ = State::Reset;
        if (!gmu(A8XX_GMUCX_CM3_SYSRESET, A830_GMU_CM3_SYSRESET_ASSERT) ||
            !gmu(A8XX_GMUCX_GENERAL_9, 0) ||
            !gmu(A8XX_GMUCX_CM3_SYSRESET, A830_GMU_CM3_SYSRESET_RELEASE)) return false;
        state_ = State::Cm3Wait;
        if (!W::gmu(A8XX_GMUCX_CM3_FW_INIT_RESULT, addr) ||
            !io.poll(addr, A830_GMU_FW_INIT_READY, A830_GMU_FW_INIT_MASK, 100, 100000)) return false;
        state_ = State::HfiInit;
        if (!gmu(A8XX_GMUCX_HFI_CTRL_INIT, A830_GMU_HFI_CTRL_INIT_VALUE)) return false;
        state_ = State::HfiWait;
        if (!W::gmu(A8XX_GMUCX_HFI_CTRL_STATUS, addr) ||
            !io.poll(addr, A830_GMU_HFI_CTRL_STATUS_READY, 1, 100, 10000)) return false;
        state_ = State::Barrier;
        if (!io.barrier()) return false;
        state_ = State::Ready;
        return true;
    }
private:
    State state_ = State::Idle;
    uint32_t version_ = 0, hfiIova_ = 0;
};
