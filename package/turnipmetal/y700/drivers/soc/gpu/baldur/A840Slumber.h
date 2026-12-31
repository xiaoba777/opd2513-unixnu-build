// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Gx.h"
#include "A840Startup.h"

// Normal shutdown only. y38 a6xx_gmu.c:1461-1529. The owner must serialize
// this with submission, drain GPU work and retain CX, clocks, IRQs and DMA
// mappings until the result is known. No perf-counter OOB is held at boot.
// On failure the stage identifies the handoff to platform recovery. Never
// infer that collapsing a domain is safe from an unconfirmed sleep request.
class A840Slumber {
public:
    enum class Step { New, Handshake, Idle, Clients, Arbiter, Notify, Busy, Queues,
                      Interrupts, Reset, Sleep, Asleep };
    Step step() const { return step_; }

    template<class Io>
    bool run(Io &io, A830Hfi &hfi, A840Gx &gx) {
        if (step_ != Step::New) return false;
        step_ = Step::Handshake;
        using W = A840Windows;
        W::Address a{};
        auto healthy = [&] { return hfi.faultMonitorClear() && !io.faulted(); };
        if (!healthy()) return false;
        // y38 requires one complete GPU handshake even if no job was run.
        if (gx.state() == A840Gx::State::Idle && !gx.run(io, [] { return true; })) return false;
        if (gx.state() != A840Gx::State::Released || gx.error() != A840Gx::Error::None) return false;
        auto put = [&](uint32_t reg, uint32_t value) {
            return W::gmu(reg, a) && io.write(a, value);
        };
        auto get = [&](uint32_t reg, uint32_t &v) {
            return W::gmu(reg, a) && io.read(a, v) && v != UINT32_MAX;
        };
        // Keep the existing driver bounds for spin_until. The explicit CX
        // and RSCC polls below use y38 a6xx_gmu.c:1497-1500,672-675.
        auto wait = [&](uint32_t timeout, auto sample) {
            const uint64_t start = io.nowUs();
            for (unsigned n = 0; n <= timeout / A830_POLL_STEP_US; ++n) {
                bool done = false;
                // The clock before the sample, and a sample that is done is done, however late this thread came to take it (A840Gx.h).
                const bool over = io.nowUs() - start >= timeout;
                if (!healthy() || !sample(done) || !healthy()) return false;
                if (done) return true;
                if (over || n == timeout / A830_POLL_STEP_US || !io.delay(A830_POLL_STEP_US)) return false;
            }
            return false;
        };
        step_ = Step::Idle;
        // a6xx_catalog.c:2536-2540, a6xx_gmu.c:144-158,277-305.
        if (!wait(A830_T_LOWEST_IDLE_US, [&](bool &done) {
            uint32_t state, power;
            if (!get(A8XX_GMUCX_RPMH_POWER_STATE, state)) return false;
            if (state != A830_GMU_RPMH_POWER_STATE_IFPC) return true;
            if (!get(A8XX_GMUCX_GFX_PWR_CLK_STATUS, power)) return false;
            done = (power & A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF) != 0;
            return true;
        })) return false;

        // y38 a8xx_gpu.c:1294-1316, non-hung path. Never touch GX RBBM.
        W::Address halt{}, ack{};
        if (!W::gbif(A8XX_GBIF_HALT, halt) || !W::gbif(A8XX_GBIF_HALT_ACK, ack)) return false;
        auto drain = [&](Step step, uint32_t mask) {
            step_ = step;
            return io.write(halt, mask) && wait(A830_T_GBIF_HALT_US, [&](bool &done) {
                uint32_t bits;
                if (!io.read(ack, bits) || bits == UINT32_MAX) return false;
                done = (bits & mask) == mask;
                return true;
            });
        };
        const bool halted = drain(Step::Clients, A8XX_GBIF_HALT_CLIENT) &&
                            drain(Step::Arbiter, A8XX_GBIF_HALT_ARB);
        if (!io.write(halt, 0) || !halted || !healthy()) return false;

        // a6xx_gmu.c:569-625 and a6xx_hfi.c:1107-1116. Both cleanup writes
        // are required even when PREPARE_SLUMBER returns a firmware error.
        step_ = Step::Notify;
        if (!put(A8XX_GMUCX_POWER_COUNTER_ENABLE, 0)) return false;
        const uint32_t payload[2] = {};
        A830HfiAck reply{};
        const auto rc = hfi.send(A830_HFI_H2F_PREPARE_SLUMBER, payload, 2, &reply);
        const bool fence = put(A8XX_GMUAO_AHB_FENCE_CTRL, 0);
        const bool veto = put(A8XX_GMUCX_CX_FALNEXT_INTF, A830_GMU_CX_FAL_VETO);
        if (!fence || !veto || rc || !A840Startup::validReply(hfi, reply) || reply.error) return false;

        step_ = Step::Busy;
        constexpr unsigned pollUs = 10000; // a6xx_gmu.c:1497,674
        if (!wait(pollUs, [&](bool &done) {
            uint32_t status;
            if (!get(A8XX_GMUAO_GPU_CX_BUSY_STATUS, status)) return false;
            done = !(status & A830_GMU_CX_BUSY_LINUX);
            return true;
        })) return false;
        step_ = Step::Queues;
        if (!hfi.retireLinuxQueue()) return false;
        step_ = Step::Interrupts;
        // disableIrq must also synchronize with in-flight handlers.
        if (!io.disableIrq(BaldurGpuBoard::gmuIrq) || !io.disableIrq(BaldurGpuBoard::hfiIrq) ||
            !put(A8XX_GMUAO_AO_HOST_INTERRUPT_MASK, UINT32_MAX) ||
            !put(A8XX_GMUCX_GMU2HOST_INTR_MASK, UINT32_MAX) || !healthy()) return false;
        // ArmCpu can still have a pending delivery outside the closed ISR
        // gate. Sample both sources while CX is held, before reset erases
        // evidence. Leave status, MSGQ and OOB replies untouched for recovery.
        uint32_t ao, info;
        constexpr uint32_t cm3 = A830_GMU2HOST_CM3_FAULT | A830_GMU2HOST_CM3_FAULT_LINUX;
        if (!get(A8XX_GMUAO_AO_HOST_INTERRUPT_STATUS, ao) || (ao & A830_GMU_AO_WDOG_BITE) ||
            !get(A8XX_GMUCX_GMU2HOST_INTR_INFO, info) || (info & cm3) || !healthy()) return false;
        step_ = Step::Reset;
        if (!put(A8XX_GMUCX_CM3_SYSRESET, A830_GMU_CM3_SYSRESET_ASSERT) || !io.barrier()) return false;

        step_ = Step::Sleep;
        W::Address status{};
        if (!W::rscc(A8XX_RSCC_RSC_STATUS0_DRV0, status) ||
            !put(A8XX_GMUAO_RSCC_CONTROL_REQ, A830_GMU_RSCC_CONTROL_SLEEP)) return false;
        const bool slept = wait(pollUs, [&](bool &done) {
            uint32_t bits;
            if (!io.read(status, bits) || bits == UINT32_MAX) return false;
            done = (bits & (1u << 30)) != 0; // a6xx_gmu.c:669-675, A840 only
            return true;
        });
        if (!put(A8XX_GMUAO_RSCC_CONTROL_REQ, 0) || !io.barrier() || !slept || !healthy()) return false;
        step_ = Step::Asleep;
        return true;
    }

private:
    Step step_ = Step::New;
};
