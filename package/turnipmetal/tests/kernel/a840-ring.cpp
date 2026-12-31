/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2 slice 3e-2: GpuIb ring words and the NativeAdrenoRing bridge, over host fakes (no MMIO). */
#include "A840GpuRing.h"
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using namespace a840;

int failures;

#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

struct FakeRing {
    unsigned useContextCalls = 0, submitCalls = 0, fenceCalls = 0, kickCalls = 0, resetContextCalls = 0;
    uint32_t lastContext = 0, nextSeq = 10, fence = 0;
    IOReturn submitStatus = kIOReturnSuccess, fenceStatus = kIOReturnSuccess;
    uint32_t words[RingMaxWords]{};
    size_t wordCount = 0;
};

void fakeUseContext(void *context, uint32_t gpuContext)
{
    FakeRing &fake = *static_cast<FakeRing *>(context);
    ++fake.useContextCalls;
    fake.lastContext = gpuContext;
}

IOReturn fakeSubmitFramed(void *context, const uint32_t *words, size_t count, uint32_t *sequence)
{
    FakeRing &fake = *static_cast<FakeRing *>(context);
    ++fake.submitCalls;
    if (sequence)
        *sequence = 0;
    if (fake.submitStatus)
        return fake.submitStatus;
    if (!words || !count || count > sizeof fake.words / sizeof fake.words[0])
        return kIOReturnBadArgument;
    fake.wordCount = count;
    std::memcpy(fake.words, words, count * sizeof(uint32_t));
    if (sequence)
        *sequence = fake.nextSeq++;
    return kIOReturnSuccess;
}

IOReturn fakeFenceValue(void *context, uint32_t *value)
{
    FakeRing &fake = *static_cast<FakeRing *>(context);
    ++fake.fenceCalls;
    if (fake.fenceStatus)
        return fake.fenceStatus;
    *value = fake.fence;
    return kIOReturnSuccess;
}

IOReturn fakeKick(void *context)
{
    ++static_cast<FakeRing *>(context)->kickCalls;
    return kIOReturnSuccess;
}

void fakeRequestContextReset(void *context)
{
    ++static_cast<FakeRing *>(context)->resetContextCalls;
}

A840RingDeviceOps deviceOps(FakeRing &fake)
{
    A840RingDeviceOps ops{};
    ops.context = &fake;
    ops.useContext = fakeUseContext;
    ops.submitFramed = fakeSubmitFramed;
    ops.fenceValue = fakeFenceValue;
    ops.requestContextReset = fakeRequestContextReset;
    ops.kick = fakeKick;
    return ops;
}

void encoding()
{
    const GpuIb one{0x1234567890ull, 7u, uint32_t(GpuIbBegins)};
    uint32_t words[RingMaxWords]{};
    size_t count = 99;
    CHECK(EncodeGpuIbs(&one, 1, words, 4, &count) == kIOReturnSuccess);
    CHECK(count == 4);
    CHECK(words[0] == kCpIndirectBufferHeader && kCpIndirectBufferHeader == 0x70bf8003u);
    CHECK(words[1] == 0x34567890u && words[2] == 0x12u && words[3] == 7u);
    CHECK(EncodeGpuIbs(nullptr, 0, words, 1, &count) == kIOReturnSuccess);
    CHECK(count == 1 && words[0] == kCpNopHeader && words[0] == 0x70108000u);
    const GpuIb two[2] = {one, {0x20000000ull, 4u, 0u}};
    CHECK(EncodeGpuIbs(two, 2, words, 8, &count) == kIOReturnSuccess);
    CHECK(count == 8 && words[4] == kCpIndirectBufferHeader && words[5] == 0x20000000u &&
          words[6] == 0 && words[7] == 4u);
    CHECK(EncodeGpuIbs(nullptr, 0, words, 2, nullptr) == kIOReturnBadArgument);
    CHECK(EncodeGpuIbs(&one, 1, nullptr, 4, &count) == kIOReturnBadArgument && count == 0);
    count = 99;
    CHECK(EncodeGpuIbs(&one, 1, words, 3, &count) == kIOReturnBadArgument && count == 0);
    CHECK(EncodeGpuIbs(nullptr, 1, words, 4, &count) == kIOReturnBadArgument && count == 0);
    CHECK(EncodeGpuIbs(nullptr, unsigned(GpuMaxIbs) + 1u, words, 4, &count) == kIOReturnBadArgument && count == 0);
    const GpuIb bad[] = {
        {0x20000000ull, 0u, 0u},
        {0x20000000ull, kMaxIbDwords + 1u, 0u},
        {0x20000000ull, 4u, 2u},
        {0x20000001ull, 4u, 0u},
    };
    for (const GpuIb &ib : bad) {
        count = 99;
        CHECK(EncodeGpuIbs(&ib, 1, words, 4, &count) == kIOReturnBadArgument && count == 0);
    }
    std::vector<GpuIb> many(size_t(GpuMaxIbs), one);
    std::vector<uint32_t> large(RingMaxWords);
    CHECK(EncodeGpuIbs(many.data(), unsigned(many.size()), large.data(), large.size(), &count) == kIOReturnSuccess);
    CHECK(count == RingMaxWords);
    CHECK(large[0] == kCpIndirectBufferHeader && large[count - 4] == kCpIndirectBufferHeader);
}

