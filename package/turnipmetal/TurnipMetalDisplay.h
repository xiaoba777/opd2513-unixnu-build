/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef TURNIPMETAL_DISPLAY_H
#define TURNIPMETAL_DISPLAY_H
#include <stdint.h>

/* The display's non-blocking wait for the GPU's writes of its scanout surfaces. The TurnipMetal KMD exports
 * turnipmetal_display_provider(); NativeLegacyDisplay declares it weak-import by defining
 * TURNIPMETAL_DISPLAY_PROVIDER_ATTR as __attribute__((weak_import)) before including this header. The provider
 * snapshots each surface's newest write once per frame, and later polls only those captured writes; it never
 * sleeps, and no callback is made from a poll for a write submitted after the snapshot. */

#ifndef TURNIPMETAL_DISPLAY_PROVIDER_ATTR
#define TURNIPMETAL_DISPLAY_PROVIDER_ATTR
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum { TURNIPMETAL_DISPLAY_MAX_SURFACES = 4 };

enum TurnipMetalFrameStatus {
    TurnipMetalFramePending = 0,   /* at least one captured write is not done */
    TurnipMetalFrameComplete = 1,  /* every surface of this frame is done */
    TurnipMetalFrameLost = 2,      /* the GPU is lost */
    TurnipMetalFrameUnknown = 3,   /* no such surface is registered with the GPU */
    TurnipMetalFrameBusy = 4,      /* the GPU's lock was contended; snapshot again */
    TurnipMetalFrameInvalid = 5
};

typedef struct TurnipMetalDisplayProvider {
    void *context;
    /* Non-blocking. Samples surface's newest write at now. Complete means it has no pending write (or no write at
     * all); Pending returns an opaque token in *token. Lost, Unknown, Busy and Invalid fail the frame closed. */
    uint32_t (*snapshot)(void *context, const void *surface, uint64_t now, uint64_t *token);
    /* Non-blocking. Checks only the captured write behind token. *done is a timestamp merged into the frame when
     * the token completes (zero when the provider has none). */
    uint32_t (*poll)(void *context, uint64_t token, uint64_t now, uint64_t *done);
    /* Releases token and whatever it holds. Must not sleep. */
    void (*release)(void *context, uint64_t token);
} TurnipMetalDisplayProvider;

typedef struct TurnipMetalDisplayFrame {
    uint64_t token[TURNIPMETAL_DISPLAY_MAX_SURFACES];
    unsigned count;
    uint64_t done;
} TurnipMetalDisplayFrame;

/* The KMD's export. */
const TurnipMetalDisplayProvider *turnipmetal_display_provider(void) TURNIPMETAL_DISPLAY_PROVIDER_ATTR;

/* Collects the distinct non-null surfaces of one frame from the request's surfaces, a primary direct slot and
 * the overlay slots, in that order. Returns Complete with *outCount filled, or Invalid when an argument is
 * missing or more than TURNIPMETAL_DISPLAY_MAX_SURFACES distinct surfaces are offered. */
static inline uint32_t TurnipMetalDisplayCollectSurfaces(const void *const *requestSurfaces, unsigned requestCount,
                                                         const void *primary,
                                                         const void *const *extraSurfaces, unsigned extraCount,
                                                         const void *out[TURNIPMETAL_DISPLAY_MAX_SURFACES],
                                                         unsigned *outCount)
{
    if (!outCount) return (uint32_t)TurnipMetalFrameInvalid;
    *outCount = 0;
    if (!out || (requestCount && !requestSurfaces) || (extraCount && !extraSurfaces))
        return (uint32_t)TurnipMetalFrameInvalid;
    unsigned count = 0;
    for (unsigned pass = 0; pass < 3; ++pass) {
        const unsigned total = pass == 0 ? requestCount : (pass == 1 ? 1u : extraCount);
        for (unsigned i = 0; i < total; ++i) {
            const void *surface = pass == 0 ? requestSurfaces[i] : (pass == 1 ? primary : extraSurfaces[i]);
            if (!surface) continue;
            unsigned at = 0;
            while (at < count && out[at] != surface) ++at;
            if (at < count) continue;
            if (count >= (unsigned)TURNIPMETAL_DISPLAY_MAX_SURFACES) {
                *outCount = 0;
                return (uint32_t)TurnipMetalFrameInvalid;
            }
            out[count++] = surface;
        }
    }
    *outCount = count;
    return (uint32_t)TurnipMetalFrameComplete;
}

