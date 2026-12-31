// SPDX-License-Identifier: BSD-2-Clause-Patent
// KMD side of the display surface-fence provider. The display takes a non-blocking snapshot of each surface; this
// file owns the retained GpuSurfaceWait objects behind the opaque tokens. The token table is a fixed pool and is
// lock-free so callbacks never sleep on the display work loop.
#include "TurnipMetalDisplay.h"
#include "GpuUserClient.h"

namespace {

enum : unsigned {
    kTokenIndexBits = 8,
    kTokenIndexMask = (1u << kTokenIndexBits) - 1u,
    kTokenSlots = 16,
};

struct TokenSlot {
    uint32_t state;            /* 0 free, 1 claimed by snapshot or release, 2 live; atomic */
    uint64_t generation;       /* atomic; changes when the slot is claimed */
    GpuSurfaceWait wait;
};

TokenSlot gSlots[kTokenSlots];

TokenSlot *liveSlot(uint64_t token)
{
    const unsigned index = static_cast<unsigned>(token & kTokenIndexMask);
    if (index == 0 || index > kTokenSlots) return nullptr;
    TokenSlot &slot = gSlots[index - 1];
    if (__atomic_load_n(&slot.state, __ATOMIC_ACQUIRE) != 2) return nullptr;
    if (__atomic_load_n(&slot.generation, __ATOMIC_ACQUIRE) != (token >> kTokenIndexBits)) return nullptr;
    return &slot;
}

uint64_t publishSlot(GpuSurfaceWait &wait)
{
    for (unsigned i = 0; i < kTokenSlots; ++i) {
        TokenSlot &slot = gSlots[i];
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&slot.state, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        const uint64_t generation = __atomic_add_fetch(&slot.generation, 1, __ATOMIC_RELAXED);
        slot.wait = wait;
        __atomic_store_n(&slot.state, 2, __ATOMIC_RELEASE);
        return (generation << kTokenIndexBits) | static_cast<uint64_t>(i + 1);
    }
    return 0;
}

} // namespace

extern "C" {

static uint32_t providerSnapshot(void *context, const void *surface, uint64_t now, uint64_t *token)
{
    (void)context;
    (void)now;
    if (!token) return static_cast<uint32_t>(TurnipMetalFrameInvalid);
    *token = 0;
    GpuDevice *device = GpuStarted();
    if (!device || device->lost()) return static_cast<uint32_t>(TurnipMetalFrameLost);
    GpuSurfaceWait wait{};
    const IOReturn status = device->snapshotSurface(surface, &wait);
    if (status == kIOReturnNotFound) return static_cast<uint32_t>(TurnipMetalFrameUnknown);
    if (status == kIOReturnBusy) return static_cast<uint32_t>(TurnipMetalFrameBusy);
    if (status == kIOReturnNotResponding) return static_cast<uint32_t>(TurnipMetalFrameLost);
    if (status) return static_cast<uint32_t>(TurnipMetalFrameInvalid);
    if (device->lost()) {
        GpuDevice::releaseSurfaceWait(wait);
        return static_cast<uint32_t>(TurnipMetalFrameLost);
    }
    if (device->surfaceWaitDone(wait)) {
        GpuDevice::releaseSurfaceWait(wait);
        return static_cast<uint32_t>(TurnipMetalFrameComplete);
    }
    const uint64_t published = publishSlot(wait);
    if (!published) {
        GpuDevice::releaseSurfaceWait(wait);
        return static_cast<uint32_t>(TurnipMetalFrameBusy);
    }
    *token = published;
    return static_cast<uint32_t>(TurnipMetalFramePending);
}

static uint32_t providerPoll(void *context, uint64_t token, uint64_t now, uint64_t *done)
{
    (void)context;
    (void)now;
    if (done) *done = 0;
    TokenSlot *slot = liveSlot(token);
    if (!slot) return static_cast<uint32_t>(TurnipMetalFrameInvalid);
    GpuDevice *device = GpuStarted();
    if (!device || device->lost()) return static_cast<uint32_t>(TurnipMetalFrameLost);
    return device->surfaceWaitDone(slot->wait) ? static_cast<uint32_t>(TurnipMetalFrameComplete) :
           static_cast<uint32_t>(TurnipMetalFramePending);
}

static void providerRelease(void *context, uint64_t token)
{
    (void)context;
    TokenSlot *slot = liveSlot(token);
    if (!slot) return;
    uint32_t expected = 2;
    if (!__atomic_compare_exchange_n(&slot->state, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    GpuDevice::releaseSurfaceWait(slot->wait);
    __atomic_store_n(&slot->state, 0, __ATOMIC_RELEASE);
}

static const TurnipMetalDisplayProvider gProvider = {
    nullptr,
    providerSnapshot,
    providerPoll,
    providerRelease,
};

const TurnipMetalDisplayProvider *turnipmetal_display_provider(void)
{
    return &gProvider;
}

} // extern "C"
