// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// y38 cold-start readback expectations. All offsets are bytes within
// GPUCC. No physical base, access method, PLL ownership or lock is implied.
namespace A840ClockPlan {

// gpucc-kaanapali.c:96-161. The enum values are the hardware selectors.
enum class Parent : uint32_t { Xo = 0, Pll0Even = 2, Gpll0Main = 5, Gpll0MainDiv = 6 };
struct Rate {
    uint32_t hz;
    Parent parent;
    uint32_t twiceDivisor;
};

// clk-rcg2.c:26-49,503-559. Both paths have 5 HID bits, zero M/N mode
// and hardware clock control. Other CFG bits are outside this comparison.
constexpr uint32_t cfgMask = (1u << 20) | (3u << 12) | (7u << 8) | 31u;
struct Target {
    uint32_t branchOffset, cmdOffset, requestHz;
    Rate rate;
    constexpr uint32_t cfgOffset() const { return cmdOffset + 4; }
    constexpr uint32_t parentHz() const { return rate.hz / 2 * rate.twiceDivisor; }
    constexpr uint32_t hid() const { return rate.twiceDivisor - 1; }
    constexpr uint32_t cfg() const { return (1u << 20) | (uint32_t(rate.parent) << 8) | hid(); }
};

// a6xx_gmu.c:1371-1375 requests rates before bulk enable. The shared RCG
// uses CEIL and propagates the parent request (clk-rcg2.c:229-283,395-400,
// 1399-1408,1545-1555). Only the rows up to the first match are needed.
constexpr uint32_t gmuRequest = 200000000, hubRequest = 150000000;
constexpr Rate xo{19200000, Parent::Xo, 2};
constexpr Rate firstPll{475000000, Parent::Pll0Even, 2};
constexpr Rate firstHub{150000000, Parent::Gpll0MainDiv, 4};
static_assert(xo.hz < gmuRequest && gmuRequest <= firstPll.hz && hubRequest == firstHub.hz);

// Kaanapali DTS GPU support patch 0003:219-228 names CX_GMU and HUB_CX_INT
// as "gmu" and "hub". Both vote via bit 0 (gpucc-kaanapali.c:210-226,
// 324-358). HUB_AON is another consumer of the HUB source, not its RCG.
constexpr uint32_t cxGmu = 0x90d4, hubAon = 0x93ec, hubCxInt = 0x90e8;
// gpucc-kaanapali.c:373-385 plus gdsc.c:21-46,66-92,278-284,472-491.
// The GDSCR holds the local vote. VOTABLE power status is in GDS_HW_CTRL.
constexpr uint32_t cxControl = 0x9080, cxStatus = 0x9094;
constexpr uint32_t cxWait = (2u << 20) | (2u << 16) | (8u << 12);
constexpr uint32_t retainFF = 1u << 11;
constexpr bool cxReady(uint32_t control, uint32_t status) {
    return (control & (0xfff000u | retainFF | 7u)) == (cxWait | retainFF) &&
           status != UINT32_MAX && (status & (1u << 31));
}

// clk-branch.c:43-62 and clk-branch.h:63-65, branch2 with voted halt
// checking. A vote alone can be observed while the branch is still off.
constexpr bool branchRunning(uint32_t value) {
    return !(value & (1u << 31)) || ((value >> 28) & 7u) == 2;
}
constexpr Target gmu{cxGmu, 0x9318, gmuRequest, firstPll};
constexpr Target hub{hubCxInt, 0x93f0, hubRequest, firstHub};

// gpucc-kaanapali.c:43-94. PLL0 OUT_EVEN uses USER_CTL[13:10] = 1
// for /2. clk-alpha-pll.c:1578-1600 describes the post-divider lookup.
// The nominal request does not predict the rounded PLL output or its state.
constexpr uint32_t pll0RequestHz = gmu.parentHz() * 2;
constexpr bool evenDiv2(uint32_t userCtl) { return ((userCtl >> 10) & 15u) == 1; }

// GPU PLL0 from cold. M3c round 3 read it unconfigured when XNU starts
// (MODE 0x100: calibration pending, in reset; L 0, USER_CTL 9), so the
// GPUCC owner programs it as y38's probe does: gpucc-kaanapali.c:43-76
// (Taycan EKO_T, 950 MHz), which clk-alpha-pll.h:33,201,251 drives as a
// Lucid EVO with the TAYCAN_ELU offsets (clk-alpha-pll.c:220-233).
namespace Pll0 {
constexpr uint32_t mode = 0x0, opmode = 0x4, l = 0x10, alpha = 0x14, user = 0x18, userU = 0x1c,
                   config = 0x20, configU = 0x24, configU1 = 0x28;
// clk-alpha-pll.c:16-34,348-370.
constexpr uint32_t outctrl = 1u << 0, resetN = 1u << 2, calPending = 1u << 8, lockDet = 1u << 31;
constexpr uint32_t run = 1, standby = 0, outputs = 7, voteRun = 1u << 25;
// clk_lucid_evo_pll_configure (clk-alpha-pll.c:2331-2360) in its order. It
// skips zero fields (clk-alpha-pll.c:449-454): y38 sets no TEST_CTL word.
struct Word { uint32_t offset, value; };
constexpr Word configure[] = {
    {l, 0x31u | 0x48u << 16}, {alpha, 0x7aaa}, {config, 0x25c400e7}, {configU, 0x0a8062e0},
    {configU1, 0xf51dea20}, {user, 0x408}, {userU, 2},
};
// wait_for_pll (clk-alpha-pll.c:396-426): 1500 reads 1 us apart.
constexpr unsigned lockReads = 1500;
static_assert(evenDiv2(0x408) && ((uint64_t(xo.hz) * ((0x31u << 16) | 0x7aaa) >> 16) + 500000) / 1000000 == 950);
}

struct Sample { uint32_t offset, value; };
enum class Result { Missing, Duplicate, NoVote, Unsettled, Mismatch, Match };

// Compare a single, enabled, steady-state capture. A disabled shared RCG
// can keep the requested CFG only in parked_cfg until enable (clk-rcg2.c:
// 1388-1396,1423-1474). Reject ROOT_OFF, dirty CFG, forced enable or UPDATE.
// A match describes the vote, mux and divider, never a measured clock rate.
constexpr Result compare(const Target &target, const Sample *samples, unsigned count)
{
    const Sample *cmd = nullptr, *cfg = nullptr, *branch = nullptr;
    if (!samples) return Result::Missing;
    for (unsigned i = 0; i < count; ++i) {
        if (samples[i].offset == target.cmdOffset) {
            if (cmd) return Result::Duplicate;
            cmd = &samples[i];
        } else if (samples[i].offset == target.cfgOffset()) {
            if (cfg) return Result::Duplicate;
            cfg = &samples[i];
        } else if (samples[i].offset == target.branchOffset) {
            if (branch) return Result::Duplicate;
            branch = &samples[i];
        }
    }
    if (!cmd || !cfg || !branch) return Result::Missing;
    if (branch->value == ~0u) return Result::Unsettled;
    if (!(branch->value & 1u)) return Result::NoVote;
    if (!branchRunning(branch->value)) return Result::Unsettled;
    if (cmd->value & ((1u << 31) | (1u << 4) | 3u)) return Result::Unsettled;
    return (cfg->value & cfgMask) == target.cfg() ? Result::Match : Result::Mismatch;
}

} // namespace A840ClockPlan
