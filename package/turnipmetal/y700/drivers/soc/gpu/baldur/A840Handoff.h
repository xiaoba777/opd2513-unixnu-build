// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include "A840CommandDb.h"
#include "A840Icc.h"
#include "A840Tcs.h"
#include "A840Trace.h"
#include "A840Translation.h"
#include "BaldurGpuBoard.h"
#include "Sm8750AossQmp.h"

// What BaldurGpuPlatform.cpp, the XNU provider of A840Platform, knows when
// it takes the GPU's shared resources over from the firmware, and the fixed
// choices it makes for them. Pure: the reads come through Io, one 32-bit
// load each (bool read(uint32_t physical, uint32_t &value)); nothing is
// written.
//
// The reads are the state the consumers would otherwise be the first to
// see, taken once before any of them runs:
//   - the AOSS message RAM (qcom_aoss.c:124-199): a valid descriptor,
//     our channel closed and its close acknowledged, our link settled (down
//     with its ack down, or up with its ack up), our mailbox empty. The
//     Y700 hands XNU our link up and acknowledged and our channel down and
//     acknowledged (Y700.md, M3c round 10), a state no y38 path leaves:
//     qmp_close and qmp_open's timeout take both down. qmp_open writes the
//     link up and waits for its ack either way, so a settled link is no
//     owner; an open channel is (A840Qmp refuses it as q.reused), and a
//     state whose ack disagrees is still changing. The AOP's side is only
//     recorded: qmp_open acks whatever it finds and then waits for it.
//   - the APSS DRV-2's three ACTIVE TCSes in the v3 layout (rpmh-rsc.c
//     157-193, 1094-1097; the Y700's DRV-2 reads 0x00040300): what
//     A840Rsc::idle requires, with the IRQ status of all three clear.
//   - GCC GPU_CFG_AHB, then, only while it runs, GPUCC's CX GDSC: the GPU
//     subsystem was never powered by the firmware (Y700.md, M3c round 3).
// Ownership itself is not something a register can show. The provider adds
// it from this kernel's module list (boards/baldur/modules.toml: no
// other module maps the GPU, its SMMU, the AOSS message RAM or the DRV-2
// with sm8750-rpmh=0) and from an exclusive attach of the DRV-2's SPI.
//
// Records (A840Trace, tools/baldur-gpu-trace.py): index 0 is the summary
// {'HAND', version, verdict, register count}, then two registers each,
// {address, value, address, value}. A read the adapter refused reads as
// address | 1 with value 0. An odd count pairs the last one with zeros.
namespace A840Handoff {
constexpr uint32_t magic = 0x444e4148, version = 1;   // "HAND"
enum Verdict : uint32_t { Mailbox = 1, Apps = 2, Cold = 4 };

constexpr uint32_t cfgAhb = 0x71004, clkOff = 1u << 31, cxGdscr = 0x9080, gdscOn = 1u << 31;
constexpr uint32_t tcs = BaldurGpuBoard::appsTcsOffset, stride = A840Tcs::stride;
// rpmh-rsc.c v3: per TCS, CMD_WAIT_FOR_CMPL, CONTROL, STATUS, CMD_ENABLE.
constexpr uint32_t slotWords[] = {0x20, 0x24, 0x28, 0x2c};
constexpr unsigned qmpWords = Sm8750AossQmpDescBytes / 4, slots = A840Tcs::slots;
// Message RAM descriptor, mailbox length, DRV-2 id, config, IRQ enable and
// status, the ACTIVE slots, GPU_CFG_AHB, the CX GDSC.
constexpr unsigned rscAt = qmpWords + 1, gccAt = rscAt + 4 + 4 * slots, limit = gccAt + 2;

struct Evidence {
    uint32_t address[limit], value[limit];
    bool ok[limit];
    unsigned count;
    uint32_t verdict;
};

// qmp_close leaves STATE_DOWN, an AOSS reset zero.
inline bool down(uint32_t v) { return !v || v == uint32_t(Sm8750AossQmpStateDown); }
// A state and its ack that agree: nothing is in flight.
inline bool settled(uint32_t state, uint32_t ack) {
    return (down(state) && down(ack)) || (state == Sm8750AossQmpStateUp && ack == Sm8750AossQmpStateUp);
}

// Sm8750AossQmp.c descriptor(): the same bounds on our mailbox.
inline bool mailbox(uint32_t offset, uint32_t size) {
    return size >= 4 + Sm8750AossQmpMessageBytes && !(offset & 3) && offset >= Sm8750AossQmpDescBytes &&
           offset <= BaldurGpuBoard::qmpBytes && size <= BaldurGpuBoard::qmpBytes - offset;
}

inline uint32_t judge(const Evidence &e) {
    auto word = [&](unsigned i, uint32_t &v) {
        if (i >= e.count || !e.ok[i]) return false;
        v = e.value[i];
        return true;
    };
    uint32_t verdict = 0, v[qmpWords + 1] = {};
    bool read = e.count > qmpWords;
    for (unsigned i = 0; i <= qmpWords && read; ++i) read = word(i, v[i]);
    const auto at = [&](uint32_t offset) { return v[offset / 4]; };
    if (read && at(Sm8750AossQmpDescMagic) == Sm8750AossQmpMagic &&
        at(Sm8750AossQmpDescVersion) == Sm8750AossQmpVersion &&
        settled(at(Sm8750AossQmpMcoreLinkState), at(Sm8750AossQmpMcoreLinkStateAck)) &&
        down(at(Sm8750AossQmpMcoreChState)) && down(at(Sm8750AossQmpMcoreChStateAck)) &&
        mailbox(at(Sm8750AossQmpMcoreMboxOffset), at(Sm8750AossQmpMcoreMboxSize)) && !v[qmpWords])
        verdict |= Mailbox;

    uint32_t r[4 + 4 * slots] = {};
    read = e.count >= gccAt;
    for (unsigned i = 0; i < 4 + 4 * slots && read; ++i) read = word(rscAt + i, r[i]);
    // A840Rsc probe(): v3 from major 3 on, 3/2/2 slots, one unsplit batch.
    const uint32_t major = (r[0] >> 16) & 255, tcsCount = (r[1] >> 12) & 63, ncpt = (r[1] >> 27) & 31;
    bool idle = read && major >= 3 && tcsCount >= 7 && ncpt >= 4 && ncpt <= Sm8750RpmhMaxCommands &&
                !(r[3] & ((1u << slots) - 1));
    for (unsigned i = 0; i < slots && idle; ++i) {
        const uint32_t *s = r + 4 + 4 * i;
        idle = !s[0] && !s[1] && s[2] == 1 && !s[3];
    }
    if (idle) verdict |= Apps;

    uint32_t ahb = 0, gdscr = 0;
    if (word(gccAt, ahb) && !(ahb & clkOff) && word(gccAt + 1, gdscr) && !(gdscr & gdscOn)) verdict |= Cold;
    return verdict;
}

template<class Io> Evidence collect(Io &io) {
    Evidence e{};
    auto take = [&](uint32_t pa) {
        uint32_t v = 0;
        const bool ok = io.read(pa, v);
        e.address[e.count] = ok ? pa : pa | 1;
        e.value[e.count] = ok ? v : 0;
        e.ok[e.count++] = ok;
        return ok ? v : 0;
    };
    using namespace BaldurGpuBoard;
    for (unsigned i = 0; i < qmpWords; ++i) take(qmpBase + 4 * i);
    const uint32_t offset = e.value[Sm8750AossQmpMcoreMboxOffset / 4];
    const bool box = e.ok[Sm8750AossQmpMcoreMboxOffset / 4] && e.ok[Sm8750AossQmpMcoreMboxSize / 4] &&
                     mailbox(offset, e.value[Sm8750AossQmpMcoreMboxSize / 4]);
    // Never read past the message RAM: a bad descriptor reads as refused.
    if (box) take(qmpBase + offset);
    else {
        e.address[e.count] = qmpBase | 1;
        e.ok[e.count++] = false;
    }
    const uint32_t rscWords[] = {0u, 0xcu, tcs, tcs + 4}; // no <initializer_list> in the kernel
    for (uint32_t off : rscWords) take(appsRscBase + off);
    for (unsigned i = 0; i < slots; ++i)
        for (uint32_t w : slotWords) take(appsRscBase + tcs + i * stride + w);
    // GPUCC answers only while its AHB branch runs (A840Survey.h).
    if (!(take(gccBase + cfgAhb) & clkOff) && e.ok[gccAt]) take(gpuccBase + cxGdscr);
    e.verdict = judge(e);
    return e;
}

// Returns the number of records emitted.
template<class Sink> unsigned emit(const Evidence &e, uint32_t session, Sink sink) {
    unsigned index = 0;
    const uint32_t summary[4] = {magic, version, e.verdict, e.count};
    A840Trace::emit(session, index++, summary, sink);
    for (unsigned i = 0; i < e.count; i += 2) {
        const bool pair = i + 1 < e.count;
        const uint32_t words[4] = {e.address[i], e.value[i], pair ? e.address[i + 1] : 0,
                                   pair ? e.value[i + 1] : 0};
        A840Trace::emit(session, index++, words, sink);
    }
    return index;
}

// The other APSS clients of the GPU path's four BCMs. This kernel has no
// interconnect framework and cannot read what the firmware voted on DRV-2;
// a DRV has one vote per BCM, so a GPU-only vote could lower a floor the
// firmware set (the display it left scanning out included). y38 starts the
// same way: icc-rpmh sets no get_bw (icc-rpmh.c:257-259), so every node
// begins at INT_MAX and is committed so until sync_state (interconnect/
// core.c:1081-1087,1218-1246), which the GPU's first vote precedes.
// bcm-voter.c:61-125,137-147 turns that into the clamped maximum on MC0 and
// SH0 and the one-hot masks on SH1 (BIT(0)) and ACV (BIT(3))
// (kaanapali.c:1227-1232,1290-1295,1360-1378; neither mask BCM is
// keepalive). Removing the GPU's client recomputes the same ceiling, so the
// votes stay there, as on y38 before sync_state. The cost: DDR stays at
// that ceiling for the rest of the boot (Y700.md, M3c).
inline bool ceiling(const A840CommandDb &db, A840IccClients &out) {
    const auto &mc0 = db.inputs.mc0, &sh0 = db.inputs.sh0, &acv = db.inputs.acv, &sh1 = db.sh1;
    const Sm8750RpmhBcm *const bcms[] = {&mc0, &sh0, &acv, &sh1};
    for (const auto *b : bcms)
        if (!b->present || !b->unit || (b->addr >> 16) != Sm8750CmdDbSlaveBcm || (b->addr & 3)) return false;
    if (!mc0.width || !sh0.width) return false;
    // ebi and qns_llcc: 4 channels, 4- and 16-byte buses (kaanapali.c:305-309,411-417).
    const auto vote = [](const Sm8750RpmhBcm &b, uint64_t divisor) -> uint32_t {
        const uint64_t v = uint64_t(INT32_MAX) * b.width / divisor * 1000 / b.unit;
        return v > Sm8750RpmhBcmVoteMask ? uint32_t(Sm8750RpmhBcmVoteMask) : uint32_t(v ? v : 1);
    };
    out = {{mc0.addr, mc0.vcd, vote(mc0, 4 * 4), vote(mc0, 4)}, {sh1.addr, sh1.vcd, 0, 1},
           {sh0.addr, sh0.vcd, vote(sh0, 16 * 4), vote(sh0, 16)}, {acv.addr, acv.vcd, 0, 8}};
    return true;
}

// The other clients at a stated demand instead of the ceiling: what icc-rpmh commits once the drivers have asked
// (sync_state) and the nodes fall from INT_MAX to the sum of the averages and the largest peak (interconnect/core.c
// aggregate, bcm-voter.c:61-125). The caller names the two figures for ebi and qns_llcc, which the tablet's Linux
// reports alike; the masks stay on as in ceiling().
inline bool floor(const A840CommandDb &db, uint32_t avgKbps, uint32_t peakKbps, A840IccClients &out) {
    if (!avgKbps || !peakKbps || !ceiling(db, out)) return false;
    const auto vote = [](const Sm8750RpmhBcm &b, uint64_t bw, uint64_t divisor) -> uint32_t {
        const uint64_t v = bw * b.width / divisor * 1000 / b.unit;
        return v > Sm8750RpmhBcmVoteMask ? uint32_t(Sm8750RpmhBcmVoteMask) : uint32_t(v ? v : 1);
    };
    const auto &mc0 = db.inputs.mc0, &sh0 = db.inputs.sh0;
    out.mc0.x = vote(mc0, avgKbps, 4 * 4);
    out.mc0.y = vote(mc0, peakKbps, 4);
    out.sh0.x = vote(sh0, avgKbps, 16 * 4);
    out.sh0.y = vote(sh0, peakKbps, 16);
    return true;
}

// The GMU's SMMU route. y38 keeps CB0 for the GPU and allocates every other
// domain from bank 1 up (arm-smmu.c:665-672, arm-smmu-qcom.c
// qcom_adreno_smmu_alloc_context_bank): the GMU on CB1, its ASID and IRQ
// following the bank (arm-smmu.c:793-805). The cold SMMU has every SMR
// invalid and every S2CR FAULT (Y700.md, M3c round 8); slots 0-2 go to the
// GPU, LPAC and GMU streams, nothing is reserved for another owner.
// A840Translation programs only the GMU's slot and bank. ram bounds every
// buffer and table (A840Smmu.h): the hull of XNU's memory, its window
// gPhysBase..+gPhysSize and the DRAM it adopted outside it.
inline bool route(uint64_t ramBase, uint64_t ramBytes, A840Translation::Route &out) {
    if (!ramBytes || ((ramBase | ramBytes) & 4095) || ramBase > UINT64_MAX - ramBytes) return false;
    using namespace BaldurGpuBoard;
    out = {{0, 1, 2}, {0, 1}, {smmuContexts[0], smmuContexts[1]}, 0, 0, 1,
           (3u << 8) | (1u << 1) | 1u, {ramBase, ramBytes}};
    return true;
}
}
