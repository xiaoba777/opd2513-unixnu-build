// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Controller.h"
#include "A840Cx.h"

// Single-use, serialized adapter. Borrow six exact, non-aliased, ordered
// Device mappings from one platform lease. The lease must meet A840Cx's
// power, clock and quiescence requirements, including serialization of
// shared GCC words. Binding never touches MMIO. A failure latches closed.
// No mapping, ownership transfer, implicit shutdown or lease release.
//
// M3c round 11 ran A840Cx through this adapter for the first time, from
// cold, and it refused the first GPU PLL0 word. What it admits is the cold
// sequence rounds 4-7 traced on the device (Y700.md, test records 16-19):
// PLL0 configured and started as y38 does, words rewritten with the value
// they hold, CXO_AON and AHB bits that never read back, and roots parked
// on XO /1 with HW_CLK_CTRL set. tests/cx_io_cold.cpp runs it against that.
class A840CxIo final {
public:
    using Mapping = A840Controller::Mapping;
    using Space = A840Cx::Space;
    struct Views { Mapping gccPll, gccVotes, gccGpu, gpuPll, hlos, gpu; };
    struct Lease {
        void *context;
        bool (*held)(void *);
        bool (*delay)(void *, uint32_t us);
        // Optional: the lock of GCC's 0x52000, every driver's vote word (sm8750_gcc_vote_owner). take = true: true
        // once it is held. take = false: gives it back. Held only inside write(), around that word's store.
        bool (*shared)(void *, bool take) = nullptr;
    };
    A840CxIo() = default;
    A840CxIo(const A840CxIo &) = delete;
    A840CxIo &operator=(const A840CxIo &) = delete;

    static constexpr Views layout() {
        using namespace BaldurGpuBoard;
        static_assert(gccBytes >= 0x71014 && gpuccBytes >= 0x93f8);
        static_assert(A840ClockPlan::Pll0::configU1 + 4 == 0x2c);
        static_assert(!(gccBase & 4095) && !(gpuccBase & 4095));
        static_assert(uint64_t(gccBase) + gccBytes <= gpuccBase);
        return {{gccBase, nullptr, 0x1c}, {gccBase + 0x52000, nullptr, 0x24},
                {gccBase + 0x71000, nullptr, 0x14}, {gpuccBase, nullptr, 0x2c},
                {gpuccBase + 0x7000, nullptr, 4}, {gpuccBase + 0x9000, nullptr, 0x3f8}};
    }

    // A840Controller::layout().clocks borrows this tail from the same map.
    // The caller must maintain the lease for the whole borrow.
    static Mapping clocks(const Views &v) {
        if (!exact(v.gpu, layout().gpu)) return {};
        constexpr unsigned skip = A840ClockPlan::cxControl - 0x9000;
        static_assert(skip == 0x80 && A840ClockPlan::hub.cmdOffset + 8 == 0x93f8);
        return {v.gpu.physical + skip, v.gpu.data + skip / 4, v.gpu.bytes - skip};
    }

    bool bind(const Views &v, const Lease &lease) {
        if (lease_.held || !lease.context || !lease.held || !lease.delay) return false;
        const auto expected = layout();
        constexpr Mapping Views::*fields[] = {&Views::gccPll, &Views::gccVotes, &Views::gccGpu,
                                              &Views::gpuPll, &Views::hlos, &Views::gpu};
        for (unsigned i = 0; i < 6; ++i) {
            const auto &m = v.*fields[i];
            if (!exact(m, expected.*fields[i])) return false;
            for (unsigned j = 0; j < i; ++j)
                if (m.data == (v.*fields[j]).data) return false;
        }
        views_ = v;
        lease_ = lease;
        return held();
    }
    bool held() const {
        if (failed_ || !lease_.held) return false;
        if (!lease_.held(lease_.context)) return fail();
        return true;
    }
    bool delay(uint32_t us) {
        if (!held()) return false;
        if (!us || us > 500 || !lease_.delay(lease_.context, us)) return fail();
        return held();
    }
    bool read(Space space, uint32_t off, uint32_t &out) {
        if (!held()) return false;
        const auto r = reg(space, off);
        if (!r.p) return fail();
        const uint32_t value = load(r.p);
        if (value == UINT32_MAX || !held()) return fail();
        out = value;
        return true;
    }

