/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2 slice 3b: A840 adapter skeleton over host fakes (no MMIO). */
#include "A840GpuAdapter.h"
#include <cstdio>

namespace {

using namespace a840;

int failures;

#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

GpuInfo testInfo() { return MakeGpuInfo(uint64_t(12) << 30); }

struct RingFake {
    unsigned submitCalls = 0, completedCalls = 0, lookCalls = 0;
    uint32_t submitContext = 0, submitCount = 999, nextSeq = 10, completed = 0;
};

IOReturn fakeSubmit(void *context, uint32_t gpuContext, const GpuIb *, unsigned count, uint32_t *sequence)
{
    RingFake &fake = *static_cast<RingFake *>(context);
    ++fake.submitCalls;
    fake.submitContext = gpuContext;
    fake.submitCount = count;
    if (sequence) *sequence = fake.nextSeq++;
    return kIOReturnSuccess;
}

uint32_t fakeCompleted(void *context)
{
    RingFake &fake = *static_cast<RingFake *>(context);
    ++fake.completedCalls;
    return fake.completed;
}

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

struct WalkerFake {
    unsigned flushCalls = 0, stillCalls = 0, settleCalls = 0, faultCalls = 0, discardCalls = 0;
    uint64_t iova = 0, bytes = 0, physical = 0;
};

IOReturn fakeFlush(void *context, uint64_t iova, uint64_t bytes)
{
    WalkerFake &fake = *static_cast<WalkerFake *>(context);
    ++fake.flushCalls;
    fake.iova = iova;
    fake.bytes = bytes;
    return kIOReturnSuccess;
}

bool fakeStill(void *context)
{
    ++static_cast<WalkerFake *>(context)->stillCalls;
    return true;
}

IOReturn fakeSettle(void *context)
{
    ++static_cast<WalkerFake *>(context)->settleCalls;
    return kIOReturnSuccess;
}

void fakeFault(void *context) { ++static_cast<WalkerFake *>(context)->faultCalls; }

IOReturn fakeDiscard(void *context, uint64_t physical)
{
    WalkerFake &fake = *static_cast<WalkerFake *>(context);
    ++fake.discardCalls;
    fake.physical = physical;
    return kIOReturnSuccess;
}

A840WalkerOps makeWalkerOps(WalkerFake &fake)
{
    A840WalkerOps ops{};
    ops.context = &fake;
    ops.flush = fakeFlush;
    ops.still = fakeStill;
    ops.settle = fakeSettle;
    ops.fault = fakeFault;
    ops.discard = fakeDiscard;
    return ops;
}

struct PowerFake {
    unsigned acquireCalls = 0, releaseCalls = 0, awakeCalls = 0, placedCalls = 0;
    unsigned polledCalls = 0, ringFailedCalls = 0, logCalls = 0;
    const char *lastLog = nullptr;
};

PowerFake *gPowerLog = nullptr;

IOReturn fakeAcquire(void *context)
{
    ++static_cast<PowerFake *>(context)->acquireCalls;
    return kIOReturnSuccess;
}

void fakeRelease(void *context) { ++static_cast<PowerFake *>(context)->releaseCalls; }
bool fakeAwake(void *context)
{
    ++static_cast<PowerFake *>(context)->awakeCalls;
    return true;
}
void fakePlaced(void *context) { ++static_cast<PowerFake *>(context)->placedCalls; }
bool fakePolled(void *context)
{
    ++static_cast<PowerFake *>(context)->polledCalls;
    return true;
}
void fakeRingFailed(void *context) { ++static_cast<PowerFake *>(context)->ringFailedCalls; }

void fakeLog(const char *line)
{
    if (gPowerLog) {
        ++gPowerLog->logCalls;
        gPowerLog->lastLog = line;
    }
}

A840PowerOps makePowerOps(PowerFake &fake)
{
    A840PowerOps ops{};
    ops.context = &fake;
    ops.acquire = fakeAcquire;
    ops.release = fakeRelease;
    ops.awake = fakeAwake;
    ops.placed = fakePlaced;
    ops.polled = fakePolled;
    ops.ring_failed = fakeRingFailed;
    ops.log = fakeLog;
    return ops;
}

void info()
{
    const GpuInfo info = a840::MakeGpuInfo(uint64_t(16) << 30);
    CHECK(info.chip_id == a840::kChipId && a840::kChipId == 0x44050a31u);
    CHECK(info.flags == GpuInfoCached);
    CHECK(info.page == 0);
    CHECK(info.gmem_base == a840::kGmemBase && info.gmem_base == 0x04000000ull);
    CHECK(info.gmem_bytes == a840::kGmemBytes && info.gmem_bytes == (18u << 20));
    CHECK(info.uche_trap_base == a840::kUcheTrapBase && info.uche_trap_base == 0x1fffffffff000ull);
    CHECK(info.highest_bank_bit == 16u);
    CHECK(info.ubwc_swizzle == 6u && info.ubwc_version == 6u && info.macrotile_mode == 1u);
    CHECK(info.cores == 6u);
    CHECK(info.max_bo_bytes == GpuMemoryMaxBytes);
    CHECK(info.budget_bytes == (uint64_t(12288) << 20));
    CHECK(a840::kOutputBits == 36u);
    CHECK(a840::kRenderReserveBytes == (uint64_t(1536) << 20));
    CHECK(a840::ChipIdFromSlices(0x7u) == a840::kChipId);
    CHECK(a840::ChipIdFromSlices(0u) == a840::kChipId);
    CHECK(a840::ChipIdFromSlices(0x1u) == 0x44050a11u);
    const GpuInfo other = a840::MakeGpuInfo(uint64_t(8) << 30, a840::ChipIdFromSlices(0x1u));
    CHECK(other.chip_id == 0x44050a11u && other.budget_bytes == (uint64_t(6144) << 20));
    CHECK(a840::GpuBudgetMiB(0) == 7168u);
    CHECK(a840::GpuBudgetMiB(uint64_t(6) << 30) == 4096u);
    CHECK(a840::GpuBudgetMiB(uint64_t(8) << 30) == 6144u);
    CHECK(a840::GpuBudgetMiB(uint64_t(15144) << 20) == 11264u);
    CHECK(a840::GpuBudgetMiB(uint64_t(24) << 30) == 18432u);
}

void ringSingle()
{
    RingFake ring;
    A840GpuOps ops{};
    ops.rings = makeRingOps(ring);
    a840::A840GpuAdapter adapter(ops, 0x12340000, testInfo());
    uint32_t sequence = 0;
    CHECK(adapter.rings().current() == 0);
    CHECK(adapter.rings().submit(2, 7, nullptr, 0, &sequence) == kIOReturnSuccess);
    CHECK(sequence == 10 && ring.submitContext == 7 && ring.submitCount == 0);
    CHECK(adapter.rings().current() == 2);
    CHECK(adapter.rings().submit(3, 8, nullptr, 1, &sequence) == kIOReturnSuccess);
    CHECK(sequence == 11 && adapter.rings().current() == 2);
    CHECK(adapter.rings().submit(0, 9, nullptr, 0, &sequence) == kIOReturnSuccess);
    CHECK(sequence == 12);
    adapter.rings().enter(2, 555);
    CHECK(adapter.rings().used(2) == 555 && adapter.rings().used(3) == 0);
    adapter.rings().look();
    CHECK(ring.lookCalls == 1);
    GpuTimes &times = adapter.rings().switches();
    CHECK(times.counts[0] == 0 && times.longest == 0 && &adapter.rings().switches() == &times);
    ring.completed = 10;
    CHECK(adapter.rings().completed(1) == 10);
    CHECK(adapter.rings().current() == 3);
    ring.completed = 11;
    CHECK(adapter.rings().current() == 0);
    ring.completed = 12;
    CHECK(adapter.rings().current() == 0);
    CHECK(adapter.rings().submit(1, 10, nullptr, 0, &sequence) == kIOReturnSuccess);
    CHECK(sequence == 13 && adapter.rings().current() == 1);
    adapter.rings().stop();
    sequence = 123;
    CHECK(adapter.rings().submit(1, 11, nullptr, 0, &sequence) == kIOReturnNotReady && sequence == 0);
    CHECK(adapter.rings().current() == 1);
    adapter.rings().restart();
    CHECK(adapter.rings().current() == 0);
    CHECK(adapter.rings().submit(2, 12, nullptr, 0, &sequence) == kIOReturnSuccess);
    CHECK(sequence == 14 && adapter.rings().current() == 2);
    CHECK(ring.submitCalls == 5 && ring.lookCalls == 1);
}

void configuration()
{
    A840GpuOps ops{};
    const GpuInfo info = testInfo();
    A840GpuAdapter adapter(ops, 0x4000, info);
    CHECK(adapter.info().chip_id == info.chip_id && adapter.info().budget_bytes == info.budget_bytes);
    CHECK(adapter.info().gmem_base == info.gmem_base && adapter.info().cores == info.cores);
    const GpuSpaceConfig space = A840GpuAdapter::spaceConfig();
    CHECK(space.input_bits == 39u && space.output_bits == a840::kOutputBits);
    CHECK(space.bytes == (uint64_t(1) << 39) && space.bytes == a840::kApertureBytes);
    CHECK(space.pool_start == 0x20000000ull && space.pool_start == a840::kPoolStart);
    CHECK(space.pool_end == space.bytes && space.pool_end == a840::kPoolEnd);
    CHECK(a840::kInputBits == 39u && a840::kApertureBytes == 0x8000000000ull);
}

void ringCapacity()
{
    RingFake ring;
    ring.nextSeq = 100;
    A840GpuOps ops{};
    ops.rings = makeRingOps(ring);
    a840::A840GpuAdapter adapter(ops, 0, testInfo());
    uint32_t last = 0;
    for (unsigned i = 0; i < A840GpuRings::QueueCapacity; ++i) {
        uint32_t sequence = 0;
        CHECK(adapter.rings().submit(1, 0, nullptr, 0, &sequence) == kIOReturnSuccess);
        CHECK(sequence == 100u + i);
        last = sequence;
    }
    CHECK(ring.submitCalls == A840GpuRings::QueueCapacity);
    uint32_t sequence = 77;
    CHECK(adapter.rings().submit(1, 0, nullptr, 0, &sequence) == kIOReturnBusy && sequence == 0);
    CHECK(ring.submitCalls == A840GpuRings::QueueCapacity);
    ring.completed = last;
    CHECK(adapter.rings().current() == 0);
    CHECK(adapter.rings().submit(1, 0, nullptr, 0, &sequence) == kIOReturnSuccess);
    CHECK(sequence == 100u + A840GpuRings::QueueCapacity);
}

void walker()
{
    WalkerFake fake;
    A840GpuOps ops{};
    ops.walker = makeWalkerOps(fake);
    a840::A840GpuAdapter adapter(ops, 0x4000, testInfo());
    GpuWalker &walker = adapter.walker().walker();
    CHECK(walker.root == 0x4000);
    CHECK(walker.flush(walker.context, 0x1000, 0x3000) == kIOReturnSuccess);
    CHECK(fake.flushCalls == 1 && fake.iova == 0x1000 && fake.bytes == 0x3000);
    CHECK(walker.still(walker.context));
    CHECK(fake.stillCalls == 1);
    CHECK(walker.settle(walker.context) == kIOReturnSuccess && fake.settleCalls == 1);
    walker.fault(walker.context);
    CHECK(fake.faultCalls == 1);
    CHECK(walker.discard(walker.context, 0x800000) == kIOReturnSuccess);
    CHECK(fake.discardCalls == 1 && fake.physical == 0x800000);
}

void power()
{
    PowerFake fake;
    A840GpuOps ops{};
    ops.power = makePowerOps(fake);
    a840::A840GpuAdapter adapter(ops, 0, testInfo());
    GpuPower &power = adapter.power().power();
    gPowerLog = &fake;
    CHECK(power.acquire(power.context) == kIOReturnSuccess);
    power.release(power.context);
    CHECK(power.awake(power.context));
    power.placed(power.context);
    CHECK(power.polled(power.context));
    power.ring_failed(power.context);
    const char *const line = "a840 test";
    power.log(line);
    CHECK(fake.acquireCalls == 1 && fake.releaseCalls == 1 && fake.awakeCalls == 1);
    CHECK(fake.placedCalls == 1 && fake.polledCalls == 1 && fake.ringFailedCalls == 1);
    CHECK(fake.logCalls == 1 && fake.lastLog == line);
    gPowerLog = nullptr;
}

void unavailable()
{
    A840GpuOps ops{};
    a840::A840GpuAdapter adapter(ops, 0x55, testInfo());
    uint32_t sequence = 123;
    CHECK(adapter.rings().submit(0, 0, nullptr, 0, &sequence) == kIOReturnUnsupported && sequence == 0);
    CHECK(adapter.rings().completed(1) == 0 && adapter.rings().current() == 0);
    adapter.rings().enter(1, 42);
    CHECK(adapter.rings().used(1) == 42 && adapter.rings().used(2) == 0);
    adapter.rings().look();
    adapter.rings().stop();
    adapter.rings().restart();
    GpuTimes &times = adapter.rings().switches();
    CHECK(times.counts[0] == 0 && times.longest == 0);
    GpuWalker &walker = adapter.walker().walker();
    CHECK(walker.root == 0x55);
    CHECK(walker.flush(walker.context, 0, 0) == kIOReturnUnsupported);
    CHECK(!walker.still(walker.context));
    CHECK(walker.settle(walker.context) == kIOReturnUnsupported);
    walker.fault(walker.context);
    CHECK(walker.discard(walker.context, 0) == kIOReturnUnsupported);
    GpuPower &power = adapter.power().power();
    CHECK(power.acquire(power.context) == kIOReturnUnsupported);
    power.release(power.context);
    CHECK(!power.awake(power.context));
    power.placed(power.context);
    CHECK(!power.polled(power.context));
    power.ring_failed(power.context);
    power.log("ignored");
}

} // namespace

int main()
{
    info();
    configuration();
    ringSingle();
    ringCapacity();
    walker();
    power();
    unavailable();
    if (!failures) std::puts("a840 adapter: ok");
    return failures != 0;
}
