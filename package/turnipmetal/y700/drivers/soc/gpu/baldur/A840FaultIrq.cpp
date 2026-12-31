// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840FaultIrq.h"

// platform-12377-arm64e/ArmCpu/ArmCpu.cpp:651-672,850-904. attach enables
// immediately, even before it returns. No detach and no synchronize_irq.
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_set_enabled(uint32_t, bool);

namespace {
using namespace BaldurGpuBoard;
static_assert(contextBanks > 1 && contextBanks <= 32 && streamGroups <= 32);
static_assert(sizeof(smmuContexts) / sizeof(*smmuContexts) >= contextBanks);
static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr));
// Slot zero is the global interrupt. CB0 belongs to the GPU, never the GMU.
// Permanent KC storage. A late delivery cannot borrow a different bank's view.
struct Slot { uint32_t gate; bool attached, valid; };
Slot slots[contextBanks]{};
constexpr uint32_t openBit = 1u << 31;
uint32_t occupied;
A840FaultIrq *owner;
uint32_t spi(unsigned index) { return index ? smmuContexts[index] : smmuGlobal; }

// y38 arm-smmu.c:793-805,2158-2175,2193-2203. The DT has more context
// IRQs than hardware banks. Use only a platform-confirmed route, never
// the position of the first unoccupied interrupt or an inferred base.
bool validRoute(const A840FaultIrq::Route &r) {
    const unsigned bank = r.bank[1];
    if (r.bank[0] || !bank || bank >= contextBanks || r.asid != bank ||
        (r.reservedBanks & (1u | (1u << bank))) || r.actlr != 0x303 ||
        r.irq[0] != smmuContexts[0] || r.irq[1] != smmuContexts[bank] ||
        r.irq[1] == smmuGlobal || r.irq[0] == r.irq[1]) return false;
    uint32_t used = r.reservedSlots;
    for (unsigned i : r.slot) {
        if (i >= streamGroups || (used & (1u << i))) return false;
        used |= 1u << i;
    }
    constexpr uint64_t high = 1ull << ipaBits;
    const auto ram = r.ram;
    return ram.bytes && !((ram.base | ram.bytes) & 4095) && ram.base < high && ram.bytes <= high - ram.base &&
           (ram.base >= smmuBase + smmuBytes || ram.base + ram.bytes <= smmuBase);
}
} // namespace

bool A840FaultIrq::permitted(Path path) const {
    // ISR admission already pins the live mapping. Its owner may be
    // running and lease callbacks are not interrupt-safe.
    return path == Path::Interrupt ||
           (lease_.held(lease_.owner, route_) && lease_.quiet(lease_.owner));
}

bool A840FaultIrq::read(size_t offset, uint32_t &value, Path path) const {
    return permitted(path) && !io_.read32(io_.cookie, offset, &value) &&
           !io_.barrier(io_.cookie) && permitted(path);
}

bool A840FaultIrq::readFar(uint64_t &value, Path path) const {
    return permitted(path) && !io_.read64(io_.cookie, cb_ + A830_SMMU_CB_FAR, &value) &&
           !io_.barrier(io_.cookie) && permitted(path);
}

bool A840FaultIrq::geometry() {
    using namespace BaldurGpuBoard;
    uint32_t id0, id2, scr;
    constexpr unsigned features = A830_SMMU_IDR0_SMS | A830_SMMU_IDR0_S1TS | A830_SMMU_IDR0_CTTW;
    // Validate the complete GR0 layout before computing any bank address.
    if (!read(A830_SMMU_GR0_IDR0, id0) || !read(A830_SMMU_GR0_IDR1, id1_) ||
        !read(A830_SMMU_GR0_IDR2, id2) || !read(A830_SMMU_GR0_SCR0, scr) ||
        (id0 & features) != features || A830_SMMU_IDR0_NUMSMRG(id0) != streamGroups ||
        A830_SMMU_IDR1_NUMCB(id1_) != contextBanks || A830_SMMU_IDR1_NUMS2CB(id1_) ||
        (id1_ & A830_SMMU_IDR1_PAGESIZE_64K) || !(id2 & A830_SMMU_IDR2_PTFS_4K) ||
        A830_SMMU_IDR2_UBS(id2) > 5 || A830_SMMU_IDR2_OAS(id2) > 5 ||
        A830_SMMU_OAS_BITS(A830_SMMU_IDR2_UBS(id2)) != vaBits ||
        A830_SMMU_OAS_BITS(A830_SMMU_IDR2_IAS(id2)) != ipaBits ||
        A830_SMMU_OAS_BITS(A830_SMMU_IDR2_OAS(id2)) < ipaBits ||
        (scr & 0x407) != 0x406 || bool(scr & 8) != bool(id0 & 256)) return false;
    const auto pages = A830_SMMU_GLOBAL_PAGES(id1_);
    if (pages < contextBanks || 2 * pages * A830_SMMU_PAGE_BYTES != mapping_.bytes) return false;
    cb_ = A830_SMMU_CB_OFF(pages, record_.bank);
    return cb_ + A830_SMMU_CB_FSYNR0 + 4 <= mapping_.bytes &&
           A830_SMMU_GR1_CBFRSYNRA(record_.bank) + 4 <= pages * A830_SMMU_PAGE_BYTES;
}

