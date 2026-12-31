// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840GpuSpace.h"
#include "../Sm8750Gpu/adreno830/A830Cp.h"

namespace {
using M = A840CpPages;
// Upstream's kernel buffer for each of A840CpPages' first five pages.
constexpr unsigned kernel[A840GpuSpace::first] = {GpuBufferSqe, GpuBufferRing, GpuBufferMemptrs, GpuBufferPwrup,
                                                  GpuBufferScratch};
static_assert(M::iova[M::Sqe] == GpuSqeIova);
static_assert(M::iova[M::Ring] == GpuRingIova && M::bytes[M::Ring] == GpuRingBytes);
static_assert(M::iova[M::Memptrs] == GpuMemptrsIova && M::iova[M::Pwrup] == GpuPwrupIova &&
              M::iova[M::Scratch] == GpuScratchIova && M::bytes[M::Memptrs] == GpuPageSize &&
              M::bytes[M::Pwrup] == GpuPageSize && M::bytes[M::Scratch] == GpuPageSize);
// The test pages lie past the kernel buffers, below the client window.
static_assert(M::iova[M::Ib] == uint64_t(GpuPostambleIova) + GpuPageSize && M::iova[M::Target] + M::page <= GpuRecordIova);
static_assert(BaldurGpuBoard::gmemBytes <= GpuGmemBytes);
static_assert(GpuRecordIova + M::recordBytes <= M::lowRecordIova && M::lowRecordIova + M::recordBytes <= GpuGmemIova &&
              M::recordBytes % GpuPageSize == 0);
} // namespace

IOReturn A840GpuSpace::build(NativeAdrenoGpuContextConfig config, const uint8_t *sqe, size_t length) {
    if (used_) return kIOReturnBusy;
    used_ = true;
    if (!config.programmer || !sqe || length != M::sqeFile) return stop(Step::Refused, kIOReturnBadArgument);
    config.sqe_bytes = M::bytes[M::Sqe];
    IOReturn rc = gpu_.bringUp(config, &report_.context);
    if (rc) return stop(Step::Context, rc);
    // At the addresses and sizes of the static_asserts above, each with its CPU view once Ready.
    NativeAdrenoGpuBuffer buffers[GpuBufferCount];
    if ((rc = gpu_.buffers(buffers))) return stop(Step::Buffers, rc);
    auto &sqeBuffer = buffers[GpuBufferSqe];
    size_t copied = 0;
    if ((rc = A830Cp::stageMicrocode(sqe, length, const_cast<void *>(sqeBuffer.cpu), size_t(sqeBuffer.bytes), &copied)))
        return stop(Step::Sqe, rc);
    // Write-combined: the store buffer drains before the CP's first fetch.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < extra; ++i) {
        auto &page = test_[i];
        rc = page.allocate(M::page, M::bits, true);
        if (!rc) rc = page.makeWriteCombined();
        if (!rc && (!page.mapping() || page.spanCount() != 1)) rc = kIOReturnUnsupported;
        if (rc) return stop(Step::Pages, rc); // allocate() zeroed it
    }
    auto &space = gpu_.space();
    for (unsigned i = 0; i < extra; ++i)
        if ((rc = space.reserveAt(&ranges_[i], M::iova[first + i], M::page)) ||
            (rc = space.map(&ranges_[i], test_[i], {M::rights[first + i], false}))) return stop(Step::Map, rc);
    report_.ranges = uint32_t(space.rangeCount());
    for (unsigned i = 0; i < first; ++i) {
        const auto &b = buffers[kernel[i]];
        pages_.page[i] = {b.iova, size_t(b.bytes), static_cast<volatile uint32_t *>(const_cast<void *>(b.cpu))};
    }
    for (unsigned i = 0; i < extra; ++i)
        pages_.page[first + i] = {M::iova[first + i], M::page, static_cast<volatile uint32_t *>(test_[i].mapping())};
    return stop(Step::Done, kIOReturnSuccess);
}
