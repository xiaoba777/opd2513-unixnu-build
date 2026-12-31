// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Translation.h"

// One cold lease. Bind explicitly before installing the GMU translation.
// The supplied lease must independently guarantee exclusive ownership of
// GR0, the GMU bank, both level-high SPIs and a live Device mapping until
// stop succeeds. No provider callback runs in IRQ context. Keep the entire
// receiver pinned through any pending stop. Serialize lifecycle operations.
class A840FaultIrq final {
public:
    using Route = A840Translation::Route;
    using Lease = A840Translation::Lease;
    enum Event : uint32_t { Global = 1, Context = 2, Access = 4, Routing = 8, Drain = 16 };
    struct Snapshot {
        uint32_t events, captured, bank;
        uint32_t gfsr, gfsynr[3];
        uint32_t fsr, fsynr, cbfrsynra;
        uint64_t far;
    };
    A840FaultIrq() = default;
    A840FaultIrq(const A840FaultIrq &) = delete;
    A840FaultIrq &operator=(const A840FaultIrq &) = delete;
    bool bind(const A840Controller::Mapping &, const Route &, const Lease &);
    bool active() const { return armed_ && !faulted(); }
    bool faulted() const { return __atomic_load_n(&events_, __ATOMIC_ACQUIRE) != 0; }
    Snapshot snapshot() const;
    // Normal, quiescent shutdown only. Drain both lines before sampling
    // pending faults with the original lease. On failure retain the mapping
    // and use stop() to close the receiver without further MMIO.
    bool finish();
    // Only proves IRQ quiescence. Never clears evidence, retires a DMA
    // mapping, or authorizes freeing the affected context or its buffers.
    bool stop();
    bool canRelease() const { return !claimed_; }

private:
    enum class Path { Thread, Interrupt };
    static void dispatch(void *);
    void latch(uint32_t event) { __atomic_fetch_or(&events_, event, __ATOMIC_RELEASE); }
    bool permitted(Path path = Path::Thread) const;
    bool read(size_t offset, uint32_t &value, Path path = Path::Thread) const;
    bool readFar(uint64_t &value, Path path) const;
    bool geometry();
    bool sample(bool context, Path path = Path::Thread);
    bool attach(bool context);
    bool disable(bool context);
    bool drain();
    void release();
    unsigned slot(bool context) const { return context ? record_.bank : 0; }
    Lease lease_{};
    Route route_{};
    A840KitMmio mapping_{};
    ArmSmmu4KIo io_{};
    Snapshot record_{};
    uint32_t events_ = 0, id1_ = 0;
    size_t cb_ = 0;
    bool claimed_ = false, armed_ = false, pending_[2]{};
};
