// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840GpuRing.h"

namespace a840 {

IOReturn EncodeGpuIbs(const GpuIb *ibs, unsigned count, uint32_t *words, size_t capacity, size_t *wordCount)
{
    if (!wordCount)
        return kIOReturnBadArgument;
    *wordCount = 0;
    if (count > GpuMaxIbs || (count && !ibs) || !words)
        return kIOReturnBadArgument;
    const size_t needed = count ? size_t(count) * 4u : 2u;
    if (capacity < needed)
        return kIOReturnBadArgument;
    for (unsigned i = 0; i < count; ++i) {
        const GpuIb &ib = ibs[i];
        if (!ib.dwords || ib.dwords > kMaxIbDwords || (ib.flags & ~unsigned(GpuIbBegins)) || (ib.iova & 3u))
            return kIOReturnBadArgument;
    }

    size_t at = 0;
    if (!count) {
        words[at++] = kCpNopHeader;
        words[at++] = 0;
    } else {
        for (unsigned i = 0; i < count; ++i) {
            words[at++] = kCpIndirectBufferHeader;
            words[at++] = uint32_t(ibs[i].iova);
            words[at++] = uint32_t(ibs[i].iova >> 32);
            words[at++] = ibs[i].dwords;
        }
    }
    *wordCount = at;
    return kIOReturnSuccess;
}

A840GpuRingSubmit::A840GpuRingSubmit(const A840RingDeviceOps &ops) : ops_(ops) {}

IOReturn A840GpuRingSubmit::submit(uint32_t gpuContext, const GpuIb *ibs, unsigned count, uint32_t *sequence)
{
    if (sequence)
        *sequence = 0;
    if (!ops_.submitFramed)
        return kIOReturnUnsupported;
    size_t countWords = 0;
    const IOReturn encoded = EncodeGpuIbs(ibs, count, words_, sizeof words_ / sizeof words_[0], &countWords);
    if (encoded)
        return encoded;
    if (count && ops_.useContext)
        ops_.useContext(ops_.context, gpuContext);
    uint32_t issued = 0;
    IOReturn status = ops_.submitFramed(ops_.context, words_, countWords, &issued);
    if (status == kIOReturnNoResources)
        return kIOReturnBusy;
    if (status)
        return status;
    __atomic_store_n(&lastIssued_, issued, __ATOMIC_RELEASE);
    if (sequence)
        *sequence = issued;
    return kIOReturnSuccess;
}

uint32_t A840GpuRingSubmit::completed() const
{
    if (!ops_.fenceValue)
        return __atomic_load_n(&lastCompleted_, __ATOMIC_ACQUIRE);
    uint32_t value = 0;
    if (ops_.fenceValue(ops_.context, &value))
        return __atomic_load_n(&lastCompleted_, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t old = __atomic_load_n(&lastCompleted_, __ATOMIC_ACQUIRE);
        if (int32_t(value - old) <= 0)
            return old;
        if (__atomic_compare_exchange_n(&lastCompleted_, &old, value, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return value;
    }
}

void A840GpuRingSubmit::look() const
{
    if (!ops_.kick)
        return;
    const uint32_t issued = __atomic_load_n(&lastIssued_, __ATOMIC_ACQUIRE);
    const uint32_t done = __atomic_load_n(&lastCompleted_, __ATOMIC_ACQUIRE);
    if (issued != done)
        (void)ops_.kick(ops_.context);
}

void A840GpuRingSubmit::reset(uint32_t completed)
{
    __atomic_store_n(&lastCompleted_, completed, __ATOMIC_RELEASE);
    __atomic_store_n(&lastIssued_, completed, __ATOMIC_RELEASE);
}

A840RingOps A840GpuRingSubmit::ringOps()
{
    A840RingOps ops{};
    ops.context = this;
    ops.submit = &A840GpuRingSubmit::submitCallback;
    ops.completed = &A840GpuRingSubmit::completedCallback;
    ops.look = &A840GpuRingSubmit::lookCallback;
    return ops;
}

IOReturn A840GpuRingSubmit::submitCallback(void *self, uint32_t gpuContext, const GpuIb *ibs, unsigned count,
                                           uint32_t *sequence)
{
    return static_cast<A840GpuRingSubmit *>(self)->submit(gpuContext, ibs, count, sequence);
}

uint32_t A840GpuRingSubmit::completedCallback(void *self)
{
    return static_cast<const A840GpuRingSubmit *>(self)->completed();
}

void A840GpuRingSubmit::lookCallback(void *self)
{
    static_cast<const A840GpuRingSubmit *>(self)->look();
}

} // namespace a840