// y38 arm-smmu.c:412-419,455-515 and arm-smmu.h:201-225. Capture both
// sources independently. Never clear W1C, resume a stalled transaction,
// or overwrite the first sample. Publication is separate from the latch.
bool A840FaultIrq::sample(bool context, Path path) {
    const uint32_t bit = context ? Context : Global;
    if (__atomic_load_n(&events_, __ATOMIC_ACQUIRE) & bit) return false;
    uint32_t status = 0, id = 0;
    if ((context && (!read(A830_SMMU_GR0_IDR1, id, path) || id != id1_)) ||
        !read(context ? cb_ + A830_SMMU_CB_FSR : A830_SMMU_GR0_SGFSR, status, path) ||
        status == UINT32_MAX) {
        latch(Access | bit);
        return false;
    }
    if (!(context ? status & A830_SMMU_FSR_FAULT_MASK : status)) return true;
    if (__atomic_fetch_or(&events_, bit, __ATOMIC_ACQ_REL) & bit) return false;
    bool ok;
    if (context) {
        record_.fsr = status;
        ok = readFar(record_.far, path) &&
             read(cb_ + A830_SMMU_CB_FSYNR0, record_.fsynr, path) &&
             read(A830_SMMU_GR1_CBFRSYNRA(record_.bank), record_.cbfrsynra, path);
    } else {
        record_.gfsr = status;
        ok = read(A830_SMMU_GR0_SGFSYNR0, record_.gfsynr[0], path) &&
             read(A830_SMMU_GR0_SGFSYNR1, record_.gfsynr[1], path) &&
             read(A830_SMMU_GR0_SGFSYNR2, record_.gfsynr[2], path);
    }
    if (!ok) latch(Access);
    else __atomic_fetch_or(&record_.captured, bit, __ATOMIC_RELEASE);
    return false;
}

A840FaultIrq::Snapshot A840FaultIrq::snapshot() const {
    Snapshot out{};
    out.bank = record_.bank;
    out.captured = __atomic_load_n(&record_.captured, __ATOMIC_ACQUIRE);
    out.events = __atomic_load_n(&events_, __ATOMIC_ACQUIRE);
    if (out.captured & Global) {
        out.gfsr = record_.gfsr;
        for (unsigned i = 0; i < 3; ++i) out.gfsynr[i] = record_.gfsynr[i];
    }
    if (out.captured & Context) {
        out.fsr = record_.fsr;
        out.far = record_.far;
        out.fsynr = record_.fsynr;
        out.cbfrsynra = record_.cbfrsynra;
    }
    return out;
}

void A840FaultIrq::dispatch(void *p) {
    auto &line = *static_cast<Slot *>(p);
    // Admission and pin are one RMW. Closing the gate prevents every
    // subsequent arrival from even dereferencing the session pointer.
    if (__atomic_fetch_add(&line.gate, 1u, __ATOMIC_ACQUIRE) & openBit) {
        const bool context = &line != slots;
        if (!owner->sample(context, Path::Interrupt)) {
            // If masking fails the level may still be asserted. Another
            // delivery retries only ICENABLER, never the captured registers.
            if (armcpu_spi_set_enabled(spi(owner->slot(context)), false) == kIOReturnSuccess)
                __atomic_fetch_and(&line.gate, ~openBit, __ATOMIC_ACQ_REL);
            else owner->latch(Routing);
        }
    }
    __atomic_fetch_sub(&line.gate, 1u, __ATOMIC_RELEASE);
}

bool A840FaultIrq::attach(bool context) {
    const unsigned index = slot(context);
    auto &line = slots[index];
    if (line.attached && !line.valid) return false;
    // A new attach enables this level-high line before we regain control.
    // Publish a complete receiver first so it can silence an immediate fault.
    __atomic_fetch_or(&line.gate, openBit, __ATOMIC_RELEASE);
    if (!line.attached) {
        uint32_t readback = 0;
        if (armcpu_spi_attach(spi(index), false, dispatch, &line, &readback, nullptr) != kIOReturnSuccess) {
            __atomic_fetch_and(&line.gate, ~openBit, __ATOMIC_ACQ_REL);
            return false; // Not ours. Never mask a foreign SPI.
        }
        pending_[context] = true;
        line.attached = true;
        line.valid = readback == A830_SPI_LEVEL_READBACK;
        return line.valid;
    }
    pending_[context] = true;
    return armcpu_spi_set_enabled(spi(index), true) == kIOReturnSuccess;
}

