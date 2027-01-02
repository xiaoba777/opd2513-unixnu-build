/* SPDX-License-Identifier: MIT */
#include "A830Rings.h"
#include <cassert>

struct RingProbe {
    const GpuSpin *retirementLock = nullptr;
    unsigned writes = 0;
    unsigned delays = 0;
    bool dropAll = false;
    uint32_t lastPointer = 0;
};

int main() {
    RingProbe probe;
    NativeAdrenoRingIo callbacks{};
    callbacks.cookie = &probe;
    callbacks.write32 = [](void *cookie, uint32_t address, uint32_t value) {
        auto &state = *static_cast<RingProbe *>(cookie);
        assert(address == A8XX_CP_RB_WPTR);
        assert(state.retirementLock && state.retirementLock->held());
        ++state.writes;
        state.lastPointer = value;
        return 0;
    };
    callbacks.read32 = [](void *, uint32_t, uint32_t *) { return -1; };
    callbacks.barrier = [](void *) { return 0; };
    callbacks.fence_cookie = &probe;
    callbacks.fence_status = [](void *cookie, int, uint32_t *status) {
        const auto &state = *static_cast<RingProbe *>(cookie);
        assert(state.retirementLock->held());
        *status = state.dropAll || state.writes == 1 ? A830_AHB_FENCE_STATUS_WRITEDROPPED0 : 0u;
        return 0;
    };
    callbacks.delay_us = [](void *cookie, uint32_t delay) {
        auto &state = *static_cast<RingProbe *>(cookie);
        assert(state.retirementLock->held());
        assert(delay == NativeAdrenoRingWptrDelayUs);
        ++state.delays;
    };

    uint32_t storage[GpuRingBytes / sizeof(uint32_t)]{};
    uint32_t pointers[16]{};
    NativeAdrenoGpuBuffer buffers[GpuBufferCount]{};
    buffers[GpuBufferRing] = {0, sizeof(storage), GpuRingIova, storage};
    buffers[GpuBufferMemptrs] = {0, sizeof(pointers), GpuMemptrsIova, pointers};
    A830Rings rings;
    assert(rings.attach(callbacks, buffers, 0) == kIOReturnSuccess);
    assert(rings.count() == 1);
    // Capture the lock used on retirement without depending on thread timing.
    HostUnlocked = [&](const void *lock) { probe.retirementLock = static_cast<const GpuSpin *>(lock); };
    rings.look();
    HostUnlocked = {};

    uint32_t sequence = 0;
    assert(rings.submit(GpuRings::Desktop, 0, nullptr, 0, &sequence) == kIOReturnSuccess);
    assert(probe.writes == 2 && probe.lastPointer == rings[0].writeIndex());
    assert(probe.delays == 1 && !rings.failed());
    assert(rings[0].lastTold() == sequence);
    rings.look();
    assert(probe.writes == 2);

    // An application shares this ring. A failed retry must not advance its hardware fence.
    const uint32_t delivered = sequence;
    probe.dropAll = true;
    assert(rings.submit(A830Rings::Low, 0, nullptr, 0, &sequence) == kIOReturnTimeout);
    assert(rings.failed() && rings[0].poisoned());
    assert(rings[0].lastTold() == delivered);
    rings.look();
    assert(probe.writes == 2 + NativeAdrenoRingWptrRetries);
    assert(probe.delays == NativeAdrenoRingWptrRetries);
}
