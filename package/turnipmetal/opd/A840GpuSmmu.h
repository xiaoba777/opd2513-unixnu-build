// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD C2: the GpuWalker TLB layer for the hybrid A840 SMMU path. The final KMD uses
// TurnipMetal's 39-bit paged GpuSpace tables with OPD's old ArmSmmu4K programmer,
// streams and TLB; the board injects the page/all invalidation callbacks that bind to
// that programmer. This file has no ArmSmmu4K header dependency.
#pragma once
#include <stdint.h>
#include "A840GpuAdapter.h"

namespace a840 {

// The board's SMMU register power hooks. begin() false means the registers do not answer
// now (normally because the GPU sleeps); GpuSpace then sees NotReady from flush() and can
// defer the invalidation to settle() after the next wake. still() is GpuWalker::still:
// whether it is safe to defer while no job is using the stale translations.
struct A840GpuSmmuPower {
    void *context = nullptr;
    bool (*begin)(void *context) = nullptr;
    void (*end)(void *context) = nullptr;
    bool (*still)(void *context) = nullptr;
};

// Board-injected TLB maintenance for the context bank's ASID:
//   pages(iova, bytes)  TLBIVAL of every page and TLBSYNC;
//   all()               TLBIASID and TLBSYNC.
// Both return true once the invalidation has completed. The board binds them to OPD's old
// ArmSmmu4K programmer/TLB (not to the vendored new ArmSmmu4KProgram, which is excluded
// from the final A840 KMD object set).
struct A840GpuSmmuTlb {
    void *context = nullptr;
    bool (*pages)(void *context, uint64_t iova, uint64_t bytes) = nullptr;
    bool (*all)(void *context) = nullptr;
};

// Both SMMU kit generations use a 512-page TLBIVAL limit.
inline constexpr unsigned kA840SmmuTlbPageLimit = 512;

// A GpuWalker for one SMMU context bank and ASID. The bank's TTBR0 must already point at
// the GpuSpace's prepared root and its streams must already be routed to the bank:
//   - flush: page TLBIVAL up to kA840SmmuTlbPageLimit pages, else whole-ASID invalidation;
//            registers unavailable (begin false) is NotReady, any other failure is
//            kIOReturnIOError so GpuSpace fails closed;
//   - settle: whole-ASID invalidation before the first job after a GPU sleep;
//   - fault: only marks the walker; the board's stream/fault programming is separate;
//   - discard: unsupported in this first version.
class A840GpuSmmuWalker final {
public:
    A840GpuSmmuWalker(const A840GpuSmmuTlb &tlb, const A840GpuSmmuPower &power = {});
    A840GpuSmmuWalker(const A840GpuSmmuWalker &) = delete;
    A840GpuSmmuWalker &operator=(const A840GpuSmmuWalker &) = delete;

    IOReturn flush(uint64_t iova, uint64_t bytes);
    bool still() const;
    IOReturn settle();
    void fault();
    IOReturn discard(uint64_t physical);
    bool failed() const;

    // The callbacks for A840GpuWalker. They keep a pointer to this object.
    A840WalkerOps walkerOps();

private:
    template <class F>
    IOReturn awake(F f);
    static IOReturn flushCallback(void *self, uint64_t iova, uint64_t bytes);
    static bool stillCallback(void *self);
    static IOReturn settleCallback(void *self);
    static void faultCallback(void *self);
    static IOReturn discardCallback(void *self, uint64_t physical);

    A840GpuSmmuTlb tlb_{};
    A840GpuSmmuPower power_{};
    bool failed_ = false;
};

} // namespace a840