bool A840FaultIrq::disable(bool context) {
    if (!pending_[context]) return true;
    const unsigned index = slot(context);
    auto *gate = &slots[index].gate;
    const auto rc = armcpu_spi_set_enabled(spi(index), false);
    __atomic_fetch_and(gate, ~openBit, __ATOMIC_ACQ_REL);
    if (rc != kIOReturnSuccess) { latch(Routing); return false; }
    for (unsigned i = 0; i < 100000; ++i) {
        if (!__atomic_load_n(gate, __ATOMIC_ACQUIRE)) {
            pending_[context] = false;
            return true;
        }
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
    latch(Drain);
    return false;
}

bool A840FaultIrq::bind(const A840Controller::Mapping &map, const Route &route, const Lease &lease) {
    using namespace BaldurGpuBoard;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(map.data), self = reinterpret_cast<uintptr_t>(this);
    if (claimed_ || faulted() || !validRoute(route) || map.physical != smmuBase ||
        map.bytes != smmuBytes || !addr || (addr & 4095) || addr > UINTPTR_MAX - map.bytes ||
        (addr < self + sizeof *this && self < addr + map.bytes) ||
        !lease.owner || !lease.held || !lease.quiet ||
        !lease.held(lease.owner, route) || !lease.quiet(lease.owner)) return false;
    uint32_t empty = 0;
    if (!__atomic_compare_exchange_n(&occupied, &empty, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return false;
    claimed_ = true;
    lease_ = lease;
    route_ = route;
    record_.bank = route.bank[1];
    mapping_ = {reinterpret_cast<volatile unsigned char *>(map.data), map.bytes};
    const auto rc = A840KitBindMmio(&mapping_, &io_);
    io_.write32 = nullptr;
    io_.write64 = nullptr;
    uint32_t control, actlr;
    if (rc || !io_.read32 || !io_.read64 || !io_.barrier ||
        io_.register_bytes != map.bytes || !permitted() || !geometry() || !permitted() ||
        !sample(false) || !sample(true) ||
        !read(cb_ + A830_SMMU_CB_SCTLR, control) || (control & A830_SMMU_SCTLR_M) ||
        // Translation writes y38's ACTLR after this bind: until then the
        // bank holds the MMU-500 reset value (CPRE, CMTLB).
        !read(cb_ + A830_SMMU_CB_ACTLR, actlr) || (actlr != route.actlr && actlr != 3u)) {
        if (!faulted()) latch(Access);
        stop();
        return false;
    }
    owner = this;
    for (unsigned i = 0; i < 2; ++i) {
        if (!permitted() || faulted() || !attach(i != 0) || faulted()) {
            if (!faulted()) latch(Routing);
            stop();
            return false;
        }
    }
    // Also catch a fault which became pending in the registration window.
    if (!permitted() || !sample(false) || !sample(true) || faulted()) {
        if (!faulted()) latch(Access);
        stop();
        return false;
    }
    armed_ = true;
    return true;
}

bool A840FaultIrq::drain() {
    armed_ = false;
    const bool global = disable(false);
    const bool context = disable(true);
    return global && context;
}

void A840FaultIrq::release() {
    owner = nullptr;
    io_ = {};
    mapping_ = {};
    lease_ = {};
    route_ = {};
    claimed_ = false;
    __atomic_store_n(&occupied, 0u, __ATOMIC_RELEASE);
}

bool A840FaultIrq::finish() {
    if (!claimed_) return true;
    const bool normal = armed_;
    if (!drain()) return false; // disable() latches routing or drain failures
    if (!normal || faulted() || !permitted()) {
        if (!faulted()) latch(Access);
        return false;
    }
    // Both gates are closed and no handler can still modify the snapshot.
    // Pending level interrupts may have arrived after the last stream audit.
    // Keep the global claim through the last checked read.
    const bool global = sample(false);
    if (__atomic_load_n(&events_, __ATOMIC_ACQUIRE) & Access) return false;
    const bool context = sample(true);
    if (!global || !context || faulted()) return false;
    release();
    return true;
}

bool A840FaultIrq::stop() {
    if (!claimed_) return true;
    if (!drain()) return false;
    release();
    return true;
}
