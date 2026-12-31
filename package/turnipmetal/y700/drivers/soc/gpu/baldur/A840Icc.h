// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840HostBandwidth.h"

struct A840IccBatch {
    struct Command { uint32_t addr, data; };
    Command cmd[4];
    uint32_t response; // Per-command MSGID response requests.
};

// The provider supplies all other clients' current, quantized demands
// before keepalive, under its transaction lock. Recompute on removal too.
// Neither TCS contents nor an earlier batch can supply these values.
struct A840IccClients {
    A840HostBcm mc0, sh1, sh0, acv;
};

// Dedicated y38 ACTIVE batch. The GPU demand comes from the checked catalog.
// Path order puts SH1 (GFX) before SH0 (LLCC) within their shared VCD.
// See interconnect/core.c:733-746, qcom/icc-rpmh.c:56-104 and
// qcom/bcm-voter.c:61-125,156-179,248-258,288-316,382-383.
inline bool a840IccBatch(const A840HostBandwidth &gpu, const A840IccClients &others,
                         bool add, A840IccBatch &out)
{
    // MC0 and ACV both cover EBI alone (kaanapali.c:1227-1232,1290-1295).
    if (!gpu.peakKbps || others.mc0.valid() != others.acv.valid()) return false;
    const A840HostBcm *demand[] = {&gpu.mc0, &gpu.sh1, &gpu.sh0, &gpu.acv};
    A840HostBcm merged[] = {others.mc0, others.sh1, others.sh0, others.acv};
    constexpr uint32_t vcd[] = {0, 1, 1, 13};
    constexpr uint32_t mask[] = {0, 1, 0, 8};
    A840IccBatch batch{};
    for (unsigned i = 0; i < 4; ++i) {
        const auto &g = *demand[i];
        auto &b = merged[i];
        if ((g.addr >> 16) != Sm8750CmdDbSlaveBcm || (g.addr & 3) ||
            g.addr != b.addr || g.vcd != vcd[i] || b.vcd != g.vcd ||
            g.x || !g.y || (g.y | b.x | b.y) > Sm8750RpmhBcmVoteMask) return false;
        for (unsigned j = 0; j < i; ++j)
            if (g.addr == batch.cmd[j].addr) return false;
        if (mask[i] && (g.y != mask[i] || b.x || (b.y && b.y != mask[i]))) return false;

        // GPU adds no average. Max combines peaks and also the on/off masks.
        if (add && g.y > b.y) b.y = g.y;
        if (!mask[i] && !b.valid()) b.x = b.y = 1;

        // apps_bcm_voter has no qcom,tcs-wait override. Commit and request
        // a response on the last command in each ACTIVE VCD (rpmh-rsc.c:507-520).
        const bool last = i == 3 || vcd[i] != vcd[i + 1];
        batch.cmd[i] = {b.addr, b.data(last)};
        if (last) batch.response |= 1u << i;
    }
    out = batch;
    return true;
}
