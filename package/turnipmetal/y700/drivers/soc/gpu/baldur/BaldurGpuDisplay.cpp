// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the readers of the GPU's frames ask of BaldurGpu, all answered by upstream's GPU core (../Sm8750Gpu/core/GpuDevice.h) and the old
// programs' queue in it (legacy/GpuLegacy.h).
//
// GpuFrame.h: sm8750-gpu-swap when WindowServer hands a frame over, sm8750-gpu-frame, or sm8750_gpu_frame_wait for a kext that is linked
// after this one, before it is read: the GPU's last writes of the frame's surfaces, and for programs that name no surface the place in
// their queue.
//
// The contract from before it, for a display that does not know GpuFrame.h: native-adreno-display-hold (WindowServer's
// ticket for the frame it is about to swap, then that frame's own fence), native-adreno-fences and sm8750-gpu-fence-wait. Fences are the
// 32-bit numbers that the old Submit answered. It knows the old programs alone: a surface that a program of gpu_abi.h
// writes is not waited for. Without either the display finds no GPU and copies a surface the GPU may still be drawing.
//
// A wait that goes on past 4 ms asks for the GPU's highest row with baldur-gpu-active=1 (BaldurFenceWait.h). GpuFrame's wanted and
// period, which upstream's governor follows, ask for nothing here.
//
// Whether the old display really waits is read from A840Trace records
// (tools/baldur-gpu-trace.py) {'DSPY', trigger << 8 | k, a, b}, all four k at
// each trigger: 1 the first hold snapshot, 2 the 1000th, 3 the first fence
// wait, 4 the 1000th, 5 the 10000th. k 1: fence waits, those not retired;
// 2: snapshots with a hold, all snapshots; 3: hold waits drained, not
// drained; 4: fence waits that were told of as late, 0.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <mach/mach_time.h>
#include "../DisplayHold.h"
#include "../GpuFrame.h"
#include "../../../common/include/Sm8750Bandwidth.h"
#include "GpuUserClient.h"
#include "BaldurFenceWait.h"
#include "A840Trace.h"

bool baldurGpuIdleActive();     // BaldurGpuIdle.cpp: baldur-gpu-active=1 or baldur-gpu-top is in force
extern "C" bool baldur_gpu_raised(void);   // the row in force is above the start's
void baldurGpuIdleLate();       // a frame's wait is getting long

namespace {
constexpr uint32_t kTag = 0x44535059; // "DSPY"
uint32_t traceSession, traceIndex;
uint32_t waits, unretired, holds, snapshots, drained, undrained, lates;

uint32_t bump(uint32_t *counter) { return __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED); }
uint32_t load(const uint32_t *counter) { return __atomic_load_n(counter, __ATOMIC_RELAXED); }