    bool write(Space space, uint32_t off, uint32_t value) {
        if (!held()) return false;
        const auto r = reg(space, off);
        if (!r.p || !r.mask || value == UINT32_MAX) return fail();
        // 0x52000 carries other drivers' bits (Wi-Fi's, Bluetooth's, USB's). Under its lock the word is read again
        // and only this driver's bit takes the caller's value: a bit another driver changed since the caller's
        // read stays as that driver left it. Without the lock (none given) the caller's whole word must still fit.
        const bool shared = r.kind == Vote && r.id == 1 && lease_.shared;
        if (!shared) return store(r, value, false);
        if (!lease_.shared(lease_.context, true)) return fail();
        const bool stored = store(r, value, true);
        (void)lease_.shared(lease_.context, false);
        return stored;
    }

private:
    enum Kind { ReadOnly, Sticky, Vote, Halt, Power, Cmd, Cfg, Pll };
    struct Reg {
        volatile uint32_t *p;
        uint32_t mask = 0;
        Kind kind = ReadOnly;
        unsigned id = 0;
    };

    bool store(Reg r, uint32_t value, bool merge) {
        const uint32_t old = load(r.p);
        if (merge && old != UINT32_MAX) value = (old & ~r.mask) | (value & r.mask);
        // y38 rewrites PLL words that already hold the value (regmap_write
        // of OPMODE, A840Cx's read-modify-write of MODE): records 17, 19,
        // 23 and 40 of round 7. Every other word must change.
        if (old == UINT32_MAX || (old == value && r.kind != Pll) || ((old ^ value) & ~r.mask) ||
            !allowed(r, old, value) || !held()) return fail();
        *r.p = value;
        barrier();
        if (!held()) return false;
        // CMD_UPDATE is self-clearing. A840Cx separately polls UPDATE,
        // ROOT_OFF and DIRTY_CFG, then compares the effective CFG and votes.
        const uint32_t rb = load(r.p);
        // Rounds 4 and 5: the CXO_AON and AHB enable bits read 0 after the
        // write while the clock runs. y38 never reads either back; A840Cx
        // polls that the clock runs instead.
        const uint32_t stable = r.kind == Cmd && (value & 1) ? 2 : r.kind == Sticky || r.kind == Halt ? 0 : r.mask;
        if (rb == UINT32_MAX || ((rb ^ value) & stable) || !held()) return fail();
        if (r.kind == Vote || r.kind == Halt || (r.kind == Power && ((old ^ value) & 1))) acquired_ ^= r.id;
        if (r.kind == Cmd) phase_[r.id] = value & 1 ? Triggered : value & 2 ? Forced : Idle;
        if (r.kind == Cfg) {
            if (!switched_[r.id]) parked_[r.id] = old & r.mask;
            switched_[r.id] = !switched_[r.id];
            phase_[r.id] = Configured;
        }
        return true;
    }

    enum Phase { Idle, Forced, Configured, Triggered };
    Views views_{};
    Lease lease_{};
    mutable bool failed_ = false;
    unsigned acquired_ = 0;
    Phase phase_[2]{};
    bool switched_[2]{};
    uint32_t parked_[2]{}; // each root's CFG fields before its switch

    static bool exact(Mapping m, Mapping want) {
        const auto va = reinterpret_cast<uintptr_t>(m.data);
        return va && !(va & 4095) && m.physical == want.physical && m.bytes == want.bytes &&
               m.bytes <= UINTPTR_MAX - va;
    }
    bool fail() const { failed_ = true; return false; }
    static void barrier() {
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#else
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    }
    static uint32_t load(const volatile uint32_t *p) {
        const auto value = *p;
        barrier();
        return value;
    }

