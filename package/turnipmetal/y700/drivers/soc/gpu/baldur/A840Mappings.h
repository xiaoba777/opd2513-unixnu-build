// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Controller.h"
#include "A840CxIo.h"
#include "A840Tcs.h"
#include "GpuMemory.h"
#include <IOKit/IODeviceMemory.h>

// The platform serializes every call and owns the physical pages, including
// the unused part of each boundary page. No mapping is made at construction.
// No register is read or written here. The controller still checks ownership
// on access, including through any copies it keeps of the returned slices.
class A840Mappings final {
    using C = A840Controller;
    using M = C::Mapping;
public:
    enum class Area { Mailbox, Registers, Smmu, Database, Clocks, Apps };
    // y38 rpmh-rsc.c:157-193 and the verified APSS TCS groups. Include
    // just the DRV header and the three ACTIVE slots through the last byte.
    static constexpr uint32_t appsBytes = BaldurGpuBoard::appsTcsOffset +
        A840Tcs::slots * A840Tcs::stride;
    static_assert(appsBytes <= BaldurGpuBoard::appsRscBytes);
    struct Lease {
        void *context;
        bool (*held)(void *, Area); // exclusive for this group until release
    };

    A840Mappings() = default;
    A840Mappings(const A840Mappings &) = delete;
    A840Mappings &operator=(const A840Mappings &) = delete;

    const C::Mailbox *mailbox() const { return valid(Area::Mailbox) ? &mail_ : nullptr; }
    const C::Registers *registers() const {
        return valid(Area::Registers) && (!borrowed_ || clocks()) ? &regs_ : nullptr;
    }
    const A840CxIo::Views *clocks() const { return valid(Area::Clocks) ? &cx_ : nullptr; }
    const M *smmu() const { return valid(Area::Smmu) ? &smmu_ : nullptr; }
    const M *database() const { return valid(Area::Database) ? &db_ : nullptr; }
    const M *apps() const { return valid(Area::Apps) ? &apps_ : nullptr; }

    IOReturn acquire(Area area, const Lease &lease) {
        using namespace BaldurGpuBoard;
        if (unsigned(area) >= groups || !lease.held) return kIOReturnBadArgument;
        auto &group = owners_[unsigned(area)];
        if (group.lease.held) return kIOReturnBusy;
        if (!lease.held(lease.context, area)) return kIOReturnNotReady;
        if (!GpuCpuPagesFit()) return kIOReturnUnsupported;

        if (area == Area::Mailbox) mail_ = {{qmpBase, nullptr, qmpBytes}, {ipccBase, nullptr, ipccBytes}};
        else if (area == Area::Registers) {
            regs_ = C::layout();
            if (owners_[unsigned(Area::Clocks)].lease.held) {
                if (!clocks()) return kIOReturnNotReady;
                regs_.clocks = A840CxIo::clocks(cx_);
                if (!regs_.clocks.data) return kIOReturnUnsupported;
                borrowed_ = true;
            }
        }
        else if (area == Area::Smmu) smmu_ = {smmuBase, nullptr, smmuBytes};
        else if (area == Area::Database) db_ = {cmdDbBase, nullptr, cmdDbBytes};
        else if (area == Area::Apps) apps_ = {appsRscBase, nullptr, appsBytes};
        else cx_ = A840CxIo::layout();
        M *views[] = {&mail_.qmp, &mail_.ipcc, &regs_.tcm, &regs_.cx, &regs_.ao,
                      &regs_.gbif, &regs_.rscc, &regs_.clocks, &regs_.misc, &regs_.gx, &regs_.gxHigh, &regs_.gdsc,
                      &smmu_, &db_,
                      &cx_.gccPll, &cx_.gccVotes, &cx_.gccGpu, &cx_.gpuPll, &cx_.hlos, &cx_.gpu, &apps_};
        static_assert(sizeof views / sizeof views[0] == slots);
        for (unsigned i = first(area); i < end(area); ++i) {
            if (borrowed_ && views[i] == &regs_.clocks) continue;
            if (views[i] == &regs_.gdsc && !C::recovery) continue;   // layout() leaves it empty
            const auto status = lease.held(lease.context, area) ? map(i, *views[i]) : kIOReturnNotReady;
            if (status) {
                release(area); // only this attempt's unpublished maps
                return status;
            }
        }
        if (!lease.held(lease.context, area)) {
            release(area);
            return kIOReturnNotReady;
        }
        group.lease = lease;
        return kIOReturnSuccess;
    }

