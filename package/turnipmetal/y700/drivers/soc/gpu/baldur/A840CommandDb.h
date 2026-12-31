// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Power.h"

// Decode an immutable AOP command DB copy, never the device window. The
// caller owns the 128 KiB snapshot. Keep the A830 16-corner limit intact.
// Require all host and GMU resources before exposing any of the results.
struct A840CommandDb {
    A840PowerInputs inputs;
    Sm8750RpmhBcm sh1;
    uint32_t arcAddress[4]; // gfx, gmxc, cx, mx
};

inline bool a840CommandDb(const Sm8750CmdDb &db, A840CommandDb &out)
{
    A840CommandDb t{};
    A840Rail *rails[] = {&t.inputs.gfx, &t.inputs.gmxc, &t.inputs.cx, &t.inputs.mx};
    const char *arcNames[] = {"gfx.lvl", "gmxc.lvl", "cx.lvl", "mx.lvl"};
    for (unsigned i = 0; i < 4; ++i) {
        auto &r = *rails[i];
        Sm8750CmdDbEntry e{};
        if (Sm8750CmdDbFind(&db, arcNames[i], Sm8750CmdDbSlaveArc, &e) ||
            e.aux_len < 4 || e.aux_len > sizeof r.vlvl || (e.aux_len & 1)) return false;
        for (unsigned j = 0; j < i; ++j) if (t.arcAddress[j] == e.addr) return false;
        t.arcAddress[i] = e.addr;
        const uint8_t *data = db.snapshot + e.aux_offset;
        r.count = e.aux_len / 2;
        for (unsigned j = 0; j < r.count; ++j)
            r.vlvl[j] = uint16_t(data[2*j] | (data[2*j+1] << 8));
        while (r.count && !r.vlvl[r.count-1]) --r.count;
        if (!r.valid()) return false;
    }

    const char *bcmNames[] = {"SH0", "MC0", "ACV", "CN0", "SH1"};
    Sm8750RpmhBcm *bcms[] = {&t.inputs.sh0, &t.inputs.mc0, &t.inputs.acv, &t.inputs.cn0, &t.sh1};
    for (unsigned i = 0; i < 5; ++i) {
        auto &r = *bcms[i];
        Sm8750CmdDbEntry e{};
        if (Sm8750CmdDbFind(&db, bcmNames[i], Sm8750CmdDbSlaveBcm, &e) ||
            e.aux_len != 8 || db.snapshot[e.aux_offset + 7] ||
            Sm8750CmdDbBcm(&db, bcmNames[i], &r.addr, &r.unit, &r.width, &r.vcd) ||
            !r.unit || (i != 2 && !r.width)) return false;
        for (unsigned j = 0; j < i; ++j) if (bcms[j]->addr == r.addr) return false;
        r.present = 1;
        r.aux_len = e.aux_len;
    }
    out = t;
    return true;
}
