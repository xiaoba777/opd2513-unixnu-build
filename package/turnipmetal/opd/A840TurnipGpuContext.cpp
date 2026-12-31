// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840TurnipGpuContext.h"
#include <string.h>

namespace a840 {

namespace {
constexpr uint64_t kIova[A840TurnipGpuContext::Count] = {
    A840TurnipGpuContext::SqeIova, A840TurnipGpuContext::AqeIova, A840TurnipGpuContext::RingIova,
    A840TurnipGpuContext::MemptrsIova, A840TurnipGpuContext::PwrupIova, A840TurnipGpuContext::ScratchIova,
};
constexpr size_t kBytes[A840TurnipGpuContext::Count] = {
    A840TurnipGpuContext::SqeBytes, A840TurnipGpuContext::AqeBytes, A840TurnipGpuContext::RingBytes,
    A840TurnipGpuContext::MemptrsBytes, A840TurnipGpuContext::PwrupBytes, A840TurnipGpuContext::ScratchBytes,
};
}

IOReturn A840TurnipGpuContext::prepare(GpuSpace &space, unsigned output_bits,
                                       const uint8_t *sqe, size_t sqe_bytes,
                                       const uint8_t *aqe, size_t aqe_bytes)
{
    if (space_ || ready_)
        return kIOReturnBusy;
    if (!sqe && sqe_bytes)
        return kIOReturnBadArgument;
    if (!aqe && aqe_bytes)
        return kIOReturnBadArgument;
    if (sqe_bytes > SqeBytes || aqe_bytes > AqeBytes)
        return kIOReturnBadArgument;

    space_ = &space;
    IOReturn status = kIOReturnSuccess;
    for (unsigned i = 0; i < Count && !status; ++i) {
        const bool executable = i == Sqe || i == Aqe;
        const uint8_t *firmware = i == Sqe ? sqe : i == Aqe ? aqe : nullptr;
        const size_t firmwareBytes = i == Sqe ? sqe_bytes : i == Aqe ? aqe_bytes : 0;

        status = memories_[i].allocate(kBytes[i], output_bits, true);
        if (status)
            break;
        if (firmwareBytes)
            memcpy(memories_[i].mapping(), firmware, firmwareBytes);
        status = memories_[i].makeWriteCombined();
        if (status)
            break;

        ranges_[i].owner = KernelOwner;
        status = space.reserveAt(&ranges_[i], kIova[i], kBytes[i]);
        if (status)
            break;
        const GpuAccess access{
            executable ? unsigned(ArmSmmu4KRead | ArmSmmu4KExecute)
                       : unsigned(ArmSmmu4KRead | ArmSmmu4KWrite),
            false,
        };
        status = space.map(&ranges_[i], memories_[i], access);
    }
    if (status) {
        cleanup(space);
        return status;
    }
    ready_ = true;
    return kIOReturnSuccess;
}

void A840TurnipGpuContext::cleanup(GpuSpace &space)
{
    if (space_ != &space)
        return;
    for (unsigned i = 0; i < Count; ++i) {
        if (ranges_[i].bytes)
            space.release(&ranges_[i]);
    }
    for (unsigned i = 0; i < Count; ++i) {
        if (memories_[i].bytes())
            memories_[i].release();
    }
    for (unsigned i = 0; i < Count; ++i)
        ranges_[i] = GpuRange{};
    ready_ = false;
    space_ = nullptr;
}

void A840TurnipGpuContext::release(GpuSpace &space)
{
    cleanup(space);
}

uint64_t A840TurnipGpuContext::iova(unsigned index) const
{
    return ready_ && index < Count ? ranges_[index].iova : 0;
}

size_t A840TurnipGpuContext::bytes(unsigned index) const
{
    return ready_ && index < Count ? ranges_[index].bytes : 0;
}

uint64_t A840TurnipGpuContext::physical(unsigned index) const
{
    if (!ready_ || index >= Count || !memories_[index].spanCount())
        return 0;
    return memories_[index].spans()[0].physical;
}

void *A840TurnipGpuContext::cpu(unsigned index) const
{
    return ready_ && index < Count ? memories_[index].mapping() : nullptr;
}

} // namespace a840