    // Explicit teardown only, after quiescence, IRQ synchronization and
    // retirement of every borrowed pointer. Loss of ownership hides a
    // published view but never unmaps it, even on a subsequent acquire.
    void release(Area area) {
        if (unsigned(area) >= groups) return;
        if (area == Area::Clocks && borrowed_) return;
        owners_[unsigned(area)] = {};
        for (unsigned i = end(area); i > first(area); --i) {
            auto &s = maps_[i - 1];
            if (s.map) s.map->release();
            s = {};
        }
        if (area == Area::Mailbox) mail_ = {};
        else if (area == Area::Registers) { regs_ = {}; borrowed_ = false; }
        else if (area == Area::Smmu) smmu_ = {};
        else if (area == Area::Database) db_ = {};
        else if (area == Area::Apps) apps_ = {};
        else cx_ = {};
    }
    void releaseAll() {
        release(Area::Apps);
        release(Area::Database);
        release(Area::Registers);
        release(Area::Smmu);
        release(Area::Clocks);
        release(Area::Mailbox);
    }

private:
    static constexpr unsigned groups = 6, slots = 21;
    static constexpr unsigned offsets[groups + 1] = {0, 2, 12, 13, 14, 20, slots};
    static constexpr unsigned first(Area a) {
        return offsets[unsigned(a)];
    }
    static constexpr unsigned end(Area a) {
        return offsets[unsigned(a) + 1];
    }
    bool valid(Area area) const {
        const auto &g = owners_[unsigned(area)];
        if (!g.lease.held || g.lost) return false;
        if (g.lease.held(g.lease.context, area)) return true;
        g.lost = true;
        return false;
    }
    // IODeviceMemory describes exact bytes, but the CPU maps whole pages.
    // Treat even disjoint slices of one page as an alias. The baldur layout
    // needs no such duplicates (y38 a6xx_gmu.c:2473-2503 for GMU and RSCC).
    static bool shared(uint64_t a, size_t n, uint64_t b, size_t m) {
        return (a >> 12) <= ((b + m - 1) >> 12) && (b >> 12) <= ((a + n - 1) >> 12);
    }
    IOReturn map(unsigned i, M &view) {
        const auto pa = view.physical;
        const auto n = view.bytes;
        if (!pa || !n || ((pa | n) & 3) || n > UINT64_MAX - pa) return kIOReturnBadArgument;
        for (const auto &s : maps_)
            if (s.map && shared(pa, n, s.view->physical, s.view->bytes)) return kIOReturnBadArgument;

        // Adreno830Start.cpp:249-265, device memory only (no WC mappings).
        IODeviceMemory *memory = IODeviceMemory::withRange(pa, n);
        if (!memory) return kIOReturnNoMemory;
        // The AOP publishes data in reserved memory. Match the WC memory
        // type in y38 cmd-db.c. This lease is strictly read-only.
        IOMemoryMap *mapping = memory->map(&view == &db_ ?
            kIOMapAnywhere | kIOMapReadOnly | kIOMapWriteCombineCache :
            kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!mapping) return kIOReturnNoMemory;
        const uintptr_t va = mapping->getVirtualAddress();
        IOByteCount bytes = 0;
        bool ok = va && !((va ^ pa) & 4095) && n <= UINTPTR_MAX - va && mapping->getLength() == n &&
                  mapping->getPhysicalSegment(0, &bytes, kIOMemoryMapperNone) == pa && bytes == n;
        for (const auto &s : maps_)
            if (ok && s.map && shared(va, n, reinterpret_cast<uintptr_t>(s.view->data), s.view->bytes)) ok = false;
        if (!ok) {
            mapping->release();
            return kIOReturnUnsupported;
        }
        view.data = reinterpret_cast<volatile uint32_t *>(va);
        maps_[i] = {mapping, &view};
        return kIOReturnSuccess;
    }

    struct Owner { Lease lease; mutable bool lost; } owners_[groups]{};
    struct Slot { IOMemoryMap *map; M *view; } maps_[slots]{};
    C::Mailbox mail_{};
    C::Registers regs_{};
    M smmu_{}, db_{}, apps_{};
    A840CxIo::Views cx_{};
    bool borrowed_ = false;
};
