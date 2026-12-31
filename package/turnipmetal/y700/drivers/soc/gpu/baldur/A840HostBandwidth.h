// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Power.h"

// One active gfx-mem client with only opp-peak-kBps, as in the TB323FU DT.
// Linux y38 a6xx_gmu.c:1208-1219,1386-1387 selects this OPP before FW start.
// Other clients, initial floors and voter batching are unknown. These are
// isolated demands. Do not infer TCS order, commit positions or a wait mask.
struct A840HostBcm {
    uint32_t addr, vcd, x, y;
    bool valid() const { return x || y; }
    // y38 tcs.h:68-79. A batch commits only its last command per VCD
    // (bcm-voter.c:168-179,300-309). The caller supplies that context.
    uint32_t data(bool lastInVcd) const { return Sm8750BcmCommand(lastInVcd, valid(), x, y); }
};
struct A840HostBandwidth {
    uint32_t peakKbps;
    A840HostBcm sh0, mc0, sh1, acv;
};

inline bool a840HostBandwidth(const A840PowerInputs &r, const Sm8750RpmhBcm &sh1,
                              uint32_t peakKbps, A840HostBandwidth &out)
{
    // y38 kaanapali.c:305-309,371-377,411-417,549-563,1227-1232,1290-1295,
    // 1360-1378. GPU -> LLCC -> EBI crosses SH1, SH0, MC0 and ACV. The
    // HFI CNOC table is separate. SH1 and ACV are one-hot masks.
    const Sm8750RpmhBcm *path[] = {&r.sh0, &r.mc0, &sh1, &r.acv};
    for (unsigned i = 0; i < 4; ++i) {
        const auto &b = *path[i];
        if (!b.present || b.aux_len != 8 || !b.unit || (i < 3 && !b.width) ||
            (b.addr >> 16) != Sm8750CmdDbSlaveBcm || (b.addr & 3)) return false;
        for (unsigned j = 0; j < i; ++j)
            if (b.addr == path[j]->addr) return false;
    }
    // Linux y38 qcom/bcm-voter.c:50-144 and icc-rpmh.c:84-110,176-184.
    // Without an average request x stays zero unless both votes need the
    // active keepalive floor. Preserve a small nonzero vote at each division.
    const auto peak = [peakKbps](const Sm8750RpmhBcm &b, unsigned busWidth) -> A840HostBcm {
        if (!peakKbps) return {b.addr, b.vcd, 1, 1};
        const uint64_t scaled = uint64_t(peakKbps) * b.width / busWidth;
        const uint64_t vote = (scaled ? scaled : 1) * 1000 / b.unit;
        constexpr uint32_t maxVote = Sm8750RpmhBcmVoteMask;
        return {b.addr, b.vcd, 0, vote > maxVote ? maxVote : (vote ? uint32_t(vote) : 1u)};
    };
    out = {peakKbps, peak(r.sh0, 16), peak(r.mc0, 4),
           {sh1.addr, sh1.vcd, 0, peakKbps ? 1u : 0u},
           {r.acv.addr, r.acv.vcd, 0, peakKbps ? 8u : 0u}};
    return true;
}

inline bool a840InitialHostBandwidth(const A840Profile &p, const A840PowerInputs &r,
                                     const Sm8750RpmhBcm &sh1, A840HostBandwidth &out)
{
    if (!p.bootKhz || !p.gpuCount || p.gpuCount > 31) return false;
    uint32_t bootPeak = 0;
    for (unsigned i = 0; i < p.gpuCount; ++i) {
        const auto &o = p.gpu[i];
        if (!o.peakKbps || !o.khz || (i && p.gpu[i-1].khz >= o.khz)) return false;
        if (o.khz == p.bootKhz) bootPeak = o.peakKbps;
    }
    return bootPeak && a840HostBandwidth(r, sh1, bootPeak, out);
}
