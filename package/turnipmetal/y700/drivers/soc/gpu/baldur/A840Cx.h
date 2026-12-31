// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Clock.h"

// One serialized lease. Before start the platform must own both
// controllers, including the shared GCC vote words and both GPUCC roots.
// It must supply XO, fixed 600 MHz GPLL0 with its /2 output, rail and
// fabric floors, and authorize persistent AON votes. No other user may
// depend on a root we retune. These are *preconditions*, never inferred
// from a register. GPU PLL0 is GPUCC's own: a running PLL0 is checked
// against 950 MHz, a stopped one is programmed and started as y38 does
// (A840ClockPlan::Pll0). No GX, RPMh, reset or SCM access here.
//
// Io::held() attests the lease. All operations return bool. read(Space,
// byteOffset, uint32_t &), write(Space, byteOffset, uint32_t) are ordered,
// completed device accesses. delay(us) waits at least that long. Keep the
// same adapter alive through stop. Both transitions require quiescence.
// A failed operation after an attempted write leaves the lease with the
// platform for recovery. Never guess which writes reached the hardware.
class A840Cx final {
public:
    enum class Space { Gcc, Gpucc };
    A840Cx() = default;
    A840Cx(const A840Cx &) = delete;
    A840Cx &operator=(const A840Cx &) = delete;
    bool ownsCx() const { return ready() && (owned_ & Cx); }
    bool ready() const { return state_ == State::Running; }
    bool retained() const { return state_ == State::Retain; }

    template<class Io> bool start(Io &io) {
        if (state_ != State::Idle || !io.held()) return false;
        owner_ = &io;
        return bringUp(io);
    }

    // Only under the same uninterrupted lease, after stop and before
    // releasing mappings. y38 a8xx_gpu.c:908-920 waits for CX OFF. The
    // local vote alone is not a collapse (gpucc-kaanapali.c:373-384).
    // One observation here, no busy wait for other masters. stayed: the
    // caller waited and takes a CX that another master kept on, as y38's
    // runtime suspend does, which never looks (a6xx_gmu.c:1534-1573).
    template<class Io> bool restart(Io &io, bool stayed = false) {
        if (state_ != State::Stopped || owner_ != &io || !(owned_ & Cx)) return false;
        state_ = State::Retain;
        if (!expect(io, control, 7, 1)) return false;
        uint32_t status;
        if (!read(io, gpu(A840ClockPlan::cxStatus), status)) return false;
        if ((status & high) && !stayed) {
            state_ = State::Stopped;
            return false;
        }
        owned_ = parkedHub_ = parkedGmu_ = 0;
        return bringUp(io);
    }

private:
    template<class Io> bool bringUp(Io &io) {
        using namespace A840ClockPlan;
        // y38 gcc-kaanapali.c:52-89,3459-3469. CFG_AHB must precede
        // GPUCC access. GPLL0 is GCC's and must run; GPU PLL0 is ours.
        if (!parentsGcc(io) || !sticky(io, {Space::Gcc, 0x71004}) || !pll0(io) || !parentGpu(io))
            return false;
        // common.c:354-384, gpucc-kaanapali.c:425-429. Keep all three.
        if (!sticky(io, gpu(0x9008)) || !sticky(io, gpu(0x93e8)) || !sticky(io, gpu(0x9004)) ||
            !power(io) || !enable(io, hlos, Hlos)) return false;

        // kaanapali.dtsi:3043-3055,3153-3156 and clk-bulk.c:229-243.
        // HLOS is separate. AHB already needs the HUB source via its
        // read-only divider. Activate the parked parents in consumer order.
        if (!root(io, hub, Hub) || !enable(io, ahb, Ahb) ||
            !root(io, gmu, Gmu) || !enable(io, gpu(cxGmu), Aon) ||
            !enable(io, cxo, Aon) || !enable(io, memnoc, Memnoc) ||
            !enable(io, gpu(hubCxInt), Aon) || !check(io)) return false;
        state_ = State::Running;
        return true;
    }

public:
    // Only after verified GMU sleep, bus drain and SMMU detach. Branch2
    // AON has no disable (clk-branch.c:180-191). Release only our ordinary
    // votes. Restore roots that we changed to their original safe XO.
    template<class Io> bool stop(Io &io) {
        if (!ready() || owner_ != &io) return false;
        state_ = State::Retain;
        if (!check(io) || !drop(io, memnoc, Memnoc) ||
            !park(io, A840ClockPlan::gmu, Gmu) || !stopPll0(io) || !drop(io, ahb, Ahb) ||
            !park(io, A840ClockPlan::hub, Hub) || !drop(io, div, Div) ||
            !drop(io, hlos, Hlos)) return false;
        // gdsc.c:165-176. VOTABLE CX may stay up for another master.
        if ((owned_ & Cx) && (!update(io, control, 1, 0, 1) || !wait(io, 500))) return false;
        state_ = State::Stopped;
        return true;
    }

private:
    enum class State { Idle, Running, Stopped, Retain };
    enum Vote : unsigned { Aon = 0, Cx = 1, Hlos = 2, Div = 4, Ahb = 8, Memnoc = 16, Hub = 32, Gmu = 64,
                           Pll = 128 };
    struct Reg { Space space; uint32_t off; };
    using Target = A840ClockPlan::Target;
    static constexpr Reg gpu(uint32_t offset) { return {Space::Gpucc, offset}; }
    static constexpr Reg control{Space::Gpucc, A840ClockPlan::cxControl};
    static constexpr Reg hlos{Space::Gpucc, 0x7000}, ahb{Space::Gpucc, 0x90bc}, cxo{Space::Gpucc, 0x90e4};
    static constexpr Reg memnoc{Space::Gcc, 0x71010}, div{Space::Gcc, 0x52000};
    static constexpr uint32_t divVote = 1u << 16, high = 1u << 31;
    const void *owner_ = nullptr;
    State state_ = State::Idle;
    unsigned owned_ = 0;
    // The CFG fields each root had before we retuned it, restored by stop.
    uint32_t parkedHub_ = 0, parkedGmu_ = 0;

