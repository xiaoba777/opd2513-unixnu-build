// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include "../VendorFirmware.h"
#include "A840Platform.h"
#include "A840Catalog.h"
#include "A840Trace.h"
#ifndef ADRENO830_HOST_TEST
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include <mach/mach_time.h>
#include <stdarg.h>
extern "C" void opd2513_log_putc(char c) __attribute__((weak_import));
static void baldurRawLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void baldurRawLog(const char *fmt, ...) {
    if (!opd2513_log_putc) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    for (int i = 0; i < n && buf[i]; ++i) opd2513_log_putc(buf[i]);
}
#endif

// The platform has no separate GPU service in its device tree. Match once
// on the platform root and accept only the board's pinned firmware set.
// This service has no user client and publishes no accelerator personality.
class BaldurGpu final : public IOService {
    OSDeclareDefaultStructors(BaldurGpu)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setProperties(OSObject *properties) override;
#ifndef ADRENO830_HOST_TEST
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                  void *param3, void *param4) override;
#endif

private:
    IOReturn prepare(OSDictionary *files);
    void close();
    IOLock *lock_ = nullptr;
    // Stable addresses for physical memory, IRQ callbacks and table walks.
    // Never put the cold-start workspace on a kernel thread's stack.
    struct Session {
        A840Catalog catalog;
        A840Buffers buffers;
        A840Tables tables;
        A840Platform platform;
    };
    Session *session_ = nullptr;
    bool accepting_ = false, quarantined_ = false;
};

OSDefineMetaClassAndStructors(BaldurGpu, IOService)

// BaldurGpuSurvey.cpp: baldur-gpu-survey=1's read-only register survey and
// baldur-gpu-cx=1's traced cold GPUCC power-up, which baldur-gpu-gmu=1
// follows with the GMU, TCM, counter and SMMU reads (bare boot only).
void baldurGpuSurvey();
void baldurGpuCx();
// BaldurGpuPlatform.cpp: baldur-gpu-platform=N's provider and its steps on a
// staged session. Null when the argument is absent; else the stage reached.
const char *baldurGpuPlatform(A840Platform &, const A840Catalog &, void (*note)(uint32_t, uint32_t, uint32_t));
// BaldurGpuPlatform.cpp: "baldur-gpu-ring" on the service once those steps reached the ring's publish, whether or
// not it went through (BaldurGpuRing.h).
void baldurGpuRing(IOService *);
// BaldurGpuCoherence.cpp: "baldur-gpu-coherence" on the service, in every start.
void baldurGpuCoherenceProperty(IOService *);

namespace {
// One A840Trace record per step of a firmware delivery (tools/baldur-gpu-trace.py):
// {'PREP', step, IOReturn or catalog result, detail}. Step 1 retain, 2 inspect,
// 3 catalog, 4 buffers (detail: ranges), 5 tables, 6 stage, 7 the delivery's
// result, 8-13 the platform's steps (BaldurGpuPlatform.cpp). A full boot's
// console wraps, so these stay few and fixed.
constexpr uint32_t kPrepTag = 0x50455250; // "PREP"
#ifdef ADRENO830_HOST_TEST
} // namespace
void baldurPrepNoted(uint32_t step, uint32_t value); // tests/service.cpp
namespace {
void note(uint32_t step, uint32_t value, uint32_t = 0) { baldurPrepNoted(step, value); }
#else
uint32_t prepSession, prepIndex;
void note(uint32_t step, uint32_t value, uint32_t detail = 0) {
    if (!prepSession) prepSession = static_cast<uint32_t>(mach_absolute_time()) | 1;
    const uint32_t words[4] = {kPrepTag, step, value, detail};
    A840Trace::emit(prepSession, prepIndex++, words, [](const char *line) { IOLog("%s", line); });
    baldurRawLog("[baldur-prep] step=%u val=0x%x detail=0x%x\n", step, value, detail);
}
#endif
} // namespace

bool BaldurGpu::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    baldurGpuSurvey();
    baldurGpuCx();
    if (!lock_) lock_ = IOLockAlloc();
    if (!lock_) return false;
    IOLockLock(lock_);
    if (accepting_ || session_ || quarantined_) {
        IOLockUnlock(lock_);
        return false;
    }
    accepting_ = true;
    setProperty("BaldurGpuStage", "WaitingForFirmware");
    IOLockUnlock(lock_);
    registerService();
