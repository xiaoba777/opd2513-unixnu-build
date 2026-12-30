// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513) IOHIDDevice registration probe (macOS 27.3 26C5035r).
// Mirrors upstream UniXNU-sheng/package/HidInputProbe.cpp: attaches to IOHIDResource,
// loads IOHIDEventDriver, registers one combined keyboard+digitizer NativeHidInput by default,
// and runs digitizerPairGuard so WindowServer/AppleUserHIDEventDriver immediately see
// Built-In, DisplayIntegrated, PrimaryUsagePage=0x0d, PrimaryUsage=4, displayUUID, kUSBContainerID.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSKext.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <string.h>
#include "IcelandTouchPolicy.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_hid_static_init(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
extern "C" void iceland_mtp_static_init(void) __asm__("__GLOBAL__sub_I_IcelandMtpDevice.cpp");
extern "C" IOService *native_hid_input_allocate(void);
extern "C" IOService *native_hid_touch_allocate(void);
extern "C" IOService *iceland_mtp_allocate(void);
extern "C" bool iceland_mtp_active(void);
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

namespace {
IOHIDDevice *keyboardDevice = nullptr;

IOReturn submitPogo(OSObject *owner, void *data, void *, void *, void *) {
    auto *device = static_cast<IOHIDDevice *>(owner);
    if (device->isInactive()) return kIOReturnOffline;
    auto *buffer = IOBufferMemoryDescriptor::withBytes(data, static_cast<uint8_t *>(data)[0] == 2 ? 2 : 6, kIODirectionNone);
    if (!buffer) return kIOReturnNoMemory;
    const IOReturn result = device->handleReport(buffer, kIOHIDReportTypeInput, 0);
    buffer->release();
    return result;
}

IOReturn submitKeys(OSObject *owner, void *data, void *, void *, void *) {
    auto *device = static_cast<IOHIDDevice *>(owner);
    if (device->isInactive()) return kIOReturnOffline;
    uint8_t report[9] = {1};
    memcpy(report + 1, data, 8);
    IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
    if (!buffer) return kIOReturnNoMemory;
    const IOReturn result = device->handleReport(buffer, kIOHIDReportTypeInput, 0);
    buffer->release();
    return result;
}

// Keep the result alive after the iterator is released, including across
// DriverKit detach/reattach during wake. Caller releases the result.
static IORegistryEntry *copyEventDriver(IORegistryEntry *parent, unsigned depth) {
    if (!parent || !depth) return nullptr;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = it->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        if (entry->metaCast("IOHIDEventDriver") || entry->metaCast("IOHIDEventService")) {
            entry->retain();
            found = entry;
            break;
        }
        if ((found = copyEventDriver(entry, depth - 1))) break;
    }
    it->release();
    return found;
}

static bool sameProperty(IORegistryEntry *device, IORegistryEntry *driver, const char *key) {
    OSObject *expected = device->copyProperty(key);
    OSObject *actual = driver->copyProperty(key);
    const bool matches = expected && actual && expected->isEqualTo(actual);
    OSSafeReleaseNULL(actual);
    OSSafeReleaseNULL(expected);
    return matches;
}

static bool hasDigitizerPair(IORegistryEntry *device, IORegistryEntry *driver) {
    OSObject *pageVal = driver->copyProperty("PrimaryUsagePage");
    OSObject *usageVal = driver->copyProperty("PrimaryUsage");
    OSNumber *page = OSDynamicCast(OSNumber, pageVal);
    OSNumber *usage = OSDynamicCast(OSNumber, usageVal);
    bool ok = page && usage &&
              page->unsigned32BitValue() == 0x0du &&
              usage->unsigned32BitValue() == 4u &&
              driver->getProperty("Built-In") == kOSBooleanTrue &&
              driver->getProperty("DisplayIntegrated") == kOSBooleanTrue &&
              driver->getProperty("DigitizerCollectionDispatch") == kOSBooleanTrue &&
              sameProperty(device, driver, "displayUUID") &&
              (!device->getProperty("kUSBContainerID") || sameProperty(device, driver, "kUSBContainerID"));
    OSSafeReleaseNULL(usageVal);
    OSSafeReleaseNULL(pageVal);
    return ok;
}

static void copyProp(IORegistryEntry *src, IORegistryEntry *dst, const char *key) {
    if (!src || !dst) return;
    if (OSObject *v = src->copyProperty(key)) {
        dst->setProperty(key, v);
        v->release();
    }
}

