// SPDX-License-Identifier: BSD-2-Clause-Patent
// TurnipMetal's IOAccelerator service. IOGraphicsFamily's IOAccelerator is not linked at
// compile time: its metaclass is looked up (and its kext loaded if needed) once, then this
// class registers itself as AGXAccelerator so Metal discovery and the platform's sandbox
// profiles find the same service class the native A840 driver used.
#include "A840TurnipAccelerator.h"
#include "GpuUserClient.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>

extern "C" void opd2513_log_putc(char c) __attribute__((weak_import));

namespace {

void turnipRawLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void turnipRawLog(const char *fmt, ...)
{
    if (!opd2513_log_putc)
        return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    for (int i = 0; i < n && buf[i]; ++i)
        opd2513_log_putc(buf[i]);
}

constexpr char kOsClassName[] = "AGXAccelerator";
constexpr char kBaseClassName[] = "IOAccelerator";
constexpr char kGraphicsFamilyKext[] = "com.apple.iokit.IOGraphicsFamily";
constexpr char kMetalPluginName[] = "TurnipMetal";
constexpr char kMetalPluginClass[] = "TurnipMetalDevice";
constexpr char kGlBundleName[] = "AppleMetalOpenGLRenderer";
constexpr uint32_t kGpuCoreCount = 6u;
constexpr uint32_t kQualcommVendorId = 0x5143u;
constexpr uint32_t kAcceleratorWaitMs = 3150;

int gPublishState;   /* 0 idle, 1 in progress, 2 published */
char gSandboxClients[768] =
    "WindowServer,loginwindow,Dock,Finder,SystemUIServer,iconservicesagent,"
    "ControlCenter,NotificationCenter,CoreServicesUIAgent,Spotlight,MTLCompilerService,"
    "WallpaperAgent,WallpaperImageEx,com.apple.WebKit";

const OSMetaClass *waitForAcceleratorBase()
{
    const OSSymbol *name = OSSymbol::withCString(kBaseClassName);
    if (!name)
        return nullptr;
    const OSMetaClass *base = OSMetaClass::getMetaClassWithName(name);
    if (!base) {
        const OSReturn load = OSKextLoadKextWithIdentifier(kGraphicsFamilyKext);
        base = OSMetaClass::getMetaClassWithName(name);
        uint32_t waited = 0;
        for (uint32_t gap = 50; !base && waited < kAcceleratorWaitMs; gap *= 2) {
            if (gap > kAcceleratorWaitMs - waited)
                gap = kAcceleratorWaitMs - waited;
            IOSleep(gap);
            waited += gap;
            base = OSMetaClass::getMetaClassWithName(name);
        }
        if (!base) {
            IOLog("turnipmetal: IOAccelerator not present after %u ms (kext load 0x%x)\n", waited,
                  unsigned(load));
            turnipRawLog("[turnipmetal] IOAccelerator missing after %u ms (load 0x%x)\n", waited,
                         unsigned(load));
        }
    }
    OSSafeReleaseNULL(name);
    return base;
}

} // namespace

class A840TurnipAccelerator final : public IOService {
public:
    class MetaClass final : public OSMetaClass {
    public:
        explicit MetaClass(const OSMetaClass *base);
        OSObject *alloc() const APPLE_KEXT_OVERRIDE;
    };
    static MetaClass *gMeta;

    A840TurnipAccelerator();
    const OSMetaClass *getMetaClass() const APPLE_KEXT_OVERRIDE;
    using IOService::newUserClient;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE;

protected:
    virtual ~A840TurnipAccelerator() APPLE_KEXT_OVERRIDE;
    _OS_ADD_OPERATOR_PROTO
};

static_assert(sizeof(A840TurnipAccelerator) == sizeof(IOService), "IOAccelerator has no extra data");

A840TurnipAccelerator::MetaClass *A840TurnipAccelerator::gMeta;

alignas(alignof(A840TurnipAccelerator::MetaClass))
static uint8_t gMetaStorage[sizeof(A840TurnipAccelerator::MetaClass)];

A840TurnipAccelerator::MetaClass::MetaClass(const OSMetaClass *base)
    : OSMetaClass(kOsClassName, base, sizeof(A840TurnipAccelerator))
{
}

OSObject *A840TurnipAccelerator::MetaClass::alloc() const
{
    return new A840TurnipAccelerator;
}

A840TurnipAccelerator::A840TurnipAccelerator() : IOService(gMeta)
{
    gMeta->instanceConstructed();
}

A840TurnipAccelerator::~A840TurnipAccelerator() {}

const OSMetaClass *A840TurnipAccelerator::getMetaClass() const
{
    return gMeta;
}

OSDefineOperatorMethods(A840TurnipAccelerator)

IOReturn A840TurnipAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                               OSDictionary *properties, IOUserClient **handler)
{
    static uint32_t gUcLogged = 0;
    const IOReturn rc = GpuNewUserClient(this, owningTask, securityID, type, properties, handler);
    const uint32_t idx = __atomic_fetch_add(&gUcLogged, 1u, __ATOMIC_RELAXED);
    if (idx < 32) {
        turnipRawLog("[turnipmetal] uc#%u type=%u rc=0x%x\n", idx, unsigned(type), unsigned(rc));
    }
    return rc;
}