#ifndef ADRENO830_HOST_TEST
    baldurRawLog("[baldur-gpu] start registered\n");
#endif
    return true;
}

IOReturn BaldurGpu::prepare(OSDictionary *files) {
    if (!accepting_) return kIOReturnNotReady;
    if (session_) return kIOReturnExclusiveAccess;
    auto rc = retainVendorFirmware(files);
    note(1, rc);
    if (rc) return rc;

    constexpr uint64_t log = A840Memory::defaultLog, hfi = A840Memory::defaultHfi;
    const auto &gmu = gpuFirmware[NativeAdrenoFirmwareGmu];
    auto *check = new A840Firmware;
    if (!check) rc = kIOReturnNoMemory;
    else {
        if (!check->inspect(gmu.bytes, gmu.length, 4096, log, hfi)) rc = kIOReturnBadMedia;
        delete check;
    }
    note(2, rc, uint32_t(gmu.length));
    Session *candidate = nullptr;
    if (!rc && !(candidate = new Session)) rc = kIOReturnNoMemory;
    if (!rc && A840Catalog::requested()) {
        const auto result = candidate->catalog.load();
        IOLog("BaldurGpu: AOP catalog %u\n", unsigned(result));
#ifndef ADRENO830_HOST_TEST
        baldurRawLog("[baldur-gpu] catalog=%u\n", unsigned(result));
#endif
        note(3, unsigned(result));
        if (result != A840Catalog::Ready) rc = kIOReturnNotReady;
    }
    if (!rc) {
        rc = candidate->buffers.allocate(log, hfi);
        note(4, rc, rc ? 0 : uint32_t(candidate->buffers.count()));
    }
    if (!rc) {
        rc = candidate->tables.build(candidate->buffers);
        note(5, rc);
    }
    if (!rc) {
        if (!candidate->platform.stage(candidate->buffers, candidate->tables, gmu.bytes, gmu.length))
            rc = kIOReturnIOError;
        note(6, rc);
    }
    note(7, rc);
    if (rc) {
#ifndef ADRENO830_HOST_TEST
        baldurRawLog("[baldur-gpu] prepare-fail rc=0x%x\n", unsigned(rc));
#endif
        if (candidate) {
            if (candidate->tables.ready() && candidate->tables.release()) rc = kIOReturnIOError;
            if (candidate->buffers.ready() && candidate->buffers.release()) rc = kIOReturnIOError;
            delete candidate;
        }
        releaseVendorFirmware();
        return rc;
    }
    session_ = candidate;
    // The page tables are inactive. No hold, SMMU binding, IRQ or GPU MMIO until
    // the platform can guarantee ownership throughout launch and teardown.
    setProperty("BaldurGmuRanges", static_cast<uint64_t>(session_->buffers.count()), 32);
    setProperty("BaldurGpuStage", "WaitingForPlatform");
    baldurGpuCoherenceProperty(this);
    if (const char *stage = baldurGpuPlatform(session_->platform, session_->catalog, note)) {
        setProperty("BaldurGpuStage", stage);
#ifndef ADRENO830_HOST_TEST
        baldurRawLog("[baldur-gpu] stage=%s\n", stage);
#endif
    } else {
#ifndef ADRENO830_HOST_TEST
        baldurRawLog("[baldur-gpu] stage=(null)\n");
#endif
    }
    baldurGpuRing(this);
    return kIOReturnSuccess;
}

IOReturn BaldurGpu::setProperties(OSObject *properties) {
    auto *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict || dict->getCount() != 1 || !dict->getObject("AdrenoFirmware")) return kIOReturnBadArgument;
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (!lock_) return kIOReturnNotReady;
    IOLockLock(lock_);
    auto rc = prepare(OSDynamicCast(OSDictionary, dict->getObject("AdrenoFirmware")));
    IOLockUnlock(lock_);
    return rc;
}

