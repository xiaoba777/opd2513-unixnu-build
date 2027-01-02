/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2 slice 3b: single physical A840 ring against the real GpuScheduler (host fake, no MMIO). */
#include "A840GpuAdapter.h"
#include "GpuDevice.h"
#include "GpuScheduler.h"
#include <cstdio>

namespace {

using namespace a840;

int failures;

#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

struct RingFake {
    uint32_t nextSeq = 1, done = 0;
    unsigned submitCalls = 0, lookCalls = 0;
};

IOReturn fakeSubmit(void *context, uint32_t, const GpuIb *, unsigned, uint32_t *sequence)
{
    RingFake &fake = *static_cast<RingFake *>(context);
    ++fake.submitCalls;
    if (sequence) *sequence = fake.nextSeq++;
    return kIOReturnSuccess;
}

uint32_t fakeCompleted(void *context) { return static_cast<RingFake *>(context)->done; }
void fakeLook(void *context) { ++static_cast<RingFake *>(context)->lookCalls; }

A840RingOps makeRingOps(RingFake &fake)
{
    A840RingOps ops{};
    ops.context = &fake;
    ops.submit = fakeSubmit;
    ops.completed = fakeCompleted;
    ops.look = fakeLook;
    return ops;
}

struct Program {
    GpuConnection connection{};
    GpuTimeline queue{};
};

GpuJob *makeJob(Program &program)
{
    GpuJob *job = new GpuJob{};
    job->owner = &program.connection;
    job->queue = &program.queue;
    job->value = 1;
    job->serial = 1;
    return job;
}

void emptyDone(GpuScheduler &scheduler)
{
    while (GpuJob *job = scheduler.takeDone()) delete job;
}

void sharedCompletionAndCurrent()
{
    RingFake ring;
    A840RingOps ops = makeRingOps(ring);
    A840GpuRings rings(ops);
    GpuScheduler scheduler;
    CHECK(scheduler.init(&rings));
    Program a, b, c;
    GpuJob *jobA = makeJob(a), *jobB = makeJob(b), *jobC = makeJob(c);
    scheduler.add(jobA);
    scheduler.add(jobB);
    scheduler.add(jobC);
    bool placed = false, ended = false;
    CHECK(scheduler.place(&placed, &ended) == kIOReturnSuccess && placed);
    CHECK(jobA->seq == 1 && jobB->seq == 2 && jobC->seq == 3);
    CHECK(rings.current() == 1);

    ring.done = jobA->seq;
    CHECK(scheduler.complete());
    CHECK(rings.current() == 2);
    ring.done = jobB->seq;
    CHECK(scheduler.complete());
    CHECK(rings.current() == 3);
    ring.done = jobC->seq;
    CHECK(scheduler.complete());
    CHECK(rings.current() == 0);
    CHECK(!scheduler.running());
    emptyDone(scheduler);
}

void rewindUsesHeadLaneAndRestartReplays()
{
    RingFake ring;
    A840RingOps ops = makeRingOps(ring);
    A840GpuRings rings(ops);
    GpuScheduler scheduler;
    CHECK(scheduler.init(&rings));
    Program a, b, c;
    GpuJob *jobA = makeJob(a), *jobB = makeJob(b), *jobC = makeJob(c);
    scheduler.add(jobA);
    scheduler.add(jobB);
    scheduler.add(jobC);
    bool placed = false, ended = false;
    CHECK(scheduler.place(&placed, &ended) == kIOReturnSuccess && placed);
    CHECK(rings.current() == 1);

    GpuScheduler::Replay replay{};
    GpuJob *skipped = scheduler.rewind(true, replay);
    CHECK(skipped == jobA && replay.others == 2 && replay.siblings == 0);
    CHECK(rings.current() == 1);
    emptyDone(scheduler);

    /* The board must reset the physical ring before replaying the rest. */
    rings.restart();
    CHECK(rings.current() == 0);
    placed = false;
    ended = false;
    CHECK(scheduler.place(&placed, &ended) == kIOReturnSuccess && placed);
    CHECK(jobB->seq == 4 && jobC->seq == 5);
    CHECK(rings.current() == 1);
    ring.done = jobC->seq;
    CHECK(scheduler.complete());
    CHECK(!scheduler.running());
    emptyDone(scheduler);
}

void tickQueuesProbeBehindHead()
{
    RingFake ring;
    A840RingOps ops = makeRingOps(ring);
    A840GpuRings rings(ops);
    GpuScheduler scheduler;
    CHECK(scheduler.init(&rings));
    Program a;
    GpuJob *job = makeJob(a);
    scheduler.add(job);
    bool placed = false, ended = false;
    CHECK(scheduler.place(&placed, &ended) == kIOReturnSuccess && placed);
    CHECK(rings.current() == 1);
    const unsigned before = ring.submitCalls;
    CHECK(scheduler.tick());
    CHECK(scheduler.tick());
    CHECK(ring.submitCalls == before + 1);
    CHECK(rings.current() == 1);
    ring.done = 2;
    CHECK(scheduler.complete());
    CHECK(rings.current() == 0);
    CHECK(!scheduler.running());
    emptyDone(scheduler);
}

} // namespace

int main()
{
    sharedCompletionAndCurrent();
    rewindUsesHeadLaneAndRestartReplays();
    tickQueuesProbeBehindHead();
    if (!failures) std::puts("a840 scheduler: ok");
    return failures != 0;
}