    template<class Io> static bool read(Io &io, Reg r, uint32_t &v) {
        return io.held() && io.read(r.space, r.off, v) && v != UINT32_MAX && io.held();
    }
    template<class Io> bool write(Io &io, Reg r, uint32_t v) {
        if (!io.held()) return false;
        state_ = State::Retain;
        return io.write(r.space, r.off, v) && io.held();
    }
    template<class Io> static bool wait(Io &io, uint32_t us) {
        return io.held() && io.delay(us) && io.held();
    }
    template<class Io> static bool expect(Io &io, Reg r, uint32_t mask, uint32_t value) {
        uint32_t v;
        return read(io, r, v) && (v & mask) == value;
    }
    template<class Io> bool update(Io &io, Reg r, uint32_t mask, uint32_t before, uint32_t after) {
        uint32_t v;
        return read(io, r, v) && (v & mask) == before &&
               (before == after || (write(io, r, (v & ~mask) | after) && expect(io, r, mask, after)));
    }
    template<class Io, class Test> static bool poll(Io &io, Reg r, unsigned reads, Test done) {
        while (reads--) {
            uint32_t value;
            if (!read(io, r, value)) return false;
            if (done(value)) return true;
            if (!wait(io, 1)) return false;
        }
        return false;
    }
    // qcom_branch_set_clk_en (clk-branch.h:106-109) sets the bit and never
    // reads it back. M3c round 4: GPU_CC_CXO_AON_CLK (0x9008) still read
    // 0x08000000 after the write, running (CLK_OFF clear) without its own
    // bit. What has to hold is that the clock runs.
    template<class Io> bool sticky(Io &io, Reg r) {
        uint32_t v;
        if (!read(io, r, v) || (!(v & 1) && !write(io, r, v | 1))) return false;
        return poll(io, r, 200, [](uint32_t word) { return A840ClockPlan::branchRunning(word); });
    }

