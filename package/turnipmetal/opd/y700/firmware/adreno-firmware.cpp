// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2513 A840 GPU firmware loader, adapted from the Y700 reference's
// userland/firmware-loader. It waits for the static BaldurGpu service and hands
// it the four OPD gen80200 images through the AdrenoFirmware property. The KMD
// checks the pinned lengths and SHA-256 digests in VendorFirmware.cpp before it
// retains the images.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>

#include "StockFirmware.h"

static_assert(kFirmwareGpuModel == 840, "OPD firmware loader is A840 only");
static constexpr char kFirmwareService[] = "BaldurGpu";

static int result = 1;
static int finished;

static int send_firmware(io_service_t gpu)
{
    constexpr unsigned count = sizeof(kFiles) / sizeof(*kFiles);
    static_assert(count == 4, "AdrenoFirmware dictionary ABI");
    CFMutableDictionaryRef files = CFDictionaryCreateMutable(kCFAllocatorDefault, count,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!files) return 1;
    for (const auto &spec : kFiles) {
        char path[160];
        int n = snprintf(path, sizeof(path), "/Library/Firmware/%s/%s", kFirmwareDirectory, spec.name);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            fprintf(stderr, "adreno-firmware: path too long for %s\n", spec.name);
            CFRelease(files);
            return 1;
        }
        FILE *fp = fopen(path, "rb");
        if (!fp) {
            perror(path);
            CFRelease(files);
            return 1;
        }
        long size = fseek(fp, 0, SEEK_END) == 0 ? ftell(fp) : -1;
        CFMutableDataRef data = NULL;
        if (size == (long)spec.length && size > 0 && fseek(fp, 0, SEEK_SET) == 0) {
            data = CFDataCreateMutable(kCFAllocatorDefault, (CFIndex)size);
        }
        if (!data) {
            fprintf(stderr, "adreno-firmware: %s has %ld bytes, expected %u\n",
                spec.name, size, spec.length);
            fclose(fp);
            CFRelease(files);
            return 1;
        }
        CFDataSetLength(data, (CFIndex)size);
        int complete = fread(CFDataGetMutableBytePtr(data), 1, (size_t)size, fp) == (size_t)size;
        fclose(fp);
        if (!complete) {
            fprintf(stderr, "adreno-firmware: could not read %s\n", path);
            CFRelease(data);
            CFRelease(files);
            return 1;
        }
        CFStringRef key = CFStringCreateWithCString(kCFAllocatorDefault, spec.name, kCFStringEncodingASCII);
        if (!key) {
            CFRelease(data);
            CFRelease(files);
            return 1;
        }
        CFDictionarySetValue(files, key, data);
        CFRelease(key);
        CFRelease(data);
    }
    kern_return_t kr = IORegistryEntrySetCFProperty(gpu, CFSTR("AdrenoFirmware"), files);
    CFRelease(files);
    fprintf(stderr, "adreno-firmware: AdrenoFirmware delivery returned 0x%x\n", kr);
    if (kr != KERN_SUCCESS && kr != kIOReturnExclusiveAccess) return 1;
    CFTypeRef stage = IORegistryEntryCreateCFProperty(gpu, CFSTR("BaldurGpuStage"), kCFAllocatorDefault, 0);
    if (stage && CFGetTypeID(stage) == CFStringGetTypeID()) {
        char text[80];
        if (CFStringGetCString((CFStringRef)stage, text, sizeof(text), kCFStringEncodingUTF8)) {
            fprintf(stderr, "adreno-firmware: BaldurGpuStage=%s\n", text);
        }
    } else {
        fprintf(stderr, "adreno-firmware: BaldurGpuStage unavailable\n");
    }
    if (stage) CFRelease(stage);
    return 0;
}

static void matched(void *context, io_iterator_t iterator)
{
    (void)context;
    io_service_t gpu;
    while ((gpu = IOIteratorNext(iterator))) {
        if (!finished) {
            result = send_firmware(gpu);
            finished = 1;
        }
        IOObjectRelease(gpu);
    }
    if (finished) CFRunLoopStop(CFRunLoopGetCurrent());
}

int main(void)
{
    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    if (!port) return 1;
    CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);
    io_iterator_t iterator = 0;
    kern_return_t kr = IOServiceAddMatchingNotification(port, kIOFirstMatchNotification,
        IOServiceMatching(kFirmwareService), matched, NULL, &iterator);
    if (kr == KERN_SUCCESS) {
        matched(NULL, iterator);
        if (!finished) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 30.0, false);
            if (!finished) fprintf(stderr, "adreno-firmware: %s not found within 30 seconds\n", kFirmwareService);
        }
        IOObjectRelease(iterator);
    } else {
        fprintf(stderr, "adreno-firmware: could not match %s (0x%x)\n", kFirmwareService, kr);
    }
    IONotificationPortDestroy(port);
    return result;
}
