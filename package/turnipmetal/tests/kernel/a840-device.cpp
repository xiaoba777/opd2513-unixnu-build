/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2 slice 3e-3: the A840 adapter, ring bridge and 39-bit GpuSpace under the real
 * GpuDevice (host fakes only: no MMIO, no OPD headers, no device). */
#include "A840GpuAdapter.h"
#include "A840GpuRing.h"
#include "A840GpuSmmu.h"
#include "GpuRig.h"
#include "HostSched.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

using namespace a840;

struct FakeRing {
    unsigned useContextCalls = 0, submitCalls = 0, fenceCalls = 0, requestContextResetCalls = 0;
    uint32_t nextSequence = 1, lastSequence = 0, fence = 0, lastContext = 0;
    size_t wordCount = 0;
    uint32_t words[4]{};
};

void fakeUseContext(void *context, uint32_t gpuContext)
{
    FakeRing &ring = *static_cast<FakeRing *>(context);
    ++ring.useContextCalls;
    ring.lastContext = gpuContext;
}

void fakeRequestContextReset(void *context)
{
    ++static_cast<FakeRing *>(context)->requestContextResetCalls;
}

IOReturn fakeSubmitFramed(void *context, const uint32_t *words, size_t count, uint32_t *sequence)
{
    FakeRing &ring = *static_cast<FakeRing *>(context);
    if (!sequence || !words || !count)
        return kIOReturnBadArgument;
    ++ring.submitCalls;
    ring.wordCount = count;
    for (size_t i = 0; i < count && i < sizeof ring.words / sizeof ring.words[0]; ++i)
        ring.words[i] = words[i];
    ring.lastSequence = ring.nextSequence++;
    *sequence = ring.lastSequence;
    return kIOReturnSuccess;
}

IOReturn fakeFenceValue(void *context, uint32_t *value)
{
    FakeRing &ring = *static_cast<FakeRing *>(context);
    ++ring.fenceCalls;
    *value = ring.fence;
    return kIOReturnSuccess;
}

struct FakePower {
    bool down = false;
    unsigned holds = 0, placed = 0, ringFailed = 0;
};

IOReturn fakeAcquire(void *context)
{
    FakePower &power = *static_cast<FakePower *>(context);
    if (power.down)
        return kIOReturnNotResponding;
    ++power.holds;
    return kIOReturnSuccess;
}

void fakeRelease(void *context) { --static_cast<FakePower *>(context)->holds; }
bool fakeAwake(void *context) { return !static_cast<FakePower *>(context)->down; }
void fakePlaced(void *context) { ++static_cast<FakePower *>(context)->placed; }
bool fakePolled(void *) { return true; }
void fakeRingFailed(void *context) { ++static_cast<FakePower *>(context)->ringFailed; }
void fakeLog(const char *) {}

struct FakeSmmu {
    unsigned beginCalls = 0, endCalls = 0, stillCalls = 0, pagesCalls = 0, allCalls = 0;
    uint64_t lastIova = 0, lastBytes = 0;
};

bool smmuPages(void *cookie, uint64_t iova, uint64_t bytes)
{
    FakeSmmu &smmu = *static_cast<FakeSmmu *>(cookie);
    ++smmu.pagesCalls;
    smmu.lastIova = iova;
    smmu.lastBytes = bytes;
    return true;
}

bool smmuAll(void *cookie)
{
    ++static_cast<FakeSmmu *>(cookie)->allCalls;
    return true;
}

bool smmuBegin(void *cookie)
{
    ++static_cast<FakeSmmu *>(cookie)->beginCalls;
    return true;
}

void smmuEnd(void *cookie)
{
    ++static_cast<FakeSmmu *>(cookie)->endCalls;
}

bool smmuStill(void *cookie)
{
    ++static_cast<FakeSmmu *>(cookie)->stillCalls;
    return true;
}

A840GpuSmmuTlb smmuTlb(FakeSmmu &smmu)
{
    A840GpuSmmuTlb tlb{};
    tlb.context = &smmu;
    tlb.pages = smmuPages;
    tlb.all = smmuAll;
    return tlb;
}

A840GpuSmmuPower smmuPower(FakeSmmu &smmu)
{
    A840GpuSmmuPower power{};
    power.context = &smmu;
    power.begin = smmuBegin;
    power.end = smmuEnd;
    power.still = smmuStill;
    return power;
}

bool pageFreed;
void testPageDone(void *page)
{
    pageFreed = true;
    std::free(page);
}

void drainCalls(unsigned rounds = 32)
{
    for (unsigned i = 0; i < rounds && HostRunCalls(true); ++i) {
    }
}