/* Releases every token a frame holds and returns it to the empty state. A null provider cannot release the tokens;
 * callers only pass a provider their snapshot accepted. */
static inline void TurnipMetalDisplayFrameRelease(const TurnipMetalDisplayProvider *provider,
                                                  TurnipMetalDisplayFrame *frame)
{
    if (!frame) return;
    if (provider && provider->release) {
        unsigned count = frame->count;
        if (count > (unsigned)TURNIPMETAL_DISPLAY_MAX_SURFACES) count = (unsigned)TURNIPMETAL_DISPLAY_MAX_SURFACES;
        for (unsigned i = 0; i < count; ++i) provider->release(provider->context, frame->token[i]);
    }
    frame->count = 0;
    frame->done = 0;
    for (unsigned i = 0; i < (unsigned)TURNIPMETAL_DISPLAY_MAX_SURFACES; ++i) frame->token[i] = 0;
}

/* Samples the frame's surfaces once, over each non-null entry. Call it only on an empty frame. It returns Complete
 * when every surface was already done (no tokens are held), Pending when it stored tokens for the pending ones, or
 * the provider's Lost/Unknown/Busy/Invalid after releasing the tokens stored so far. */
static inline uint32_t TurnipMetalDisplayFrameSnapshot(const TurnipMetalDisplayProvider *provider,
                                                       TurnipMetalDisplayFrame *frame,
                                                       const void *const *surfaces, unsigned count, uint64_t now)
{
    if (!provider || !frame || !provider->snapshot || !provider->release) return (uint32_t)TurnipMetalFrameInvalid;
    if (count > (unsigned)TURNIPMETAL_DISPLAY_MAX_SURFACES) return (uint32_t)TurnipMetalFrameInvalid;
    if (count && !surfaces) return (uint32_t)TurnipMetalFrameInvalid;
    if (frame->count) return (uint32_t)TurnipMetalFrameInvalid;
    frame->done = 0;
    for (unsigned i = 0; i < count; ++i) {
        const void *surface = surfaces[i];
        if (!surface) continue;
        uint64_t token = 0;
        const uint32_t status = provider->snapshot(provider->context, surface, now, &token);
        if (status == (uint32_t)TurnipMetalFrameComplete) continue;
        if (status == (uint32_t)TurnipMetalFramePending) {
            if (frame->count >= (unsigned)TURNIPMETAL_DISPLAY_MAX_SURFACES) {
                TurnipMetalDisplayFrameRelease(provider, frame);
                return (uint32_t)TurnipMetalFrameInvalid;
            }
            frame->token[frame->count++] = token;
            continue;
        }
        TurnipMetalDisplayFrameRelease(provider, frame);
        return status;
    }
    return frame->count ? (uint32_t)TurnipMetalFramePending : (uint32_t)TurnipMetalFrameComplete;
}

/* Polls only the tokens a previous snapshot stored; it never calls snapshot again. Returns Complete when all of
 * them are done (frame->done is the newest completion timestamp), Pending while any is pending, or the
 * provider's Lost/Unknown/Busy/Invalid with the frame's tokens left for the caller to release. */
static inline uint32_t TurnipMetalDisplayFramePoll(const TurnipMetalDisplayProvider *provider,
                                                   TurnipMetalDisplayFrame *frame, uint64_t now)
{
    if (!provider || !frame || !provider->poll) return (uint32_t)TurnipMetalFrameInvalid;
    if (frame->count > (unsigned)TURNIPMETAL_DISPLAY_MAX_SURFACES) return (uint32_t)TurnipMetalFrameInvalid;
    unsigned pending = 0;
    for (unsigned i = 0; i < frame->count; ++i) {
        uint64_t done = 0;
        const uint32_t status = provider->poll(provider->context, frame->token[i], now, &done);
        if (status == (uint32_t)TurnipMetalFrameComplete) {
            if (done > frame->done) frame->done = done;
            continue;
        }
        if (status == (uint32_t)TurnipMetalFramePending) {
            pending = 1;
            continue;
        }
        return status;
    }
    return pending ? (uint32_t)TurnipMetalFramePending : (uint32_t)TurnipMetalFrameComplete;
}

#ifdef __cplusplus
}
#endif
#endif
