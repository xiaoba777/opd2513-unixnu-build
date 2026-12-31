// SPDX-License-Identifier: BSD-2-Clause-Patent
// A840 adapter for TurnipMetal's GpuRings/GpuWalker/GpuPower. The chosen first ring policy is one physical
// ring: A840GpuRings records each submit's logical lane and returns the head lane from current(); completed()
// returns the shared physical completion for every logical lane. An external A840 Hangcheck is still required
// around the core scheduler, and the board must call restart() when the CP/ring is reset. No MMIO is touched.
#pragma once
#include "A840GpuInfo.h"
#include "GpuDevice.h"
#include "GpuHardware.h"

namespace a840 {

// Hardware-facing A840 ring callbacks. A840GpuRings tracks logical lanes and owns current/enter/used/stop/switches
// locally; bind submit/completed to OPD's gRing (its DCVS counters must remain authoritative) and look to the
// A840 ring/IRQ/timer housekeeping. Null submit/completed leave jobs unsubmitted/uncompleted.
struct A840RingOps {
    void *context = nullptr;
    IOReturn (*submit)(void *context, uint32_t gpuContext, const GpuIb *ibs, unsigned count, uint32_t *seq) = nullptr;
    uint32_t (*completed)(void *context) = nullptr;
    void (*look)(void *context) = nullptr;
};

class A840GpuRings final : public ::GpuRings {
public:
    static constexpr unsigned QueueCapacity = 64;

    explicit A840GpuRings(const A840RingOps &ops);
    A840GpuRings(const A840GpuRings &) = delete;
    A840GpuRings &operator=(const A840GpuRings &) = delete;

    IOReturn submit(unsigned ring, uint32_t context, const GpuIb *ibs, unsigned count, uint32_t *seq) override;
    uint32_t completed(unsigned ring) const override;
    void look() override;
    unsigned current() const override;
    void enter(unsigned ring, uint64_t used) override;
    uint64_t used(unsigned ring) const override;
    void stop() override;
    GpuTimes &switches() override;

    // The board calls this after a CP/ring reset before any new submission. It drops the old sequence/lane
    // records, clears the local stopped flag and the per-lane used values.
    void restart();

private:
    struct Entry {
        uint32_t sequence = 0;
        unsigned lane = 0;
    };

    static bool passed(uint32_t done, uint32_t sequence) { return int32_t(done - sequence) >= 0; }
    void advanceLocked(uint32_t done) const;
    A840RingOps ops_{};
    mutable GpuSpin lock_;
    bool ready_ = false;
    mutable Entry entries_[QueueCapacity]{};
    mutable unsigned head_ = 0, tail_ = 0, count_ = 0;
    mutable uint64_t used_[::GpuRings::Count]{};
    bool stopped_ = false;
    GpuTimes times_{};
};

// The A840 SMMU hooks. flush/still/settle/fault/discard must walk the TurnipMetal GpuSpace tables, not OPD's
// old per-process NativeAdrenoVm tables. Null callbacks make the corresponding operation fail closed.
struct A840WalkerOps {
    void *context = nullptr;
    IOReturn (*flush)(void *context, uint64_t iova, uint64_t bytes) = nullptr;
    bool (*still)(void *context) = nullptr;
    IOReturn (*settle)(void *context) = nullptr;
    void (*fault)(void *context) = nullptr;
    IOReturn (*discard)(void *context, uint64_t physical) = nullptr;
};

class A840GpuWalker final {
public:
    A840GpuWalker(const A840WalkerOps &ops, uint64_t root);
    A840GpuWalker(const A840GpuWalker &) = delete;
    A840GpuWalker &operator=(const A840GpuWalker &) = delete;

    GpuWalker &walker() { return walker_; }
    const GpuWalker &walker() const { return walker_; }

private:
    A840WalkerOps ops_{};
    GpuWalker walker_{};
    static IOReturn flush(void *self, uint64_t iova, uint64_t bytes);
    static bool still(void *self);
    static IOReturn settle(void *self);
    static void fault(void *self);
    static IOReturn discard(void *self, uint64_t physical);
};

// The A840 power/idle/governor callbacks, used by TurnipMetal's scheduler and core. Null callbacks fail closed
// for acquire/awake, or become no-ops for the notifications.
struct A840PowerOps {
    void *context = nullptr;
    IOReturn (*acquire)(void *context) = nullptr;
    void (*release)(void *context) = nullptr;
    bool (*awake)(void *context) = nullptr;
    void (*placed)(void *context) = nullptr;
    bool (*polled)(void *context) = nullptr;
    void (*ring_failed)(void *context) = nullptr;
    void (*log)(const char *line) = nullptr;
};

class A840GpuPower final {
public:
    explicit A840GpuPower(const A840PowerOps &ops);
    A840GpuPower(const A840GpuPower &) = delete;
    A840GpuPower &operator=(const A840GpuPower &) = delete;

    GpuPower &power() { return power_; }
    const GpuPower &power() const { return power_; }

private:
    A840PowerOps ops_{};
    GpuPower power_{};
    static IOReturn acquire(void *self);
    static void release(void *self);
    static bool awake(void *self);
    static void placed(void *self);
    static bool polled(void *self);
    static void ring_failed(void *self);
};

struct A840GpuOps {
    A840RingOps rings{};
    A840WalkerOps walker{};
    A840PowerOps power{};
};

// One A840 board layer supplies all three callback sets. smmuRoot is the root of the SMMU tables that walk this
// GpuSpace. The ops' context pointers must outlive this object.
class A840GpuAdapter final {
public:
    A840GpuAdapter(const A840GpuOps &ops, uint64_t smmuRoot, const GpuInfo &info);
    A840GpuAdapter(const A840GpuAdapter &) = delete;
    A840GpuAdapter &operator=(const A840GpuAdapter &) = delete;

    const GpuInfo &info() const { return info_; }
    A840GpuRings &rings() { return rings_; }
    const A840GpuRings &rings() const { return rings_; }
    A840GpuWalker &walker() { return walker_; }
    const A840GpuWalker &walker() const { return walker_; }
    A840GpuPower &power() { return power_; }
    const A840GpuPower &power() const { return power_; }

    // The C2 software space: 39-bit input, kOutputBits physical, 512 GiB, client pool
    // [kPoolStart, kPoolEnd). The caller prepares the GpuSpace with this and passes its root
    // to this adapter.
    static GpuSpaceConfig spaceConfig();
    // The GpuSpace must have been prepared with the root this adapter was given and attached
    // through attachSpace() (or an equivalent walker binding) before GpuDevice starts.
    IOReturn attachSpace(GpuSpace &space) const { return space.attach(walker_.walker()); }
    // Assembles TurnipMetal's device configuration from this adapter, the prepared space,
    // the supplied OPD services and the C2 output/render-reserve defaults.
    GpuDeviceConfig deviceConfig(GpuSpace &space, const GpuServices &services = {});

private:
    A840GpuRings rings_;
    A840GpuWalker walker_;
    A840GpuPower power_;
    GpuInfo info_{};
};

} // namespace a840