void boardDevice()
{
    FakeRing ring;
    A840RingDeviceOps ringDevice{};
    ringDevice.context = &ring;
    ringDevice.useContext = fakeUseContext;
    ringDevice.submitFramed = fakeSubmitFramed;
    ringDevice.fenceValue = fakeFenceValue;
    ringDevice.requestContextReset = fakeRequestContextReset;
    A840GpuRingSubmit submit(ringDevice);
    CHECK(ring.requestContextResetCalls == 1);

    FakePower power;
    FakeSmmu smmu;
    A840GpuSmmuWalker walker(smmuTlb(smmu), smmuPower(smmu));
    A840GpuOps ops{};
    ops.rings = submit.ringOps();
    ops.walker = walker.walkerOps();
    ops.power.context = &power;
    ops.power.acquire = fakeAcquire;
    ops.power.release = fakeRelease;
    ops.power.awake = fakeAwake;
    ops.power.placed = fakePlaced;
    ops.power.polled = fakePolled;
    ops.power.ring_failed = fakeRingFailed;
    ops.power.log = fakeLog;

    GpuSpace space;
    uint64_t root = 0;
    CHECK(space.prepare(A840GpuAdapter::spaceConfig(), &root) == kIOReturnSuccess);
    A840GpuAdapter adapter(ops, root, MakeGpuInfo(uint64_t(12) << 30));
    CHECK(adapter.attachSpace(space) == kIOReturnSuccess);
    GpuServices services{};
    services.page_done = testPageDone;
    GpuDeviceConfig config = adapter.deviceConfig(space, services);
    CHECK(config.rings == &adapter.rings() && config.space == &space);
    GpuDevice device;
    CHECK(device.start(config) == kIOReturnSuccess);
    HostManualCalls(true);

    pageFreed = false;
    auto *page = static_cast<GpuPage *>(std::aligned_alloc(GpuPageBytes, GpuPageBytes));
    CHECK(page != nullptr);
    if (!page) {
        HostShutdown();
        return;
    }
    std::memset(page, 0, GpuPageBytes);
    GpuConnection *connection = device.open(page, page, 1234, "a840-device", false);
    CHECK(connection != nullptr);
    if (!connection) {
        std::free(page);
        HostShutdown();
        return;
    }
    GpuQueueCreated queue{};
    CHECK(device.createQueue(connection, &queue) == kIOReturnSuccess);
    GpuBoCreate create{};
    create.source = GpuBoNew;
    create.bytes = GpuPageSize;
    create.flags = GpuBoNoCpu;
    GpuBoCreated bo{};
    CHECK(device.createBo(connection, nullptr, create, &bo) == kIOReturnSuccess);
    const uint64_t ibIova = bo.iova;

    const GpuIb ib{bo.iova, uint32_t(GpuPageSize / 4), uint32_t(GpuIbBegins)};
    uint8_t jobBytes[sizeof(GpuSubmit) + sizeof(GpuIb)]{};
    GpuSubmit job{};
    job.queue = queue.handle;
    job.ibs = 1;
    std::memcpy(jobBytes, &job, sizeof job);
    std::memcpy(jobBytes + sizeof job, &ib, sizeof ib);
    uint64_t value = 0;
    CHECK(device.submit(connection, jobBytes, sizeof jobBytes, &value) == kIOReturnSuccess);
    CHECK(value == 1);
    for (unsigned i = 0; i < 8 && !ring.submitCalls; ++i)
        HostRunCalls(true);
    CHECK(ring.submitCalls == 1);
    CHECK(ring.wordCount == 4 && ring.words[0] == kCpIndirectBufferHeader);
    CHECK(ring.words[1] == uint32_t(bo.iova) && ring.words[2] == uint32_t(bo.iova >> 32));
    CHECK(ring.words[3] == ib.dwords);
    CHECK(ring.useContextCalls == 1 && ring.lastContext == uint32_t(connection->id));
    CHECK(power.ringFailed == 0);

    ring.fence = ring.lastSequence;
    device.completed();
    CHECK(page->slots[queue.value_slot] == 1);
    device.retired();
    drainCalls();
    CHECK(page->slots[queue.value_slot] == 1);

    const GpuSubmit probe{queue.handle, 0, 0, 0, 0};
    uint64_t second = 0;
    CHECK(device.submit(connection, &probe, sizeof probe, &second) == kIOReturnSuccess);
    CHECK(second == 2);
    for (unsigned i = 0; i < 8 && ring.submitCalls < 2; ++i)
        HostRunCalls(true);
    CHECK(ring.submitCalls == 2);
    CHECK(ring.wordCount == 1 && ring.words[0] == kCpNopHeader);
    CHECK(ring.useContextCalls == 1);
    ring.fence = ring.lastSequence;
    device.completed();
    CHECK(page->slots[queue.value_slot] == 2);
    device.retired();
    drainCalls();
    CHECK(page->slots[queue.value_slot] == 2);
    CHECK(power.ringFailed == 0 && power.holds == 0);

    device.close(connection);
    device.forget(connection);
    connection = nullptr;
    drainCalls(64);
    CHECK(pageFreed);
    CHECK(smmu.pagesCalls == 1 && smmu.allCalls == 0);
    CHECK(smmu.lastIova == ibIova && smmu.lastBytes == GpuPageSize);
    CHECK(smmu.beginCalls > 0 && smmu.endCalls == smmu.beginCalls);
    HostShutdown();
}

} // namespace

int main()
{
    boardDevice();
    if (!failures)
        std::puts("a840 device: ok");
    return failures != 0;
}