static void publishDigitizer(IORegistryEntry *device, IORegistryEntry *driver) {
    driver->setProperty("Built-In", kOSBooleanTrue);
    driver->setProperty("DisplayIntegrated", kOSBooleanTrue);
    driver->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
    driver->setProperty("PrimaryUsagePage", (unsigned long long)0x0du, 32);
    driver->setProperty("PrimaryUsage", (unsigned long long)4u, 32);
    copyProp(device, driver, "displayUUID");
    copyProp(device, driver, "kUSBContainerID");
}

static bool repairDigitizerPair(IORegistryEntry *device, IORegistryEntry *driver) {
    if (device->getProperty("Built-In") != kOSBooleanTrue || !device->getProperty("displayUUID")) return false;
    bool repaired = !hasDigitizerPair(device, driver);
    if (repaired) publishDigitizer(device, driver);
    if (IORegistryEntry *iface = driver->copyParentEntry(gIOServicePlane)) {
        if (iface != device && !hasDigitizerPair(device, iface)) {
            publishDigitizer(device, iface);
            repaired = true;
        }
        iface->release();
    }
    return repaired;
}

static void digitizerPairGuard(void *context, wait_result_t) {
    IORegistryEntry *device = static_cast<IORegistryEntry *>(context);
    unsigned publishCount = 0u;
    unsigned elapsedMs = 0u;
    unsigned stableMs = 0u;
    bool wasPaired = false;
    for (;;) {
        bool paired = false;
        if (IORegistryEntry *driver = copyEventDriver(device, 4)) {
            if (repairDigitizerPair(device, driver)) {
                if (++publishCount <= 8u) {
                    const char *cls = driver->getMetaClass() ? driver->getMetaClass()->getClassName() : "?";
                    iceland_power_log("iceland-hid: digitizer pair+UUID published #%u at +%ums (%s)\n",
                                      publishCount, elapsedMs, cls);
                }
            } else paired = device->getProperty("displayUUID") != nullptr;
            driver->release();
        }
        // Also back off if DriverKit is unavailable for an extended period.
        if (paired != wasPaired) stableMs = 0u;
        wasPaired = paired;
        const unsigned step = iceland_touch::guardDelayMs(stableMs);
        IOSleep(step);
        if (stableMs < 60000u) stableMs += step;
        elapsedMs += step;
    }
}

static void startDigitizerGuard(IOService *device) {
    thread_t guard = nullptr;
    if (kernel_thread_start(digitizerPairGuard, device, &guard) == KERN_SUCCESS)
        thread_deallocate(guard);
}
}  // namespace

extern "C" {
int iceland_pogo_pointer(const uint8_t *report) {
    IOHIDDevice *device = __atomic_load_n(&keyboardDevice, __ATOMIC_ACQUIRE);
    IOWorkLoop *loop = device ? device->getWorkLoop() : nullptr;
    if (!loop) return kIOReturnNotReady;
    return loop->runAction(submitPogo, device, const_cast<uint8_t *>(report));
}

int iceland_pogo_consumer(uint8_t bits) {
    uint8_t report[2] = {2, bits};
    return iceland_pogo_pointer(report);
}

int iceland_pogo_report(const uint8_t *keys) {
    IOHIDDevice *device = __atomic_load_n(&keyboardDevice, __ATOMIC_ACQUIRE);
    IOWorkLoop *loop = device ? device->getWorkLoop() : nullptr;
    if (!loop) return kIOReturnNotReady;
    return loop->runAction(submitKeys, device, const_cast<uint8_t *>(keys));
}

volatile uint32_t native_hid_stage = 0;
volatile int native_hid_load_status = -1;
volatile int native_hid_input_meta_status = -1;
volatile uint32_t native_hid_input_events[8] = {};
volatile int native_hid_input_results[8] = {-1,-1,-1,-1,-1,-1,-1,-1};

bool native_hid_input_requested(void) { return false; }

void native_hid_live_checkpoint(IOService *device) {
    if (!device || device->getProperty("Built-In") != kOSBooleanTrue || !device->getProperty("displayUUID")) return;
    if (IORegistryEntry *driver = copyEventDriver(device, 4)) {
        repairDigitizerPair(device, driver);
        driver->release();
    }
}

void native_hid_input_observed(unsigned event, int result) {
    if (event < 8u) {
        native_hid_input_events[event] = native_hid_input_events[event] + 1;
        native_hid_input_results[event] = result;
    }
}
}

