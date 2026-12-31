// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Controller.h"
#include "GpuMemory.h"
#include "smmu/A840Kit.h"
#include <IOKit/IOLib.h>

// A840 GMU DDR only. The platform owns the table pool, stream bindings and
// firmware image separately. Serialize all calls and keep this object until
// release succeeds. Nothing here installs a translation or enables DMA.
class A840Buffers final {
    enum Index { Cache, Dummy, Debug, Log, Hfi, Objects };
    static constexpr unsigned page = GpuPageSize; // GpuCpuPagesFit
    static constexpr unsigned bits = BaldurGpuBoard::ipaBits;
    static constexpr unsigned maxRanges = 4096; // A840Smmu / NativeAdrenoGmuContext
    static_assert(bits == 36);

public:
    A840Buffers() = default;
    A840Buffers(const A840Buffers &) = delete;
    A840Buffers &operator=(const A840Buffers &) = delete;

    bool ready() const { return ready_; }
    bool defaultLayout() const {
        // Sorting equal-size, equal-permission ranges erases their roles.
        return ready_ && layout_.log.iova == A840Memory::defaultLog &&
               layout_.hfi.iova == A840Memory::defaultHfi;
    }
    const A840KitRange *ranges() const { return ready_ ? ranges_ : nullptr; }
    unsigned count() const { return ready_ ? count_ : 0; }

    IOReturn allocate(uint64_t logIova, uint64_t hfiIova) {
        if (ready_ || held_) return kIOReturnBusy;
        if (!A840Memory::plan(page, logIova, hfiIova, layout_)) return kIOReturnBadArgument;
        const A840Memory::Region regions[] = {
            layout_.icache, layout_.dummy, layout_.debug, layout_.log, layout_.hfi
        };
        unsigned order[Objects];
        for (unsigned i = 0; i < Objects; ++i) {
            auto &bo = objects_[i];
            const size_t bytes = regions[i].bytes;
            // One CPU view for the full I-cache, with no demand for a 16 MiB
            // contiguous run. Prefer a single span for each small allocation.
            auto rc = bo.allocate(bytes, bits, i != Cache);
            if (i != Cache && (rc == kIOReturnNoMemory || rc == kIOReturnUnsupported)) rc = bo.allocate(bytes, bits, false);
            if (rc) return fail(rc);
            if (bo.spanCount() > maxRanges - count_) return fail(kIOReturnNoResources);
            count_ += unsigned(bo.spanCount());
            unsigned j = i;
            while (j && regions[order[j - 1]].iova > regions[i].iova) {
                order[j] = order[j - 1];
                --j;
            }
            order[j] = i;
        }
        ranges_ = newRanges(count_);
        if (!ranges_) return fail(kIOReturnNoMemory);
        unsigned at = 0;
        for (unsigned i : order)
            if (!describe(i, regions[i], at)) return fail(kIOReturnBadArgument);
        for (auto &bo : objects_) {
            const auto rc = bo.makeWriteCombined();
            if (rc) return fail(rc);
        }
        ready_ = true;
        return kIOReturnSuccess;
    }

    // Hold before publishing ANY of the ranges. Only the owner can prove
    // quiescence and completed TLB unmap, including after a failed launch.
    IOReturn holdForDevice() {
        if (!ready_) return kIOReturnNotReady;
        if (held_) return kIOReturnBusy;
        held_ = true;
        return kIOReturnSuccess;
    }

    bool memory(const uint8_t *image, size_t length, A840Controller::Memory &out) const {
        out = {};
        if (!ready_ || !held_ || !image || !length) return false;
        // The controller and A840Firmware check the caller's image and
        // mappings. Debug and log remain backed for the same lifetime.
        out = {image, length, span(Cache), span(Dummy), span(Hfi), page,
               layout_.log.iova, layout_.hfi.iova};
        return true;
    }

    IOReturn retireAfterQuiescence() {
        if (!held_) return kIOReturnNotReady;
        held_ = false;
        return kIOReturnSuccess;
    }

    IOReturn release() {
        if (held_) return kIOReturnBusy;
        if (!ready_) return kIOReturnNotReady;
        cleanup();
        return kIOReturnSuccess;
    }

private:
    A840Controller::Span span(Index i) const {
        return {static_cast<uint8_t *>(objects_[i].mapping()), objects_[i].bytes()};
    }

    bool describe(unsigned i, A840Memory::Region region, unsigned &at) {
        const auto &bo = objects_[i];
        // Use A840Smmu's candidate policy for XNU: Normal NC, outer
        // shareable, privileged, executable only for instruction storage.
        // Linux's MAP_PRIV flag applies only to the fixed-address BOs.
        constexpr uint64_t limit = uint64_t(1) << bits;
        const unsigned permissions = ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KPrivileged |
                                     (i == Cache ? ArmSmmu4KExecute : 0);
        uint64_t offset = 0;
        for (size_t n = 0; n < bo.spanCount(); ++n) {
            const auto &s = bo.spans()[n];
            if (!s.physical || !s.bytes || ((s.physical | s.bytes) & (page - 1)) ||
                s.physical >= limit || s.bytes > limit - s.physical ||
                s.offset != offset || s.bytes > region.bytes - offset) return false;
            for (unsigned j = 0; j < at; ++j) {
                const auto &r = ranges_[j];
                if (s.physical < r.physical + r.bytes && r.physical < s.physical + s.bytes) return false;
            }
            ranges_[at++] = {region.iova + offset, s.physical, s.bytes, permissions, 0, 2};
            offset += s.bytes;
        }
        return offset == region.bytes;
    }

    IOReturn fail(IOReturn cause) {
        cleanup();
        return cause;
    }
    void cleanup() {
        ready_ = false;
        if (ranges_) deleteRanges(ranges_, count_);
        ranges_ = nullptr;
        count_ = 0;
        for (unsigned i = Objects; i; --i) objects_[i - 1].release();
    }
    // From the shared data range, as the core's span lists (GpuMemory.cpp): the private one can run out.
#ifdef ADRENO830_HOST_TEST
    static A840KitRange *newRanges(size_t n) { return IONewData(A840KitRange, n); }
    static void deleteRanges(A840KitRange *r, size_t n) { (void)n; IODeleteData(r, A840KitRange, n); }
#else
    static A840KitRange *newRanges(size_t n) { return IONewDataShareable(A840KitRange, n); }
    static void deleteRanges(A840KitRange *r, size_t n) { IODeleteDataShareable(r, A840KitRange, n); }
#endif

    GpuMemory objects_[Objects];
    A840Memory::Plan layout_{};
    A840KitRange *ranges_ = nullptr;
    unsigned count_ = 0;
    bool ready_ = false, held_ = false;
};
