// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Icc.h"
#include "A840Tcs.h"
#include "BaldurGpuBoard.h"
#include "Sm8750Rpmh.h"

// One APSS DRV-2 ACTIVE transaction. The caller owns the shared DRV-2
// lock, the completion IRQ and the aggregate BCM votes. Only submit a batch
// from the authenticated board catalog. Empty slots give no such authority.
// Io performs ordered 32-bit accesses relative to appsRscBase. On Retain
// keep the controller and votes quarantined, even if no trigger was seen.
class A840Rsc final {
public:
    enum class Result { Refused, Complete, Retain };

    template<class Io> static Result submit(Io &io, const A840IccBatch &batch) {
        const auto copy = batch;
        if (!valid(copy)) return Result::Refused;
        Transfer<Io> t{io};
        if (t.send(copy)) return Result::Complete;
        return t.attempted ? Result::Retain : Result::Refused;
    }

private:
    static constexpr uint32_t base = BaldurGpuBoard::appsTcsOffset;
    static constexpr uint32_t irqEnable = base, irqStatus = base + 4, irqClear = base + 8;
    static constexpr uint32_t slots = A840Tcs::slots, stride = A840Tcs::stride;
    static constexpr uint32_t active = (1u << slots) - 1, ours = 1; // always TCS 0
    static constexpr uint32_t enable = A840Tcs::amcEnable, trigger = A840Tcs::amcTrigger;
    static constexpr unsigned count = 4;
    static_assert(slots == 3 && base >= 0x10 && !(base & 3) &&
                  uint64_t(base) + slots * stride <= BaldurGpuBoard::appsRscBytes);
    static_assert(BaldurGpuBoard::appsRscBase != 0 && !(BaldurGpuBoard::appsRscBase & 3) &&
                  BaldurGpuBoard::appsRscIrq >= 32 && BaldurGpuBoard::appsRscIrq < 1020);

    // y38 tcs.h:68-79, bcm-voter.c:128-189. VCD groups on this path are
    // [MC0], [SH1, SH0], [ACV]. Only their last commands commit and wait.
    static bool valid(const A840IccBatch &b) {
        constexpr uint32_t commit = 1u << 30, present = 1u << 29;
        constexpr uint32_t votes = Sm8750RpmhBcmVoteMask | (Sm8750RpmhBcmVoteMask << 14);
        static_assert(sizeof(b.cmd) / sizeof(b.cmd[0]) == count);
        if (b.response != 0xd) return false;
        for (unsigned i = 0; i < count; ++i) {
            const auto &c = b.cmd[i];
            if ((c.addr >> 16) != Sm8750CmdDbSlaveBcm || (c.addr & 3) ||
                (c.data & ~(commit | present | votes)) ||
                bool(c.data & present) != bool(c.data & votes) ||
                bool(c.data & commit) != bool(b.response & (1u << i))) return false;
            for (unsigned j = 0; j < i; ++j)
                if (c.addr == b.cmd[j].addr) return false;
        }
        return true;
    }

    // y38 rpmh-rsc.c:157-193. Byte offsets from the first TCS.
    struct Layout { uint32_t wait, ctl, status, cmds, msg, step; };

