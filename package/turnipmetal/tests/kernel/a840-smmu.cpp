/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2 slice 3e-4: the A840 SMMU TLB walker over a fake SMMU and the real ArmSmmu4K kit. */
#include "A840GpuSmmu.h"
#include <cstdio>

namespace {

using namespace a840;

int failures;

#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

struct FakeSmmu {
    unsigned beginCalls = 0, endCalls = 0, stillCalls = 0, barriers = 0;
    unsigned asidWrites = 0, pageWrites = 0, syncWrites = 0, statusReads = 0;
    uint32_t asidValues[4]{};
    uint64_t pageValues[8]{};
    bool beginResult = true, stillResult = true, busy = false, ioError = false;
};

constexpr size_t kContextOffset = 0x1000;

int fakeRead32(void *cookie, size_t offset, uint32_t *value)
{
    FakeSmmu &smmu = *static_cast<FakeSmmu *>(cookie);
    if (smmu.ioError)
        return 1;
    if (offset == kContextOffset + 0x7f4) {
        ++smmu.statusReads;
        *value = smmu.busy ? 1u : 0u;
        return 0;
    }
    return 1;
}

int fakeRead64(void *, size_t, uint64_t *)
{
    return 1;
}

int fakeWrite32(void *cookie, size_t offset, uint32_t value)
{
    FakeSmmu &smmu = *static_cast<FakeSmmu *>(cookie);
    if (smmu.ioError)
        return 1;
    if (offset == kContextOffset + 0x610) {
        if (smmu.asidWrites < sizeof smmu.asidValues / sizeof smmu.asidValues[0])
            smmu.asidValues[smmu.asidWrites] = value;
        ++smmu.asidWrites;
        return 0;
    }
    if (offset == kContextOffset + 0x7f0) {
        ++smmu.syncWrites;
        return 0;
    }
    return 1;
}

int fakeWrite64(void *cookie, size_t offset, uint64_t value)
{
    FakeSmmu &smmu = *static_cast<FakeSmmu *>(cookie);
    if (smmu.ioError)
        return 1;
    if (offset == kContextOffset + 0x620) {
        if (smmu.pageWrites < sizeof smmu.pageValues / sizeof smmu.pageValues[0])
            smmu.pageValues[smmu.pageWrites] = value;
        ++smmu.pageWrites;
        return 0;
    }
    return 1;
}

int fakeBarrier(void *cookie)
{
    ++static_cast<FakeSmmu *>(cookie)->barriers;
    return 0;
}

ArmSmmu4KIo fakeIo(FakeSmmu &smmu)
{
    ArmSmmu4KIo io{};
    io.cookie = &smmu;
    io.register_bytes = 0x2000;
    io.read32 = fakeRead32;
    io.read64 = fakeRead64;
    io.write32 = fakeWrite32;
    io.write64 = fakeWrite64;
    io.barrier = fakeBarrier;
    return io;
}

bool fakeBegin(void *cookie)
{
    FakeSmmu &smmu = *static_cast<FakeSmmu *>(cookie);
    ++smmu.beginCalls;
    return smmu.beginResult;
}

void fakeEnd(void *cookie)
{
    ++static_cast<FakeSmmu *>(cookie)->endCalls;
}

bool fakeStill(void *cookie)
{
    FakeSmmu &smmu = *static_cast<FakeSmmu *>(cookie);
    ++smmu.stillCalls;
    return smmu.stillResult;
}

A840GpuSmmuPower fakePower(FakeSmmu &smmu)
{
    A840GpuSmmuPower power{};
    power.context = &smmu;
    power.begin = fakeBegin;
    power.end = fakeEnd;
    power.still = fakeStill;
    return power;
}

void pageAndAsidFlush()
{
    FakeSmmu smmu;
    A840GpuSmmuWalker walker(fakeIo(smmu), kContextOffset, 7, 4, fakePower(smmu));
    CHECK(walker.flush(0x2000, 2 * GpuPageSize) == kIOReturnSuccess);
    CHECK(smmu.beginCalls == 1 && smmu.endCalls == 1);
    CHECK(smmu.pageWrites == 2 && smmu.asidWrites == 0 && smmu.syncWrites == 1 && smmu.statusReads == 1);
    CHECK(smmu.pageValues[0] == ((0x2000ull >> 12) | (7ull << 48)));
    CHECK(smmu.pageValues[1] == ((0x3000ull >> 12) | (7ull << 48)));
    CHECK(smmu.barriers > 0);

    FakeSmmu wide;
    A840GpuSmmuWalker large(fakeIo(wide), kContextOffset, 9, 4, fakePower(wide));
    CHECK(large.flush(0, 513 * GpuPageSize) == kIOReturnSuccess);
    CHECK(wide.asidWrites == 1 && wide.asidValues[0] == 9 && wide.pageWrites == 0);
    CHECK(wide.syncWrites == 1 && wide.statusReads == 1);

    FakeSmmu settle;
    A840GpuSmmuWalker all(fakeIo(settle), kContextOffset, 11, 4, fakePower(settle));
    CHECK(all.settle() == kIOReturnSuccess);
    CHECK(settle.asidWrites == 1 && settle.asidValues[0] == 11 && settle.pageWrites == 0);
    CHECK(settle.beginCalls == 1 && settle.endCalls == 1);
}

void powerStates()
{
    FakeSmmu smmu;
    smmu.beginResult = false;
    A840GpuSmmuWalker walker(fakeIo(smmu), kContextOffset, 7, 4, fakePower(smmu));
    CHECK(walker.flush(0x2000, GpuPageSize) == kIOReturnNotReady);
    CHECK(smmu.beginCalls == 1 && smmu.endCalls == 0);
    CHECK(smmu.pageWrites == 0 && smmu.syncWrites == 0 && smmu.statusReads == 0);
    smmu.stillResult = true;
    CHECK(walker.still() && smmu.stillCalls == 1);
    smmu.stillResult = false;
    CHECK(!walker.still() && smmu.stillCalls == 2);

    FakeSmmu bare;
    A840GpuSmmuWalker direct(fakeIo(bare), kContextOffset, 7, 4, A840GpuSmmuPower{});
    CHECK(!direct.still());
    CHECK(direct.flush(0x2000, GpuPageSize) == kIOReturnSuccess);
    CHECK(bare.pageWrites == 1 && bare.beginCalls == 0 && bare.endCalls == 0);
}

void errorPaths()
{
    FakeSmmu timeout;
    timeout.busy = true;
    A840GpuSmmuWalker t(fakeIo(timeout), kContextOffset, 7, 4, fakePower(timeout));
    CHECK(t.flush(0x2000, GpuPageSize) == kIOReturnIOError);
    CHECK(timeout.statusReads == 4 && timeout.beginCalls == 1 && timeout.endCalls == 1);
    timeout.busy = false;
    CHECK(t.settle() == kIOReturnSuccess);

    FakeSmmu failed;
    failed.ioError = true;
    A840GpuSmmuWalker io(fakeIo(failed), kContextOffset, 7, 4, fakePower(failed));
    CHECK(io.flush(0x2000, GpuPageSize) == kIOReturnIOError);
    CHECK(failed.beginCalls == 1 && failed.endCalls == 1);

    FakeSmmu settleTimeout;
    settleTimeout.busy = true;
    A840GpuSmmuWalker settle(fakeIo(settleTimeout), kContextOffset, 7, 4, fakePower(settleTimeout));
    CHECK(settle.settle() == kIOReturnIOError);

    FakeSmmu faulted;
    A840GpuSmmuWalker fault(fakeIo(faulted), kContextOffset, 7, 4, fakePower(faulted));
    fault.fault();
    CHECK(fault.failed());
    CHECK(fault.flush(0x2000, GpuPageSize) == kIOReturnNotReady);
    CHECK(fault.settle() == kIOReturnNotReady);
    CHECK(faulted.beginCalls == 0 && faulted.pageWrites == 0);
    CHECK(fault.discard(0x1000) == kIOReturnUnsupported);
}

void callbacks()
{
    FakeSmmu smmu;
    A840GpuSmmuWalker walker(fakeIo(smmu), kContextOffset, 5, 4, fakePower(smmu));
    A840WalkerOps ops = walker.walkerOps();
    CHECK(ops.context == &walker && ops.flush && ops.still && ops.settle && ops.fault && ops.discard);
    CHECK(ops.flush(ops.context, 0x4000, GpuPageSize) == kIOReturnSuccess);
    CHECK(smmu.pageWrites == 1 && smmu.pageValues[0] == ((0x4000ull >> 12) | (5ull << 48)));
    smmu.stillResult = true;
    CHECK(ops.still(ops.context));
    smmu.stillResult = false;
    CHECK(!ops.still(ops.context));
    ops.fault(ops.context);
    CHECK(walker.failed());
    CHECK(ops.flush(ops.context, 0x4000, GpuPageSize) == kIOReturnNotReady);
    CHECK(ops.settle(ops.context) == kIOReturnNotReady);
    CHECK(ops.discard(ops.context, 0) == kIOReturnUnsupported);
}

} // namespace

int main()
{
    pageAndAsidFlush();
    powerStates();
    errorPaths();
    callbacks();
    if (!failures)
        std::puts("a840 smmu: ok");
    return failures != 0;
}
