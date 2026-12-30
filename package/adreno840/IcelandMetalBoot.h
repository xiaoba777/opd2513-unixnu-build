// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef ICELAND_METAL_BOOT_H
#define ICELAND_METAL_BOOT_H

#include <stdint.h>

namespace iceland_gpu {
// One load request only. The graphics family can finish registering its
// metaclass asynchronously. Never retry class creation or device publication.
template <typename Lookup, typename Load, typename Sleep>
auto waitForAccelerator(Lookup lookup, Load load, Sleep sleep, int &loadStatus, uint32_t &waitMs)
    -> decltype(lookup()) {
    loadStatus = 0;
    waitMs = 0;
    auto parent = lookup();
    if (parent) return parent;
    loadStatus = load();
    parent = lookup();
    for (uint32_t ms = 50; !parent && waitMs < 3150; ms *= 2) {
        sleep(ms);
        waitMs += ms;
        parent = lookup();
    }
    return parent;
}

// Hybrid OPD2513 VM16K has 16 KiB software pages but two 4 KiB granules.
// This check is used only for an unsupported native page geometry.
template <typename CpuState>
inline bool hybridPages(const CpuState &cpu, uint64_t pageBytes, unsigned pgShift) {
    return pageBytes == 16384 && pgShift == 12 &&
           cpu.kernel_page_bytes == 16384 && cpu.kernel_map_page_bytes == 16384 &&
           ((cpu.tcr >> 14) & 3u) == 0u && ((cpu.tcr >> 30) & 3u) == 2u &&
           (cpu.sctlr & 1u) && (cpu.ttbr1 & UINT64_C(0x0000fffffffff000)) &&
           !(cpu.ttbr1 & UINT64_C(0xffe));
}
} // namespace iceland_gpu
#endif
