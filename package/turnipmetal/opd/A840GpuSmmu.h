// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD C2: the SMMU TLB half of the A840 GpuWalker, using TurnipMetal's ArmSmmu4K kit.
// The board still owns the bank/stream bring-up and the 39-bit root that this walker
// flushes; this file has no OPD header dependency and only performs TLB maintenance.
#pragma once
#include <stdint.h>
#include "A840GpuAdapter.h"
#include "ArmSmmu4KProgram.h"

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

// A GpuWalker for one SMMU context bank and ASID. The bank's TTBR0 must already point at
// the GpuSpace's prepared root and its streams must already be routed to the bank. TLB
// maintenance follows the A840 board's proven rules:
//   - flush: page-range TLBIVAL up to ArmSmmu4KTlbPageLimit pages, else TLBIASID;
//            registers unavailable (begin false) is NotReady, any other kit failure is
//            kIOReturnIOError so GpuSpace fails closed;
//   - settle: whole-ASID invalidation before the first job after a GPU sleep;
//   - fault: only marks the walker; the board's stream/fault programming is separate;
//   - discard: unsupported in this first version.
class A840GpuSmmuWalker final {
public:
    A840GpuSmmuWalker(const ArmSmmu4KIo &io, uint64_t contextOffset, unsigned asid, unsigned budget,
                      const A840GpuSmmuPower &power = {});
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

    ArmSmmu4KIo io_{};
    uint64_t contextOffset_ = 0;
    unsigned asid_ = 0, budget_ = 0;
    A840GpuSmmuPower power_{};
    bool failed_ = false;
};

} // namespace a840