void checkpoint(uint32_t trigger)
{
    uint32_t session = __atomic_load_n(&traceSession, __ATOMIC_RELAXED);
    if (!session) {
        uint32_t expected = 0;
        session = static_cast<uint32_t>(mach_absolute_time()) | 1;
        if (!__atomic_compare_exchange_n(&traceSession, &expected, session, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            session = expected;
    }
    const uint32_t rows[4][2] = {{load(&waits), load(&unretired)}, {load(&holds), load(&snapshots)},
                                 {load(&drained), load(&undrained)}, {load(&lates), 0}};
    for (uint32_t k = 0; k < 4; ++k) {
        const uint32_t words[4] = {kTag, trigger << 8 | (k + 1), rows[k][0], rows[k][1]};
        A840Trace::emit(session, __atomic_fetch_add(&traceIndex, 1, __ATOMIC_RELAXED), words,
                        [](const char *line) { IOLog("%s", line); });
    }
}

template <class Wait> IOReturn waitForFrame(uint64_t deadline, Wait wait) {
    BaldurFenceWait::Late late{0};
    if (baldurGpuIdleActive()) {
        nanoseconds_to_absolutetime(uint64_t(baldur_gpu_raised() ? BaldurFenceWait::kLateAboveUs : BaldurFenceWait::kLateUs) * 1000, &late.at);
        late.at += mach_absolute_time();
    }
    const IOReturn status = BaldurFenceWait::tellingLate(late, deadline, kIOReturnTimeout, [] { return mach_absolute_time(); }, [] {
        bump(&lates);
        baldurGpuIdleLate();
    }, wait);
    return status == kIOReturnAborted ? kIOReturnNotResponding : status;
}

// The device, or null before the publish and once it is given up: the old contract answers NotReady to both.
GpuDevice *living() {
    GpuDevice *device = GpuStarted();
    return device && !device->lost() ? device : nullptr;
}

IOReturn holdSnapshot(DisplayHoldSnapshot *out) {
    if (!out) return kIOReturnBadArgument;
    *out = {};
    if (!living()) return kIOReturnNotReady;
    return kIOReturnSuccess;
}

IOReturn holdWait(uint64_t watermark, uint32_t, DisplayHoldWaitResult *out) {
    if (!out || !watermark) return kIOReturnBadArgument;
    *out = {};
    out->watermark = watermark;
    const IOReturn status = living() ? kIOReturnSuccess : kIOReturnNotReady;
    out->timedOut = status != kIOReturnSuccess;
    bump(status == kIOReturnSuccess ? &drained : &undrained);
    return status;
}

// Success, NotResponding (lost) or Timeout. deadline: mach_absolute_time, 0 for none.
IOReturn fenceWait(uint32_t, uint64_t) {
    const IOReturn status = living() ? kIOReturnSuccess : kIOReturnNotResponding;
    if (status) bump(&unretired);
    const uint32_t n = bump(&waits);
    if (n == 1 || n == 1000 || n == 10000) checkpoint(n == 1 ? 3 : n == 1000 ? 4 : 5);
    return status;
}
} // namespace

extern "C" int sm8750_gpu_frame_wait(GpuFrame *frame) {
    GpuDevice *device = GpuStarted();
    if (!device) return kIOReturnNotReady;
    GpuRun run{};
    IOReturn status = waitForFrame(frame->deadline, [&](uint64_t until) {
        IOReturn waited = kIOReturnSuccess;
        for (const void *surface : frame->surfaces)
            if (surface && !waited) waited = device->waitSurface(surface, until, &run);
        return waited;
    });
    frame->fence = run.seq;
    frame->done = run.done;
    return status;
}

// Sm8750Bandwidth.h: who needs how much of the DRAM. This board's votes have their own ways (Sm8750PowerContract.h gpuDisplayScanout,
// gpuVideoPowered; BaldurCpu's busy answer): only the storage's word is taken here, and of it only that commands begin and end.
void baldurGpuIdleStorage(bool begin);
extern "C" void sm8750_bandwidth(unsigned user, uint32_t, uint32_t peak) {
    if (user == SM8750_BANDWIDTH_STORAGE) baldurGpuIdleStorage(peak != 0);
}
extern "C" int sm8750_bandwidth_settle(void) { return 0; }

bool baldurGpuDisplayCall(const OSSymbol *name, void *param1, void *param2, void *param3, void *param4, IOReturn *result)
{
    if (!name)
        return false;
    if (name->isEqualTo(kGpuSwapFunction)) {
        *result = !param1 ? kIOReturnBadArgument : !GpuStarted() ? kIOReturnNotReady : kIOReturnSuccess;
        if (!*result) *static_cast<GpuSwap *>(param1) = {};
        return true;
    }
    if (name->isEqualTo(kGpuFrameFunction)) {
        *result = param1 ? sm8750_gpu_frame_wait(static_cast<GpuFrame *>(param1)) : kIOReturnBadArgument;
        return true;
    }
    if (name->isEqualTo("native-adreno-display-hold")) {
        const uintptr_t op = reinterpret_cast<uintptr_t>(param1);
        *result = op == 0 ? holdSnapshot(static_cast<DisplayHoldSnapshot *>(param2))
                : op == 1 ? holdWait(uint64_t(uintptr_t(param2)), uint32_t(uintptr_t(param3)), static_cast<DisplayHoldWaitResult *>(param4))
                : kIOReturnBadArgument;
        return true;
    }
    if (name->isEqualTo("native-adreno-fences")) {
        *result = !param1 || !param2 ? kIOReturnBadArgument : !living() ? kIOReturnNotReady : kIOReturnSuccess;
        if (!*result) {
            *static_cast<uint32_t *>(param1) = 0;
            *static_cast<uint32_t *>(param2) = 0;
        }
        return true;
    }
    // param1 = the fence, param2 = the deadline, param3 = IOReturn *: its answer. Blocks; thread context (NativeGopDisplay's copy thread).
    if (name->isEqualTo("sm8750-gpu-fence-wait")) {
        *result = param3 ? kIOReturnSuccess : kIOReturnBadArgument;
        if (param3) *static_cast<IOReturn *>(param3) = fenceWait(uint32_t(uintptr_t(param1)), uint64_t(uintptr_t(param2)));
        return true;
    }
    return false;
}