namespace a840 {

bool A840TurnipAcceleratorPublished()
{
    return __atomic_load_n(&gPublishState, __ATOMIC_ACQUIRE) == 2;
}

IOReturn A840TurnipAcceleratorPublish(GpuDevice *device, const GpuDeviceConfig &config)
{
    if (!device)
        return kIOReturnBadArgument;
    int expected = 0;
    if (!__atomic_compare_exchange_n(&gPublishState, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == 2 ? kIOReturnSuccess : kIOReturnBusy;

    IOReturn result = kIOReturnSuccess;
    A840TurnipAccelerator *accelerator = nullptr;
    IOService *parent = nullptr;
    bool attached = false;

    do {
        if (!A840TurnipAccelerator::gMeta) {
            const OSMetaClass *base = waitForAcceleratorBase();
            if (!base) {
                result = kIOReturnNotReady;
                break;
            }
            if (base->getSuperClass() != IOService::metaClass ||
                base->getClassSize() != sizeof(A840TurnipAccelerator)) {
                IOLog("turnipmetal: unexpected IOAccelerator layout (size %u, base size %u)\n",
                      unsigned(sizeof(A840TurnipAccelerator)), unsigned(base->getClassSize()));
                turnipRawLog("[turnipmetal] bad IOAccelerator layout size=%u base=%u\n",
                             unsigned(sizeof(A840TurnipAccelerator)), unsigned(base->getClassSize()));
                result = kIOReturnUnsupported;
                break;
            }
            const OSSymbol *existingName = OSSymbol::withCString(kOsClassName);
            if (!existingName) {
                result = kIOReturnNoMemory;
                break;
            }
            const bool taken = OSMetaClass::getMetaClassWithName(existingName) != nullptr;
            OSSafeReleaseNULL(existingName);
            if (taken) {
                IOLog("turnipmetal: class %s already exists\n", kOsClassName);
                turnipRawLog("[turnipmetal] class %s already exists\n", kOsClassName);
                result = kIOReturnBusy;
                break;
            }
            void *handle = OSMetaClass::preModLoad(kOSKextKernelIdentifier);
            if (!handle) {
                result = kIOReturnNoResources;
                break;
            }
            auto *meta = ::new (gMetaStorage) A840TurnipAccelerator::MetaClass(base);
            const OSReturn loaded = OSMetaClass::postModLoad(handle);
            if (loaded != kOSReturnSuccess) {
                IOLog("turnipmetal: %s postModLoad failed 0x%x\n", kOsClassName, unsigned(loaded));
                turnipRawLog("[turnipmetal] %s postModLoad failed 0x%x\n", kOsClassName, unsigned(loaded));
                result = kIOReturnError;
                break;
            }
            A840TurnipAccelerator::gMeta = meta;
        }

        accelerator = new A840TurnipAccelerator;
        if (!accelerator) {
            result = kIOReturnNoMemory;
            break;
        }
        if (!accelerator->init()) {
            result = kIOReturnError;
            break;
        }
        if (!accelerator->setProperty("MetalPluginName", kMetalPluginName) ||
            !accelerator->setProperty("MetalPluginClassName", kMetalPluginClass) ||
            !accelerator->setProperty("IOGLBundleName", kGlBundleName) ||
            !accelerator->setProperty("IOMatchCategory", kBaseClassName) ||
            !accelerator->setProperty("IOClass", kOsClassName)) {
            result = kIOReturnNoMemory;
            break;
        }
        (void)accelerator->setProperty("gpu-core-count", uint64_t(kGpuCoreCount), 32);
        const uint32_t vendor = kQualcommVendorId;
        if (OSData *data = OSData::withBytes(&vendor, sizeof vendor)) {
            (void)accelerator->setProperty("vendor-id", data);
            data->release();
        }
        const uint32_t deviceId = config.info.chip_id;
        if (OSData *data = OSData::withBytes(&deviceId, sizeof deviceId)) {
            (void)accelerator->setProperty("device-id", data);
            data->release();
        }
        if (!PE_parse_boot_argn("turnipmetal-clients", gSandboxClients, sizeof gSandboxClients))
            (void)PE_parse_boot_argn("iceland-gpu-clients", gSandboxClients, sizeof gSandboxClients);
        (void)accelerator->setProperty("NativeSandboxGrantProcess", gSandboxClients);

        parent = static_cast<IOService *>(IOService::getPlatform());
        if (!parent)
            parent = IOService::getResourceService();
        if (!parent || !accelerator->attach(parent)) {
            IOLog("turnipmetal: no accelerator parent or attach failed\n");
            turnipRawLog("[turnipmetal] no accelerator parent or attach failed\n");
            result = kIOReturnNotAttached;
            break;
        }
        attached = true;
        result = GpuStart(device, accelerator, config);
        if (result) {
            IOLog("turnipmetal: GpuStart failed 0x%x\n", unsigned(result));
            turnipRawLog("[turnipmetal] GpuStart failed 0x%x\n", unsigned(result));
            break;
        }
        accelerator->registerService();
        __atomic_store_n(&gPublishState, 2, __ATOMIC_RELEASE);
        IOLog("turnipmetal: %s registered (IOAccelerator, MetalPluginName=%s, chip_id=0x%08x)\n",
              kOsClassName, kMetalPluginName, config.info.chip_id);
        turnipRawLog("[turnipmetal] %s registered (MetalPluginName=%s chip=0x%08x)\n",
                     kOsClassName, kMetalPluginName, config.info.chip_id);
        return kIOReturnSuccess;
    } while (false);

    if (attached && parent)
        accelerator->detach(parent);
    if (accelerator)
        accelerator->release();
    __atomic_store_n(&gPublishState, 0, __ATOMIC_RELEASE);
    return result;
}

} // namespace a840
