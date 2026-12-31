// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "A840Power.h"
#include "A840Clx.h"
#include "A840GmuInit.h"
#include "A840Qmp.h"
#include "../Sm8750Gpu/adreno830/A830Hfi.h"

// Cold start for the full y38 configuration (a6xx_hfi.c:1150-1182).
// Exclusive owner of a fresh Linux-layout transport until completion. Never
// enter the A830 start/perf policy. An interrupted sequence needs a GMU reset
// and a new instance, even if the last command was only a frequency vote.
class A840Startup {
public:
    enum class Step : uint8_t {
        Idle, Prepare, Perf, Bandwidth, AcdEnable, Acd, ClxEnable, Clx,
        LimitsEnable, Limits, Ifpc, Core, Start, Vote, Complete, FaultIrq
    };
    struct FaultIo {
        void *context;
        bool (*write)(void *, A840Windows::Address, uint32_t);
        bool (*enable)(void *, uint32_t);
    };
    Step step() const { return step_; }
    uint32_t status() const { return status_; }
    // The last reply as received: its header and length (0 before one).
    uint32_t reply() const { return reply_; }
    uint8_t replyDwords() const { return replyDwords_; }

    bool prepare(const A840Profile &profile, const A840PowerInputs &rails, const A840ClxInput &clx) {
        if (step_ != Step::Idle) return false;
        step_ = Step::Prepare;
        prepared_ = a840Power(profile, rails, power_) && power_.acd[0] && a840Clx(clx, clx_);
        return prepared_;
    }
    uint32_t acdMask() const { return prepared_ ? power_.acd[A830_HFI_ACD_ENABLE_IDX] : 0; }

    IOReturn run(A830Hfi &hfi, const A840GmuInit &gmu, const FaultIo &irq, const A840Qmp &qmp, const A840Profile &profile,
                 const A840PowerInputs &rails, const A840ClxInput &clx)
    {
        if (step_ != Step::Idle || !ready(hfi, gmu, irq, qmp)) return kIOReturnNotReady;
        if (!prepare(profile, rails, clx)) return kIOReturnBadArgument;
        return sendPrepared(hfi, gmu, irq, qmp);
    }

    IOReturn sendPrepared(A830Hfi &hfi, const A840GmuInit &gmu, const FaultIo &irq, const A840Qmp &qmp) {
        if (step_ != Step::Prepare || !prepared_ || !ready(hfi, gmu, irq, qmp))
            return kIOReturnNotReady;
        constexpr auto feature = A830_HFI_HDR(A830_HFI_H2F_FEATURE_CTRL, A830_HFI_MSG_CMD, 4, 0);
        const uint32_t acd[] = {feature, A830_HFI_FEATURE_ACD, 1, 0};
        const uint32_t ifpc[] = {feature, A830_HFI_FEATURE_IFPC, 1, A830_HFI_IFPC_HYSTERESIS};
        const uint32_t core[] = {A830_HFI_HDR(A830_HFI_H2F_CORE_FW_START, A830_HFI_MSG_CMD, 2, 0), 0};
        const uint32_t start[] = {A830_HFI_HDR(A830_HFI_H2F_START, A830_HFI_MSG_CMD, 1, 0)};
        const struct { Step step; const uint32_t *data; } commands[] = {
            {Step::Perf, power_.perf}, {Step::Bandwidth, power_.bw.words},
            {Step::AcdEnable, acd}, {Step::Acd, power_.acd},
            {Step::ClxEnable, clx_.enable}, {Step::Clx, clx_.table},
            {Step::LimitsEnable, clx_.enableLimits}, {Step::Limits, clx_.limits},
            {Step::Ifpc, ifpc}, {Step::Core, core}, {Step::Start, start}, {Step::Vote, power_.initial}
        };
        for (const auto &command : commands) {
            // y38 a6xx_gmu.c:1416-1429. Enable only the firmware fault
            // before the first DCVS vote. Replies still use polling.
            if (command.step == Step::Vote) {
                step_ = Step::FaultIrq;
                A840Windows::Address addr{};
                if (!A840Windows::gmu(A8XX_GMUCX_GMU2HOST_INTR_CLR, addr) ||
                    !irq.write(irq.context, addr, ~0u) ||
                    !A840Windows::gmu(A8XX_GMUCX_GMU2HOST_INTR_MASK, addr) ||
                    !irq.write(irq.context, addr, ~A830_GMU2HOST_CM3_FAULT_LINUX) ||
                    !irq.enable(irq.context, BaldurGpuBoard::hfiIrq) ||
                    !hfi.faultMonitorClear()) return kIOReturnIOError;
            }
            step_ = command.step;
            const uint8_t id = A830_HFI_HDR_ID(command.data[0]);
            const uint8_t size = A830_HFI_HDR_DWORDS(command.data[0]);
            A830HfiAck ack{};
            const auto rc = hfi.send(id, command.data + 1, size - 1, &ack);
            // y38 consumes the third word. Also reject nonzero extended
            // FEATURE_CTRL status. Never accept a header-only response.
            status_ = ack.error;
            reply_ = ack.words[0];
            replyDwords_ = ack.dwords;
            if (rc != kIOReturnSuccess) return rc;
            if (!validReply(hfi, ack)) return kIOReturnIOError;
            if (id == A830_HFI_H2F_FEATURE_CTRL && ack.dwords > 3) status_ = ack.words[3];
            if (status_) return kIOReturnIOError;
        }
        step_ = Step::Complete;
        return kIOReturnSuccess;
    }

