/* SPDX-License-Identifier: MIT */
#pragma once
#include "../Sm8750Gpu/adreno830/A830Regs.h"

// Common Gen8 voltage rounding and HFI_TABLE_GPU_PERF layout. The two chips
// have different OPP counts and independent limits on the ARC corner lists.
namespace gen8 {
template<class Rail>
inline unsigned ceiling(const Rail &r, uint32_t level)
{
    unsigned i = 0;
    while (i < r.count && r.vlvl[i] < level) ++i;
    return i;
}

// Caller validates nonempty, bounded input rails.
template<class Rail>
inline bool arc(const Rail &primary, const Rail &secondary, uint32_t level, uint32_t &vote)
{
    const unsigned p = ceiling(primary, level);
    if (p == primary.count) return false;
    // Secondary follows the rounded primary, saturating at its last corner.
    const unsigned s = ceiling(secondary, primary.vlvl[p]);
    vote = A830_ARC_VOTE(p, s == secondary.count ? s - 1 : s, primary.vlvl[p]);
    return true;
}

template<class Tables>
inline unsigned packPerf(Tables &t)
{
    static_assert(sizeof(t.perf) >= 7 * sizeof(uint32_t) + sizeof(t.gx) + sizeof(t.cx));
    static_assert(sizeof(t.perf) / sizeof(uint32_t) <= 255);
    if (t.gx_count > sizeof(t.gx) / sizeof(t.gx[0]) || t.cx_count > sizeof(t.cx) / sizeof(t.cx[0])) return 0;
    auto *p = t.perf;
    unsigned n = 1;
    p[n++] = 0;
    p[n++] = A830_HFI_TABLE_GPU_PERF;
    p[n++] = t.gx_count;
    p[n++] = 3;
    for (unsigned i = 0; i < t.gx_count; ++i) {
        p[n++] = t.gx[i].vote;
        p[n++] = t.gx[i].dep;
        p[n++] = t.gx[i].khz;
    }
    p[n++] = t.cx_count;
    p[n++] = 2;
    for (unsigned i = 0; i < t.cx_count; ++i) {
        p[n++] = t.cx[i].vote;
        p[n++] = t.cx[i].khz;
    }
    p[0] = A830_HFI_HDR(A830_HFI_H2F_TABLE, A830_HFI_MSG_CMD, n, 0);
    return n;
}
} // namespace gen8