    // clk-alpha-pll.h:32-33,201-213; clk-alpha-pll.c:220-233,2408-2445,
    // 2527-2542. Nominal rate checks allow one fractional step for PLL
    // rounding. Firmware/provider still guarantees continuous output.
    template<class Io> static bool pll(Io &io, Space s, uint32_t hz) {
        uint32_t l, alpha, user;
        if (!expect(io, {s, 0}, high, high) || !read(io, {s, 0x10}, l) ||
            !read(io, {s, 0x14}, alpha) || !read(io, {s, 0x18}, user) ||
            !A840ClockPlan::evenDiv2(user)) return false;
        constexpr uint64_t xo = A840ClockPlan::xo.hz;
        const uint64_t actual = xo * (((l & 0xffffu) << 16) | (alpha & 0xffffu));
        const uint64_t target = uint64_t(hz) << 16;
        return actual <= target + xo && target <= actual + xo;
    }
    // clk_lucid_evo_pll_configure, _alpha_pll_lucid_evo_prepare and
    // alpha_pll_lucid_evo_enable (clk-alpha-pll.c:2331-2369,2399-2506):
    // configure, calibrate by one enable and disable, then enable. A PLL
    // that runs (trion_pll_is_enabled, clk-alpha-pll.c:1078-1090) is left
    // alone for parentGpu to check. FSM voting is not y38's mode here.
    template<class Io> bool set(Io &io, uint32_t offset, uint32_t mask, uint32_t bits) {
        uint32_t v;
        return read(io, gpu(offset), v) && write(io, gpu(offset), (v & ~mask) | bits) &&
               expect(io, gpu(offset), mask, bits);
    }
    template<class Io> bool runPll0(Io &io) {
        using namespace A840ClockPlan::Pll0;
        return set(io, mode, resetN, resetN) && write(io, gpu(opmode), run) &&
               poll(io, gpu(mode), lockReads, [](uint32_t v) { return v & lockDet; }) &&
               set(io, user, outputs, outputs) && set(io, mode, outctrl, outctrl);
    }
    template<class Io> bool haltPll0(Io &io) {
        using namespace A840ClockPlan::Pll0;
        return set(io, mode, outctrl, 0) && set(io, user, outputs, 0) && write(io, gpu(opmode), standby);
    }
    template<class Io> bool pll0(Io &io) {
        using namespace A840ClockPlan::Pll0;
        uint32_t m, op, u;
        if (!read(io, gpu(mode), m) || !read(io, gpu(opmode), op) || !read(io, gpu(user), u)) return false;
        if ((op & run) && (m & outctrl)) return true;
        if (u & voteRun) return false;
        for (const auto &w : configure)
            if (!write(io, gpu(w.offset), w.value)) return false;
        if (!set(io, mode, outctrl, 0) || !write(io, gpu(opmode), standby) || !set(io, mode, resetN, resetN) ||
            !read(io, gpu(mode), m)) return false;
        if ((m & calPending) && (!runPll0(io) || !haltPll0(io))) return false;
        if (!runPll0(io)) return false;
        owned_ |= Pll;
        return true;
    }
    // _alpha_pll_lucid_evo_disable without reset, once GMU is parked on XO.
    template<class Io> bool stopPll0(Io &io) {
        return !(owned_ & Pll) || haltPll0(io);
    }

    template<class Io> static bool parentsGcc(Io &io) {
        return expect(io, {Space::Gcc, 0x52020}, 1, 1) &&
               pll(io, Space::Gcc, 2 * A840ClockPlan::hub.parentHz());
    }
    template<class Io> static bool parentGpu(Io &io) {
        return pll(io, Space::Gpucc, A840ClockPlan::pll0RequestHz) &&
               expect(io, gpu(0), 1, 1) && expect(io, gpu(4), 1, 1);
    }

    template<class Io> static bool powered(Io &io) {
        uint32_t ctl, status;
        return read(io, control, ctl) && read(io, gpu(A840ClockPlan::cxStatus), status) &&
               A840ClockPlan::cxReady(ctl, status);
    }
    template<class Io> bool power(Io &io) {
        using namespace A840ClockPlan;
        // gdsc.c:22-51,62-92,165-193,305-322,473-531. Never change an
        // inherited local vote. A global ON alone is not a local vote.
        uint32_t ctl;
        if (!read(io, control, ctl)) return false;
        if (!(ctl & 1)) return powered(io);
        constexpr uint32_t fields = 0xfff006;
        if (!update(io, control, fields | 1, ctl & (fields | 1), cxWait | 1) ||
            !update(io, control, 1, 1, 0) || !wait(io, 1) ||
            !poll(io, gpu(cxStatus), 2001, [](uint32_t v) { return v & high; }) ||
            !wait(io, 1) || !update(io, control, retainFF, ctl & retainFF, retainFF)) return false;
        owned_ |= Cx;
        return powered(io);
    }

