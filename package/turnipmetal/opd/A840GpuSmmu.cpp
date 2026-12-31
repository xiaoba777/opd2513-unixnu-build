// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840GpuSmmu.h"

namespace a840 {

A840GpuSmmuWalker::A840GpuSmmuWalker(const A840GpuSmmuTlb &tlb, const A840GpuSmmuPower &power)
    : tlb_(tlb), power_(power)
{
}

template <class F>
IOReturn A840GpuSmmuWalker::awake(F f)
{
    if (!power_.begin)
        return f();
    if (!power_.begin(power_.context))
        return kIOReturnNotReady;
    const IOReturn status = f();
    if (power_.end)
        power_.end(power_.context);
    return status;
}

IOReturn A840GpuSmmuWalker::flush(uint64_t iova, uint64_t bytes)
{
    if (__atomic_load_n(&failed_, __ATOMIC_ACQUIRE))
        return kIOReturnNotReady;
    return awake([&] {
        const bool pageRange = bytes && bytes <= uint64_t(kA840SmmuTlbPageLimit) * GpuPageSize;
        const bool done = pageRange ? tlb_.pages && tlb_.pages(tlb_.context, iova, bytes)
                                    : tlb_.all && tlb_.all(tlb_.context);
        return done ? kIOReturnSuccess : kIOReturnIOError;
    });
}

bool A840GpuSmmuWalker::still() const
{
    return power_.still ? power_.still(power_.context) : false;
}

IOReturn A840GpuSmmuWalker::settle()
{
    return flush(0, 0);
}

void A840GpuSmmuWalker::fault()
{
    __atomic_store_n(&failed_, true, __ATOMIC_RELEASE);
}

IOReturn A840GpuSmmuWalker::discard(uint64_t)
{
    return kIOReturnUnsupported;   /* the old SMMU programmer has no discard path here */
}

bool A840GpuSmmuWalker::failed() const
{
    return __atomic_load_n(&failed_, __ATOMIC_ACQUIRE);
}

A840WalkerOps A840GpuSmmuWalker::walkerOps()
{
    A840WalkerOps ops{};
    ops.context = this;
    ops.flush = &A840GpuSmmuWalker::flushCallback;
    ops.still = &A840GpuSmmuWalker::stillCallback;
    ops.settle = &A840GpuSmmuWalker::settleCallback;
    ops.fault = &A840GpuSmmuWalker::faultCallback;
    ops.discard = &A840GpuSmmuWalker::discardCallback;
    return ops;
}

IOReturn A840GpuSmmuWalker::flushCallback(void *self, uint64_t iova, uint64_t bytes)
{
    return static_cast<A840GpuSmmuWalker *>(self)->flush(iova, bytes);
}

bool A840GpuSmmuWalker::stillCallback(void *self)
{
    return static_cast<const A840GpuSmmuWalker *>(self)->still();
}

IOReturn A840GpuSmmuWalker::settleCallback(void *self)
{
    return static_cast<A840GpuSmmuWalker *>(self)->settle();
}

void A840GpuSmmuWalker::faultCallback(void *self)
{
    static_cast<A840GpuSmmuWalker *>(self)->fault();
}

IOReturn A840GpuSmmuWalker::discardCallback(void *self, uint64_t physical)
{
    return static_cast<A840GpuSmmuWalker *>(self)->discard(physical);
}

} // namespace a840
