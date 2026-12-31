// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TURNIPMETAL_DISPLAY_H
#define TURNIPMETAL_DISPLAY_H
#include <stdint.h>

/* The display's wait for the GPU's writes of its scanout surfaces.
 *
 * The TurnipMetal KMD implements Ops::waitSurface over GpuDevice::waitSurface;
 * a display thread drives waitFrame with the IOSurface objects of the frame's
 * direct slots. A null surface is skipped. deadline is a mach_absolute_time
 * deadline (the provider interprets UINT64_MAX as none). run holds the newest
 * completed submission; the provider updates it only when a newer submission
 * is done, through mergeRun. */
namespace turnipmetal {

enum : unsigned { MaxSurfaces = 4 };

enum class Status : int {
    Ok = 0,
    Timeout = 1,
    Lost = 2,
    Invalid = 3,
};

struct Run {
    uint32_t fence = 0;
    uint64_t done = 0;
};

struct Frame {
    const void *surfaces[MaxSurfaces] = {};
    unsigned count = 0;
    uint64_t deadline = 0;
    Run run;
};

struct Ops {
    /* Waits for one surface. Returns Ok when its last submitted write is done
     * (or when it has no write), Timeout or Lost otherwise. A successful call
     * merges its newest completed submission into run. */
    Status (*waitSurface)(void *context, const void *surface, uint64_t deadline, Run *run);
};

inline void mergeRun(Run &into, const Run &from)
{
    if (from.done > into.done) into = from;
}

inline Status waitFrame(Frame *frame, const Ops *ops, void *context)
{
    if (!frame || !ops || !ops->waitSurface || frame->count > MaxSurfaces) return Status::Invalid;
    Run run{};
    for (unsigned i = 0; i < frame->count; ++i) {
        const void *surface = frame->surfaces[i];
        if (!surface) continue;
        const Status status = ops->waitSurface(context, surface, frame->deadline, &run);
        if (status != Status::Ok) {
            frame->run = run;
            return status;
        }
    }
    frame->run = run;
    return Status::Ok;
}

}
#endif
