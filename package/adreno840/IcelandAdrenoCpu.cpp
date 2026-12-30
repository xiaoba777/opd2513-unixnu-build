/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemory.h"
#include "IcelandMetalBoot.h"
IOReturn NativeAdrenoQueryCpuPages_upstream(NativeAdrenoCpuState *out);
#define NativeAdrenoQueryCpuPages NativeAdrenoQueryCpuPages_upstream
#include "NativeAdrenoCpu.cpp"
#undef NativeAdrenoQueryCpuPages

IOReturn NativeAdrenoQueryCpuPages(NativeAdrenoCpuState *out)
{
    const IOReturn status = NativeAdrenoQueryCpuPages_upstream(out);
#if defined(ICELAND_VM16K) && ICELAND_VM16K
    if (status == kIOReturnUnsupported && out && iceland_gpu::hybridPages(*out, PAGE_SIZE, ARM_PGSHIFT))
        return kIOReturnSuccess;
#endif
    return status;
}
