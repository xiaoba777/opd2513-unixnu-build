// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include "A840Trace.h"
#include "BaldurGpuBoard.h"

// baldur-gpu-survey=1: one read-only pass over what the firmware left on for
// the GPU and USB paths when this kernel starts cold (no Linux before it).
// Nothing is written. GCC, the APSS RSC and the AOSS message RAM are always
// on. GPUCC is read only while GCC_GPU_CFG_AHB_CLK reports running (CLK_OFF,
// bit 31, clear): y38 keeps that branch on as critical (gcc-kaanapali.c:3466),
// but no Linux ran before this kernel.
//
// Records (A840Trace, tools/baldur-gpu-trace.py): index 0 is the summary
// {'SURV', version, GPUCC read, register count}, then two registers each,
// {address, value, address, value}. A read the adapter refused reads as
// address | 1 with value 0.
namespace A840Survey {
struct Reg { uint32_t base, offset; };
constexpr uint32_t magic = 0x56525553, version = 1;   // "SURV"
constexpr uint32_t cfgAhb = 0x71004, clkOff = 1u << 31;

// gcc-kaanapali.c (y38 /usr/local/src/linux-t52): GPLL0 mode, L, user and
// test control; the GPLL0 GPU source votes (0x52000 bits 15, 16) and the
// vote word A840CxIo reads; GPU_CFG_AHB and GPU_GEMNOC_GFX; the USB30_PRIM
// GDSC and its master, sleep, mock UTMI, PHY aux/com aux/pipe and both AXI
// branches.
constexpr Reg always[] = {
    {BaldurGpuBoard::gccBase, 0x0}, {BaldurGpuBoard::gccBase, 0x4}, {BaldurGpuBoard::gccBase, 0x10},
    {BaldurGpuBoard::gccBase, 0x14}, {BaldurGpuBoard::gccBase, 0x18},
    {BaldurGpuBoard::gccBase, 0x52000}, {BaldurGpuBoard::gccBase, 0x52020},
    {BaldurGpuBoard::gccBase, cfgAhb}, {BaldurGpuBoard::gccBase, 0x71010},
    {BaldurGpuBoard::gccBase, 0x39004}, {BaldurGpuBoard::gccBase, 0x39018}, {BaldurGpuBoard::gccBase, 0x39028},
    {BaldurGpuBoard::gccBase, 0x3902c}, {BaldurGpuBoard::gccBase, 0x39068}, {BaldurGpuBoard::gccBase, 0x3906c},
    {BaldurGpuBoard::gccBase, 0x39070}, {BaldurGpuBoard::gccBase, 0x39090}, {BaldurGpuBoard::gccBase, 0x39094},
    // rpmh-rsc.c: DRV id/version and config, then the first eight words of
    // TCS 0 (A840Mappings appsBytes covers them).
    {BaldurGpuBoard::appsRscBase, 0x0}, {BaldurGpuBoard::appsRscBase, 0x4}, {BaldurGpuBoard::appsRscBase, 0xc},
    {BaldurGpuBoard::appsRscBase, BaldurGpuBoard::appsTcsOffset + 0x0},
    {BaldurGpuBoard::appsRscBase, BaldurGpuBoard::appsTcsOffset + 0x4},
    {BaldurGpuBoard::appsRscBase, BaldurGpuBoard::appsTcsOffset + 0x8},
    {BaldurGpuBoard::appsRscBase, BaldurGpuBoard::appsTcsOffset + 0xc},
    {BaldurGpuBoard::appsRscBase, BaldurGpuBoard::appsTcsOffset + 0x10},
    {BaldurGpuBoard::appsRscBase, BaldurGpuBoard::appsTcsOffset + 0x14},
    {BaldurGpuBoard::appsRscBase, BaldurGpuBoard::appsTcsOffset + 0x18},
    {BaldurGpuBoard::appsRscBase, BaldurGpuBoard::appsTcsOffset + 0x1c},
    // qcom_aoss.c: the message RAM descriptor (magic, version, features,
    // both cores' state and channel words).
    {BaldurGpuBoard::qmpBase, 0x0}, {BaldurGpuBoard::qmpBase, 0x4}, {BaldurGpuBoard::qmpBase, 0x8},
    {BaldurGpuBoard::qmpBase, 0xc}, {BaldurGpuBoard::qmpBase, 0x10}, {BaldurGpuBoard::qmpBase, 0x14},
    {BaldurGpuBoard::qmpBase, 0x18}, {BaldurGpuBoard::qmpBase, 0x1c},
};
// gpucc-kaanapali.c and A840Clock.h: GPU PLL0 mode, L, user and test
// control; the HLOS1 vote; the CX GDSC, its status and AON branches; the
// GMU and HUB root command and config words.
constexpr Reg gated[] = {
    {BaldurGpuBoard::gpuccBase, 0x0}, {BaldurGpuBoard::gpuccBase, 0x4}, {BaldurGpuBoard::gpuccBase, 0x10},
    {BaldurGpuBoard::gpuccBase, 0x14}, {BaldurGpuBoard::gpuccBase, 0x18}, {BaldurGpuBoard::gpuccBase, 0x7000},
    {BaldurGpuBoard::gpuccBase, 0x9004}, {BaldurGpuBoard::gpuccBase, 0x9008}, {BaldurGpuBoard::gpuccBase, 0x9080},
    {BaldurGpuBoard::gpuccBase, 0x9094}, {BaldurGpuBoard::gpuccBase, 0x90bc}, {BaldurGpuBoard::gpuccBase, 0x90d4},
    {BaldurGpuBoard::gpuccBase, 0x90e4}, {BaldurGpuBoard::gpuccBase, 0x90e8}, {BaldurGpuBoard::gpuccBase, 0x9318},
    {BaldurGpuBoard::gpuccBase, 0x931c}, {BaldurGpuBoard::gpuccBase, 0x93e8}, {BaldurGpuBoard::gpuccBase, 0x93ec},
    {BaldurGpuBoard::gpuccBase, 0x93f0}, {BaldurGpuBoard::gpuccBase, 0x93f4},
};
constexpr unsigned alwaysCount = sizeof always / sizeof always[0];
constexpr unsigned gatedCount = sizeof gated / sizeof gated[0];

// Io: bool read(uint32_t physical, uint32_t &value), one 32-bit load.
// Returns the number of records emitted.
template<class Io, class Sink>
unsigned run(Io &io, uint32_t session, Sink sink)
{
    uint32_t addresses[alwaysCount + gatedCount + 1] = {}, values[alwaysCount + gatedCount + 1] = {};
    unsigned count = 0;
    bool gpucc = false;
    auto take = [&](const Reg &r) {
        const uint32_t pa = r.base + r.offset;
        uint32_t v = 0;
        const bool ok = io.read(pa, v);
        addresses[count] = ok ? pa : pa | 1;
        values[count++] = ok ? v : 0;
        return ok;
    };
    for (const auto &r : always) {
        const bool ok = take(r);
        if (r.base == BaldurGpuBoard::gccBase && r.offset == cfgAhb)
            gpucc = ok && !(values[count - 1] & clkOff);
    }
    if (gpucc)
        for (const auto &r : gated) take(r);
    unsigned index = 0;
    const uint32_t summary[4] = {magic, version, gpucc, count};
    A840Trace::emit(session, index++, summary, sink);
    // An odd count pairs the last register with the zeroed spare slot.
    for (unsigned i = 0; i < count; i += 2) {
        const uint32_t words[4] = {addresses[i], values[i], addresses[i + 1], values[i + 1]};
        A840Trace::emit(session, index++, words, sink);
    }
    return index;
}
}