void bridge()
{
    FakeRing fake;
    A840GpuRingSubmit submit(deviceOps(fake));
    A840RingOps ops = submit.ringOps();
    CHECK(ops.context == &submit && ops.submit && ops.completed && ops.look);
    CHECK(fake.resetContextCalls == 1);

    const GpuIb ib{0x1234567890ull, 7u, uint32_t(GpuIbBegins)};
    uint32_t sequence = 0;
    CHECK(ops.submit(ops.context, 7, &ib, 1, &sequence) == kIOReturnSuccess);
    CHECK(sequence == 10 && fake.useContextCalls == 1 && fake.lastContext == 7);
    CHECK(fake.submitCalls == 1 && fake.wordCount == 4 && fake.words[0] == kCpIndirectBufferHeader);
    CHECK(ops.submit(ops.context, 9, nullptr, 0, &sequence) == kIOReturnSuccess);
    CHECK(sequence == 11 && fake.useContextCalls == 1 && fake.submitCalls == 2);
    CHECK(fake.wordCount == 1 && fake.words[0] == kCpNopHeader);

    fake.submitStatus = kIOReturnNoResources;
    sequence = 123;
    CHECK(ops.submit(ops.context, 7, &ib, 1, &sequence) == kIOReturnBusy && sequence == 0);
    CHECK(fake.useContextCalls == 2 && fake.lastContext == 7);
    fake.submitStatus = kIOReturnNotReady;
    sequence = 123;
    CHECK(ops.submit(ops.context, 7, &ib, 1, &sequence) == kIOReturnNotReady && sequence == 0);
    fake.submitStatus = kIOReturnSuccess;

    fake.fence = 11;
    CHECK(ops.completed(ops.context) == 11);
    fake.fence = 9;
    CHECK(submit.completed() == 11);
    fake.fenceStatus = kIOReturnIOError;
    CHECK(submit.completed() == 11);
    fake.fenceStatus = kIOReturnSuccess;
    fake.fence = 12;
    CHECK(submit.completed() == 12);

    submit.reset(0xffffffffu);
    fake.fence = 1;
    CHECK(submit.completed() == 1);
    submit.reset(0xfffffffeu);
    fake.fence = 0xffffffffu;
    CHECK(submit.completed() == 0xffffffffu);
    fake.fence = 2;
    CHECK(submit.completed() == 2);

    fake.kickCalls = 0;
    submit.reset(5);
    ops.look(ops.context);
    CHECK(fake.kickCalls == 0);
    CHECK(submit.kick() == kIOReturnSuccess && fake.kickCalls == 1);
    CHECK(fake.resetContextCalls == 1);

    FakeRing noSubmitRing;
    A840RingDeviceOps missing = deviceOps(noSubmitRing);
    missing.submitFramed = nullptr;
    A840GpuRingSubmit missingSubmit(missing);
    CHECK(missingSubmit.submit(7, &ib, 1, &sequence) == kIOReturnUnsupported && sequence == 0);
    CHECK(noSubmitRing.useContextCalls == 0);

    A840RingDeviceOps minimal{};
    A840GpuRingSubmit bare(minimal);
    CHECK(bare.submit(7, &ib, 1, &sequence) == kIOReturnUnsupported);
    CHECK(bare.completed() == 0);
    bare.look();
    CHECK(bare.kick() == kIOReturnUnsupported);
    CHECK(bare.submit(7, nullptr, 0, &sequence) == kIOReturnUnsupported);
}

void adapterChain()
{
    FakeRing fake;
    fake.nextSeq = 1;
    A840GpuRingSubmit submit(deviceOps(fake));
    A840GpuRings rings(submit.ringOps());
    const GpuIb ib{0x20000000ull, 4u, uint32_t(GpuIbBegins)};
    uint32_t sequence = 0;
    CHECK(rings.submit(1, 7, &ib, 1, &sequence) == kIOReturnSuccess && sequence == 1);
    CHECK(rings.current() == 1);
    CHECK(rings.submit(2, 8, &ib, 1, &sequence) == kIOReturnSuccess && sequence == 2);
    fake.fence = 1;
    CHECK(rings.completed(0) == 1 && rings.current() == 2);
    fake.fence = 2;
    CHECK(rings.completed(0) == 2 && rings.current() == 0);
    CHECK(rings.submit(2, 8, nullptr, 0, &sequence) == kIOReturnSuccess && sequence == 3);
    CHECK(rings.current() == 2);
    rings.stop();
    CHECK(rings.submit(1, 9, &ib, 1, &sequence) == kIOReturnNotReady);
}

} // namespace

int main()
{
    encoding();
    bridge();
    adapterChain();
    if (!failures)
        std::puts("a840 ring: ok");
    return failures != 0;
}