    // clk-branch.c:43-91. HALT_DELAY and HWCG skip the normal status poll.
    // GPU_CC_AHB_CLK is BRANCH_HALT_DELAY (gpucc-kaanapali.c:180-183):
    // y38 sets its bit and waits, never reading either back. M3c round 5
    // saw why: the bit reads 0 after the write, CLK_OFF clear throughout.
    template<class Io> bool enable(Io &io, Reg r, Vote vote) {
        uint32_t v;
        if (!read(io, r, v)) return false;
        const uint32_t mask = vote == Div ? divVote : 1;
        if (!(v & mask)) {
            if (vote == Ahb ? !write(io, r, v | mask) : !update(io, r, mask, 0, mask)) return false;
            owned_ |= vote;
        }
        if (vote == Div || vote == Ahb) return wait(io, 10);
        if (vote == Memnoc && (v & 2)) return true;
        return poll(io, r, 200, [](uint32_t word) {
            return (word & 1) && A840ClockPlan::branchRunning(word);
        });
    }
    template<class Io> bool drop(Io &io, Reg r, Vote vote) {
        if (!(owned_ & vote)) return true;
        const uint32_t mask = vote == Div ? divVote : 1;
        uint32_t v;
        // clk_disable_regmap's regmap_update_bits writes only a change: y38
        // never clears an AHB bit that already reads 0 (rounds 5 and 7).
        if (vote == Ahb) return read(io, r, v) && (!(v & mask) || write(io, r, v & ~mask)) && wait(io, 10);
        return update(io, r, mask, mask, 0) && wait(io, 10);
    }

    // Shared RCGs, clk-rcg2.c:26-43,114-134,1322-1351,1423-1474.
    // Only switch stable roots. Keep unrelated CFG fields untouched.
    template<class Io> bool change(Io &io, const Target &t, uint32_t from, uint32_t to) {
        using namespace A840ClockPlan;
        const Reg cmd = gpu(t.cmdOffset), cfg = gpu(t.cfgOffset());
        uint32_t v;
        if (!update(io, cmd, 0xf3, 0, 2) ||
            !poll(io, cmd, 500, [](uint32_t c) { return (c & (high | 0xf3)) == 2; }) ||
            !update(io, cfg, cfgMask, from, to) || !read(io, cmd, v) ||
            (v & (high | 0xe3)) != 2 || !write(io, cmd, v | 1) ||
            !poll(io, cmd, 500, [](uint32_t c) { return (c & (high | 0xf3)) == 2; }) ||
            !update(io, cmd, 0xf3, 2, 0)) return false;
        return expect(io, cfg, cfgMask, to);
    }
    template<class Io> bool root(Io &io, const Target &t, Vote vote) {
        using namespace A840ClockPlan;
        uint32_t cmd, cfg;
        if (!read(io, gpu(t.cmdOffset), cmd) || (cmd & 0xf3) ||
            !read(io, gpu(t.cfgOffset()), cfg)) return false;
        if ((cfg & cfgMask) == t.cfg())
            return vote != Hub || expect(io, div, divVote, divVote);
        // We only retune a root that sits on XO /1. M3c round 3 read both
        // so from cold, with HW_CLK_CTRL set (0x00100000), the HUB root on
        // for RSCC_HUB_AON and the GMU and HUB_CX_INT branches already
        // voted: y38 retunes them as found (clk-rcg2.c shared ops). Never
        // touch a root someone runs from another parent or divider.
        const uint32_t from = cfg & cfgMask;
        if (from & ~(1u << 20)) return false;
        if (vote == Hub && (!expect(io, ahb, 1, 0) || !expect(io, gpu(hubAon), 1, 0) ||
                            !enable(io, div, Div))) return false;
        if (!change(io, t, from, t.cfg())) return false;
        (vote == Hub ? parkedHub_ : parkedGmu_) = from;
        owned_ |= vote;
        return true;
    }
    template<class Io> bool park(Io &io, const Target &t, Vote vote) {
        return !(owned_ & vote) || change(io, t, t.cfg(), vote == Hub ? parkedHub_ : parkedGmu_);
    }

    template<class Io> static bool active(Io &io, const Target &t) {
        using namespace A840ClockPlan;
        Sample s[] = {{t.branchOffset, 0}, {t.cmdOffset, 0}, {t.cfgOffset(), 0}};
        for (auto &v : s) if (!read(io, gpu(v.offset), v.value)) return false;
        return compare(t, s, 3) == Result::Match;
    }
    template<class Io> static bool check(Io &io) {
        using namespace A840ClockPlan;
        uint32_t h, a, m, x;
        return parentsGcc(io) && expect(io, {Space::Gcc, 0x71004}, 1, 1) &&
               parentGpu(io) && powered(io) && expect(io, div, divVote, divVote) &&
               read(io, hlos, h) && (h & 1) && branchRunning(h) && read(io, ahb, a) && branchRunning(a) &&
               read(io, cxo, x) && (x & 1) && branchRunning(x) &&
               read(io, memnoc, m) && (m & 1) && ((m & 2) || branchRunning(m)) &&
               active(io, gmu) && active(io, hub);
    }
};
