// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/turnipmetal/TurnipMetalDisplay.h"
#include <cassert>
#include <cstdio>

using namespace turnipmetal;

namespace {

struct Call {
    const void *surface;
    Status status;
    uint32_t fence;
    uint64_t done;
};

struct Fake {
    uint64_t deadline = 0;
    const Call *calls = nullptr;
    unsigned count = 0;
    unsigned index = 0;
    bool wrongDeadline = false;
    bool wrongSurface = false;
};

Status waitSurface(void *context, const void *surface, uint64_t deadline, Run *run)
{
    Fake &fake = *static_cast<Fake *>(context);
    if (fake.index >= fake.count) {
        ++fake.index;
        fake.wrongSurface = true;
        return Status::Invalid;
    }
    const Call &call = fake.calls[fake.index++];
    if (call.surface != surface) fake.wrongSurface = true;
    if (deadline != fake.deadline) fake.wrongDeadline = true;
    if (call.status == Status::Ok) mergeRun(*run, Run{call.fence, call.done});
    return call.status;
}

Ops makeOps()
{
    Ops ops{};
    ops.waitSurface = waitSurface;
    return ops;
}

}

int main()
{
    const Ops ops = makeOps();

    {
        Frame frame{};
        Fake fake{};
        assert(waitFrame(&frame, &ops, &fake) == Status::Ok);
        assert(fake.index == 0);
        assert(frame.run.fence == 0 && frame.run.done == 0);
    }

    {
        static int surfaces[4];
        const Call calls[] = {
            {&surfaces[0], Status::Ok, 5, 100},
            {&surfaces[2], Status::Ok, 7, 300},
            {&surfaces[3], Status::Ok, 6, 200},
        };
        Fake fake{};
        fake.deadline = 500;
        fake.calls = calls;
        fake.count = 3;
        Frame frame{};
        frame.surfaces[0] = &surfaces[0];
        frame.surfaces[1] = nullptr;
        frame.surfaces[2] = &surfaces[2];
        frame.surfaces[3] = &surfaces[3];
        frame.count = 4;
        frame.deadline = 500;
        assert(waitFrame(&frame, &ops, &fake) == Status::Ok);
        assert(fake.index == 3 && !fake.wrongSurface && !fake.wrongDeadline);
        assert(frame.run.fence == 7 && frame.run.done == 300);
    }

    {
        static int surfaces[3];
        const Call calls[] = {
            {&surfaces[0], Status::Ok, 2, 50},
            {&surfaces[1], Status::Timeout, 0, 0},
            {&surfaces[2], Status::Ok, 3, 60},
        };
        Fake fake{};
        fake.deadline = 10;
        fake.calls = calls;
        fake.count = 3;
        Frame frame{};
        frame.surfaces[0] = &surfaces[0];
        frame.surfaces[1] = &surfaces[1];
        frame.surfaces[2] = &surfaces[2];
        frame.count = 3;
        frame.deadline = 10;
        assert(waitFrame(&frame, &ops, &fake) == Status::Timeout);
        assert(fake.index == 2);
        assert(frame.run.fence == 2 && frame.run.done == 50);
    }

    {
        static int surfaces[2];
        const Call calls[] = {
            {&surfaces[0], Status::Lost, 0, 0},
            {&surfaces[1], Status::Ok, 4, 400},
        };
        Fake fake{};
        fake.calls = calls;
        fake.count = 2;
        Frame frame{};
        frame.surfaces[0] = &surfaces[0];
        frame.surfaces[1] = &surfaces[1];
        frame.count = 2;
        assert(waitFrame(&frame, &ops, &fake) == Status::Lost);
        assert(fake.index == 1);
        assert(frame.run.fence == 0 && frame.run.done == 0);
    }

    {
        static int surfaces[5];
        Fake fake{};
        Frame frame{};
        frame.surfaces[0] = &surfaces[0];
        frame.count = 5;
        assert(waitFrame(&frame, &ops, &fake) == Status::Invalid);
        assert(fake.index == 0);
        assert(waitFrame(nullptr, &ops, &fake) == Status::Invalid);

        Ops bad{};
        assert(waitFrame(&frame, &bad, &fake) == Status::Invalid);
        frame.count = 1;
        frame.surfaces[0] = &surfaces[1];
        assert(waitFrame(&frame, &bad, &fake) == Status::Invalid);
        assert(fake.index == 0);
    }

    std::puts("TurnipMetal display wait tests passed");
    return 0;
}
