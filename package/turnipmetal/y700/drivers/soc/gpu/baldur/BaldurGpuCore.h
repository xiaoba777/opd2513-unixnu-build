// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GpuDevice.h"
#include "NativeAdrenoSmmuContext.h"

// Whether the SMMU's registers answer, for upstream's GPU core (TurnipMetal/kernel). With BaldurGpuGate.h what the core asks of whoever
// owns the power; tests/core.cpp runs both against the real GpuDevice.
//
// NativeAdrenoSmmuPower: a buffer that goes away wants its addresses out of the TLB, whatever the GPU does. While the SMMU is off or restarted
// the lock is held; once it is off for longer the core is told so, and flushes the whole TLB before the first job after it (settle()).
//
// Inside, nothing may take the device's lock (GpuDevice::rewind, halt, retired) or wait for somebody who does (the completion's drain):
// a program's call can hold that lock and wait for the space's, whose holder waits here.
class BaldurGpuBanks {
public:
    bool init() { return lock_.init(); }
    // The registers go away: whatever becomes of work(), nobody reaches them afterwards but through up().
    template <class Work> bool down(Work work) {
        GpuHeld held(lock_);
        off_ = true;
        return work();
    }
    // They are back if work() says so. Also for off and on in one go.
    template <class Work> bool up(Work work) {
        GpuHeld held(lock_);
        const bool on = work();
        off_ = !on;
        return on;
    }
    NativeAdrenoSmmuPower power() {
        return {this,
                [](void *c) {
                    auto &b = *static_cast<BaldurGpuBanks *>(c);
                    b.lock_.lock();
                    if (!b.off_) return true;
                    b.lock_.unlock();
                    return false;
                },
                [](void *c) { static_cast<BaldurGpuBanks *>(c)->lock_.unlock(); },
                // Off means that nothing is on the ring, and the next job comes behind settle(); or that the device was given up.
                [](void *) { return true; }};
    }

private:
    GpuMutex lock_;
    bool off_ = false;
};