    template<class Io> struct Transfer {
        Io &io;
        bool attempted = false;
        Layout r{};

        bool read(uint32_t off, uint32_t &v) {
            return io.held() && io.read(off, v) && v != UINT32_MAX && io.held();
        }
        bool write(uint32_t off, uint32_t v) {
            if (!io.held()) return false;
            attempted = true;
            return io.write(off, v) && io.held();
        }
        bool delay(uint32_t us) {
            return io.held() && io.delay(us) && io.held();
        }
        bool expect(uint32_t off, uint32_t value, uint32_t mask = UINT32_MAX) {
            uint32_t v;
            return read(off, v) && (v & mask) == value;
        }
        // Bounded sync writes (rpmh-rsc.c:230-248). Never retry a write.
        bool sync(uint32_t off, uint32_t value) {
            if (!write(off, value)) return false;
            for (unsigned n = 0; n < A840Tcs::readbackTries; ++n) {
                uint32_t v;
                if (!read(off, v)) return false;
                if (v == value) return true;
                if (!delay(1)) return false; // y38 rpmh-rsc.c:230-246, write_tcs_reg_sync
            }
            return false;
        }
        bool idle() {
            // A stricter alternative to an in-flight resource ledger.
            // Never borrow a WAKE slot or acknowledge an inherited IRQ.
            for (unsigned i = 0; i < slots; ++i) {
                const uint32_t at = base + i * stride;
                if (!expect(at + r.ctl, 0) || !expect(at + r.cmds, 0) ||
                    !expect(at + r.wait, 0) || !expect(at + r.status, 1)) return false;
            }
            return expect(irqStatus, 0, active);
        }
        bool probe() {
            // rpmh-rsc.c:998-1005,1088-1097. DRV-2 requires enough slots
            // for ACTIVE/SLEEP/WAKE (3/2/2) and a single unsplit BCM batch.
            uint32_t id, config;
            if (!read(0, id) || !read(0xc, config)) return false;
            const auto major = (id >> 16) & 255, minor = (id >> 8) & 255;
            const auto tcs = (config >> 12) & 63, ncpt = (config >> 27) & 31;
            if (tcs < 7 || ncpt < count || ncpt > Sm8750RpmhMaxCommands) return false;
            // y38 rpmh-rsc.c:1094-1097: the v3 layout from major 3 on. The
            // Y700's DRV-2 reads 0x00040300 (Y700.md, M3c round 3).
            if (major >= 3) r = {0x20, 0x24, 0x28, 0x2c, 0x34, 24};
            else if (major == 2 && minor >= 7) r = {0x10, 0x14, 0x18, 0x1c, 0x30, 20};
            else return false;
            return idle();
        }
        bool complete() {
            // CMD_STATUS may still describe an older transaction. Wait for
            // a fresh IRQ using XNU's 100 ms bound (sm8750_rpmh.h).
            for (unsigned us = 0;; us += 10) {
                uint32_t v;
                if (!read(irqStatus, v) || (v & active & ~ours)) return false;
                if (v & ours) return true;
                if (us >= 100000 || !delay(10)) return false; // XNU sm8750_rpmh.h:1456-1467
            }
        }
        bool send(const A840IccBatch &batch) {
            uint32_t saved;
            if (!probe() || !read(irqEnable, saved) || !expect(irqStatus, 0, active)) return false;
            const uint32_t armed = saved | ours;
            if (saved != armed && !sync(irqEnable, armed)) return false;
            if (!expect(irqStatus, 0, active)) return false;

            // rpmh.c:381-395, rpmh-rsc.c:507-529. Batch wait is MSGID
            // RESP_REQ per command. Do not touch CMD_WAIT_FOR_CMPL.
            constexpr uint32_t withReply = A840Tcs::msgWrite, noReply = withReply & ~(1u << 8);
            for (unsigned i = 0; i < count; ++i) {
                const uint32_t off = base + r.msg + i * r.step;
                const uint32_t msg = (batch.response & (1u << i)) ? withReply : noReply;
                if (!sync(off, msg) || !sync(off + 4, batch.cmd[i].addr) ||
                    !sync(off + 8, batch.cmd[i].data)) return false;
            }
            // rpmh-rsc.c:383-406. Both clears precede the enable edge.
            const uint32_t ctl = base + r.ctl, cmds = base + r.cmds;
            if (!idle() || !sync(cmds, (1u << count) - 1) || !sync(ctl, 0) || !sync(ctl, 0) ||
                !sync(ctl, enable) || !expect(irqEnable, armed) || !expect(irqStatus, 0, active) ||
                !write(ctl, enable | trigger) || !complete()) return false;

            // rpmh-rsc.c:462-470. Drop TRIGGER, then ENABLE, then the
            // command mask. ACK only our bit. Never clean up on timeout.
            if (!expect(ctl, enable, ~trigger) || !sync(ctl, enable) || !sync(ctl, 0) ||
                !sync(cmds, 0) || !write(irqClear, ours) || !expect(irqStatus, 0, active) ||
                !expect(irqEnable, armed)) return false;
            return (saved == armed || sync(irqEnable, saved)) && idle();
        }
    };
};
