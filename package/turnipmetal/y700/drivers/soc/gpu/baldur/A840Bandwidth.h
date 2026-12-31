// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../Sm8750Gpu/adreno830/A830Regs.h"
#include "../Sm8750Gpu/adreno830/platform/sm8750/Sm8750Rpmh.h"

// TB323FU y38 drm/msm/adreno/a6xx_hfi.h:135-148. Sequence 0 until queued.
struct A840Bandwidth {
    uint32_t words[A830_HFI_BW_TABLE_DWORDS];
    uint32_t kbps[A830_HFI_BW_MAX_LEVELS];
    unsigned count;
};

// a6xx_catalog.c:2550-2558 and a6xx_gmu.c:1682-1734 match the existing GMU
// encoder, including ACV's inclusive threshold. Host interconnect votes differ.
static_assert(Sm8750RpmhSh0BusWidth == 16 && Sm8750RpmhMc0BusWidth == 4 &&
              Sm8750RpmhAcvGpuPerfmode == (1u << 2) && Sm8750RpmhAcvPerfmodeKbps == 10687500);

// One peak per enabled GPU OPP. A shared peak occupies only one slot. Do not
// expose a partial table if the resources or the OPP set cannot be encoded.
inline bool a840Bandwidth(const Sm8750RpmhResources &resources, const uint32_t *peakKbps,
                          unsigned count, A840Bandwidth &out)
{
    if (!peakKbps || !count) return false;
    const Sm8750RpmhBcm *bcms[] = {&resources.sh0, &resources.mc0, &resources.acv, &resources.cn0};
    for (unsigned i = 0; i < 4; ++i) {
        const auto &b = *bcms[i];
        if (!b.present || (b.addr >> 16) != Sm8750CmdDbSlaveBcm || (b.addr & 3)) return false;
        for (unsigned j = 0; j < i; ++j)
            if (bcms[j]->addr == b.addr) return false;
        // Only the two per-bandwidth channels consume width/unit. ACV is fixed.
        if (i < 3 && b.aux_len < 8) return false;
        if (i < 2 && (!b.width || !b.unit)) return false;
    }

    // a6xx_gmu.c:1965-1994 enumerates distinct peaks in ascending order after off.
    A840Bandwidth table{};
    table.count = 1;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t peak = peakKbps[i];
        if (!peak) return false;
        unsigned at = 1;
        while (at < table.count && table.kbps[at] < peak) ++at;
        if (at < table.count && table.kbps[at] == peak) continue;
        if (table.count == A830_HFI_BW_MAX_LEVELS) return false;
        for (unsigned j = table.count; j > at; --j) table.kbps[j] = table.kbps[j - 1];
        table.kbps[at] = peak;
        ++table.count;
    }

    // a6xx_hfi.c:375-415. Only three of the eight DDR columns and one CNOC
    // column are populated. The commit mask is common to all bandwidth levels.
    auto *w = table.words;
    w[0] = A830_HFI_HDR(A830_HFI_H2F_BW_VOTE_TBL, A830_HFI_MSG_CMD, A830_HFI_BW_TABLE_DWORDS, 0);
    w[A830_HFI_BW_LEVEL_NUM] = table.count;
    w[A830_HFI_BW_CNOC_CMDS] = 1;
    w[A830_HFI_BW_CNOC_WAIT] = 1;
    w[A830_HFI_BW_CNOC_ADDRS] = resources.cn0.addr;
    w[A830_HFI_BW_CNOC_DATA] = Sm8750RpmhCn0Off;
    w[A830_HFI_BW_CNOC_DATA + A830_HFI_BW_MAX_CNOC_CMDS] = Sm8750RpmhCn0On;
    for (unsigned i = 0; i < table.count; ++i) {
        Sm8750RpmhRequest row;
        if (Sm8750RpmhGmuBwRequest(&resources, table.kbps[i], &row) != Sm8750RpmhOk || row.count != 3)
            return false;
        if (i == 0) {
            w[A830_HFI_BW_DDR_CMDS] = row.count;
            w[A830_HFI_BW_DDR_WAIT] = row.wait_mask;
            for (unsigned j = 0; j < row.count; ++j) w[A830_HFI_BW_DDR_ADDRS + j] = row.cmd[j].addr;
        }
        for (unsigned j = 0; j < row.count; ++j)
            w[A830_HFI_BW_DDR_DATA + i * A830_HFI_BW_MAX_DDR_CMDS + j] = row.cmd[j].data;
    }
    out = table;
    return true;
}