namespace {
void hidWorker(void *, wait_result_t) {
    IOSleep(1500);
    native_hid_stage = 1;
    native_hid_load_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    int drvRc = -1;
    int mtRc = -1, topRc = -1;
    if (native_hid_load_status == KERN_SUCCESS) {
        drvRc = (int)OSKext::loadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver",
                                                    true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
        mtRc = (int)OSKext::loadKextWithIdentifier("com.apple.driver.AppleMultitouchDriver",
                                                   true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
        topRc = (int)OSKext::loadKextWithIdentifier("com.apple.driver.AppleTopCaseHIDEventDriver",
                                                    true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    }
    iceland_power_log("iceland-hid: IOHIDFamily=0x%x IOHIDEventDriver=0x%x AppleMultitouch=0x%x TopCase=0x%x\n",
                      (unsigned)native_hid_load_status, (unsigned)drvRc, (unsigned)mtRc, (unsigned)topRc);
    if (native_hid_load_status != KERN_SUCCESS) {
        thread_terminate(current_thread());
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        iceland_power_log("iceland-hid: preModLoad failed\n");
        thread_terminate(current_thread());
        return;
    }
    native_hid_static_init();
    // Like NativeHidInput, IcelandMtpDevice is a late IOHIDDevice subclass:
    // its static initializer was removed from __mod_init_func and must run
    // here after IOHIDFamily is loaded so its meta class and vtable are ready.
    iceland_mtp_static_init();
    native_hid_input_meta_status = OSMetaClass::postModLoad(handle);
    if (native_hid_input_meta_status != 0) {
        iceland_power_log("iceland-hid: postModLoad failed status=0x%x\n", (unsigned)native_hid_input_meta_status);
        thread_terminate(current_thread());
        return;
    }

    OSDictionary *match = IOService::serviceMatching("IOHIDResource");
    IOService *resource = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(match);
    IOService *parent = resource ? resource : IOService::getResourceService();
    if (!parent) {
        iceland_power_log("iceland-hid: no IOHIDResource/ResourceService\n");
        OSSafeReleaseNULL(resource);
        thread_terminate(current_thread());
        return;
    }

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    unsigned split = 1, touchHid = 0;
#else
    unsigned split = 0, touchHid = 0;
#endif
    PE_parse_boot_argn("touch-split", &split, sizeof split);
    PE_parse_boot_argn("touch-hid", &touchHid, sizeof touchHid);
    const bool separateTouch = split == 1u && touchHid == 1u;
    // Start exactly one guard, even if DriverKit publishes displayUUID late.
    IOService *device = native_hid_input_allocate();
    bool started = false;
    if (device) {
        started = device->init() && device->attach(parent) && device->start(parent);
        if (started) {
            device->registerService();
            __atomic_store_n(&keyboardDevice, static_cast<IOHIDDevice *>(device), __ATOMIC_RELEASE);
            if (!separateTouch) startDigitizerGuard(device);
        } else {
            device->detach(parent);
            OSSafeReleaseNULL(device);
        }
    }
    iceland_power_log("iceland-hid: NativeHidInput(%s) started=%u parent=%s\n",
                      separateTouch ? "keyboard" : "combined", started ? 1u : 0u,
                      resource ? "IOHIDResource" : "IOResources");

    // The Apple HID bridge on 26C5035r can register successfully but
    // leave both surface bounds at zero. Do not suppress the wheel path
    // based on registration alone. Retain native MT for opt-in testing.
    unsigned useNative = 1;
    PE_parse_boot_argn("pogo-native-mt", &useNative, sizeof useNative);
    bool mtpStarted = false;
    if (started && useNative == 1u) {
        IOService *mtp = iceland_mtp_allocate();
        if (mtp) {
            mtpStarted = mtp->init() && mtp->attach(parent) && mtp->start(parent);
            if (mtpStarted) {
                mtp->registerService();
            } else {
                mtp->detach(parent);
                OSSafeReleaseNULL(mtp);
            }
        }
    }
    iceland_power_log("iceland-hid: IcelandMtpDevice(MTCompactV7 trackpad) started=%u active=%u\n",
                      mtpStarted ? 1u : 0u, iceland_mtp_active() ? 1u : 0u);

    if (started && separateTouch) {
        IOService *touch = native_hid_touch_allocate();
        bool tok = touch && touch->init() && touch->attach(parent) && touch->start(parent);
        if (tok) {
            touch->registerService();
            startDigitizerGuard(touch);
        }
        iceland_power_log("iceland-hid: NativeHidTouch(split) started=%u\n", tok ? 1u : 0u);
    }

    OSSafeReleaseNULL(resource);
    native_hid_stage = 2;
    thread_terminate(current_thread());
}
}  // namespace

extern "C" void iceland_hid_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-hid-input", &enabled, sizeof enabled) || enabled != 1u) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(hidWorker, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
}
