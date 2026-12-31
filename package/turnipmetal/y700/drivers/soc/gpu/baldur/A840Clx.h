// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../Sm8750Gpu/adreno830/A830Regs.h"

// Protocol reference: Linux drm/msm/adreno, y38 a6xx_hfi.h:168-202,
// 210-252, 261-285, 309-336 and a6xx_hfi.c:913-982 (upstream 967e62fbeecc).
// The operating limits come from a local catalog, never from the wire encoder.
struct A840ClxDomain {
    uint32_t rating, phases, notify, extra, clxt, clxh, urgent, leakage, budget;
};
struct A840Limit {
    uint32_t feature, domain, revision, enable, path, leakage, mode, sid, timeUs, currentMa;
};
struct A840ClxInput {
    A840ClxDomain domains[2]; // GX, MXG
    A840Limit limits[4];     // IFF and PCLX, each covering GX and MX
};
struct A840Clx {
    uint32_t enable[4], table[14], enableLimits[4], limits[37];
};

// y38 full CLX mode, between ACD and IFPC. The transport assigns each
// sequence number separately and must wait for its ACK before the next step.
inline bool a840Clx(const A840ClxInput &input, A840Clx &out)
{
    constexpr uint32_t control = A830_HFI_HDR(A830_HFI_H2F_FEATURE_CTRL, A830_HFI_MSG_CMD, 4, 0);
    constexpr uint32_t iffPclx = 32, limitsTable = 10;
    A840Clx messages{
        {control, A830_HFI_FEATURE_CLX, 1, 0},
        {A830_HFI_HDR(A830_HFI_H2F_CLX_TBL, A830_HFI_MSG_CMD, 14, 0), 0x20001},
        {control, iffPclx, 1, 0},
        {A830_HFI_HDR(A830_HFI_H2F_TABLE, A830_HFI_MSG_CMD, 37, 0), 0, limitsTable, 4, 8}
    };
    for (unsigned i = 0; i < 2; ++i) {
        const auto &d = input.domains[i];
        if (d.rating > 63 || d.phases > 63 || d.notify > 1 || d.extra > 7) return false;
        auto *p = messages.table + 2 + 6 * i;
        p[0] = (d.rating << 16) | (d.phases << 22) | (d.notify << 28) | (d.extra << 29);
        p[1] = d.clxt;
        p[2] = d.clxh;
        p[3] = d.urgent;
        p[4] = d.leakage;
        p[5] = d.budget;
    }
    unsigned seen = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const auto &l = input.limits[i];
        if (l.feature > 1 || l.domain > 1 || l.revision > 0xffff || l.enable > 1 || l.mode > 3) return false;
        const unsigned key = 1u << (2 * l.feature + l.domain);
        if (seen & key) return false;
        seen |= key;
        auto *p = messages.limits + 5 + 8 * i;
        p[0] = l.feature | (l.domain << 8) | (l.revision << 16);
        p[1] = l.enable;
        p[2] = l.path;
        p[3] = l.leakage;
        p[4] = l.mode;
        p[5] = l.sid;
        p[6] = l.timeUs;
        p[7] = l.currentMa;
    }
    out = messages;
    return true;
}
