/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemory.h"
IOReturn NativeAdrenoQueryCpuPages_upstream(NativeAdrenoCpuState *out);
#define NativeAdrenoQueryCpuPages NativeAdrenoQueryCpuPages_upstream
#include "NativeAdrenoCpu.cpp"
#undef NativeAdrenoQueryCpuPages

IOReturn NativeAdrenoQueryCpuPages(NativeAdrenoCpuState *out)
{
    const IOReturn status = NativeAdrenoQueryCpuPages_upstream(out);
    if (status == kIOReturnSuccess || !out) return status;
#if defined(ICELAND_VM16K) && ICELAND_VM16K
    const bool hybrid_vm16k =
        PAGE_SIZE == 16384 &&
        ARM_PGSHIFT == 12 &&
        out->kernel_page_bytes == 16384 &&
        out->kernel_map_page_bytes == 16384 &&
        ((out->tcr >> 14) & 3u) == 0u &&
        ((out->tcr >> 30) & 3u) == 2u &&
        (out->sctlr & 1u) != 0 &&
        (out->ttbr1 & UINT64_C(0x0000fffffffff000)) != 0 &&
        !(out->ttbr1 & UINT64_C(0xffe));
    if (hybrid_vm16k) return kIOReturnSuccess;
#endif
    return status;
}
