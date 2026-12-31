// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Buffers.h"
#include "A840BootMap.h"
#include "smmu/A840Kit.h"

// Immutable GMU boot map, separate from the growable 2 GiB VM. Serialize
// with the buffer owner. A840Translation owns the hardware lifetime.
class A840Tables final {
    friend class A840Translation;
    static constexpr size_t pages = A840BootMap::pages, bytes = A840BootMap::bytes;
    static constexpr size_t leaves = A840BootMap::leaves;
    GpuMemory pool_;
    ArmSmmu4KConfig config_{};
    ArmSmmu4KResult result_{};
    bool built_ = false, held_ = false;

public:
    A840Tables() = default;
    A840Tables(const A840Tables &) = delete;
    A840Tables &operator=(const A840Tables &) = delete;
    bool ready() const { return built_; }
    const ArmSmmu4KResult *result() const { return ready() ? &result_ : nullptr; }

    IOReturn build(const A840Buffers &backing) {
        if (built_) return kIOReturnBusy;
        if (!backing.ready()) return kIOReturnNotReady;
        if (!backing.defaultLayout() || !A840BootMap::covers(backing.ranges(), backing.count()))
            return kIOReturnBadArgument;
        auto rc = pool_.allocate(bytes, BaldurGpuBoard::ipaBits, true);
        if (rc) return rc;
        if (!pool_.mapping() || (reinterpret_cast<uintptr_t>(pool_.mapping()) & 4095) ||
            pool_.bytes() != bytes || pool_.spanCount() != 1 || !pool_.spans() ||
            !pool_.spans()[0].physical || pool_.spans()[0].offset || pool_.spans()[0].bytes != bytes)
            return discard(kIOReturnBadArgument);
        config_ = {32, BaldurGpuBoard::ipaBits, pool_.spans()[0].physical, leaves};
        if (A840KitBuild(&config_, backing.ranges(), backing.count(),
                           static_cast<uint64_t *>(pool_.mapping()), pages, &result_) != ArmSmmu4KSuccess)
            return discard(kIOReturnBadArgument);
        // Clean the actual page-table memory, then read it back through a
        // bounded physical mapping. This does not prove device visibility.
        rc = GpuCacheMaintain(pool_.mapping(), bytes, GpuCacheClean);
        if (rc) return discard(rc);
        if (!verify(backing)) return discard(kIOReturnIOError);
        built_ = true;
        return kIOReturnSuccess;
    }

    bool audit(const A840Buffers &backing) const { return ready() && verify(backing); }
    IOReturn holdForDevice() {
        if (!built_ || held_) return built_ ? kIOReturnBusy : kIOReturnNotReady;
        held_ = true;
        return kIOReturnSuccess;
    }
    IOReturn retireAfterQuiescence() {
        if (!held_) return kIOReturnNotReady;
        held_ = false;
        return kIOReturnSuccess;
    }
    IOReturn release() {
        if (held_) return kIOReturnBusy;
        if (!built_) return kIOReturnNotReady;
        return discard(kIOReturnSuccess);
    }

private:
    bool verify(const A840Buffers &backing, const ArmSmmu4KIo *io = nullptr, unsigned bank = 0,
                const A840KitContext *context = nullptr) const {
        if (!backing.defaultLayout() || !A840BootMap::covers(backing.ranges(), backing.count()) ||
            !A840BootMap::shape(result_, config_.table_physical)) return false;
        const A840KitTableMemory memory{static_cast<const uint64_t *>(pool_.mapping()), config_.table_physical, pages};
        unsigned char visited[pages]{};
        constexpr size_t reads = pages * 512;
        const A840KitAuditRegion region{backing.ranges(), backing.count(), pages, reads, visited, sizeof visited};
        if (io) {
            if (!held_ || !context) return false;
            A840KitAuditResult observed{};
            return A840KitObserveAuditedContext(io, bank, context, &memory, &config_, &result_, &region, &observed) ==
                       ArmSmmu4KSuccess && observed.complete && observed.lower.complete &&
                   observed.lower.descriptor_reads == reads;
        }
        A840KitTableAuditResult walk{};
        return A840KitAuditTables(&memory, &config_, &result_, &region, config_.table_physical, &walk)
                   == ArmSmmu4KSuccess && walk.complete && walk.descriptor_reads == reads &&
               walk.table_pages == pages && walk.leaf_pages == leaves;
    }
    IOReturn discard(IOReturn cause) {
        built_ = false;
        config_ = {};
        result_ = {};
        pool_.release();
        return cause;
    }
};
