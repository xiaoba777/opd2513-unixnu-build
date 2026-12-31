// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Bandwidth.h"
#include "Gen8Perf.h"

// Linux y38 drm/msm/adreno/a6xx_gmu.h has 32 GX and 6 CX rows including off.
// This board's command database has 20 GFX corners, exceeding the 830 layout.
struct A840Rail {
    uint16_t vlvl[20];
    unsigned count;
    bool valid() const {
        if (count < 2 || count > 20 || vlvl[0] != 0) return false;
        for (unsigned i = 1; i < count; ++i) if (vlvl[i] <= vlvl[i-1]) return false;
        return true;
    }
};

struct A840Clock { uint32_t khz, level; };
struct A840Opp { uint32_t khz, level, peakKbps, acd; bool hasAcd; };
struct A840Profile {
    A840Opp gpu[31];
    A840Clock gmu[5];
    unsigned gpuCount, gmuCount;
    uint32_t bootKhz;
};
struct A840PowerInputs {
    A840Rail gfx, gmxc, cx, mx;
    Sm8750RpmhBcm sh0, mc0, acv, cn0;
};
struct A840Power {
    struct { uint32_t vote, dep, khz; } gx[32];
    struct { uint32_t vote, khz; } cx[6];
    unsigned gx_count, cx_count;
    uint32_t perf[7 + 32 * 3 + 6 * 2];
    unsigned perfWords;
    A840Bandwidth bw;
    uint8_t bus[32];   // each gx row's index in bw (0 for row 0, off): GX_BW_PERF_VOTE's third word
    uint32_t acd[A830_HFI_ACD_TABLE_DWORDS];
    uint32_t initial[A830_HFI_GX_BW_PERF_VOTE_DWORDS];
};

// Build only the payloads. Sequence assignment, handshakes and transport
// belong to the caller. No MMIO or clock changes. See y38 a6xx_gmu.c:1790-1959,
// 2009-2022,2083-2114 and a6xx_hfi.c:298-344,1095-1104.
inline bool a840Power(const A840Profile &p, const A840PowerInputs &r, A840Power &out)
{
    if (!p.gpuCount || p.gpuCount > 31 || !p.gmuCount || p.gmuCount > 5 || !p.bootKhz ||
        !r.gfx.valid() || !r.gmxc.valid() || !r.cx.valid() || !r.mx.valid()) return false;

    A840Power t{};
    t.gx_count = p.gpuCount + 1;
    t.cx_count = p.gmuCount + 1;
    t.gx[0].dep = A830_DEP_VOTE_OFF;
    uint32_t peaks[31];
    unsigned boot = 0, acdCount = 0;
    for (unsigned i = 0; i < p.gpuCount; ++i) {
        const auto &o = p.gpu[i];
        auto &row = t.gx[i+1];
        if (!o.level || o.khz <= t.gx[i].khz || !gen8::arc(r.gfx, r.gmxc, o.level, row.vote)) return false;
        // MX is indexed by the original OPP, independently of GX quantization.
        const unsigned mx = gen8::ceiling(r.mx, o.level);
        if (mx == r.mx.count) return false;
        row.dep = A830_DEP_VOTE_LINUX(A830_DEP_CX_NONE, mx);
        row.khz = o.khz;
        peaks[i] = o.peakKbps;
        if (o.khz == p.bootKhz) boot = i + 1;
        if (o.hasAcd) {
            t.acd[A830_HFI_ACD_ENABLE_IDX] |= 1u << (i + 1);
            t.acd[A830_HFI_ACD_DATA_IDX + acdCount++] = o.acd;
        }
    }
    if (!boot) return false; // Only accept an actual enabled startup OPP.
    for (unsigned i = 0; i < p.gmuCount; ++i) {
        const auto &o = p.gmu[i];
        auto &row = t.cx[i+1];
        if (!o.level || o.khz <= t.cx[i].khz || !gen8::arc(r.cx, r.mx, o.level, row.vote)) return false;
        row.khz = o.khz;
    }
    t.perfWords = gen8::packPerf(t);
    if (!t.perfWords) return false;
    if (acdCount) {
        t.acd[0] = A830_HFI_HDR(A830_HFI_H2F_ACD_TBL, A830_HFI_MSG_CMD, A830_HFI_ACD_TABLE_DWORDS, 0);
        t.acd[A830_HFI_ACD_VERSION_IDX] = A830_HFI_ACD_TABLE_VERSION;
        t.acd[A830_HFI_ACD_STRIDE_IDX] = A830_HFI_ACD_TABLE_STRIDE;
        t.acd[A830_HFI_ACD_LEVELS_IDX] = acdCount;
    }
    Sm8750RpmhResources bcm{};
    bcm.sh0 = r.sh0; bcm.mc0 = r.mc0; bcm.acv = r.acv; bcm.cn0 = r.cn0;
    if (!a840Bandwidth(bcm, peaks, p.gpuCount, t.bw)) return false;
    for (unsigned i = 0; i < p.gpuCount; ++i) {
        unsigned bus = 1;
        while (bus < t.bw.count && t.bw.kbps[bus] != peaks[i]) ++bus;
        if (bus == t.bw.count) return false;
        t.bus[i+1] = uint8_t(bus);
    }
    t.initial[0] = A830_HFI_HDR(A830_HFI_H2F_GX_BW_PERF_VOTE, A830_HFI_MSG_CMD, A830_HFI_GX_BW_PERF_VOTE_DWORDS, 0);
    t.initial[1] = 1;
    t.initial[2] = boot;
    t.initial[3] = t.bus[boot];
    out = t;
    return true;
}