void BaldurGpu::close() {
    if (!lock_) return;
    IOLockLock(lock_);
    if (accepting_) {
        accepting_ = false;
        IOReturn rc = kIOReturnSuccess;
        if (session_ && !session_->platform.canRelease()) {
            // Retain the complete session and firmware on uncertain quiescence.
            rc = kIOReturnBusy;
        } else if (session_) {
            rc = session_->tables.release();
            if (session_->buffers.release()) rc = kIOReturnIOError;
            releaseVendorFirmware();
            delete session_;
            session_ = nullptr;
            removeProperty("BaldurGmuRanges");
        }
        quarantined_ = rc != kIOReturnSuccess;
        setProperty("BaldurGpuStage", rc ? "Quarantined" : "Stopped");
    }
    IOLockUnlock(lock_);
}

#ifndef ADRENO830_HOST_TEST
// The displays' GPU contracts, the old one and GpuFrame.h's (BaldurGpuDisplay.cpp): true when it answered.
// OPD's static first link does not include BaldurGpuDisplay.cpp; the weak
// fallback keeps this hook linkable, and a strong definition still wins if the
// Y700 display bridge is linked later.
__attribute__((weak)) bool baldurGpuDisplayCall(const OSSymbol *, void *, void *, void *, void *, IOReturn *)
{
    return false;
}
// Sm8750PowerContract.h gpuDisplayScanout (BaldurGpuIdle.cpp).
IOReturn baldurGpuIdleDisplay(bool scanout);
IOReturn baldurGpuIdleVideo(bool powered);   // and gpuVideoPowered
IOReturn baldurGpuIdleCamera(bool powered);  // and gpuCameraPowered
IOReturn baldurGpuIdleMonitor(bool powered); // and gpuMonitorPowered
IOReturn baldurGpuIdleUsb(bool resting);     // and gpuUsbResting

IOReturn BaldurGpu::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                         void *param3, void *param4) {
    IOReturn result = kIOReturnUnsupported;
    if (baldurGpuDisplayCall(functionName, param1, param2, param3, param4, &result)) return result;
    if (functionName && functionName->isEqualTo("baldur-gpu-display-scanout")) return baldurGpuIdleDisplay(param1 != nullptr);
    if (functionName && functionName->isEqualTo("baldur-gpu-video-power")) return baldurGpuIdleVideo(param1 != nullptr);
    if (functionName && functionName->isEqualTo("baldur-gpu-camera-power")) return baldurGpuIdleCamera(param1 != nullptr);
    if (functionName && functionName->isEqualTo("baldur-gpu-monitor-power")) return baldurGpuIdleMonitor(param1 != nullptr);
    if (functionName && functionName->isEqualTo("baldur-gpu-usb-resting")) return baldurGpuIdleUsb(param1 != nullptr);
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}
#endif

void BaldurGpu::stop(IOService *provider) {
    close();
    IOService::stop(provider);
}

void BaldurGpu::free() {
    close();
    if (lock_) IOLockFree(lock_);
    IOService::free();
}

#ifndef ADRENO830_HOST_TEST
// OPD static boot hook. The final image calls this once from its boot probe
// when the Y700 boot profile names baldur-gpu-platform; the standard Y700
// firmware loader then matches the registered BaldurGpu service and delivers
// AdrenoFirmware through setProperties.  No user client or native accelerator
// is published here.
extern "C" void baldur_gpu_probe(void)
{
    unsigned level = 0;
    if (!PE_parse_boot_argn("baldur-gpu-platform", &level, sizeof level)) return;
    static uint32_t tried;
    if (__atomic_exchange_n(&tried, 1u, __ATOMIC_ACQ_REL)) return;
    IOService *provider = IOService::getPlatform();
    if (!provider) {
        IOLog("BaldurGpu: no platform root for the firmware service\n");
        return;
    }
    auto *service = new BaldurGpu;
    if (!service || !service->init()) {
        OSSafeReleaseNULL(service);
        return;
    }
    service->setName("BaldurGpu");
    if (!service->attach(provider)) {
        service->release();
        IOLog("BaldurGpu: firmware service did not attach\n");
        return;
    }
    if (!service->start(provider)) {
        service->detach(provider);
        service->release();
        IOLog("BaldurGpu: firmware service did not start\n");
        return;
    }
    service->release();
}
#endif
