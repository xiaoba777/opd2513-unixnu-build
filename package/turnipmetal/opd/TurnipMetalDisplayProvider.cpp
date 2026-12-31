// SPDX-License-Identifier: BSD-2-Clause-Patent
// KMD side of the display surface-fence provider. The display takes a non-blocking snapshot of each surface; this
// file owns the retained GpuSurfaceWait objects behind the opaque tokens. The token table is a fixed pool and is
// lock-free so callbacks never sleep on the display work loop.
#include "TurnipMetalDisplay.h"
#include "GpuUserClient.h"

namespace {

enum : uint64_t {
    kTokenIndexBits = 8,
    kTokenIndexMask = (1u << kTokenIndexBits) - 1u,
    kTokenSlots = 16,

    /* One atomic word per slot holds its pin count, state and generation:
     * bits 0..9 pins, bits 10..12 state, bits 13..63 generation. Generation is
     * also the token's high part, so a stale token can never match a later use
     * of the same slot. */
    kPinBits = 10,
    kPinMask = (1ULL << kPinBits) - 1ULL,
    kStateShift = kPinBits,
    kStateMask = 0x7u,
    kGenerationShift = kStateShift + 3,
    kGenerationMask = (1ULL << (64 - kGenerationShift)) - 1ULL,
};

enum : uint64_t {
    kSlotFree = 0,
    kSlotPublishing = 1,
    kSlotLive = 2,
    kSlotReleasePending = 3,
    kSlotCleaning = 4,
};

struct TokenSlot {
    uint64_t word;             /* atomic; generation, state and pins */
    GpuSurfaceWait wait;
};

TokenSlot gSlots[kTokenSlots];

unsigned stateOf(uint64_t word)
{
    return static_cast<unsigned>((word >> kStateShift) & kStateMask);
}

unsigned pinsOf(uint64_t word)
{
    return static_cast<unsigned>(word & kPinMask);
}

uint64_t generationOf(uint64_t word)
{
    return (word >> kGenerationShift) & kGenerationMask;
}

uint64_t packWord(uint64_t generation, unsigned state, unsigned pins)
{
    return ((generation & kGenerationMask) << kGenerationShift) |
           (static_cast<uint64_t>(state & kStateMask) << kStateShift) |
           static_cast<uint64_t>(pins & kPinMask);
}

TokenSlot *tokenSlot(uint64_t token)
{
    const unsigned index = static_cast<unsigned>(token & kTokenIndexMask);
    if (index == 0 || index > kTokenSlots) return nullptr;
    return &gSlots[index - 1];
}

/* Validates and pins in one compare-and-swap. An invalid or stale token does
 * not pin the slot, so it cannot keep a release waiting or touch its wait. */
bool pinSlot(TokenSlot &slot, uint64_t generation)
{
    for (;;) {
        uint64_t word = __atomic_load_n(&slot.word, __ATOMIC_SEQ_CST);
        if (stateOf(word) != kSlotLive || generationOf(word) != generation) return false;
        const unsigned pins = pinsOf(word);
        if (pins == kPinMask) return false;
        if (__atomic_compare_exchange_n(&slot.word, &word, packWord(generation, kSlotLive, pins + 1),
                                        false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return true;
    }
}

/* Drops one pin. The last pin of a released slot claims the cleanup in the
 * same atomic word, so a delayed cleanup cannot match a later generation. */
void dropPin(TokenSlot &slot)
{
    for (;;) {
        uint64_t word = __atomic_load_n(&slot.word, __ATOMIC_SEQ_CST);
        const unsigned pins = pinsOf(word);
        const unsigned state = stateOf(word);
        const uint64_t generation = generationOf(word);
        if (!pins) return;
        if (state == kSlotReleasePending && pins == 1) {
            if (__atomic_compare_exchange_n(&slot.word, &word, packWord(generation, kSlotCleaning, 0),
                                            false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                GpuDevice::releaseSurfaceWait(slot.wait);
                __atomic_store_n(&slot.word, packWord(generation, kSlotFree, 0), __ATOMIC_SEQ_CST);
                return;
            }
        } else if (state == kSlotLive || state == kSlotReleasePending) {
            if (__atomic_compare_exchange_n(&slot.word, &word, packWord(generation, state, pins - 1),
                                            false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return;
        } else {
            return;
        }
    }
}

uint64_t publishSlot(GpuSurfaceWait &wait)
{
    for (unsigned i = 0; i < kTokenSlots; ++i) {
        TokenSlot &slot = gSlots[i];
        uint64_t word = __atomic_load_n(&slot.word, __ATOMIC_SEQ_CST);
        if (stateOf(word) != kSlotFree) continue;
        const uint64_t generation = (generationOf(word) + 1) & kGenerationMask;
        if (!__atomic_compare_exchange_n(&slot.word, &word, packWord(generation, kSlotPublishing, 0),
                                         false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            continue;
        slot.wait = wait;
        __atomic_store_n(&slot.word, packWord(generation, kSlotLive, 0), __ATOMIC_SEQ_CST);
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
    TokenSlot *slot = tokenSlot(token);
    if (!slot || !pinSlot(*slot, token >> kTokenIndexBits))
        return static_cast<uint32_t>(TurnipMetalFrameInvalid);
    GpuDevice *device = GpuStarted();
    uint32_t result;
    if (!device || device->lost()) result = static_cast<uint32_t>(TurnipMetalFrameLost);
    else result = device->surfaceWaitDone(slot->wait) ? static_cast<uint32_t>(TurnipMetalFrameComplete) :
                  static_cast<uint32_t>(TurnipMetalFramePending);
    dropPin(*slot);
    return result;
}

static void providerRelease(void *context, uint64_t token)
{
    (void)context;
    TokenSlot *slot = tokenSlot(token);
    if (!slot) return;
    const uint64_t generation = token >> kTokenIndexBits;
    if (!pinSlot(*slot, generation)) return;
    for (;;) {
        uint64_t word = __atomic_load_n(&slot->word, __ATOMIC_SEQ_CST);
        if (stateOf(word) != kSlotLive || generationOf(word) != generation) break;
        if (__atomic_compare_exchange_n(&slot->word, &word,
                                        packWord(generation, kSlotReleasePending, pinsOf(word)),
                                        false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            break;
    }
    dropPin(*slot);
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