    // The start's last command again for another row of the perf table: y38
    // __a6xx_gmu_set_freq on the path this GPU takes (a6xx_gmu.c:173-243, the
    // AB vote of :191 is a750's) sends GX_BW_PERF_VOTE {1, perf index, its
    // bandwidth index} and waits for the acknowledgement. Only after a
    // Complete start. A failure says nothing about the level in force: the
    // caller stops voting (A830Hfi::perfVote would report success without
    // sending: its own start never ran here).
    IOReturn vote(A830Hfi &hfi, uint32_t level) {
        if (step_ != Step::Complete || !level || level >= power_.gx_count) return kIOReturnBadArgument;
        const uint32_t data[] = {1, level, power_.bus[level]};
        A830HfiAck ack{};
        const auto rc = hfi.send(A830_HFI_H2F_GX_BW_PERF_VOTE, data, 3, &ack);
        if (rc != kIOReturnSuccess) return rc;
        return validReply(hfi, ack) && !ack.error ? kIOReturnSuccess : kIOReturnIOError;
    }
    // The row the start voted for, and the number of rows (row 0 is off).
    uint32_t bootLevel() const { return prepared_ ? power_.initial[2] : 0; }
    uint32_t levels() const { return prepared_ ? power_.gx_count : 0; }
    // A row's clock, above the start's too (0: no such row). Its bandwidth goes with the GMU's vote (power_.bus), whatever
    // the host voted, as in y38 (a6xx_gmu.c:227-243).
    uint32_t khz(uint32_t row) const { return row && row < levels() ? power_.gx[row].khz : 0; }
    // Frequency order alone does not imply bandwidth order.
    uint32_t activeKhz(uint32_t row) const {
        if (!row || row > bootLevel()) return 0;
        const auto *peak = power_.bw.kbps;
        return peak[power_.bus[row]] <= peak[power_.bus[bootLevel()]] ? power_.gx[row].khz : 0;
    }

    // y38 a6xx_hfi.h:62-77 reserves 16 payload words after header, echoed
    // request and error. Check wire size before any truncation. y38 never
    // reads the reply's own ID (a6xx_hfi.c:167-224, HFI_F2H_MSG_ACK 126 is
    // defined but unused). This firmware puts the request's ID there: M3c
    // round 17 (Y700.md record 29) read PERF_TABLE's ACK as 0x0001030f.
    static bool validReply(const A830Hfi &hfi, const A830HfiAck &ack) {
        return hfi.faultMonitorClear() && !hfi.stats().info_bit23 && !hfi.stats().malformed &&
               ack.dwords >= 3 && A830_HFI_HDR_DWORDS(ack.words[0]) <= 19 &&
               A830_HFI_HDR_ID(ack.words[0]) == A830_HFI_HDR_ID(ack.words[1]);
    }

private:
    friend class A840ColdBoot;
    static bool ready(const A830Hfi &hfi, const A840GmuInit &gmu, const FaultIo &irq, const A840Qmp &qmp) {
        return qmp.acknowledged() && irq.write && irq.enable && gmu.state() == A840GmuInit::State::Ready &&
               hfi.freshLinuxQueue(gmu.hfiIova());
    }
    Step step_ = Step::Idle;
    bool prepared_ = false;
    uint32_t status_ = 0, reply_ = 0;
    uint8_t replyDwords_ = 0;
    A840Power power_{};
    A840Clx clx_{};
};