    // Only the y38 words A840Cx actually uses, GPU PLL0's included. No
    // range-based fallback, reset, GX, or generic MMIO access.
    Reg reg(Space s, uint32_t off) const {
        using namespace A840ClockPlan;
        const auto &v = views_;
        if (s == Space::Gcc) {
            switch (off) {
            case 0: case 0x10: case 0x14: case 0x18: return {v.gccPll.data + off / 4};
            case 0x52020: return {v.gccVotes.data + 8};
            case 0x52000: return {v.gccVotes.data, 1u << 16, Vote, 1};
            case 0x71004: return {v.gccGpu.data + 1, 1, Sticky};
            case 0x71010: return {v.gccGpu.data + 4, 1, Vote, 2};
            default: return {};
            }
        }
        if (s != Space::Gpucc) return {};
        if (off == 0x7000) return {v.hlos.data, 1, Vote, 4};
        if (off < 0x2c && !(off & 3) && off != 8 && off != 0xc) {
            using namespace Pll0;
            const uint32_t mask = off == mode ? outctrl | resetN : off == opmode ? run : ~0u;
            return {v.gpuPll.data + off / 4, mask, Pll, off};
        }
        if (off < 0x9000 || off >= 0x93f8 || (off & 3)) return {};
        auto *p = v.gpu.data + (off - 0x9000) / 4;
        switch (off) {
        case cxStatus: case hubAon: return {p};
        case 0x9004: case 0x9008: case 0x93e8: case cxGmu: case 0x90e4: case hubCxInt:
            return {p, 1, Sticky};
        case 0x90bc: return {p, 1, Halt, 8}; // BRANCH_HALT_DELAY
        case cxControl: return {p, 0xfff807, Power, 16};
        case gmu.cmdOffset: case hub.cmdOffset: return {p, 3, Cmd, unsigned(off == hub.cmdOffset)};
        case gmu.cfgOffset(): case hub.cfgOffset(): return {p, cfgMask, Cfg, unsigned(off == hub.cfgOffset())};
        default: return {};
        }
    }

    bool allowed(Reg r, uint32_t a, uint32_t b) const {
        using namespace A840ClockPlan;
        switch (r.kind) {
        case Sticky: return b & 1;
        case Vote: case Halt: return (b & r.mask) || (acquired_ & r.id);
        case Pll: return pll(r.id, a, b);
        case Power:
            // Wait fields with SW_COLLAPSE set, local on, retain FF,
            // then release only a vote we acquired ourselves.
            a &= r.mask;
            b &= r.mask;
            if ((a & 1) && (b & 1)) return b == (cxWait | (a & retainFF) | 1);
            if (a == (cxWait | 1 | (a & retainFF))) return b == (a & ~1u);
            if (!(acquired_ & r.id)) return false;
            return (a == cxWait && b == (cxWait | retainFF)) ||
                   (a == (cxWait | retainFF) && b == (a | 1));
        case Cmd:
            if (phase_[r.id] == Idle) return !(a & 0xf3) && (b & 3) == 2;
            if (phase_[r.id] == Configured) return (a & 0x800000e3) == 2 && (b & 3) == 3;
            return phase_[r.id] == Triggered && (a & 0x800000f3) == 2 && !(b & 3);
        case Cfg: {
            const uint32_t target = (r.id ? hub : gmu).cfg();
            if (phase_[r.id] != Forced) return false;
            // Round 3: both roots sit on XO /1 with HW_CLK_CTRL (bit 20)
            // set. Switch only from there and park back exactly there.
            if (switched_[r.id]) return (a & cfgMask) == target && (b & cfgMask) == parked_[r.id];
            return !(a & cfgMask & ~(1u << 20)) && (b & cfgMask) == target;
        }
        default: return false;
        }
    }

    // clk_lucid_evo_pll_configure and the lucid evo prepare, enable and
    // disable paths (clk-alpha-pll.c:2331-2506) as A840Cx::pll0 runs them:
    // y38's configuration values only, and only with the output off; never
    // assert reset; RUN only out of reset; STANDBY only with the output
    // off; the output on only once locked; outputs all or none.
    bool pll(uint32_t off, uint32_t a, uint32_t b) const {
        using namespace A840ClockPlan::Pll0;
        const uint32_t m = load(views_.gpuPll.data);
        if (off == mode)
            return !((a & resetN) && !(b & resetN)) && ((a & outctrl) || !(b & outctrl) || (a & lockDet));
        if (off == opmode) return b & run ? (m & resetN) != 0 : !(m & outctrl);
        if (off == user && !((a ^ b) & ~outputs) && (!(b & outputs) || (b & outputs) == outputs)) return true;
        for (const auto &w : configure)
            if (w.offset == off) return b == w.value && !(m & outctrl);
        return false;
    }
};
