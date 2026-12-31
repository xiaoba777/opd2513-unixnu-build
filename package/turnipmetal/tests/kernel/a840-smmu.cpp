/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2 slice 3f: the hybrid A840 SMMU TLB walker over board-injected page/all callbacks. */
#include "A840GpuSmmu.h"
#include <cstdio>

namespace {

using namespace a840;

int failures;

#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

struct FakeTlb {
    unsigned pagesCalls = 0, allCalls = 0, beginCalls = 0, endCalls = 0, stillCalls = 0;
    uint64_t lastIova = 0, lastBytes = 0;
    bool pagesOk = true, allOk = true, beginOk = true, stillOk = true;
};

bool fakePages(void *cookie, uint64_t iova, uint64_t bytes)
{
    FakeTlb &tlb = *static_cast<FakeTlb *>(cookie);
    ++tlb.pagesCalls;
    tlb.lastIova = iova;
    tlb.lastBytes = bytes;
    return tlb.pagesOk;
}

bool fakeAll(void *cookie)
{
    FakeTlb &tlb = *static_cast<FakeTlb *>(cookie);
    ++tlb.allCalls;
    return tlb.allOk;
}

bool fakeBegin(void *cookie)
{
    FakeTlb &tlb = *static_cast<FakeTlb *>(cookie);
    ++tlb.beginCalls;
    return tlb.beginOk;
}

void fakeEnd(void *cookie)
{
    ++static_cast<FakeTlb *>(cookie)->endCalls;
}

bool fakeStill(void *cookie)
{
    FakeTlb &tlb = *static_cast<FakeTlb *>(cookie);
    ++tlb.stillCalls;
    return tlb.stillOk;
}

A840GpuSmmuTlb fakeTlb(FakeTlb &tlb)
{
    A840GpuSmmuTlb ops{};
    ops.context = &tlb;
    ops.pages = fakePages;
    ops.all = fakeAll;
    return ops;
}

A840GpuSmmuPower fakePower(FakeTlb &tlb)
{
    A840GpuSmmuPower power{};
    power.context = &tlb;
    power.begin = fakeBegin;
    power.end = fakeEnd;
    power.still = fakeStill;
    return power;
}

void flushPaths()
{
    FakeTlb tlb;
    A840GpuSmmuWalker walker(fakeTlb(tlb), fakePower(tlb));
    CHECK(walker.flush(0x2000, 2 * GpuPageSize) == kIOReturnSuccess);
    CHECK(tlb.pagesCalls == 1 && tlb.allCalls == 0);
    CHECK(tlb.lastIova == 0x2000 && tlb.lastBytes == 2 * GpuPageSize);
    CHECK(tlb.beginCalls == 1 && tlb.endCalls == 1);
    CHECK(walker.flush(0x10000, 512 * GpuPageSize) == kIOReturnSuccess);
    CHECK(tlb.pagesCalls == 2 && tlb.allCalls == 0);
    CHECK(walker.flush(0x10000, 513 * GpuPageSize) == kIOReturnSuccess);
    CHECK(tlb.pagesCalls == 2 && tlb.allCalls == 1);
    CHECK(walker.settle() == kIOReturnSuccess && tlb.allCalls == 2);
    CHECK(walker.flush(0x2000, 0) == kIOReturnSuccess);
    CHECK(tlb.pagesCalls == 2 && tlb.allCalls == 3);
}

void powerStates()
{
    FakeTlb tlb;
    tlb.beginOk = false;
    A840GpuSmmuWalker walker(fakeTlb(tlb), fakePower(tlb));
    CHECK(walker.flush(0x2000, GpuPageSize) == kIOReturnNotReady);
    CHECK(tlb.pagesCalls == 0 && tlb.beginCalls == 1 && tlb.endCalls == 0);
    tlb.stillOk = true;
    CHECK(walker.still() && tlb.stillCalls == 1);
    tlb.stillOk = false;
    CHECK(!walker.still() && tlb.stillCalls == 2);

    FakeTlb bare;
    A840GpuSmmuWalker direct(fakeTlb(bare), A840GpuSmmuPower{});
    CHECK(!direct.still());
    CHECK(direct.flush(0x2000, GpuPageSize) == kIOReturnSuccess);
    CHECK(bare.pagesCalls == 1 && bare.beginCalls == 0 && bare.endCalls == 0);
}

void errorPaths()
{
    FakeTlb tlb;
    tlb.pagesOk = false;
    A840GpuSmmuWalker walker(fakeTlb(tlb), fakePower(tlb));
    CHECK(walker.flush(0x2000, GpuPageSize) == kIOReturnIOError);
    CHECK(tlb.beginCalls == 1 && tlb.endCalls == 1);
    tlb.allOk = false;
    CHECK(walker.settle() == kIOReturnIOError);

    FakeTlb noPagesTlb;
    A840GpuSmmuTlb noPages = fakeTlb(noPagesTlb);
    noPages.pages = nullptr;
    A840GpuSmmuWalker pagesMissing(noPages, fakePower(noPagesTlb));
    CHECK(pagesMissing.flush(0x2000, GpuPageSize) == kIOReturnIOError);

    FakeTlb noAllTlb;
    A840GpuSmmuTlb noAll = fakeTlb(noAllTlb);
    noAll.all = nullptr;
    A840GpuSmmuWalker allMissing(noAll, fakePower(noAllTlb));
    CHECK(allMissing.settle() == kIOReturnIOError);

    FakeTlb faulted;
    A840GpuSmmuWalker fault(fakeTlb(faulted), fakePower(faulted));
    fault.fault();
    CHECK(fault.failed());
    CHECK(fault.flush(0x2000, GpuPageSize) == kIOReturnNotReady);
    CHECK(fault.settle() == kIOReturnNotReady);
    CHECK(faulted.beginCalls == 0 && faulted.pagesCalls == 0 && faulted.allCalls == 0);
    CHECK(fault.discard(0x1000) == kIOReturnUnsupported);
}

void callbacks()
{
    FakeTlb tlb;
    A840GpuSmmuWalker walker(fakeTlb(tlb), fakePower(tlb));
    A840WalkerOps ops = walker.walkerOps();
    CHECK(ops.context == &walker && ops.flush && ops.still && ops.settle && ops.fault && ops.discard);
    CHECK(ops.flush(ops.context, 0x4000, GpuPageSize) == kIOReturnSuccess);
    CHECK(tlb.pagesCalls == 1 && tlb.lastIova == 0x4000 && tlb.lastBytes == GpuPageSize);
    tlb.stillOk = true;
    CHECK(ops.still(ops.context));
    tlb.stillOk = false;
    CHECK(!ops.still(ops.context));
    CHECK(ops.settle(ops.context) == kIOReturnSuccess && tlb.allCalls == 1);
    ops.fault(ops.context);
    CHECK(walker.failed());
    CHECK(ops.flush(ops.context, 0x4000, GpuPageSize) == kIOReturnNotReady);
    CHECK(ops.settle(ops.context) == kIOReturnNotReady);
    CHECK(ops.discard(ops.context, 0) == kIOReturnUnsupported);
}

} // namespace

int main()
{
    flushPaths();
    powerStates();
    errorPaths();
    callbacks();
    if (!failures)
        std::puts("a840 smmu: ok");
    return failures != 0;
}
