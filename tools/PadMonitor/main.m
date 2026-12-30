// SPDX-License-Identifier: BSD-2-Clause-Patent
// 一加平板3Pro控制台 — Modern Liquid-Glass Hardware Telemetry, Fast-Charge, UFS 4.0 Storage & 6-Speaker Pro Acoustic Studio
#import <Cocoa/Cocoa.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDManager.h>
#import <IOKit/hidsystem/IOHIDLib.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreAudio/CoreAudio.h>
#import <QuartzCore/QuartzCore.h>
#import <dlfcn.h>
#import <mach/mach.h>
#import <mach/processor_info.h>
#import <mach/mach_host.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <arpa/inet.h>
#include <math.h>
#include <unistd.h>
#include "../PadAudio/PadAudioConfig.h"
#include "PadDisplayPolicy.h"

#define PAD_AUDIO_PROP_STATUS ((uint32_t)'PAST')

// ============================================================================
// Display Clamshell Helpers (SkyLight / CoreGraphics)
// ============================================================================
typedef CGError (*ConfigureDisplayEnabledFn)(CGDisplayConfigRef config, CGDirectDisplayID display, bool enabled);

// The CG callback can arrive off the main thread. Only the latest completed
// configuration may enable another transaction, after the burst has settled.
static uint64_t displayChangeGeneration;
static uint64_t settledDisplayGeneration; // main thread only
static BOOL displayChangePending(void) {
    return settledDisplayGeneration != __atomic_load_n(&displayChangeGeneration, __ATOMIC_ACQUIRE);
}

static ConfigureDisplayEnabledFn resolveConfigureDisplayEnabled(void) {
    static ConfigureDisplayEnabledFn fn = NULL;
    static BOOL tried = NO;
    if (!tried) {
        tried = YES;
        fn = (ConfigureDisplayEnabledFn)dlsym(RTLD_DEFAULT, "CGSConfigureDisplayEnabled");
        if (!fn) {
            void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
            if (sl) {
                fn = (ConfigureDisplayEnabledFn)dlsym(sl, "SLSConfigureDisplayEnabled");
                if (!fn) fn = (ConfigureDisplayEnabledFn)dlsym(sl, "CGSConfigureDisplayEnabled");
            }
        }
    }
    return fn;
}

static BOOL displayIsActuallyActive(CGDirectDisplayID did) {
    return (did != 0 && CGDisplayIsOnline(did) == 1 && CGDisplayIsActive(did) == 1 && CGDisplayPixelsWide(did) > 0);
}

static BOOL windowNeedsUpdates(NSWindow *window) {
    return window.isVisible && !window.isMiniaturized &&
           (window.occlusionState & NSWindowOcclusionStateVisible) != 0;
}

static BOOL isBuiltinDisplayID(CGDirectDisplayID did) {
    if (did == 0) return NO;
    if (CGDisplayIsBuiltin(did) == 1) return YES;
    if (CGDisplayVendorNumber(did) == 0x55d8u) return YES;
    for (NSScreen *sc in [NSScreen screens]) {
        if ((CGDirectDisplayID)[sc.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == did) {
            NSString *name = sc.localizedName ?: @"";
            if ([name containsString:@"内建"] || [name localizedCaseInsensitiveContainsString:@"Built-in"] ||
                [name localizedCaseInsensitiveContainsString:@"UniXNU"]) return YES;
        }
    }
    return NO;
}

static NSString *screenNameForDisplayID(CGDirectDisplayID did) {
    for (NSScreen *sc in [NSScreen screens]) {
        if ((CGDirectDisplayID)[sc.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == did) return sc.localizedName ?: @"";
    }
    return @"";
}

static BOOL isRealExternalDisplayID(CGDirectDisplayID did, CGDirectDisplayID builtinID) {
    if (!displayIsActuallyActive(did) || did == builtinID || isBuiltinDisplayID(did)) return NO;
    uint32_t vendor = CGDisplayVendorNumber(did), model = CGDisplayModelNumber(did);
    if (vendor == 0x756e6b6eu || model == 0x756e6b6eu || vendor == 0x0610u || vendor == 0x55d8u || vendor == 0xffffffffu) return NO;
    NSString *name = screenNameForDisplayID(did);
    if (name.length == 0 || [name isEqualToString:@"Display"] || [name isEqualToString:@"显示器"] ||
        [name localizedCaseInsensitiveContainsString:@"Virtual"] || [name containsString:@"虚拟"]) return NO;
    return YES;
}

// ============================================================================
// Telemetry Data Readers (SM8850P + SuperVOOC + APFS + UFS 4.0)
// ============================================================================
typedef struct {
    BOOL valid;
    int soc, rawCap, maxCap, designCap, cycleCount, voltageMv;
    long long amperageMa;
    double tempC;
    BOOL externalConnected, isCharging, fullyCharged;
    int adapterWatts, adapterVoltageMv, adapterCurrentMa;
    int svoocMode, svoocStage, svoocWatts, svoocVbusMv, svoocVacMv, svoocVbatMv, svoocIbusMa;
    int svoocAdapterId, svoocMasterId, svoocSlaveId;
    int soccpUsbType, soccpOplusChgType, soccpPdActive, soccpIsPdSvooc;
    NSString *health;

    BOOL hasHwTelemetry;
    uint32_t cpuMMHz, cpuMMaxMHz, cpuMUtilPct; double cpuMTempC; BOOL cpuMTempValid;
    uint32_t cpuPMHz, cpuPMaxMHz, cpuPUtilPct; double cpuPTempC; BOOL cpuPTempValid;
    uint32_t gpuMHz, gpuMaxMHz, gpuCapMHz, gpuPanelHz, gpuBusyPct, gpuPerfLevel, gpuBwLevel; double gpuTempC; BOOL gpuTempValid;
    uint32_t gpuCapReason, gpuThermalSeconds;
    BOOL hasVpuTelemetry;
    uint32_t vpuReady, vpuActive, vpuMHz, vpuSessions, vpuFrames, vpuSuspends, vpuResolution, vpuErrors;
    BOOL hasThermalUnlock;
    BOOL thermalUnlock;
    BOOL hasPerfMode;
    uint32_t perfMode;
    BOOL hasPsciTelemetry;
    uint32_t psciIdleTotal, psciIdleFails, sleepPsciEntries, sleepPsciDepth;
} BattTelemetry;

static NSString *gpuCapReason(const BattTelemetry *t) {
    switch (t->gpuCapReason) {
        case 1: return @"省电模式";
        case 2: return @"均衡模式";
        case 3: return @"GPU 温控";
        case 4: return @"CPU 温控";
        case 5: return @"电池温控";
        case 6: return @"等待恢复";
        default: return t->gpuCapMHz < t->gpuMaxMHz ? @"已限频" : @"正常";
    }
}

static NSString *gpuCapDetail(const BattTelemetry *t) {
    if (!t->gpuCapMHz) return @"";
    NSString *duration = t->gpuCapReason >= 3 ?
        [NSString stringWithFormat:@" · 已持续 %u 秒", t->gpuThermalSeconds] : @"";
    return [NSString stringWithFormat:@"调频上限 %u MHz · 内屏 %u Hz · %@%@",
            t->gpuCapMHz, t->gpuPanelHz, gpuCapReason(t), duration];
}

static long long dictSignedInt(NSDictionary *d, NSString *k, long long def) { id v = d[k]; return [v isKindOfClass:[NSNumber class]] ? [v longLongValue] : def; }
static int32_t dictSignedInt32(NSDictionary *d, NSString *k, int32_t def) { id v = d[k]; return [v isKindOfClass:[NSNumber class]] ? (int32_t)[v unsignedIntValue] : def; }
static uint32_t dictUInt32(NSDictionary *d, NSString *k, uint32_t def) { id v = d[k]; return [v isKindOfClass:[NSNumber class]] ? [v unsignedIntValue] : def; }
static BOOL dictBool(NSDictionary *d, NSString *k) { id v = d[k]; return [v isKindOfClass:[NSNumber class]] ? [v boolValue] : NO; }

static BattTelemetry readBatteryTelemetry(void) {
    BattTelemetry t = {0}; t.health = @"良好";
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMPowerSource"));
    if (!svc) svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    if (!svc) return t;
    CFMutableDictionaryRef cfProps = NULL;
    if (IORegistryEntryCreateCFProperties(svc, &cfProps, kCFAllocatorDefault, 0) == KERN_SUCCESS && cfProps) {
        NSDictionary *p = (__bridge_transfer NSDictionary *)cfProps;
        // A partially republished power source after wake is not an unplug.
        t.valid = [p[@"ExternalConnected"] isKindOfClass:[NSNumber class]] &&
                  [p[@"CurrentCapacity"] isKindOfClass:[NSNumber class]];
        t.soc = (int)dictSignedInt(p, @"CurrentCapacity", 0);
        t.rawCap = (int)dictSignedInt(p, @"AppleRawCurrentCapacity", 0);
        t.maxCap = (int)dictSignedInt(p, @"AppleRawMaxCapacity", 12140);
        t.designCap = (int)dictSignedInt(p, @"DesignCapacity", 12140);
        t.cycleCount = (int)dictSignedInt(p, @"CycleCount", 0);
        t.voltageMv = (int)dictSignedInt(p, @"Voltage", 0);
        t.amperageMa = dictSignedInt(p, @"InstantAmperage", dictSignedInt(p, @"Amperage", 0));
        t.tempC = (double)dictSignedInt(p, @"Temperature", 0) / 100.0;
        t.externalConnected = dictBool(p, @"ExternalConnected");
        t.isCharging = dictBool(p, @"IsCharging");
        t.fullyCharged = dictBool(p, @"FullyCharged");
        NSDictionary *ad = p[@"AdapterDetails"];
        if ([ad isKindOfClass:[NSDictionary class]]) {
            t.adapterWatts = (int)dictSignedInt(ad, @"Watts", 0);
            t.adapterVoltageMv = (int)dictSignedInt(ad, @"AdapterVoltage", 0);
            t.adapterCurrentMa = (int)dictSignedInt(ad, @"Current", 0);
        }
        t.svoocMode = (int)dictSignedInt(p, @"SuperVOOCMode", 0);
        t.svoocStage = (int)dictSignedInt(p, @"SuperVOOCStage", 0);
        t.svoocWatts = (int)dictSignedInt(p, @"SuperVOOCWatts", 0);
        t.svoocVbusMv = (int)dictSignedInt(p, @"SuperVOOCVbusMv", 0);
        t.svoocVacMv = (int)dictSignedInt(p, @"SuperVOOCVacMv", 0);
        t.svoocVbatMv = (int)dictSignedInt(p, @"SuperVOOCVbatMv", 0);
        t.svoocIbusMa = (int)dictSignedInt(p, @"SuperVOOCIbusMa", 0);
        t.svoocMasterId = (int)dictSignedInt(p, @"SuperVOOCMasterId", 0);
        t.svoocSlaveId = (int)dictSignedInt(p, @"SuperVOOCSlaveId", 0);
        t.soccpUsbType = (int)dictSignedInt(p, @"SoccpUsbType", 0);
        t.soccpPdActive = (int)dictSignedInt(p, @"SoccpPdActive", 0);
        t.soccpIsPdSvooc = (int)dictSignedInt(p, @"SoccpIsPdSvooc", 0);
        if ([p[@"BatteryHealth"] isKindOfClass:[NSString class]]) t.health = p[@"BatteryHealth"];
        if (p[@"CpuMMHz"] != nil || p[@"GpuMHz"] != nil) {
            t.hasHwTelemetry = YES;
            t.cpuMMHz = dictUInt32(p, @"CpuMMHz", 0); t.cpuMMaxMHz = dictUInt32(p, @"CpuMMaxMHz", 3630); t.cpuMUtilPct = dictUInt32(p, @"CpuMUtilPct", 0);
            int32_t cm = dictSignedInt32(p, @"CpuMTempDeciC", -1000); if (cm > -500 && cm < 1500) { t.cpuMTempValid = YES; t.cpuMTempC = cm / 10.0; }
            t.cpuPMHz = dictUInt32(p, @"CpuPMHz", 0); t.cpuPMaxMHz = dictUInt32(p, @"CpuPMaxMHz", 4230); t.cpuPUtilPct = dictUInt32(p, @"CpuPUtilPct", 0);
            int32_t cp = dictSignedInt32(p, @"CpuPTempDeciC", -1000); if (cp > -500 && cp < 1500) { t.cpuPTempValid = YES; t.cpuPTempC = cp / 10.0; }
            t.gpuCapReason = dictUInt32(p, @"GpuCapReason", 0);
            t.gpuThermalSeconds = dictUInt32(p, @"GpuThermalSeconds", 0);
            t.gpuCapMHz = dictUInt32(p, @"GpuCapMHz", 0);
            t.gpuPanelHz = dictUInt32(p, @"GpuPanelHz", 0);
            t.gpuMHz = dictUInt32(p, @"GpuMHz", 0); t.gpuMaxMHz = dictUInt32(p, @"GpuMaxMHz", 1200); t.gpuBusyPct = dictUInt32(p, @"GpuBusyPct", 0);
            int32_t gd = dictSignedInt32(p, @"GpuTempDeciC", -1000); if (gd > -500 && gd < 1500) { t.gpuTempValid = YES; t.gpuTempC = gd / 10.0; }
            t.gpuPerfLevel = dictUInt32(p, @"GpuPerfLevel", 0); t.gpuBwLevel = dictUInt32(p, @"GpuBwLevel", 0);
        }
        if (p[@"VpuReady"] != nil) {
            t.hasVpuTelemetry = YES;
            t.vpuReady      = dictUInt32(p, @"VpuReady", 0);
            t.vpuActive     = dictUInt32(p, @"VpuActive", 0);
            t.vpuMHz        = dictUInt32(p, @"VpuMHz", 0);
            t.vpuSessions   = dictUInt32(p, @"VpuSessions", 0);
            t.vpuFrames     = dictUInt32(p, @"VpuFrames", 0);
            t.vpuSuspends   = dictUInt32(p, @"VpuSuspends", 0);
            t.vpuResolution = dictUInt32(p, @"VpuResolution", 0);
            t.vpuErrors     = dictUInt32(p, @"VpuErrors", 0);
        }
        if (p[@"ThermalUnlock"] != nil) {
            t.hasThermalUnlock = YES;
            t.thermalUnlock = (dictUInt32(p, @"ThermalUnlock", 0) != 0);
        }
        if (p[@"PerfMode"] != nil) {
            t.hasPerfMode = YES;
            t.perfMode = dictUInt32(p, @"PerfMode", 1);
            if (t.perfMode > 3u) t.perfMode = 3u;
        }
        if (p[@"PsciIdleTotal"] != nil || p[@"SleepPsciEntries"] != nil) {
            t.hasPsciTelemetry = YES;
            t.psciIdleTotal    = dictUInt32(p, @"PsciIdleTotal", 0);
            t.psciIdleFails    = dictUInt32(p, @"PsciIdleFails", 0);
            t.sleepPsciEntries = dictUInt32(p, @"SleepPsciEntries", 0);
            t.sleepPsciDepth   = dictUInt32(p, @"SleepPsciDepth", 0);
        }
    }
    IOObjectRelease(svc);
    return t;
}

static BOOL writeThermalUnlock(BOOL unlock) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleARMBacklight"));
    if (!svc) return NO;
    NSDictionary *d = @{ @"thermal-unlock": @(unlock ? 1 : 0) };
    kern_return_t kr = IORegistryEntrySetCFProperties(svc, (__bridge CFDictionaryRef)d);
    IOObjectRelease(svc);
    return (kr == KERN_SUCCESS);
}

static BOOL writePerfMode(uint32_t mode) {
    if (mode > 3u) mode = 3u;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleARMBacklight"));
    if (!svc) return NO;
    NSDictionary *d = @{ @"perf-mode": @(mode) };
    kern_return_t kr = IORegistryEntrySetCFProperties(svc, (__bridge CFDictionaryRef)d);
    IOObjectRelease(svc);
    return (kr == KERN_SUCCESS);
}

static BOOL readBacklightBrightness(int32_t *curOut, int32_t *minOut, int32_t *maxOut) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleARMBacklight"));
    if (!svc) return NO;
    BOOL ok = NO;
    CFTypeRef params = IORegistryEntryCreateCFProperty(svc, CFSTR("IODisplayParameters"), kCFAllocatorDefault, 0);
    if (params && CFGetTypeID(params) == CFDictionaryGetTypeID()) {
        NSDictionary *d = (__bridge NSDictionary *)params;
        NSDictionary *b = d[@"brightness"];
        if ([b isKindOfClass:[NSDictionary class]]) {
            if (minOut) *minOut = (int32_t)dictSignedInt(b, @"min", 0);
            if (maxOut) *maxOut = (int32_t)dictSignedInt(b, @"max", 3542);
            if (curOut) *curOut = (int32_t)dictSignedInt(b, @"value", 0);
            ok = YES;
        }
    }
    if (params) CFRelease(params);
    IOObjectRelease(svc);
    return ok;
}

static BOOL writeBacklightPercent(double pct) {
    int32_t cur = 0, minV = 0, maxV = 3542;
    if (!readBacklightBrightness(&cur, &minV, &maxV) || maxV <= minV) return NO;
    double clamped = fmax(2.0, fmin(100.0, pct));
    int32_t goal = minV + (int32_t)llround(((double)(maxV - minV) * clamped) / 100.0);
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleARMBacklight"));
    if (!svc) return NO;
    NSDictionary *d = @{ @"brightness": @(goal) };
    kern_return_t kr = IORegistryEntrySetCFProperties(svc, (__bridge CFDictionaryRef)d);
    IOObjectRelease(svc);
    return (kr == KERN_SUCCESS);
}

// Do not read or reconfigure the external monitor when the lid is closed.
static CGDirectDisplayID builtinPanelID(void) {
    CGDirectDisplayID did = 0;
    CGDirectDisplayID list[8]; uint32_t count = 0;
    if (CGGetOnlineDisplayList(8, list, &count) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; i++) {
            if (isBuiltinDisplayID(list[i])) { did = list[i]; break; }
        }
    }
    return did;
}

static uint32_t readLiveRefreshRateHz(void) {
    CGDirectDisplayID did = builtinPanelID();
    if (did) {
        CGDisplayModeRef cur = CGDisplayCopyDisplayMode(did);
        if (cur) {
            double rr = CGDisplayModeGetRefreshRate(cur);
            CGDisplayModeRelease(cur);
            uint32_t cghz = (uint32_t)llround(rr);
            if (cghz == 60u || cghz == 90u || cghz == 120u || cghz == 144u) return cghz;
        }
    }
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleARMBacklight"));
    if (!svc) return 0u;
    CFTypeRef val = IORegistryEntryCreateCFProperty(svc, CFSTR("dpu-dfps-res"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    uint32_t hz = 0u;
    if (val && CFGetTypeID(val) == CFStringGetTypeID()) {
        const char *s = [(__bridge NSString *)val UTF8String];
        if (s && strncmp(s, "c=", 2) == 0) hz = (uint32_t)atoi(s + 2);
    }
    if (val) CFRelease(val);
    return (hz == 60u || hz == 90u || hz == 120u || hz == 144u) ? hz : 0u;
}

static NSInteger hzToSelectorIndex(uint32_t hz) {
    return (hz == 60u) ? 0 : (hz == 90u ? 1 : (hz == 120u ? 2 : 3));
}

static BOOL writeRefreshRateHz(uint32_t hz) {
    if (hz != 60u && hz != 90u && hz != 120u && hz != 144u) return NO;
    // Prefer native CoreGraphics mode switch so WindowServer, CVDisplayLink,
    // IOMFBDisplayRefresh, and DPU DFPS (via setDigitalOutMode) stay in lockstep.
    CGDirectDisplayID did = builtinPanelID();
    if (!did || displayChangePending() || !displayIsActuallyActive(did) || CGDisplayIsAsleep(did)) return NO;
    BOOL cgApplied = NO;
    if (did) {
        NSDictionary *opts = @{ (__bridge id)kCGDisplayShowDuplicateLowResolutionModes: @YES };
        CFArrayRef modes = CGDisplayCopyAllDisplayModes(did, (__bridge CFDictionaryRef)opts);
        if (modes) {
            CGDisplayModeRef pick = NULL;
            CFIndex n = CFArrayGetCount(modes);
            // Always prefer HiDPI 2x (1696x1200 logical / 3392x2400 pixels) so switching Hz never
            // drops the desktop to tiny 1x 3392x2400.
            for (CFIndex i = 0; i < n; i++) {
                CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
                if (fabs(CGDisplayModeGetRefreshRate(m) - (double)hz) >= 0.5) continue;
                size_t mpw = CGDisplayModeGetPixelWidth(m), mph = CGDisplayModeGetPixelHeight(m);
                size_t mlw = CGDisplayModeGetWidth(m), mlh = CGDisplayModeGetHeight(m);
                if (mpw == 3392 && mph == 2400 && mlw == 1696 && mlh == 1200) {
                    pick = m;
                    break;
                }
            }
            if (!pick) {
                for (CFIndex i = 0; i < n; i++) {
                    CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
                    if (fabs(CGDisplayModeGetRefreshRate(m) - (double)hz) >= 0.5) continue;
                    size_t mpw = CGDisplayModeGetPixelWidth(m), mph = CGDisplayModeGetPixelHeight(m);
                    if (mpw == 3392 && mph == 2400) { pick = m; break; }
                }
            }
            if (pick) {
                CGDisplayConfigRef cfg = NULL;
                if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
                    CGError err = CGConfigureDisplayWithDisplayMode(cfg, did, pick, NULL);
                    if (err == kCGErrorSuccess) {
                        cgApplied = (CGCompleteDisplayConfiguration(cfg, kCGConfigurePermanently) == kCGErrorSuccess);
                    } else {
                        CGCancelDisplayConfiguration(cfg);
                    }
                }
            }
            CFRelease(modes);
        }
    }
    // Only poke dpu-dfps-set if hardware DFPS doesn't already match (prevents double TDDI reload).
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleARMBacklight"));
    if (!svc) return cgApplied;
    uint32_t hwHz = 0u;
    CFTypeRef val = IORegistryEntryCreateCFProperty(svc, CFSTR("dpu-dfps-res"), kCFAllocatorDefault, 0);
    if (val && CFGetTypeID(val) == CFStringGetTypeID()) {
        const char *s = [(__bridge NSString *)val UTF8String];
        if (s && strncmp(s, "c=", 2) == 0) hwHz = (uint32_t)atoi(s + 2);
    }
    if (val) CFRelease(val);
    if (cgApplied && hwHz == hz) {
        IOObjectRelease(svc);
        return YES;
    }
    NSDictionary *d = @{ @"dpu-dfps-set": @(hz) };
    kern_return_t kr = IORegistryEntrySetCFProperties(svc, (__bridge CFDictionaryRef)d);
    IOObjectRelease(svc);
    return cgApplied || (kr == KERN_SUCCESS);
}

static NSString *sleepDepthName(uint32_t depth) {
    switch (depth) {
        case 3u: return @"APPS-PC (系统级深睡)";
        case 2u: return @"CL5 (簇级深睡)";
        case 1u: return @"C4 (核级掉电)";
        default: return @"尚未进入深睡";
    }
}

static NSString *formatEtaMinutes(double mins, BOOL charging) {
    if (mins <= 1.0 || mins > 6000.0) return @"";
    int total = (int)llround(mins);
    int h = total / 60, m = total % 60;
    if (charging) {
        return (h > 0) ? [NSString stringWithFormat:@"预计 %d 小时 %d 分充满", h, m]
                       : [NSString stringWithFormat:@"预计 %d 分钟充满", m];
    }
    return (h > 0) ? [NSString stringWithFormat:@"预计可用 %d 小时 %d 分", h, m]
                   : [NSString stringWithFormat:@"预计可用 %d 分钟", m];
}

static NSArray<NSRunningApplication *> *runningAppsForBundleId(NSString *bundleId) {
    NSMutableArray<NSRunningApplication *> *alive = [NSMutableArray array];
    for (NSRunningApplication *a in [NSRunningApplication runningApplicationsWithBundleIdentifier:bundleId]) {
        if (!a.terminated) [alive addObject:a];
    }
    return alive;
}

static BOOL isAppBundleRunning(NSString *bundleId) {
    return runningAppsForBundleId(bundleId).count > 0;
}

static BOOL launchAppByBundleOrPaths(NSString *bundleId, NSArray<NSString *> *fallbackPaths) {
    NSURL *url = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:bundleId];
    if (!url) {
        NSFileManager *fm = [NSFileManager defaultManager];
        for (NSString *p in fallbackPaths) {
            if ([fm fileExistsAtPath:p]) { url = [NSURL fileURLWithPath:p]; break; }
        }
    }
    if (!url) return NO;
    NSTask *t = [[NSTask alloc] init];
    t.launchPath = @"/usr/bin/open";
    t.arguments = @[url.path];
    @try { [t launch]; return YES; } @catch (NSException *e) { (void)e; return NO; }
}

static NSString *svoocStageName(int s) {
    switch (s) {
        case 0: return @"待机"; case 1: return @"握手中"; case 2: return @"协议协商"; case 3: return @"升压中";
        case 4: return @"单电荷泵直充"; case 5: return @"双电荷泵闪充"; case 6: return @"满电/温控保持"; case 7: return @"保护退出";
        default: return [NSString stringWithFormat:@"阶段 %d", s];
    }
}
static NSColor *socTempColor(double c) {
    if (c < 55.0) return [NSColor systemGreenColor];
    if (c < 75.0) return [NSColor systemCyanColor];
    if (c < 90.0) return [NSColor systemOrangeColor];
    return [NSColor systemRedColor];
}
static NSString *protocolLabel(const BattTelemetry *t, NSColor **col) {
    if (!t->externalConnected) { *col = [NSColor secondaryLabelColor]; return @"电池供电"; }
    if (t->svoocMode == 3 || t->svoocStage == 5) { *col = [NSColor systemGreenColor]; return @"SuperVOOC 双泵闪充"; }
    if (t->svoocMode == 2 || t->svoocStage == 4) { *col = [NSColor systemGreenColor]; return @"SuperVOOC 单泵闪充"; }
    if (t->svoocMode == 1 || (t->svoocStage >= 1 && t->svoocStage <= 3) || t->svoocStage == 6) {
        *col = [NSColor systemTealColor]; return [NSString stringWithFormat:@"SuperVOOC (%@)", svoocStageName(t->svoocStage)];
    }
    if (t->soccpIsPdSvooc) { *col = [NSColor systemGreenColor]; return @"PD SuperVOOC 快充"; }
    if (t->soccpPdActive == 2 || t->soccpUsbType == 8) { *col = [NSColor systemCyanColor]; return @"USB-PD PPS 快充"; }
    if (t->soccpPdActive >= 1 || t->soccpUsbType == 6 || t->soccpUsbType == 7 || t->soccpUsbType == 9) { *col = [NSColor systemBlueColor]; return @"USB-PD 快充"; }
    if (t->soccpUsbType == 4 || t->soccpUsbType == 5) { *col = [NSColor systemOrangeColor]; return @"DCP / CDP 标准充"; }
    *col = [NSColor systemOrangeColor]; return @"USB 常规供电";
}

static uint64_t gPrevTotalTicks = 0, gPrevIdleTicks = 0;
static double readCpuUsagePercent(void) {
    host_cpu_load_info_data_t cpu; mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&cpu, &count) != KERN_SUCCESS) return 0.0;
    uint64_t tot = (uint64_t)cpu.cpu_ticks[CPU_STATE_USER] + cpu.cpu_ticks[CPU_STATE_SYSTEM] + cpu.cpu_ticks[CPU_STATE_IDLE] + cpu.cpu_ticks[CPU_STATE_NICE];
    uint64_t idl = (uint64_t)cpu.cpu_ticks[CPU_STATE_IDLE];
    double pct = (gPrevTotalTicks > 0 && tot > gPrevTotalTicks) ? (100.0 * (double)((tot - gPrevTotalTicks) - (idl - gPrevIdleTicks)) / (double)(tot - gPrevTotalTicks)) : 0.0;
    gPrevTotalTicks = tot; gPrevIdleTicks = idl;
    return pct;
}
static void readMemoryGB(double *usedGB, double *totalGB) {
    *totalGB = (double)[NSProcessInfo processInfo].physicalMemory / (1024.0 * 1024.0 * 1024.0);
    vm_size_t ps = 4096; host_page_size(mach_host_self(), &ps);
    vm_statistics64_data_t vm; mach_msg_type_number_t cnt = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm, &cnt) == KERN_SUCCESS) {
        *usedGB = (double)(((uint64_t)vm.active_count + vm.wire_count + vm.compressor_page_count) * ps) / (1024.0 * 1024.0 * 1024.0);
    } else *usedGB = 0.0;
}

typedef struct { BOOL mounted; double totalGB, usedGB, freeGB, usedPct; } VolumeUsage;
static VolumeUsage readVolumeUsage(const char *path) {
    VolumeUsage u = {0}; struct statfs st;
    if (statfs(path, &st) != 0) return u;
    double tot = (double)st.f_blocks * st.f_bsize, avail = (double)st.f_bavail * st.f_bsize, fr = (double)st.f_bfree * st.f_bsize;
    if (tot <= 0.0) return u;
    double used = fmax(0.0, tot - fr), kGiB = 1024.0 * 1024.0 * 1024.0;
    u.mounted = YES; u.totalGB = tot / kGiB; u.freeGB = avail / kGiB; u.usedGB = used / kGiB; u.usedPct = fmin(100.0, (used / tot) * 100.0);
    return u;
}

typedef struct { uint64_t bytesRead, bytesWrite, opsRead, opsWrite, errors, retries; uint32_t driveCount; } DiskIoTotals;
static DiskIoTotals readDiskIoTotals(void) {
    DiskIoTotals tot = {0}; io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOBlockStorageDriver"), &iter) != KERN_SUCCESS || !iter) return tot;
    io_object_t obj = 0;
    while ((obj = IOIteratorNext(iter)) != 0) {
        CFTypeRef ref = IORegistryEntryCreateCFProperty(obj, CFSTR("Statistics"), kCFAllocatorDefault, 0);
        if (ref && CFGetTypeID(ref) == CFDictionaryGetTypeID()) {
            NSDictionary *s = (__bridge NSDictionary *)ref;
            tot.bytesRead += [s[@"Bytes (Read)"] unsignedLongLongValue];
            tot.bytesWrite += [s[@"Bytes (Write)"] unsignedLongLongValue];
            tot.errors += [s[@"Errors (Read)"] unsignedLongLongValue] + [s[@"Errors (Write)"] unsignedLongLongValue];
            tot.retries += [s[@"Retries (Read)"] unsignedLongLongValue] + [s[@"Retries (Write)"] unsignedLongLongValue];
            tot.driveCount++;
        }
        if (ref) CFRelease(ref);
        IOObjectRelease(obj);
    }
    IOObjectRelease(iter);
    return tot;
}
static uint64_t gPrevDiskRead = 0, gPrevDiskWrite = 0;
static NSTimeInterval gPrevDiskTs = 0;
static uint32_t gPrevVpuFrames = 0;
static NSTimeInterval gPrevVpuTs = 0;

typedef struct {
    BOOL up;
    uint64_t rxBytes, txBytes;
    char ifName[16];
    char ipAddr[48];
} NetIoTotals;

static NetIoTotals readNetIoTotals(void) {
    NetIoTotals n = {0};
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0 || !ifap) return n;
    for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_name || !ifa->ifa_addr) continue;
        if (ifa->ifa_flags & IFF_LOOPBACK) continue;
        if (strncmp(ifa->ifa_name, "en", 2) != 0) continue;
        if (ifa->ifa_addr->sa_family == AF_LINK && ifa->ifa_data) {
            const struct if_data *d = (const struct if_data *)ifa->ifa_data;
            n.rxBytes += (uint64_t)d->ifi_ibytes;
            n.txBytes += (uint64_t)d->ifi_obytes;
            if ((ifa->ifa_flags & IFF_UP) && (ifa->ifa_flags & IFF_RUNNING)) {
                n.up = YES;
                if (n.ifName[0] == '\0' || strcmp(ifa->ifa_name, "en0") == 0) {
                    strlcpy(n.ifName, ifa->ifa_name, sizeof(n.ifName));
                }
            }
        } else if (ifa->ifa_addr->sa_family == AF_INET) {
            char buf[INET_ADDRSTRLEN] = {0};
            const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
                if (n.ipAddr[0] == '\0' || strcmp(ifa->ifa_name, "en0") == 0) {
                    strlcpy(n.ipAddr, buf, sizeof(n.ipAddr));
                    strlcpy(n.ifName, ifa->ifa_name, sizeof(n.ifName));
                    n.up = YES;
                }
            }
        }
    }
    freeifaddrs(ifap);
    return n;
}

static NSString *formatNetRate(double bytesPerSec) {
    if (bytesPerSec >= 1024.0 * 1024.0) return [NSString stringWithFormat:@"%5.2f MB/s", bytesPerSec / (1024.0 * 1024.0)];
    if (bytesPerSec >= 1024.0) return [NSString stringWithFormat:@"%5.1f KB/s", bytesPerSec / 1024.0];
    return [NSString stringWithFormat:@"%5.0f  B/s", fmax(0.0, bytesPerSec)];
}
static uint64_t gPrevNetRx = 0, gPrevNetTx = 0;
static NSTimeInterval gPrevNetTs = 0;

static NSString *launchAgentPath(void) {
    return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/LaunchAgents/com.unixnu.padmonitor.plist"];
}

// ============================================================================
// CoreAudio HAL Bridge & Presets
// ============================================================================
typedef struct { const char *name; float preampDb; float bands[PAD_AUDIO_BANDS]; float hpfHz; float width; } AudioPreset;
static const AudioPreset kPresets[6] = {
    { "澎湃低音",   -0.5f, { 3.5f,  2.5f,  0.5f,  0.5f, -0.5f,  1.0f,  1.5f }, 35.0f, 1.15f },
    { "重低音狂热", -1.5f, { 6.5f,  5.0f,  2.0f, -0.5f,  0.0f,  1.5f,  1.5f }, 30.0f, 1.20f },
    { "均衡自然",    0.0f, { 2.0f,  1.5f,  0.0f,  0.0f,  0.0f,  0.5f,  1.0f }, 35.0f, 1.05f },
    { "人声清澈",    0.0f, { 0.0f, -1.0f, -1.5f,  3.5f,  3.0f,  1.5f,  0.5f }, 50.0f, 1.00f },
    { "影院环绕",   -1.0f, { 5.0f,  3.5f,  1.5f,  1.0f,  0.5f,  2.0f,  3.0f }, 35.0f, 1.38f },
    { "原声直通",    0.0f, { 0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f }, 35.0f, 1.00f },
};
static const char *kBandFreqLabels[PAD_AUDIO_BANDS] = { "60Hz", "120Hz", "250Hz", "1kHz", "3kHz", "6kHz", "12kHz" };
static const char *kBandRoleLabels[PAD_AUDIO_BANDS] = { "低潜", "鼓点", "暖度", "人声", "明亮", "细节", "空气" };

static AudioDeviceID findShengDevice(void) {
    AudioObjectPropertyAddress addr = { kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size) != noErr || size == 0) return kAudioObjectUnknown;
    UInt32 count = size / (UInt32)sizeof(AudioDeviceID);
    AudioDeviceID *devs = (AudioDeviceID *)calloc(count, sizeof(AudioDeviceID));
    if (!devs) return kAudioObjectUnknown;
    AudioDeviceID found = kAudioObjectUnknown;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, devs) == noErr) {
        for (UInt32 i = 0; i < count; ++i) {
            CFStringRef uid = NULL; UInt32 usz = sizeof(uid);
            AudioObjectPropertyAddress uaddr = { kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            if (AudioObjectGetPropertyData(devs[i], &uaddr, 0, NULL, &usz, &uid) == noErr && uid) {
                if (CFStringCompare(uid, CFSTR("ShengAudioDevice"), 0) == kCFCompareEqualTo) found = devs[i];
                CFRelease(uid);
                if (found != kAudioObjectUnknown) break;
            }
        }
    }
    free(devs);
    return found;
}

// ============================================================================
// Modern Liquid-Glass Custom Controls (ZERO Ancient Aqua Widgets!)
// ============================================================================

// 1. OnePlus Brand Logo Badge ("1+" in crisp signature crimson rounded square)
@interface BrandBadgeView : NSView
@end
@implementation BrandBadgeView
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = NSInsetRect(self.bounds, 1, 1);
    CGFloat cr = fmax(5.0, b.size.height * 0.26);
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:b xRadius:cr yRadius:cr];
    NSGradient *g = [[NSGradient alloc] initWithStartingColor:[NSColor colorWithSRGBRed:0.94 green:0.15 blue:0.22 alpha:1.0]
                                                  endingColor:[NSColor colorWithSRGBRed:0.76 green:0.06 blue:0.15 alpha:1.0]];
    [g drawInBezierPath:p angle:-60.0];
    [[[NSColor whiteColor] colorWithAlphaComponent:0.28] setStroke];
    p.lineWidth = 1.0; [p stroke];
    NSDictionary *attr = @{
        NSFontAttributeName: [NSFont systemFontOfSize:fmax(10.0, b.size.height * 0.42) weight:NSFontWeightHeavy],
        NSForegroundColorAttributeName: [NSColor whiteColor]
    };
    NSString *s = @"1+";
    NSSize sz = [s sizeWithAttributes:attr];
    [s drawAtPoint:NSMakePoint(NSMidX(b) - sz.width * 0.5, NSMidY(b) - sz.height * 0.5 + 0.5) withAttributes:attr];
}
@end

// 2. Crisp Custom Sidebar Nav Pill (fixes icon-to-border spacing 100%!)
@interface PadNavPill : NSControl
@property (copy) NSString *label;
@property (copy) NSString *symbolName;
@property (assign) BOOL active;
@property (assign) BOOL hovered;
@end

@implementation PadNavPill
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    for (NSTrackingArea *ta in self.trackingAreas) [self removeTrackingArea:ta];
    [self addTrackingArea:[[NSTrackingArea alloc] initWithRect:self.bounds
                                                       options:(NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways)
                                                         owner:self userInfo:nil]];
}
- (void)mouseEntered:(NSEvent *)e { (void)e; self.hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)e  { (void)e; self.hovered = NO;  [self setNeedsDisplay:YES]; }
- (void)mouseDown:(NSEvent *)e {
    (void)e;
    if (self.target && self.action) [NSApp sendAction:self.action to:self.target from:self];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = NSInsetRect(self.bounds, 1, 1);
    NSBezierPath *pill = [NSBezierPath bezierPathWithRoundedRect:b xRadius:10 yRadius:10];
    if (self.active) {
        NSGradient *g = [[NSGradient alloc] initWithStartingColor:[[NSColor systemCyanColor] colorWithAlphaComponent:0.28]
                                                      endingColor:[[NSColor systemBlueColor] colorWithAlphaComponent:0.20]];
        [g drawInBezierPath:pill angle:0.0];
        [[[NSColor systemCyanColor] colorWithAlphaComponent:0.50] setStroke];
        pill.lineWidth = 1.0; [pill stroke];
    } else if (self.hovered) {
        [[[NSColor labelColor] colorWithAlphaComponent:0.08] setFill];
        [pill fill];
    }

    // Properly padded SF Symbol (14px from left edge, vertically centered!)
    NSColor *fg = self.active ? [NSColor labelColor] : [NSColor secondaryLabelColor];
    NSColor *iconCol = self.active ? [NSColor systemCyanColor] : [NSColor secondaryLabelColor];
    CGFloat textX = 16.0;
    if (@available(macOS 11.0, *)) {
        NSImage *img = [NSImage imageWithSystemSymbolName:self.symbolName accessibilityDescription:self.label];
        if (img) {
            NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:14.5 weight:self.active ? NSFontWeightSemibold : NSFontWeightMedium];
            NSImage *sym = [img imageWithSymbolConfiguration:cfg];
            NSSize isz = sym.size;
            // Tint via template draw
            NSRect ir = NSMakeRect(14.0, floor((b.size.height - isz.height) * 0.5) + 1.0, isz.width, isz.height);
            NSImage *tinted = [NSImage imageWithSize:isz flipped:NO drawingHandler:^BOOL(NSRect r) {
                [sym drawInRect:r];
                [iconCol setFill];
                NSRectFillUsingOperation(r, NSCompositingOperationSourceAtop);
                return YES;
            }];
            [tinted drawInRect:ir];
            textX = 14.0 + isz.width + 11.0;
        }
    }
    NSDictionary *attr = @{
        NSFontAttributeName: [NSFont systemFontOfSize:13.5 weight:self.active ? NSFontWeightSemibold : NSFontWeightMedium],
        NSForegroundColorAttributeName: fg
    };
    NSSize tsz = [self.label sizeWithAttributes:attr];
    [self.label drawAtPoint:NSMakePoint(textX, floor((b.size.height - tsz.height) * 0.5) + 1.0) withAttributes:attr];
}
@end

// 3. Modern Glowing Progress / Level Bar (replaces retro NSProgressIndicator & NSLevelIndicator)
@interface PadGlowBar : NSView
@property (nonatomic, assign) double progress; // 0.0 .. 1.0
@property (strong) NSColor *startColor;
@property (strong) NSColor *endColor;
@end
@implementation PadGlowBar
- (instancetype)initWithFrame:(NSRect)f {
    if ((self = [super initWithFrame:f])) {
        _startColor = [NSColor systemBlueColor];
        _endColor = [NSColor systemCyanColor];
    }
    return self;
}
- (void)setProgress:(double)progress {
    _progress = fmax(0.0, fmin(1.0, progress));
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    CGFloat r = b.size.height * 0.5;
    NSBezierPath *track = [NSBezierPath bezierPathWithRoundedRect:b xRadius:r yRadius:r];
    [[[NSColor labelColor] colorWithAlphaComponent:0.12] setFill];
    [track fill];
    if (_progress > 0.005) {
        CGFloat fw = fmax(b.size.height, b.size.width * _progress);
        NSRect fr = NSMakeRect(0, 0, fw, b.size.height);
        NSBezierPath *fill = [NSBezierPath bezierPathWithRoundedRect:fr xRadius:r yRadius:r];
        NSGradient *g = [[NSGradient alloc] initWithStartingColor:self.startColor endingColor:self.endColor];
        [g drawInBezierPath:fill angle:0.0];
    }
}
@end

// 4. Modern Floating Glass Pill Segmented Selector (replaces retro NSSegmentedControl)
@interface PadPillSelector : NSControl
@property (strong) NSArray<NSString *> *items;
@property (nonatomic, assign) NSInteger selectedIndex;
@property (nonatomic, assign) BOOL dimmed;
@end
@implementation PadPillSelector
- (instancetype)initWithFrame:(NSRect)f items:(NSArray<NSString *> *)items {
    if ((self = [super initWithFrame:f])) { _items = items; _selectedIndex = 0; }
    return self;
}
- (void)setSelectedIndex:(NSInteger)idx { if (_selectedIndex != idx) { _selectedIndex = idx; [self setNeedsDisplay:YES]; } }
- (void)setDimmed:(BOOL)dimmed { if (_dimmed != dimmed) { _dimmed = dimmed; [self setNeedsDisplay:YES]; } }
- (void)mouseDown:(NSEvent *)e {
    if (self.dimmed || self.items.count == 0) return;
    NSPoint pt = [self convertPoint:e.locationInWindow fromView:nil];
    NSInteger idx = (NSInteger)floor(pt.x / (self.bounds.size.width / (CGFloat)self.items.count));
    if (idx < 0) idx = 0;
    if (idx >= (NSInteger)self.items.count) idx = (NSInteger)self.items.count - 1;
    self.selectedIndex = idx;
    if (self.target && self.action) [NSApp sendAction:self.action to:self.target from:self];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    CGFloat n = (CGFloat)self.items.count;
    if (n <= 0) return;
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:b xRadius:10 yRadius:10];
    [[[NSColor labelColor] colorWithAlphaComponent:0.08] setFill];
    [bg fill];
    [[[NSColor whiteColor] colorWithAlphaComponent:0.10] setStroke];
    bg.lineWidth = 0.8; [bg stroke];

    CGFloat segW = b.size.width / n;
    for (NSInteger i = 0; i < (NSInteger)self.items.count; ++i) {
        NSRect sr = NSMakeRect(i * segW, 0, segW, b.size.height);
        BOOL sel = (i == self.selectedIndex);
        if (sel) {
            NSRect pr = NSInsetRect(sr, 2.5, 2.5);
            NSBezierPath *pill = [NSBezierPath bezierPathWithRoundedRect:pr xRadius:8 yRadius:8];
            NSColor *c1 = self.dimmed ? [NSColor secondaryLabelColor] : [NSColor systemCyanColor];
            NSColor *c2 = self.dimmed ? [NSColor tertiaryLabelColor]  : [NSColor systemBlueColor];
            NSGradient *g = [[NSGradient alloc] initWithStartingColor:[c1 colorWithAlphaComponent:0.82]
                                                          endingColor:[c2 colorWithAlphaComponent:0.88]];
            [g drawInBezierPath:pill angle:-90.0];
        }
        NSColor *tc = sel ? [NSColor whiteColor] : (self.dimmed ? [NSColor tertiaryLabelColor] : [NSColor labelColor]);
        NSDictionary *attr = @{
            NSFontAttributeName: [NSFont systemFontOfSize:11.5 weight:sel ? NSFontWeightSemibold : NSFontWeightMedium],
            NSForegroundColorAttributeName: tc
        };
        NSSize tsz = [self.items[i] sizeWithAttributes:attr];
        [self.items[i] drawAtPoint:NSMakePoint(NSMidX(sr) - tsz.width * 0.5, NSMidY(sr) - tsz.height * 0.5 + 0.5) withAttributes:attr];
    }
}
@end

// 5. Modern iOS/macOS 27 Capsule Toggle Switch (replaces legacy checkboxes!)
@interface PadCapsuleSwitch : NSControl
@property (nonatomic, assign) BOOL on;
@property (nonatomic, assign) BOOL dimmed;
@property (strong) NSColor *onColor;
@end
@implementation PadCapsuleSwitch
- (instancetype)initWithFrame:(NSRect)f {
    if ((self = [super initWithFrame:f])) { _onColor = [NSColor systemCyanColor]; }
    return self;
}
- (void)setOn:(BOOL)on { if (_on != on) { _on = on; [self setNeedsDisplay:YES]; } }
- (void)setDimmed:(BOOL)dimmed { if (_dimmed != dimmed) { _dimmed = dimmed; [self setNeedsDisplay:YES]; } }
- (void)mouseDown:(NSEvent *)e {
    (void)e;
    if (self.dimmed) return;
    self.on = !self.on;
    if (self.target && self.action) [NSApp sendAction:self.action to:self.target from:self];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = NSInsetRect(self.bounds, 1, 1);
    CGFloat r = b.size.height * 0.5;
    NSBezierPath *cap = [NSBezierPath bezierPathWithRoundedRect:b xRadius:r yRadius:r];
    NSColor *fill = (self.on && !self.dimmed) ? [self.onColor colorWithAlphaComponent:0.90] : [[NSColor labelColor] colorWithAlphaComponent:0.18];
    [fill setFill]; [cap fill];
    CGFloat d = b.size.height - 4.0;
    CGFloat kx = self.on ? (NSMaxX(b) - d - 2.0) : (NSMinX(b) + 2.0);
    NSBezierPath *knob = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(kx, NSMinY(b) + 2.0, d, d)];
    [[[NSColor whiteColor] colorWithAlphaComponent:self.dimmed ? 0.5 : 0.98] setFill];
    [knob fill];
}
@end

// 6. Modern Pro-Audio Vertical EQ Fader (glowing center-zero track + luminous knob + double-click reset!)
@interface PadEqFader : NSControl
@property (assign) double minVal;
@property (assign) double maxVal;
@property (nonatomic, assign) double val;
@property (nonatomic, assign) BOOL dimmed;
@property (assign) NSInteger bandIndex;
@end
@implementation PadEqFader
- (void)setVal:(double)v { _val = fmax(_minVal, fmin(_maxVal, v)); [self setNeedsDisplay:YES]; }
- (void)setDimmed:(BOOL)d { _dimmed = d; [self setNeedsDisplay:YES]; }
- (void)updateFromEvent:(NSEvent *)e {
    if (self.dimmed) return;
    NSPoint pt = [self convertPoint:e.locationInWindow fromView:nil];
    CGFloat pad = 10.0, trackH = self.bounds.size.height - 2.0 * pad;
    double norm = fmax(0.0, fmin(1.0, (pt.y - pad) / trackH));
    double raw = self.minVal + norm * (self.maxVal - self.minVal);
    self.val = round(raw * 2.0) * 0.5;
    if (self.target && self.action) [NSApp sendAction:self.action to:self.target from:self];
}
- (void)mouseDown:(NSEvent *)e {
    if (self.dimmed) return;
    if (e.clickCount >= 2) {
        self.val = 0.0;
        if (self.target && self.action) [NSApp sendAction:self.action to:self.target from:self];
        return;
    }
    [self updateFromEvent:e];
}
- (void)mouseDragged:(NSEvent *)e { [self updateFromEvent:e]; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    CGFloat pad = 10.0, trackW = 5.0, cx = NSMidX(b);
    CGFloat trackH = b.size.height - 2.0 * pad;
    NSRect tr = NSMakeRect(cx - trackW * 0.5, pad, trackW, trackH);
    NSBezierPath *track = [NSBezierPath bezierPathWithRoundedRect:tr xRadius:2.5 yRadius:2.5];
    [[[NSColor labelColor] colorWithAlphaComponent:0.14] setFill];
    [track fill];

    // Subtle 0 dB center notch
    double zeroNorm = (0.0 - self.minVal) / (self.maxVal - self.minVal);
    CGFloat yZero = pad + (CGFloat)zeroNorm * trackH;
    NSBezierPath *notch = [NSBezierPath bezierPath];
    [notch moveToPoint:NSMakePoint(cx - 8, yZero)]; [notch lineToPoint:NSMakePoint(cx + 8, yZero)];
    notch.lineWidth = 1.0;
    [[[NSColor labelColor] colorWithAlphaComponent:0.20] setStroke];
    [notch stroke];

    double norm = (self.val - self.minVal) / (self.maxVal - self.minVal);
    CGFloat ky = pad + (CGFloat)norm * trackH;

    // Glowing active bar from 0 dB to knob
    if (!self.dimmed && fabs(ky - yZero) > 1.0) {
        CGFloat yMin = fmin(ky, yZero), yMax = fmax(ky, yZero);
        NSBezierPath *act = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(cx - trackW * 0.5, yMin, trackW, yMax - yMin) xRadius:2.5 yRadius:2.5];
        NSColor *cTop = (self.val >= 0.0) ? [NSColor systemCyanColor] : [NSColor systemOrangeColor];
        NSColor *cBot = (self.val >= 0.0) ? [NSColor systemBlueColor] : [NSColor systemPinkColor];
        NSGradient *g = [[NSGradient alloc] initWithStartingColor:cTop endingColor:cBot];
        [g drawInBezierPath:act angle:-90.0];
    }

    // Luminous Studio Thumb Knob
    CGFloat kr = 8.0;
    if (!self.dimmed) {
        NSBezierPath *glow = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(cx - kr - 3, ky - kr - 3, (kr + 3) * 2, (kr + 3) * 2)];
        NSColor *hc = (self.val >= 0.0) ? [NSColor systemCyanColor] : [NSColor systemOrangeColor];
        [[hc colorWithAlphaComponent:0.22] setFill];
        [glow fill];
    }
    NSRect knobR = NSMakeRect(cx - kr, ky - kr, kr * 2, kr * 2);
    NSBezierPath *knob = [NSBezierPath bezierPathWithOvalInRect:knobR];
    [[[NSColor whiteColor] colorWithAlphaComponent:self.dimmed ? 0.45 : 0.96] setFill];
    [knob fill];
    [[[NSColor blackColor] colorWithAlphaComponent:0.22] setStroke];
    knob.lineWidth = 0.8; [knob stroke];

    // Inner accent dot
    if (!self.dimmed) {
        NSBezierPath *dot = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(cx - 2.6, ky - 2.6, 5.2, 5.2)];
        [(self.val >= 0.0 ? [NSColor systemBlueColor] : [NSColor systemOrangeColor]) setFill];
        [dot fill];
    }
}
@end

// 7. Modern Horizontal Glass Slider (Preamp & Stereo Width)
@interface PadHorizSlider : NSControl
@property (assign) double minVal;
@property (assign) double maxVal;
@property (nonatomic, assign) double val;
@property (assign) double defaultVal;
@property (assign) double step;
@property (nonatomic, assign) BOOL dimmed;
@end
@implementation PadHorizSlider
- (void)setVal:(double)v { _val = fmax(_minVal, fmin(_maxVal, v)); [self setNeedsDisplay:YES]; }
- (void)setDimmed:(BOOL)d { _dimmed = d; [self setNeedsDisplay:YES]; }
- (void)updateFromEvent:(NSEvent *)e {
    if (self.dimmed) return;
    NSPoint pt = [self convertPoint:e.locationInWindow fromView:nil];
    CGFloat pad = 9.0, tw = self.bounds.size.width - 2.0 * pad;
    double norm = fmax(0.0, fmin(1.0, (pt.x - pad) / tw));
    double raw = self.minVal + norm * (self.maxVal - self.minVal);
    if (self.step > 0.0) raw = round(raw / self.step) * self.step;
    self.val = raw;
    if (self.target && self.action) [NSApp sendAction:self.action to:self.target from:self];
}
- (void)mouseDown:(NSEvent *)e {
    if (self.dimmed) return;
    if (e.clickCount >= 2) {
        self.val = self.defaultVal;
        if (self.target && self.action) [NSApp sendAction:self.action to:self.target from:self];
        return;
    }
    [self updateFromEvent:e];
}
- (void)mouseDragged:(NSEvent *)e { [self updateFromEvent:e]; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    CGFloat pad = 9.0, th = 5.0, cy = NSMidY(b), tw = b.size.width - 2.0 * pad;
    NSBezierPath *tr = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(pad, cy - th * 0.5, tw, th) xRadius:2.5 yRadius:2.5];
    [[[NSColor labelColor] colorWithAlphaComponent:0.14] setFill];
    [tr fill];

    double norm = (self.val - self.minVal) / (self.maxVal - self.minVal);
    CGFloat kx = pad + (CGFloat)norm * tw;
    if (!self.dimmed && kx > pad + 1.0) {
        NSBezierPath *fill = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(pad, cy - th * 0.5, kx - pad, th) xRadius:2.5 yRadius:2.5];
        NSGradient *g = [[NSGradient alloc] initWithStartingColor:[NSColor systemBlueColor] endingColor:[NSColor systemCyanColor]];
        [g drawInBezierPath:fill angle:0.0];
    }
    CGFloat kr = 7.5;
    NSBezierPath *knob = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(kx - kr, cy - kr, kr * 2, kr * 2)];
    [[[NSColor whiteColor] colorWithAlphaComponent:self.dimmed ? 0.45 : 0.96] setFill];
    [knob fill];
    [[[NSColor blackColor] colorWithAlphaComponent:0.20] setStroke];
    knob.lineWidth = 0.8; [knob stroke];
}
@end

// 8. Modern Glass Pill Button (replaces legacy rounded bezel buttons)
@interface PadGlassButton : NSControl
@property (nonatomic, copy) NSString *title;
@property (nonatomic, assign) BOOL destructive;
@property (assign) BOOL hovered;
@property (assign) BOOL pressed;
@end
@implementation PadGlassButton
- (void)setTitle:(NSString *)title {
    if (_title == title || [_title isEqualToString:title]) return;
    _title = [title copy];
    [self setNeedsDisplay:YES];
}
- (void)setDestructive:(BOOL)destructive {
    if (_destructive == destructive) return;
    _destructive = destructive;
    [self setNeedsDisplay:YES];
}
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    for (NSTrackingArea *ta in self.trackingAreas) [self removeTrackingArea:ta];
    [self addTrackingArea:[[NSTrackingArea alloc] initWithRect:self.bounds options:(NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways) owner:self userInfo:nil]];
}
- (void)mouseEntered:(NSEvent *)e { (void)e; self.hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)e  { (void)e; self.hovered = NO; self.pressed = NO; [self setNeedsDisplay:YES]; }
- (void)mouseDown:(NSEvent *)e    { (void)e; self.pressed = YES; [self setNeedsDisplay:YES]; }
- (void)mouseUp:(NSEvent *)e {
    BOOL was = self.pressed; self.pressed = NO; [self setNeedsDisplay:YES];
    NSPoint pt = [self convertPoint:e.locationInWindow fromView:nil];
    if (was && NSPointInRect(pt, self.bounds) && self.target && self.action) {
        [NSApp sendAction:self.action to:self.target from:self];
    }
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = NSInsetRect(self.bounds, 0.5, 0.5);
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:b xRadius:8 yRadius:8];
    CGFloat a = self.pressed ? 0.22 : (self.hovered ? 0.16 : 0.10);
    NSColor *base = self.destructive ? [NSColor systemRedColor] : [NSColor labelColor];
    [[base colorWithAlphaComponent:a] setFill]; [p fill];
    [[base colorWithAlphaComponent:self.destructive ? 0.35 : 0.16] setStroke];
    p.lineWidth = 0.8; [p stroke];
    NSDictionary *attr = @{
        NSFontAttributeName: [NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium],
        NSForegroundColorAttributeName: self.destructive ? [NSColor systemRedColor] : [NSColor labelColor]
    };
    NSSize sz = [self.title sizeWithAttributes:attr];
    [self.title drawAtPoint:NSMakePoint(NSMidX(b) - sz.width * 0.5, NSMidY(b) - sz.height * 0.5 + 0.5) withAttributes:attr];
}
@end

// ============================================================================
// Analytical Studio EQ Frequency Response Curve (25 Hz .. 20 kHz, Neon Bloom)
// ============================================================================
typedef struct { double b0, b1, b2, a1, a2; } CurveBiquad;
static void curveBiquadHpf(CurveBiquad *s, double fs, double fc, double q) {
    if (fc < 15.0) { s->b0 = 1; s->b1 = s->b2 = s->a1 = s->a2 = 0; return; }
    double w0 = 2.0 * M_PI * fc / fs, c = cos(w0), sn = sin(w0), alpha = sn / (2.0 * q), a0 = 1.0 + alpha;
    s->b0 = ((1.0 + c) * 0.5) / a0; s->b1 = -(1.0 + c) / a0; s->b2 = s->b0; s->a1 = (-2.0 * c) / a0; s->a2 = (1.0 - alpha) / a0;
}
static void curveBiquadLowShelf(CurveBiquad *s, double fs, double fc, double q, double g) {
    if (fabs(g) < 0.05) { s->b0 = 1; s->b1 = s->b2 = s->a1 = s->a2 = 0; return; }
    double A = pow(10.0, g / 40.0), w0 = 2.0 * M_PI * fc / fs, c = cos(w0), sn = sin(w0), alpha = sn / (2.0 * q), tsa = 2.0 * sqrt(A) * alpha;
    double a0 = (A + 1.0) + (A - 1.0) * c + tsa;
    s->b0 = (A * ((A + 1.0) - (A - 1.0) * c + tsa)) / a0; s->b1 = (2.0 * A * ((A - 1.0) - (A + 1.0) * c)) / a0;
    s->b2 = (A * ((A + 1.0) - (A - 1.0) * c - tsa)) / a0; s->a1 = (-2.0 * ((A - 1.0) + (A + 1.0) * c)) / a0;
    s->a2 = ((A + 1.0) + (A - 1.0) * c - tsa) / a0;
}
static void curveBiquadHighShelf(CurveBiquad *s, double fs, double fc, double q, double g) {
    if (fabs(g) < 0.05) { s->b0 = 1; s->b1 = s->b2 = s->a1 = s->a2 = 0; return; }
    double A = pow(10.0, g / 40.0), w0 = 2.0 * M_PI * fc / fs, c = cos(w0), sn = sin(w0), alpha = sn / (2.0 * q), tsa = 2.0 * sqrt(A) * alpha;
    double a0 = (A + 1.0) - (A - 1.0) * c + tsa;
    s->b0 = (A * ((A + 1.0) + (A - 1.0) * c + tsa)) / a0; s->b1 = (-2.0 * A * ((A - 1.0) + (A + 1.0) * c)) / a0;
    s->b2 = (A * ((A + 1.0) + (A - 1.0) * c - tsa)) / a0; s->a1 = (2.0 * ((A - 1.0) - (A + 1.0) * c)) / a0;
    s->a2 = ((A + 1.0) - (A - 1.0) * c - tsa) / a0;
}
static void curveBiquadPeak(CurveBiquad *s, double fs, double fc, double q, double g) {
    if (fabs(g) < 0.05) { s->b0 = 1; s->b1 = s->b2 = s->a1 = s->a2 = 0; return; }
    double A = pow(10.0, g / 40.0), w0 = 2.0 * M_PI * fc / fs, c = cos(w0), sn = sin(w0), alpha = sn / (2.0 * q), a0 = 1.0 + alpha / A;
    s->b0 = (1.0 + alpha * A) / a0; s->b1 = (-2.0 * c) / a0; s->b2 = (1.0 - alpha * A) / a0; s->a1 = (-2.0 * c) / a0; s->a2 = (1.0 - alpha / A) / a0;
}
static double curveBiquadMagDb(const CurveBiquad *s, double w) {
    double cw = cos(w), sw = sin(w), c2 = cos(2.0 * w), s2 = sin(2.0 * w);
    double nr = s->b0 + s->b1 * cw + s->b2 * c2, ni = -s->b1 * sw - s->b2 * s2;
    double dr = 1.0 + s->a1 * cw + s->a2 * c2, di = -s->a1 * sw - s->a2 * s2;
    return 10.0 * log10(fmax(1e-12, (nr * nr + ni * ni) / fmax(1e-18, dr * dr + di * di)));
}

@interface PadEqCurveView : NSView { PadAudioConfig _cfg; }
- (void)updateWithConfig:(PadAudioConfig)cfg;
@end
@implementation PadEqCurveView
- (void)updateWithConfig:(PadAudioConfig)cfg { _cfg = cfg; [self setNeedsDisplay:YES]; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:b xRadius:14 yRadius:14];
    NSGradient *bgGrad = [[NSGradient alloc] initWithStartingColor:[[NSColor blackColor] colorWithAlphaComponent:0.32]
                                                       endingColor:[[NSColor blackColor] colorWithAlphaComponent:0.18]];
    [bgGrad drawInBezierPath:bg angle:-90.0];
    [[[NSColor whiteColor] colorWithAlphaComponent:0.12] setStroke];
    bg.lineWidth = 0.8; [bg stroke];

    CGFloat padL = 36, padR = 14, padT = 12, padB = 22;
    CGFloat w = b.size.width - padL - padR, h = b.size.height - padT - padB;
    double minF = log10(25.0), maxF = log10(20000.0), minDb = -14.0, maxDb = 14.0;
    CGFloat (^freqX)(double) = ^CGFloat(double f) { return padL + (CGFloat)((log10(f) - minF) / (maxF - minF)) * w; };
    CGFloat (^dbY)(double)   = ^CGFloat(double db) { return padB + (CGFloat)((fmax(minDb, fmin(maxDb, db)) - minDb) / (maxDb - minDb)) * h; };

    NSDictionary *lblAttr = @{
        NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:9.5 weight:NSFontWeightMedium],
        NSForegroundColorAttributeName: [[NSColor secondaryLabelColor] colorWithAlphaComponent:0.70]
    };
    const double dbTicks[5] = { -12, -6, 0, 6, 12 };
    for (int i = 0; i < 5; ++i) {
        CGFloat y = dbY(dbTicks[i]);
        NSBezierPath *gl = [NSBezierPath bezierPath];
        [gl moveToPoint:NSMakePoint(padL, y)]; [gl lineToPoint:NSMakePoint(padL + w, y)];
        gl.lineWidth = (dbTicks[i] == 0) ? 1.0 : 0.5;
        [[[NSColor whiteColor] colorWithAlphaComponent:(dbTicks[i] == 0 ? 0.22 : 0.08)] setStroke];
        [gl stroke];
        NSString *s = (dbTicks[i] == 0) ? @"0dB" : [NSString stringWithFormat:@"%+.0f", dbTicks[i]];
        [s drawAtPoint:NSMakePoint(6, y - 6) withAttributes:lblAttr];
    }
    const double fTicks[7] = { 60, 120, 250, 1000, 3000, 6000, 12000 };
    for (int i = 0; i < 7; ++i) {
        CGFloat x = freqX(fTicks[i]);
        NSBezierPath *vl = [NSBezierPath bezierPath];
        [vl moveToPoint:NSMakePoint(x, padB)]; [vl lineToPoint:NSMakePoint(x, padB + h)];
        vl.lineWidth = 0.5;
        [[[NSColor whiteColor] colorWithAlphaComponent:0.07] setStroke];
        [vl stroke];
        NSString *s = [NSString stringWithUTF8String:kBandFreqLabels[i]];
        NSSize sz = [s sizeWithAttributes:lblAttr];
        [s drawAtPoint:NSMakePoint(x - sz.width * 0.5, 5) withAttributes:lblAttr];
    }

    CurveBiquad bq[1 + PAD_AUDIO_BANDS];
    curveBiquadHpf(&bq[0], 48000.0, _cfg.hpfHz, 0.70710678);
    curveBiquadLowShelf(&bq[1], 48000.0, kPadAudioBandFreqs[0], kPadAudioBandQs[0], _cfg.bandDb[0]);
    for (int k = 1; k < PAD_AUDIO_BANDS - 1; ++k) curveBiquadPeak(&bq[1 + k], 48000.0, kPadAudioBandFreqs[k], kPadAudioBandQs[k], _cfg.bandDb[k]);
    curveBiquadHighShelf(&bq[PAD_AUDIO_BANDS], 48000.0, kPadAudioBandFreqs[PAD_AUDIO_BANDS - 1], kPadAudioBandQs[PAD_AUDIO_BANDS - 1], _cfg.bandDb[PAD_AUDIO_BANDS - 1]);

    NSBezierPath *curve = [NSBezierPath bezierPath], *fillPath = [NSBezierPath bezierPath];
    CGFloat y0 = dbY(0.0);
    for (int i = 0; i <= 180; ++i) {
        double frac = (double)i / 180.0, f = pow(10.0, minF + frac * (maxF - minF)), totalDb = 0.0;
        if (_cfg.enabled) {
            double rad = 2.0 * M_PI * f / 48000.0;
            totalDb = _cfg.preampDb;
            for (int k = 0; k < 1 + PAD_AUDIO_BANDS; ++k) totalDb += curveBiquadMagDb(&bq[k], rad);
        }
        NSPoint pt = NSMakePoint(padL + (CGFloat)frac * w, dbY(totalDb));
        if (i == 0) { [curve moveToPoint:pt]; [fillPath moveToPoint:NSMakePoint(pt.x, y0)]; [fillPath lineToPoint:pt]; }
        else { [curve lineToPoint:pt]; [fillPath lineToPoint:pt]; }
        if (i == 180) { [fillPath lineToPoint:NSMakePoint(pt.x, y0)]; [fillPath closePath]; }
    }

    NSColor *accent = _cfg.enabled ? [NSColor systemCyanColor] : [NSColor secondaryLabelColor];
    NSGradient *grad = [[NSGradient alloc] initWithStartingColor:[accent colorWithAlphaComponent:0.32]
                                                     endingColor:[[NSColor systemBlueColor] colorWithAlphaComponent:0.02]];
    [grad drawInBezierPath:fillPath angle:-90.0];

    // Subtle neon bloom pass
    if (_cfg.enabled) {
        [[accent colorWithAlphaComponent:0.22] setStroke];
        curve.lineWidth = 6.0; curve.lineJoinStyle = NSLineJoinStyleRound; [curve stroke];
    }
    [accent setStroke];
    curve.lineWidth = 2.2; curve.lineJoinStyle = NSLineJoinStyleRound; [curve stroke];

    if (_cfg.enabled) {
        for (int i = 0; i < PAD_AUDIO_BANDS; ++i) {
            double f = kPadAudioBandFreqs[i], rad = 2.0 * M_PI * f / 48000.0, totalDb = _cfg.preampDb;
            for (int k = 0; k < 1 + PAD_AUDIO_BANDS; ++k) totalDb += curveBiquadMagDb(&bq[k], rad);
            CGFloat cx = freqX(f), cy = dbY(totalDb);
            [[accent colorWithAlphaComponent:0.35] setFill];
            [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(cx - 5.5, cy - 5.5, 11, 11)] fill];
            [[NSColor whiteColor] setFill];
            [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(cx - 2.6, cy - 2.6, 5.2, 5.2)] fill];
        }
    }
}
@end

// ============================================================================
// Touch-safe Status Bar Gesture Overlay
// macOS WindowServer converts Digitizer (Report 3) touches on the menu bar into
// instant synthetic mouseDown+mouseUp (dt=0.000, btns=0) at touch-down. So we
// observe raw Report 3 TipSwitch via IOHIDManager (zero TCC, zero idle wakeups)
// to detect true finger hold duration, while keeping standard mouseDown/mouseUp
// hold detection for trackpad/mouse!
// ============================================================================
static BOOL gHidTouchObserverActive = NO;
static BOOL gHidTouchDown = NO;
static uint64_t gHidTouchSeq = 0;
static NSTimeInterval gHidLastDownTs = 0.0;
static void (^gHidTouchLiftBlock)(uint64_t seq) = nil;
static IOHIDManagerRef gHidMgr = NULL;

static void padHidReportCallback(void *ctx, IOReturn res, void *sender,
                                 IOHIDReportType type, uint32_t rid,
                                 uint8_t *rep, CFIndex len) {
    (void)ctx; (void)res; (void)sender; (void)type;
    if (rid != 3u || !rep || len < 62) return;
    int down = 0;
    for (int i = 0; i < 10; ++i) {
        if (rep[1 + i * 6] & 0x1u) down++;
    }
    BOOL nowDown = (down > 0);
    if (nowDown && !gHidTouchDown) {
        gHidTouchDown = YES;
        gHidTouchSeq++;
        gHidLastDownTs = CFAbsoluteTimeGetCurrent();
    } else if (!nowDown && gHidTouchDown) {
        uint64_t endedSeq = gHidTouchSeq;
        gHidTouchDown = NO;
        if (gHidTouchLiftBlock) gHidTouchLiftBlock(endedSeq);
    }
}

static void startHidTouchObserver(void) {
    if (gHidMgr) return;
    IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!mgr) return;
    CFMutableDictionaryRef match = CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(match, CFSTR(kIOHIDProductKey), CFSTR("Offline HID input probe"));
    IOHIDManagerSetDeviceMatching(mgr, match);
    CFRelease(match);
    IOReturn kr = IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone);
    if (kr == kIOReturnSuccess) {
        IOHIDManagerRegisterInputReportCallback(mgr, padHidReportCallback, NULL);
        IOHIDManagerScheduleWithRunLoop(mgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        gHidMgr = mgr;
        gHidTouchObserverActive = YES;
    } else {
        gHidTouchObserverActive = NO;
        CFRelease(mgr);
    }
}

static void stopHidTouchObserver(void) {
    gHidTouchLiftBlock = nil;
    gHidTouchObserverActive = NO;
    if (gHidMgr) {
        IOHIDManagerUnscheduleFromRunLoop(gHidMgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        IOHIDManagerClose(gHidMgr, kIOHIDOptionsTypeNone);
        CFRelease(gHidMgr);
        gHidMgr = NULL;
    }
}

// External mouse / pointer / trackpad observer + SkyLight background cursor hide
typedef int (*PadSlsConnIdFn)(void);
typedef CGError (*PadSlsSetPropFn)(int cid, int targetCid, CFStringRef key, CFTypeRef value);

static IOHIDManagerRef gPtrMgr = NULL;
static int gExternalPointerCount = 0;
static BOOL gCursorHiddenByUs = NO;
static BOOL gBgCursorPropSet = NO;
static void (^gPointerChangedBlock)(int count) = nil;

static void applySystemCursorHidden(BOOL wantHidden) {
    if (wantHidden == gCursorHiddenByUs) return;
    if (wantHidden) {
        if (!gBgCursorPropSet) {
            void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
            PadSlsConnIdFn getCid = (PadSlsConnIdFn)dlsym(sl ? sl : RTLD_DEFAULT, "SLSMainConnectionID");
            if (!getCid) getCid = (PadSlsConnIdFn)dlsym(RTLD_DEFAULT, "_CGSDefaultConnection");
            PadSlsSetPropFn setProp = (PadSlsSetPropFn)dlsym(sl ? sl : RTLD_DEFAULT, "SLSSetConnectionProperty");
            if (!setProp) setProp = (PadSlsSetPropFn)dlsym(RTLD_DEFAULT, "CGSSetConnectionProperty");
            if (getCid && setProp) {
                int cid = getCid();
                if (cid > 0 && setProp(cid, cid, CFSTR("SetsCursorInBackground"), kCFBooleanTrue) == kCGErrorSuccess) {
                    gBgCursorPropSet = YES;
                }
            }
        }
        if (CGDisplayHideCursor(kCGDirectMainDisplay) == kCGErrorSuccess) {
            gCursorHiddenByUs = YES;
        }
    } else {
        (void)CGDisplayShowCursor(kCGDirectMainDisplay);
        gCursorHiddenByUs = NO;
    }
}

static int countExternalPointers(IOHIDManagerRef mgr, IOHIDDeviceRef excludingDev) {
    if (!mgr) return 0;
    CFSetRef devs = IOHIDManagerCopyDevices(mgr);
    if (!devs) return 0;
    CFIndex n = CFSetGetCount(devs);
    int cnt = 0;
    if (n > 0) {
        const void **vals = (const void **)calloc((size_t)n, sizeof(void *));
        if (vals) {
            CFSetGetValues(devs, vals);
            for (CFIndex i = 0; i < n; ++i) {
                IOHIDDeviceRef d = (IOHIDDeviceRef)vals[i];
                if (excludingDev && d == excludingDev) continue;
                CFStringRef prod = (CFStringRef)IOHIDDeviceGetProperty(d, CFSTR(kIOHIDProductKey));
                if (prod && CFGetTypeID(prod) == CFStringGetTypeID() &&
                    CFStringCompare(prod, CFSTR("Offline HID input probe"), 0) == kCFCompareEqualTo) {
                    continue;
                }
                CFBooleanRef builtIn = (CFBooleanRef)IOHIDDeviceGetProperty(d, CFSTR(kIOHIDBuiltInKey));
                CFStringRef transport = (CFStringRef)IOHIDDeviceGetProperty(d, CFSTR(kIOHIDTransportKey));
                if (builtIn && CFGetTypeID(builtIn) == CFBooleanGetTypeID() && CFBooleanGetValue(builtIn) &&
                    transport && CFGetTypeID(transport) == CFStringGetTypeID() &&
                    CFStringCompare(transport, CFSTR("FIFO"), 0) == kCFCompareEqualTo) {
                    continue;
                }
                cnt++;
            }
            free(vals);
        }
    }
    CFRelease(devs);
    return cnt;
}

static void padPtrMatchedCallback(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)ctx; (void)res; (void)sender; (void)dev;
    gExternalPointerCount = countExternalPointers(gPtrMgr, NULL);
    if (gPointerChangedBlock) gPointerChangedBlock(gExternalPointerCount);
}

static void padPtrRemovedCallback(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)ctx; (void)res; (void)sender;
    gExternalPointerCount = countExternalPointers(gPtrMgr, dev);
    if (gPointerChangedBlock) gPointerChangedBlock(gExternalPointerCount);
}

static void startPointerHidObserver(void) {
    if (gPtrMgr) return;
    IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!mgr) return;
    NSArray *matches = @[
        @{ @(kIOHIDDeviceUsagePageKey): @(0x01), @(kIOHIDDeviceUsageKey): @(0x02) }, // Mouse
        @{ @(kIOHIDDeviceUsagePageKey): @(0x01), @(kIOHIDDeviceUsageKey): @(0x01) }, // Pointer
        @{ @(kIOHIDDeviceUsagePageKey): @(0x0D), @(kIOHIDDeviceUsageKey): @(0x05) }, // TouchPad
    ];
    IOHIDManagerSetDeviceMatchingMultiple(mgr, (__bridge CFArrayRef)matches);
    IOHIDManagerRegisterDeviceMatchingCallback(mgr, padPtrMatchedCallback, NULL);
    IOHIDManagerRegisterDeviceRemovalCallback(mgr, padPtrRemovedCallback, NULL);
    IOHIDManagerScheduleWithRunLoop(mgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
    (void)IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone);
    gPtrMgr = mgr;
    gExternalPointerCount = countExternalPointers(mgr, NULL);
}

static void stopPointerHidObserver(void) {
    gPointerChangedBlock = nil;
    if (gPtrMgr) {
        IOHIDManagerUnscheduleFromRunLoop(gPtrMgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        IOHIDManagerClose(gPtrMgr, kIOHIDOptionsTypeNone);
        CFRelease(gPtrMgr);
        gPtrMgr = NULL;
    }
}

@interface PadStatusTouchView : NSView
@property (weak) NSButton *hostButton;
@property (copy) void (^onShortClick)(void);
@property (copy) void (^onLongPress)(void);
@property (copy) void (^onRightClick)(void);
@property (assign) BOOL pressDown;
@property (assign) BOOL longFired;
@property (assign) BOOL waitingTouchHold;
@property (assign) uint64_t touchWatchSeq;
@property (assign) uint64_t pressSeq;
@property (assign) NSTimeInterval pressStartTs;
@property (assign) NSPoint pressStartPt;
@property (strong) NSTimer *holdTimer;
@end

@implementation PadStatusTouchView
- (NSView *)hitTest:(NSPoint)point {
    return NSPointInRect([self convertPoint:point fromView:self.superview], self.bounds) ? self : nil;
}
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }
- (void)cancelHold {
    if (self.holdTimer) { [self.holdTimer invalidate]; self.holdTimer = nil; }
    self.pressDown = NO;
    self.waitingTouchHold = NO;
    self.pressSeq++;
}
- (void)onHoldTimer:(NSTimer *)t {
    uint64_t seq = [t.userInfo unsignedLongLongValue];
    self.holdTimer = nil;
    if (self.pressSeq != seq) return;
    if (self.waitingTouchHold) {
        if (!gHidTouchDown || gHidTouchSeq != self.touchWatchSeq) {
            self.waitingTouchHold = NO;
            return;
        }
        self.waitingTouchHold = NO;
        self.longFired = YES;
        self.pressDown = NO;
        if (self.hostButton) self.hostButton.highlighted = NO;
        if (self.onLongPress) self.onLongPress();
        return;
    }
    if (!self.pressDown) return;
    self.longFired = YES;
    self.pressDown = NO;
    if (self.hostButton) self.hostButton.highlighted = NO;
    if (self.onLongPress) self.onLongPress();
}
- (void)handleTouchLifted:(uint64_t)endedSeq {
    if (!self.waitingTouchHold || endedSeq != self.touchWatchSeq) return;
    [self cancelHold];
    if (self.hostButton) self.hostButton.highlighted = NO;
    if (self.onShortClick) self.onShortClick();
}
- (void)mouseDown:(NSEvent *)ev {
    if (ev.modifierFlags & NSEventModifierFlagControl) {
        [self cancelHold];
        if (self.onRightClick) self.onRightClick();
        return;
    }
    [self cancelHold];
    self.pressDown = YES;
    self.longFired = NO;
    self.pressStartTs = ev.timestamp;
    self.pressStartPt = [self convertPoint:ev.locationInWindow fromView:nil];
    uint64_t seq = self.pressSeq;
    if (self.hostButton) self.hostButton.highlighted = YES;
    NSTimer *tm = [NSTimer timerWithTimeInterval:0.35 target:self selector:@selector(onHoldTimer:) userInfo:@(seq) repeats:NO];
    [[NSRunLoop mainRunLoop] addTimer:tm forMode:NSRunLoopCommonModes];
    self.holdTimer = tm;
}
- (void)mouseDragged:(NSEvent *)ev {
    if (!self.pressDown || self.waitingTouchHold) return;
    NSPoint pt = [self convertPoint:ev.locationInWindow fromView:nil];
    if (hypot(pt.x - self.pressStartPt.x, pt.y - self.pressStartPt.y) > 32.0) {
        [self cancelHold];
        if (self.hostButton) self.hostButton.highlighted = NO;
    }
}
- (void)mouseUp:(NSEvent *)ev {
    double dt = (self.pressStartTs > 0.0) ? (ev.timestamp - self.pressStartTs) : 0.0;
    BOOL wasLong = self.longFired;
    BOOL wasDown = self.pressDown;
    if (wasLong) {
        [self cancelHold];
        if (self.hostButton) self.hostButton.highlighted = NO;
        return;
    }
    // Synthetic touch click (dt < 0.05s) while finger is still physically on the glass!
    if (wasDown && gHidTouchDown && dt < 0.05) {
        if (self.holdTimer) { [self.holdTimer invalidate]; self.holdTimer = nil; }
        self.pressDown = NO;
        self.waitingTouchHold = YES;
        self.touchWatchSeq = gHidTouchSeq;
        self.pressSeq++;
        uint64_t seq = self.pressSeq;
        NSTimeInterval held = fmax(0.0, CFAbsoluteTimeGetCurrent() - gHidLastDownTs);
        NSTimeInterval remain = fmax(0.05, 0.35 - held);
        NSTimer *tm = [NSTimer timerWithTimeInterval:remain target:self selector:@selector(onHoldTimer:) userInfo:@(seq) repeats:NO];
        [[NSRunLoop mainRunLoop] addTimer:tm forMode:NSRunLoopCommonModes];
        self.holdTimer = tm;
        return;
    }
    [self cancelHold];
    if (self.hostButton) self.hostButton.highlighted = NO;
    if (wasDown && dt >= 0.35) {
        if (self.onLongPress) self.onLongPress();
        return;
    }
    if (wasDown && self.onShortClick) self.onShortClick();
}
- (void)rightMouseDown:(NSEvent *)ev {
    (void)ev;
    [self cancelHold];
    if (self.hostButton) self.hostButton.highlighted = NO;
}
- (void)rightMouseUp:(NSEvent *)ev {
    (void)ev;
    [self cancelHold];
    if (self.hostButton) self.hostButton.highlighted = NO;
    if (self.onRightClick) self.onRightClick();
}
@end

// ============================================================================
// Floating Quick Control Widget Panel (Long-press Menu Bar)
// ============================================================================
@interface PadQuickWidgetPanel : NSPanel
@end
@implementation PadQuickWidgetPanel
- (BOOL)canBecomeKeyWindow  { return YES; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

// ============================================================================
// Main Console Controller
// ============================================================================
@interface PadConsoleDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate> {
    PadAudioConfig _eqCfg;
    AudioDeviceID _audioDevId;
}
@property (strong) NSStatusItem *statusItem;
@property (strong) PadStatusTouchView *statusTouchView;
@property (strong) NSWindow *window;
@property (strong) NSTimer *hwTimer;
@property (strong) NSTimer *audioTimer;
@property (strong) id widgetOutsideMonitor;

// Floating Quick Control Widget
@property (strong) PadQuickWidgetPanel *widgetPanel;
@property (assign) BOOL widgetPinned;
@property (strong) PadGlassButton *wPinBtn;
@property (strong) NSTextField *wHeaderSub;
@property (strong) NSTextField *wPowerBig;
@property (strong) NSTextField *wProtoBadge;
@property (strong) PadGlowBar  *wBattBar;
@property (strong) NSTextField *wBattSub;
@property (strong) NSTextField *wCpuMLabel; @property (strong) NSTextField *wCpuMTemp; @property (strong) PadGlowBar *wCpuMBar;
@property (strong) NSTextField *wCpuPLabel; @property (strong) NSTextField *wCpuPTemp; @property (strong) PadGlowBar *wCpuPBar;
@property (strong) NSTextField *wGpuLabel;  @property (strong) NSTextField *wGpuTemp;  @property (strong) PadGlowBar *wGpuBar;
@property (strong) NSTextField *wMetaLabel;
@property (strong) PadPillSelector *wModeSelector;
@property (strong) PadPillSelector *wHzSelector;
@property (strong) NSTextField *wBrightLabel;
@property (strong) PadHorizSlider *wBrightSlider;
@property (assign) NSTimeInterval wLastBrightWriteAt;
@property (strong) PadCapsuleSwitch *wKeepAwakeSwitch;
@property (strong) PadCapsuleSwitch *wCompactSwitch;
@property (strong) PadCapsuleSwitch *wThermalSwitch;
@property (strong) PadGlassButton *wHudBtn;
@property (strong) PadGlassButton *wDiagBtn;
@property (strong) NSArray<PadNavPill *> *navPills;
@property (strong) NSArray<NSView *> *pages;
@property (assign) NSInteger activePage;

// Page 0: Hardware + Power + Storage
@property (strong) NSTextField *socBadge;
@property (strong) NSTextField *cpuMFreq; @property (strong) NSTextField *cpuMTemp; @property (strong) PadGlowBar *cpuMBar;
@property (strong) NSTextField *cpuPFreq; @property (strong) NSTextField *cpuPTemp; @property (strong) PadGlowBar *cpuPBar;
@property (strong) NSTextField *gpuFreq;  @property (strong) NSTextField *gpuTemp;  @property (strong) PadGlowBar *gpuBar;
@property (strong) NSTextField *gpuCapLabel; @property (strong) NSTextField *gpuCapBadge; @property (strong) PadGlowBar *gpuCapBar;
@property (strong) NSTextField *vpuFreq;  @property (strong) NSTextField *vpuState; @property (strong) PadGlowBar *vpuBar;
@property (strong) NSTextField *thermalUnlockLabel; @property (strong) PadCapsuleSwitch *thermalUnlockSwitch;
@property (strong) NSTextField *perfModeLabel; @property (strong) PadPillSelector *perfModeSelector;
@property (strong) NSTextField *protoBadge; @property (strong) NSTextField *powerBig; @property (strong) NSTextField *powerSub; @property (strong) NSTextField *inputDetail;
@property (strong) NSTextField *tempBig;    @property (strong) NSTextField *tempStatus; @property (strong) NSTextField *cpDetail;
@property (strong) NSTextField *diskHealthBadge;
@property (strong) NSTextField *sysVolLabel;  @property (strong) PadGlowBar *sysVolBar;
@property (strong) NSTextField *dataVolLabel; @property (strong) PadGlowBar *dataVolBar;
@property (strong) NSTextField *diskIoLabel;
@property (strong) NSTextField *netBadge;   @property (strong) NSTextField *netDownLabel; @property (strong) NSTextField *netUpLabel;
@property (strong) PadGlowBar  *netBar;     @property (strong) NSTextField *netTotalLabel;
@property (strong) NSTextField *battDetail; @property (strong) PadGlowBar *battBar;
@property (strong) NSTextField *sysDetail;  @property (strong) NSTextField *dispDetail;
@property (strong) PadCapsuleSwitch *autoHideSwitch;

// Page 1: Modern Pro Acoustic Studio
@property (strong) NSTextField *audioStatusBadge;
@property (strong) PadGlowBar *audioPeakMeter;
@property (strong) PadCapsuleSwitch *audioMasterSwitch;
@property (strong) PadPillSelector *presetSelector;
@property (strong) PadEqCurveView *eqCurveView;
@property (strong) NSMutableArray<PadEqFader *> *bandFaders;
@property (strong) NSMutableArray<NSTextField *> *bandValLabels;
@property (strong) PadHorizSlider *preampSlider; @property (strong) NSTextField *preampLabel;
@property (strong) PadHorizSlider *widthSlider;  @property (strong) NSTextField *widthLabel;
@property (strong) PadPillSelector *hpfSelector;
@property (strong) PadCapsuleSwitch *limiterSwitch;
@property (strong) PadCapsuleSwitch *standbySwitch;

// Page 2: Tablet Quick Tools & Automation
@property (strong) PadPillSelector *refreshRateSelector;
@property (strong) NSTextField *refreshRateBadge;
@property (strong) PadCapsuleSwitch *keepAwakeSwitch;
@property (strong) NSTextField *keepAwakeBadge;
@property (strong) PadCapsuleSwitch *compactMenuSwitch;
@property (strong) PadCapsuleSwitch *hideCursorSwitch;
@property (strong) NSTextField *hideCursorBadge;
@property (strong) PadCapsuleSwitch *autoPowerSwitch;
@property (strong) NSTextField *autoPowerBadge;
@property (strong) PadPillSelector *acModeSelector;
@property (strong) PadPillSelector *battModeSelector;
@property (strong) PadPillSelector *chargeLimitSelector;
@property (strong) NSTextField *chargeLimitBadge;
@property (strong) NSTextField *psciSummaryLabel;
@property (strong) NSTextField *psciSleepLabel;
@property (strong) NSTextField *etaSummaryLabel;
@property (strong) PadGlassButton *hudToggleBtn;
@property (strong) PadGlassButton *diagCopyBtn;
@property (strong) NSTextField *widgetHintLabel;
@property (strong) PadGlassButton *authTouchBtn;

// Runtime state for automation, keep-awake & low-power background polling
@property (assign) IOPMAssertionID keepAwakeAssertion;
@property (assign) BOOL keepAwakeOn;
@property (assign) uint32_t targetRefreshHz;
@property (assign) int lastExternalState;
@property (assign) BOOL chargeLimitAlerted;
@property (assign) double smoothBattMa;
@property (assign) BOOL hwTimerSlow;
@property (assign) int hudPendingTarget;
@property (assign) NSTimeInterval hudPendingUntil;
@property (nonatomic, assign) BattTelemetry lastTelemetry;
@property (copy)   NSString *lastEtaText;

// Sidebar Footer
@property (strong) PadCapsuleSwitch *pinSwitch;
@property (strong) PadCapsuleSwitch *autoStartSwitch;

// Clamshell state
@property (assign) CGDirectDisplayID hiddenBuiltinID;
@property (assign) CGDirectDisplayID knownRealExternalID;
@property (assign) BOOL hideBuiltinFailed;
@property (assign) BOOL configuringPanel;
@property (assign) NSTimeInterval externalFirstSeenAt;
@property (assign) BOOL screensAsleep;
@property (strong) NSTimer *restoreTimer;
@property (assign) NSUInteger restoreAttempts;
@property (assign) NSTimeInterval nextRestoreTime;

- (void)syncExternalClamshell;
- (void)refreshHardware;
- (BOOL)effectiveHudRunning;
- (void)syncHudButtons;
- (void)syncAutoHideCursor;
@end

static void displayReconfigCallback(CGDirectDisplayID d, CGDisplayChangeSummaryFlags f, void *ctx) {
    (void)d;
    const uint64_t generation = __atomic_add_fetch(&displayChangeGeneration, 1, __ATOMIC_ACQ_REL);
    if (f & kCGDisplayBeginConfigurationFlag) return;
    PadConsoleDelegate *del = (__bridge PadConsoleDelegate *)ctx;
    if (!del) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 350 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        if (generation != __atomic_load_n(&displayChangeGeneration, __ATOMIC_ACQUIRE)) return;
        settledDisplayGeneration = generation;
        if (del.screensAsleep) return;
        uint32_t liveHz = readLiveRefreshRateHz();
        if (liveHz && liveHz != del.targetRefreshHz) {
            del.targetRefreshHz = liveHz;
            if (del.refreshRateSelector) del.refreshRateSelector.selectedIndex = hzToSelectorIndex(liveHz);
            if (del.wHzSelector) del.wHzSelector.selectedIndex = hzToSelectorIndex(liveHz);
        }
        [del refreshHardware];
    });
}

@implementation PadConsoleDelegate

- (NSTextField *)makeLabel:(NSString *)text font:(NSFont *)font color:(NSColor *)color frame:(NSRect)frame {
    NSTextField *tf = [[NSTextField alloc] initWithFrame:frame];
    tf.stringValue = text; tf.font = font; tf.textColor = color ?: [NSColor labelColor];
    tf.bezeled = NO; tf.drawsBackground = NO; tf.editable = NO; tf.selectable = NO;
    tf.lineBreakMode = NSLineBreakByTruncatingTail;
    return tf;
}

- (NSView *)makeGlassCard:(NSRect)frame {
    NSBox *box = [[NSBox alloc] initWithFrame:frame];
    box.boxType = NSBoxCustom; box.cornerRadius = 14.0; box.borderWidth = 0.8;
    box.borderColor = [[NSColor whiteColor] colorWithAlphaComponent:0.13];
    box.fillColor = [[NSColor controlBackgroundColor] colorWithAlphaComponent:0.44];
    box.titlePosition = NSNoTitle;
    return box;
}

// ============================================================================
// Audio Config Load / Push / Sync
// ============================================================================
- (void)loadInitialAudioConfig {
    padAudioDefaultConfig(&_eqCfg);
    _audioDevId = findShengDevice();
    FILE *fp = fopen(PAD_AUDIO_CFG_PATH, "r");
    if (fp) {
        char buf[256] = {0};
        if (fread(buf, 1, sizeof(buf) - 1, fp) > 0) (void)padAudioParseConfig(buf, &_eqCfg);
        fclose(fp); return;
    }
    if (_audioDevId != kAudioObjectUnknown) {
        AudioObjectPropertyAddress addr = { PAD_AUDIO_PROP_EQ, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        CFStringRef cf = NULL; UInt32 sz = sizeof(cf);
        if (AudioObjectGetPropertyData(_audioDevId, &addr, 0, NULL, &sz, &cf) == noErr && cf) {
            char buf[256] = {0};
            if (CFStringGetCString(cf, buf, sizeof(buf), kCFStringEncodingUTF8)) (void)padAudioParseConfig(buf, &_eqCfg);
            CFRelease(cf);
        }
    }
}

- (void)pushAudioConfigLive {
    padAudioSanitize(&_eqCfg);
    char buf[256] = {0};
    padAudioFormatConfig(&_eqCfg, buf, sizeof(buf));
    FILE *fp = fopen(PAD_AUDIO_CFG_PATH, "w");
    if (fp) { fputs(buf, fp); fputc('\n', fp); fclose(fp); chmod(PAD_AUDIO_CFG_PATH, 0666); }
    if (_audioDevId == kAudioObjectUnknown) _audioDevId = findShengDevice();
    if (_audioDevId != kAudioObjectUnknown) {
        AudioObjectPropertyAddress addr = { PAD_AUDIO_PROP_EQ, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        CFStringRef cf = CFStringCreateWithCString(kCFAllocatorDefault, buf, kCFStringEncodingUTF8);
        if (cf) { (void)AudioObjectSetPropertyData(_audioDevId, &addr, 0, NULL, sizeof(cf), &cf); CFRelease(cf); }
    }
    [self.eqCurveView updateWithConfig:_eqCfg];
}

- (void)syncAudioUIFromConfig {
    BOOL en = (_eqCfg.enabled != 0);
    self.audioMasterSwitch.on = en;
    self.presetSelector.selectedIndex = (_eqCfg.presetIndex >= 0 && _eqCfg.presetIndex < 6) ? _eqCfg.presetIndex : -1;
    self.presetSelector.dimmed = !en;
    for (int i = 0; i < PAD_AUDIO_BANDS; ++i) {
        self.bandFaders[i].val = _eqCfg.bandDb[i];
        self.bandFaders[i].dimmed = !en;
        self.bandValLabels[i].stringValue = [NSString stringWithFormat:@"%+.1f", _eqCfg.bandDb[i]];
        self.bandValLabels[i].textColor = !en ? [NSColor tertiaryLabelColor] : (_eqCfg.bandDb[i] >= 0 ? [NSColor systemCyanColor] : [NSColor systemOrangeColor]);
    }
    self.preampSlider.val = _eqCfg.preampDb; self.preampSlider.dimmed = !en;
    self.preampLabel.stringValue = [NSString stringWithFormat:@"%+.1f dB", _eqCfg.preampDb];
    self.widthSlider.val = _eqCfg.stereoWidth * 100.0; self.widthSlider.dimmed = !en;
    self.widthLabel.stringValue = [NSString stringWithFormat:@"%.0f%%", _eqCfg.stereoWidth * 100.0];

    int hIdx = 1;
    if (_eqCfg.hpfHz < 20.0f) hIdx = 0; else if (_eqCfg.hpfHz <= 42.0f) hIdx = 1;
    else if (_eqCfg.hpfHz <= 60.0f) hIdx = 2; else if (_eqCfg.hpfHz <= 85.0f) hIdx = 3; else hIdx = 4;
    self.hpfSelector.selectedIndex = hIdx; self.hpfSelector.dimmed = !en;
    self.limiterSwitch.on = (_eqCfg.limiterOn != 0); self.limiterSwitch.dimmed = !en;
    self.standbySwitch.on = (_eqCfg.standbyOn != 0);
    [self.eqCurveView updateWithConfig:_eqCfg];
}

// ============================================================================
// Page 0: Hardware + Fast-Charge + UFS 4.0 Storage + Display
// ============================================================================
- (NSView *)buildHardwarePage:(NSRect)frame {
    NSView *v = [[NSView alloc] initWithFrame:frame];
    CGFloat pw = frame.size.width, ph = frame.size.height, fullW = pw - 40.0;

    [v addSubview:[self makeLabel:@"硬件监控与快充电源" font:[NSFont systemFontOfSize:20 weight:NSFontWeightBold] color:[NSColor labelColor] frame:NSMakeRect(22, ph - 40, 320, 26)]];
    [v addSubview:[self makeLabel:@"SM8850P · Adreno 840 · Iris VPU 4.0 · SuperVOOC 双泵 · UFS 4.0 · Wi-Fi 7" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(22, ph - 60, 560, 16)]];

    // Card 1: CPU, GPU, frequency cap, VPU, 4-Mode Scheduler & Thermal Wall Unlock
    CGFloat gap = 10.0;
    CGFloat c0H = 330.0, y1 = ph - 68.0 - c0H;
    NSView *c0 = [self makeGlassCard:NSMakeRect(20, y1, fullW, c0H)];
    [v addSubview:c0];
    CGFloat cw = c0.bounds.size.width;
    [c0 addSubview:[self makeLabel:@"CPU / GPU / VPU 实时性能监控" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, 304, 260, 16)]];
    self.socBadge = [self makeLabel:@"SM8850P" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(cw - 260, 304, 244, 16)];
    self.socBadge.alignment = NSTextAlignmentRight;
    [c0 addSubview:self.socBadge];

    self.cpuMFreq = [self makeLabel:@"CPU 中核 (6×M): ---- / 3630 MHz   负载 --%" font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 278, cw - 115, 16)];
    [c0 addSubview:self.cpuMFreq];
    self.cpuMTemp = [self makeLabel:@"--.-°C" font:[NSFont monospacedDigitSystemFontOfSize:13 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(cw - 96, 277, 80, 18)];
    self.cpuMTemp.alignment = NSTextAlignmentRight;
    [c0 addSubview:self.cpuMTemp];
    self.cpuMBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(16, 266, cw - 32, 6)];
    [c0 addSubview:self.cpuMBar];

    self.cpuPFreq = [self makeLabel:@"CPU 大核 (2×P): ---- / 4400 MHz   负载 --%" font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 234, cw - 115, 16)];
    [c0 addSubview:self.cpuPFreq];
    self.cpuPTemp = [self makeLabel:@"--.-°C" font:[NSFont monospacedDigitSystemFontOfSize:13 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(cw - 96, 233, 80, 18)];
    self.cpuPTemp.alignment = NSTextAlignmentRight;
    [c0 addSubview:self.cpuPTemp];
    self.cpuPBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(16, 222, cw - 32, 6)];
    self.cpuPBar.startColor = [NSColor systemIndigoColor]; self.cpuPBar.endColor = [NSColor systemCyanColor];
    [c0 addSubview:self.cpuPBar];

    self.gpuFreq = [self makeLabel:@"GPU Adreno 840: ---- / 1200 MHz   占用 --%" font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 190, cw - 115, 16)];
    [c0 addSubview:self.gpuFreq];
    self.gpuTemp = [self makeLabel:@"--.-°C" font:[NSFont monospacedDigitSystemFontOfSize:13 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(cw - 96, 189, 80, 18)];
    self.gpuTemp.alignment = NSTextAlignmentRight;
    [c0 addSubview:self.gpuTemp];
    self.gpuBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(16, 178, cw - 32, 6)];
    self.gpuBar.startColor = [NSColor systemTealColor]; self.gpuBar.endColor = [NSColor systemGreenColor];
    [c0 addSubview:self.gpuBar];

    self.gpuCapLabel = [self makeLabel:@"GPU 调频上限   等待内核遥测" font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 146, cw - 115, 16)];
    [c0 addSubview:self.gpuCapLabel];
    self.gpuCapBadge = [self makeLabel:@"待机" font:[NSFont systemFontOfSize:12 weight:NSFontWeightBold] color:[NSColor systemOrangeColor] frame:NSMakeRect(cw - 96, 145, 80, 18)];
    self.gpuCapBadge.alignment = NSTextAlignmentRight;
    [c0 addSubview:self.gpuCapBadge];
    self.gpuCapBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(16, 134, cw - 32, 6)];
    self.gpuCapBar.startColor = [NSColor systemOrangeColor]; self.gpuCapBar.endColor = [NSColor systemPinkColor];
    [c0 addSubview:self.gpuCapBar];

    self.vpuFreq = [self makeLabel:@"VPU Iris 4.0:   检测中..." font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 102, cw - 115, 16)];
    [c0 addSubview:self.vpuFreq];
    self.vpuState = [self makeLabel:@"待机" font:[NSFont systemFontOfSize:12 weight:NSFontWeightBold] color:[NSColor systemCyanColor] frame:NSMakeRect(cw - 96, 101, 80, 18)];
    self.vpuState.alignment = NSTextAlignmentRight;
    [c0 addSubview:self.vpuState];
    self.vpuBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(16, 90, cw - 32, 6)];
    self.vpuBar.startColor = [NSColor systemPurpleColor]; self.vpuBar.endColor = [NSColor systemCyanColor];
    [c0 addSubview:self.vpuBar];

    NSBox *thDiv = [[NSBox alloc] initWithFrame:NSMakeRect(16, 81, cw - 32, 1)];
    thDiv.boxType = NSBoxCustom; thDiv.borderWidth = 0; thDiv.fillColor = [[NSColor whiteColor] colorWithAlphaComponent:0.09];
    [c0 addSubview:thDiv];

    self.perfModeLabel = [self makeLabel:@"性能调度模式（均衡 · 日常推荐）" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 51, cw - 296, 16)];
    [c0 addSubview:self.perfModeLabel];
    self.perfModeSelector = [[PadPillSelector alloc] initWithFrame:NSMakeRect(cw - 272, 45, 256, 28) items:@[@"省电", @"均衡", @"性能", @"极致"]];
    self.perfModeSelector.selectedIndex = 1;
    self.perfModeSelector.target = self; self.perfModeSelector.action = @selector(onPerfModeChanged:);
    [c0 addSubview:self.perfModeSelector];

    self.thermalUnlockLabel = [self makeLabel:@"解锁 CPU/GPU 温度墙（标准温控模式）" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 11, cw - 82, 16)];
    [c0 addSubview:self.thermalUnlockLabel];
    self.thermalUnlockSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(cw - 56, 8, 40, 22)];
    self.thermalUnlockSwitch.onColor = [NSColor systemOrangeColor];
    self.thermalUnlockSwitch.target = self; self.thermalUnlockSwitch.action = @selector(toggleThermalUnlock:);
    [c0 addSubview:self.thermalUnlockSwitch];

    // Row 2: Power (left 56%) + Battery Temp / Charge Pump (right 44%)
    CGFloat leftW = floor((fullW - gap) * 0.56), rightW = fullW - gap - leftW;
    CGFloat row2H = 126.0, row2Y = y1 - gap - row2H;

    NSView *c1 = [self makeGlassCard:NSMakeRect(20, row2Y, leftW, row2H)];
    [v addSubview:c1];
    [c1 addSubview:[self makeLabel:@"快充与实时功率" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(14, 102, 106, 16)]];
    self.protoBadge = [self makeLabel:@"检测中..." font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(118, 102, leftW - 132, 16)];
    self.protoBadge.alignment = NSTextAlignmentRight;
    [c1 addSubview:self.protoBadge];
    self.powerBig = [self makeLabel:@"0.00 W" font:[NSFont monospacedDigitSystemFontOfSize:30 weight:NSFontWeightBold] color:[NSColor labelColor] frame:NSMakeRect(14, 56, leftW - 28, 36)];
    [c1 addSubview:self.powerBig];
    self.powerSub = [self makeLabel:@"电池端: -- V  |  -- mA" font:[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(14, 32, leftW - 28, 16)];
    [c1 addSubview:self.powerSub];
    self.inputDetail = [self makeLabel:@"输入端: --" font:[NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(14, 10, leftW - 28, 16)];
    [c1 addSubview:self.inputDetail];

    NSView *c2 = [self makeGlassCard:NSMakeRect(20 + leftW + gap, row2Y, rightW, row2H)];
    [v addSubview:c2];
    [c2 addSubview:[self makeLabel:@"电池温度与电荷泵" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(14, 102, 116, 16)]];
    self.tempStatus = [self makeLabel:@"正常" font:[NSFont systemFontOfSize:11 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(122, 102, rightW - 136, 16)];
    self.tempStatus.alignment = NSTextAlignmentRight;
    [c2 addSubview:self.tempStatus];
    self.tempBig = [self makeLabel:@"--.- °C" font:[NSFont monospacedDigitSystemFontOfSize:30 weight:NSFontWeightBold] color:[NSColor labelColor] frame:NSMakeRect(14, 56, rightW - 28, 36)];
    [c2 addSubview:self.tempBig];
    self.cpDetail = [self makeLabel:@"SC8547D 双泵: --" font:[NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(14, 12, rightW - 28, 34)];
    self.cpDetail.maximumNumberOfLines = 2; self.cpDetail.lineBreakMode = NSLineBreakByWordWrapping;
    [c2 addSubview:self.cpDetail];

    // Row 3: Storage Capacity & UFS 4.0 Disk Status
    CGFloat row3H = 124.0, row3Y = row2Y - gap - row3H;
    NSView *cDisk = [self makeGlassCard:NSMakeRect(20, row3Y, fullW, row3H)];
    [v addSubview:cDisk];
    [cDisk addSubview:[self makeLabel:@"存储容量与硬盘状态" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, 100, 180, 16)]];
    self.diskHealthBadge = [self makeLabel:@"UFS 4.0 固态 · 状态检测中" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(cw - 280, 100, 264, 16)];
    self.diskHealthBadge.alignment = NSTextAlignmentRight;
    [cDisk addSubview:self.diskHealthBadge];

    self.sysVolLabel = [self makeLabel:@"系统盘 (macOS Data): 检测中..." font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 77, cw - 32, 16)];
    [cDisk addSubview:self.sysVolLabel];
    self.sysVolBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(16, 66, cw - 32, 6)];
    self.sysVolBar.startColor = [NSColor systemBlueColor]; self.sysVolBar.endColor = [NSColor systemCyanColor];
    [cDisk addSubview:self.sysVolBar];

    self.dataVolLabel = [self makeLabel:@"数据盘 (MacData): 检测中..." font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 43, cw - 32, 16)];
    [cDisk addSubview:self.dataVolLabel];
    self.dataVolBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(16, 32, cw - 32, 6)];
    self.dataVolBar.startColor = [NSColor systemPurpleColor]; self.dataVolBar.endColor = [NSColor systemCyanColor];
    [cDisk addSubview:self.dataVolBar];

    self.diskIoLabel = [self makeLabel:@"实时吞吐: 读 0.0 MB/s · 写 0.0 MB/s" font:[NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, 10, cw - 32, 16)];
    [cDisk addSubview:self.diskIoLabel];

    // Row 4: Dedicated Standalone Network Transfer Card
    CGFloat row4H = 104.0, row4Y = row3Y - gap - row4H;
    NSView *cNet = [self makeGlassCard:NSMakeRect(20, row4Y, fullW, row4H)];
    [v addSubview:cNet];
    [cNet addSubview:[self makeLabel:@"网络传输状态" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, 80, 140, 16)]];
    self.netBadge = [self makeLabel:@"网络检测中..." font:[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightBold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(cw - 300, 80, 284, 16)];
    self.netBadge.alignment = NSTextAlignmentRight;
    [cNet addSubview:self.netBadge];

    self.netDownLabel = [self makeLabel:@"↓ 下载速率:     0  B/s" font:[NSFont monospacedDigitSystemFontOfSize:14 weight:NSFontWeightBold] color:[NSColor systemCyanColor] frame:NSMakeRect(16, 52, (cw - 32) * 0.5, 20)];
    [cNet addSubview:self.netDownLabel];
    self.netUpLabel = [self makeLabel:@"↑ 上传速率:     0  B/s" font:[NSFont monospacedDigitSystemFontOfSize:14 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(16 + (cw - 32) * 0.5, 52, (cw - 32) * 0.5, 20)];
    self.netUpLabel.alignment = NSTextAlignmentRight;
    [cNet addSubview:self.netUpLabel];

    self.netBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(16, 36, cw - 32, 6)];
    self.netBar.startColor = [NSColor systemCyanColor]; self.netBar.endColor = [NSColor systemBlueColor];
    [cNet addSubview:self.netBar];

    self.netTotalLabel = [self makeLabel:@"累计接收: 0.00 GB   |   累计发送: 0.00 GB   |   接口: en0" font:[NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, 11, cw - 32, 16)];
    [cNet addSubview:self.netTotalLabel];

    // Row 5: Battery Health, System Resources & External Display
    CGFloat c3H = row4Y - gap - 14.0;
    NSView *c3 = [self makeGlassCard:NSMakeRect(20, 14, fullW, c3H)];
    [v addSubview:c3];
    [c3 addSubview:[self makeLabel:@"电池健康、系统资源与外接显示" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, c3H - 24, 240, 16)]];
    self.battDetail = [self makeLabel:@"电池: --%" font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, c3H - 45, cw - 32, 16)];
    [c3 addSubview:self.battDetail];
    self.battBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(16, c3H - 57, cw - 32, 6)];
    self.battBar.startColor = [NSColor systemGreenColor]; self.battBar.endColor = [NSColor systemMintColor];
    [c3 addSubview:self.battBar];
    self.sysDetail = [self makeLabel:@"CPU 总占用: --%  |  内存: -- / -- GB" font:[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, c3H - 78, cw - 32, 16)];
    [c3 addSubview:self.sysDetail];
    self.dispDetail = [self makeLabel:@"屏幕: --" font:[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, c3H - 96, cw - 32, 16)];
    [c3 addSubview:self.dispDetail];

    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    if ([ud objectForKey:@"AutoHideBuiltinOnExternal"] == nil) [ud setBool:YES forKey:@"AutoHideBuiltinOnExternal"];
    [c3 addSubview:[self makeLabel:@"外接显示器时自动隐藏平板内建副屏（锁定单屏省算力）" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 11, cw - 80, 16)]];
    self.autoHideSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(cw - 56, 8, 40, 22)];
    self.autoHideSwitch.on = [ud boolForKey:@"AutoHideBuiltinOnExternal"];
    self.autoHideSwitch.target = self; self.autoHideSwitch.action = @selector(toggleAutoHide:);
    [c3 addSubview:self.autoHideSwitch];

    return v;
}

// ============================================================================
// Page 1: Modern Pro-Audio Studio (ZERO Ancient Aqua Controls!)
// ============================================================================
- (NSView *)buildAudioPage:(NSRect)frame {
    NSView *v = [[NSView alloc] initWithFrame:frame];
    CGFloat pw = frame.size.width, ph = frame.size.height, fullW = pw - 40.0;

    // Top Header + Live Amp Status + Sleek Glowing Level Meter + Capsule DSP Toggle
    [v addSubview:[self makeLabel:@"6 扬声器声学调音台" font:[NSFont systemFontOfSize:20 weight:NSFontWeightBold] color:[NSColor labelColor] frame:NSMakeRect(22, ph - 44, 240, 26)]];
    self.audioStatusBadge = [self makeLabel:@"正在连接内建 6 扬声器..." font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(22, ph - 66, 300, 16)];
    [v addSubview:self.audioStatusBadge];

    self.audioPeakMeter = [[PadGlowBar alloc] initWithFrame:NSMakeRect(330, ph - 62, 160, 8)];
    self.audioPeakMeter.startColor = [NSColor systemCyanColor]; self.audioPeakMeter.endColor = [NSColor systemGreenColor];
    [v addSubview:self.audioPeakMeter];

    [v addSubview:[self makeLabel:@"DSP 引擎" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(pw - 126, ph - 41, 58, 16)]];
    self.audioMasterSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(pw - 64, ph - 44, 44, 24)];
    self.audioMasterSwitch.onColor = [NSColor systemCyanColor];
    self.audioMasterSwitch.target = self; self.audioMasterSwitch.action = @selector(onAudioMasterToggle:);
    [v addSubview:self.audioMasterSwitch];

    // Floating Glass Preset Pill Selector
    NSMutableArray<NSString *> *presetTitles = [NSMutableArray arrayWithCapacity:6];
    for (int i = 0; i < 6; ++i) [presetTitles addObject:[NSString stringWithUTF8String:kPresets[i].name]];
    self.presetSelector = [[PadPillSelector alloc] initWithFrame:NSMakeRect(20, ph - 110, fullW, 34) items:presetTitles];
    self.presetSelector.target = self; self.presetSelector.action = @selector(onPresetChanged:);
    [v addSubview:self.presetSelector];

    // Neon Bloom Frequency Response Curve
    self.eqCurveView = [[PadEqCurveView alloc] initWithFrame:NSMakeRect(20, ph - 278, fullW, 156)];
    [v addSubview:self.eqCurveView];

    // 7-Band Pro Studio Vertical Faders Card
    NSView *eqCard = [self makeGlassCard:NSMakeRect(20, ph - 504, fullW, 214)];
    [v addSubview:eqCard];
    CGFloat eqW = eqCard.bounds.size.width;
    self.bandFaders = [NSMutableArray arrayWithCapacity:PAD_AUDIO_BANDS];
    self.bandValLabels = [NSMutableArray arrayWithCapacity:PAD_AUDIO_BANDS];
    CGFloat colW = (eqW - 24.0) / PAD_AUDIO_BANDS;
    for (int i = 0; i < PAD_AUDIO_BANDS; ++i) {
        CGFloat cx = 12.0 + i * colW;
        NSTextField *val = [self makeLabel:@"+0.0" font:[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightBold] color:[NSColor systemCyanColor] frame:NSMakeRect(cx, 186, colW, 16)];
        val.alignment = NSTextAlignmentCenter;
        [eqCard addSubview:val];
        [self.bandValLabels addObject:val];

        PadEqFader *fader = [[PadEqFader alloc] initWithFrame:NSMakeRect(cx + colW * 0.5 - 18, 46, 36, 136)];
        fader.minVal = -12.0; fader.maxVal = 12.0; fader.val = 0.0; fader.bandIndex = i;
        fader.target = self; fader.action = @selector(onBandFader:);
        [eqCard addSubview:fader];
        [self.bandFaders addObject:fader];

        NSTextField *freq = [self makeLabel:[NSString stringWithUTF8String:kBandFreqLabels[i]] font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightSemibold] color:[NSColor labelColor] frame:NSMakeRect(cx, 25, colW, 16)];
        freq.alignment = NSTextAlignmentCenter;
        [eqCard addSubview:freq];

        NSTextField *role = [self makeLabel:[NSString stringWithUTF8String:kBandRoleLabels[i]] font:[NSFont systemFontOfSize:10 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(cx, 8, colW, 14)];
        role.alignment = NSTextAlignmentCenter;
        [eqCard addSubview:role];
    }

    // Bottom Pro Controls Glass Card
    CGFloat proH = ph - 532;
    NSView *proCard = [self makeGlassCard:NSMakeRect(20, 16, fullW, proH)];
    [v addSubview:proCard];
    CGFloat pcw = proCard.bounds.size.width;

    // Row 1: Preamp + Stereo Width (Modern Horizontal Glass Sliders)
    [proCard addSubview:[self makeLabel:@"前级增益" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, proH - 36, 56, 16)]];
    self.preampSlider = [[PadHorizSlider alloc] initWithFrame:NSMakeRect(76, proH - 39, 155, 22)];
    self.preampSlider.minVal = -12.0; self.preampSlider.maxVal = 9.0; self.preampSlider.defaultVal = 0.0; self.preampSlider.step = 0.5;
    self.preampSlider.target = self; self.preampSlider.action = @selector(onPreampChanged:);
    [proCard addSubview:self.preampSlider];
    self.preampLabel = [self makeLabel:@"0.0 dB" font:[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightSemibold] color:[NSColor labelColor] frame:NSMakeRect(236, proH - 36, 58, 16)];
    [proCard addSubview:self.preampLabel];

    [proCard addSubview:[self makeLabel:@"声场宽度" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(310, proH - 36, 56, 16)]];
    self.widthSlider = [[PadHorizSlider alloc] initWithFrame:NSMakeRect(370, proH - 39, 168, 22)];
    self.widthSlider.minVal = 50.0; self.widthSlider.maxVal = 180.0; self.widthSlider.defaultVal = 100.0; self.widthSlider.step = 5.0;
    self.widthSlider.target = self; self.widthSlider.action = @selector(onWidthChanged:);
    [proCard addSubview:self.widthSlider];
    self.widthLabel = [self makeLabel:@"115%" font:[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightSemibold] color:[NSColor labelColor] frame:NSMakeRect(544, proH - 36, 48, 16)];
    [proCard addSubview:self.widthLabel];

    // Row 2: HPF Pill Selector + Soft Limiter Switch + Action Pill Buttons
    [proCard addSubview:[self makeLabel:@"高通保护" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, proH - 78, 56, 16)]];
    self.hpfSelector = [[PadPillSelector alloc] initWithFrame:NSMakeRect(76, proH - 84, 240, 28) items:@[@"关闭", @"35Hz", @"50Hz", @"70Hz", @"100Hz"]];
    self.hpfSelector.target = self; self.hpfSelector.action = @selector(onHpfChanged:);
    [proCard addSubview:self.hpfSelector];

    [proCard addSubview:[self makeLabel:@"防破音限幅" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(334, proH - 78, 68, 16)]];
    self.limiterSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(406, proH - 81, 40, 22)];
    self.limiterSwitch.target = self; self.limiterSwitch.action = @selector(onAudioFlagsChanged:);
    [proCard addSubview:self.limiterSwitch];

    PadGlassButton *testBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(pcw - 134, proH - 84, 56, 28)];
    testBtn.title = @"试听"; testBtn.target = self; testBtn.action = @selector(onTestSound:);
    [proCard addSubview:testBtn];

    PadGlassButton *resetBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(pcw - 72, proH - 84, 56, 28)];
    resetBtn.title = @"重置"; resetBtn.target = self; resetBtn.action = @selector(onResetAudio:);
    [proCard addSubview:resetBtn];

    // Row 3: Anti-Buzz Auto-Standby Glass Row
    NSBox *div = [[NSBox alloc] initWithFrame:NSMakeRect(16, 48, pcw - 32, 1)];
    div.boxType = NSBoxCustom; div.borderWidth = 0; div.fillColor = [[NSColor whiteColor] colorWithAlphaComponent:0.09];
    [proCard addSubview:div];

    [proCard addSubview:[self makeLabel:@"无声 1.5 秒自动关闭 6 颗扬声器功放（物理断电 · 彻底消除待机滋滋声 · 双击推子归零）" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 17, pcw - 80, 18)]];
    self.standbySwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(pcw - 56, 15, 40, 22)];
    self.standbySwitch.onColor = [NSColor systemGreenColor];
    self.standbySwitch.target = self; self.standbySwitch.action = @selector(onAudioFlagsChanged:);
    [proCard addSubview:self.standbySwitch];

    return v;
}

// ============================================================================
// Page 2: Tablet Quick Tools, Refresh Rate, Power Automation & Diagnostics
// ============================================================================
- (NSView *)buildToolsPage:(NSRect)frame {
    NSView *v = [[NSView alloc] initWithFrame:frame];
    CGFloat pw = frame.size.width, ph = frame.size.height, fullW = pw - 40.0;
    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];

    [v addSubview:[self makeLabel:@"平板快捷工具与自动化" font:[NSFont systemFontOfSize:20 weight:NSFontWeightBold] color:[NSColor labelColor] frame:NSMakeRect(22, ph - 40, 320, 26)]];
    [v addSubview:[self makeLabel:@"独立刷新率 · 插拔电自动切模式 · 充电提醒 · 防休眠 · 悬浮 HUD · PSCI 深睡遥测" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(22, ph - 60, 560, 16)]];

    CGFloat gap = 12.0;

    // Card 1: Refresh Rate, Keep Awake, Menu Bar & Auto-Hide Cursor
    CGFloat c1H = 202.0, y1 = ph - 72.0 - c1H;
    NSView *c1 = [self makeGlassCard:NSMakeRect(20, y1, fullW, c1H)];
    [v addSubview:c1];
    CGFloat cw = c1.bounds.size.width;
    [c1 addSubview:[self makeLabel:@"屏幕刷新率、防休眠与指针" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, c1H - 26, 220, 16)]];
    self.refreshRateBadge = [self makeLabel:@"DPU 动态刷新率 · 当前 120 Hz" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightBold] color:[NSColor systemCyanColor] frame:NSMakeRect(cw - 250, c1H - 26, 234, 16)];
    self.refreshRateBadge.alignment = NSTextAlignmentRight;
    [c1 addSubview:self.refreshRateBadge];

    [c1 addSubview:[self makeLabel:@"屏幕刷新率（独立设置，日常建议 90 Hz）" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, c1H - 60, cw - 300, 16)]];
    self.refreshRateSelector = [[PadPillSelector alloc] initWithFrame:NSMakeRect(cw - 276, c1H - 66, 260, 28) items:@[@"60 Hz", @"90 Hz", @"120 Hz", @"144 Hz"]];
    NSInteger savedHz = [ud integerForKey:@"IcelandRefreshHz"];
    self.targetRefreshHz = (savedHz == 60 || savedHz == 90 || savedHz == 120 || savedHz == 144) ? (uint32_t)savedHz : 120u;
    self.refreshRateSelector.selectedIndex = (self.targetRefreshHz == 60u) ? 0 : (self.targetRefreshHz == 90u ? 1 : (self.targetRefreshHz == 120u ? 2 : 3));
    self.refreshRateSelector.target = self; self.refreshRateSelector.action = @selector(onRefreshRateChanged:);
    [c1 addSubview:self.refreshRateSelector];

    NSBox *d1 = [[NSBox alloc] initWithFrame:NSMakeRect(16, c1H - 80, cw - 32, 1)];
    d1.boxType = NSBoxCustom; d1.borderWidth = 0; d1.fillColor = [[NSColor whiteColor] colorWithAlphaComponent:0.08];
    [c1 addSubview:d1];

    self.keepAwakeBadge = [self makeLabel:@"保持亮屏防休眠（下载大文件 / 当副屏时防自动息屏）" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 88, cw - 82, 16)];
    [c1 addSubview:self.keepAwakeBadge];
    self.keepAwakeSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(cw - 56, 85, 40, 22)];
    self.keepAwakeSwitch.onColor = [NSColor systemOrangeColor];
    self.keepAwakeSwitch.target = self; self.keepAwakeSwitch.action = @selector(toggleKeepAwake:);
    [c1 addSubview:self.keepAwakeSwitch];

    [c1 addSubview:[self makeLabel:@"菜单栏精简显示（仅显示实时功率与电量，隐藏温度）" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 52, cw - 82, 16)]];
    self.compactMenuSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(cw - 56, 49, 40, 22)];
    self.compactMenuSwitch.on = [ud boolForKey:@"CompactMenuBar"];
    self.compactMenuSwitch.target = self; self.compactMenuSwitch.action = @selector(toggleCompactMenu:);
    [c1 addSubview:self.compactMenuSwitch];

    if ([ud objectForKey:@"AutoHideCursorNoMouse"] == nil) [ud setBool:YES forKey:@"AutoHideCursorNoMouse"];
    self.hideCursorBadge = [self makeLabel:@"无鼠标时自动隐藏指针（检测中...）" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 16, cw - 82, 16)];
    [c1 addSubview:self.hideCursorBadge];
    self.hideCursorSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(cw - 56, 13, 40, 22)];
    self.hideCursorSwitch.onColor = [NSColor systemCyanColor];
    self.hideCursorSwitch.on = [ud boolForKey:@"AutoHideCursorNoMouse"];
    self.hideCursorSwitch.target = self; self.hideCursorSwitch.action = @selector(toggleAutoHideCursor:);
    [c1 addSubview:self.hideCursorSwitch];

    // Card 2: Plug/Unplug Automation & Charge Limit Alert
    CGFloat c2H = 214.0, y2 = y1 - gap - c2H;
    NSView *c2 = [self makeGlassCard:NSMakeRect(20, y2, fullW, c2H)];
    [v addSubview:c2];
    [c2 addSubview:[self makeLabel:@"供电场景自动化与充电保护" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, c2H - 26, 220, 16)]];
    self.autoPowerBadge = [self makeLabel:@"未开启" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightBold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(cw - 240, c2H - 26, 224, 16)];
    self.autoPowerBadge.alignment = NSTextAlignmentRight;
    [c2 addSubview:self.autoPowerBadge];

    [c2 addSubview:[self makeLabel:@"插拔充电器时只切换调度模式" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, c2H - 58, cw - 82, 16)]];
    self.autoPowerSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(cw - 56, c2H - 61, 40, 22)];
    self.autoPowerSwitch.on = [ud boolForKey:@"AutoPowerProfile"];
    self.autoPowerSwitch.target = self; self.autoPowerSwitch.action = @selector(onAutoPowerChanged:);
    [c2 addSubview:self.autoPowerSwitch];

    [c2 addSubview:[self makeLabel:@"插电时的调度模式" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, c2H - 98, cw - 270, 16)]];
    self.acModeSelector = [[PadPillSelector alloc] initWithFrame:NSMakeRect(cw - 246, c2H - 104, 230, 26) items:@[@"均衡", @"性能", @"极致"]];
    NSInteger acIdx = ([ud objectForKey:@"AutoAcModeIdx"] != nil) ? [ud integerForKey:@"AutoAcModeIdx"] : 0;
    self.acModeSelector.selectedIndex = (acIdx >= 0 && acIdx < 3) ? acIdx : 0;
    self.acModeSelector.target = self; self.acModeSelector.action = @selector(onAutoPowerChanged:);
    [c2 addSubview:self.acModeSelector];

    [c2 addSubview:[self makeLabel:@"使用电池时的调度模式" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, c2H - 138, cw - 270, 16)]];
    self.battModeSelector = [[PadPillSelector alloc] initWithFrame:NSMakeRect(cw - 246, c2H - 144, 230, 26) items:@[@"省电", @"均衡"]];
    NSInteger battIdx = ([ud objectForKey:@"AutoBattModeIdx"] != nil) ? [ud integerForKey:@"AutoBattModeIdx"] : 0;
    self.battModeSelector.selectedIndex = (battIdx >= 0 && battIdx < 2) ? battIdx : 0;
    self.battModeSelector.target = self; self.battModeSelector.action = @selector(onAutoPowerChanged:);
    [c2 addSubview:self.battModeSelector];

    NSBox *d2 = [[NSBox alloc] initWithFrame:NSMakeRect(16, 56, cw - 32, 1)];
    d2.boxType = NSBoxCustom; d2.borderWidth = 0; d2.fillColor = [[NSColor whiteColor] colorWithAlphaComponent:0.08];
    [c2 addSubview:d2];

    self.chargeLimitBadge = [self makeLabel:@"充电上限提醒（到达设定电量提示音 + 菜单栏铃铛）" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, 21, cw - 260, 16)];
    [c2 addSubview:self.chargeLimitBadge];
    self.chargeLimitSelector = [[PadPillSelector alloc] initWithFrame:NSMakeRect(cw - 236, 15, 220, 28) items:@[@"关闭", @"80%", @"90%"]];
    NSInteger limIdx = [ud integerForKey:@"ChargeLimitAlertIdx"];
    self.chargeLimitSelector.selectedIndex = (limIdx >= 0 && limIdx < 3) ? limIdx : 0;
    self.chargeLimitSelector.target = self; self.chargeLimitSelector.action = @selector(onChargeLimitChanged:);
    [c2 addSubview:self.chargeLimitSelector];

    // Card 3: PSCI Idle & Deep Sleep Telemetry + Battery ETA
    CGFloat c3H = 128.0, y3 = y2 - gap - c3H;
    NSView *c3 = [self makeGlassCard:NSMakeRect(20, y3, fullW, c3H)];
    [v addSubview:c3];
    [c3 addSubview:[self makeLabel:@"PSCI 核级掉电与深睡状态" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, c3H - 26, 260, 16)]];
    self.psciSummaryLabel = [self makeLabel:@"PSCI 核级掉电 (C4): 检测中..." font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(16, c3H - 56, cw - 32, 18)];
    [c3 addSubview:self.psciSummaryLabel];
    self.psciSleepLabel = [self makeLabel:@"上次深睡层级: 检测中..." font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium] color:[NSColor systemGreenColor] frame:NSMakeRect(16, c3H - 84, cw - 32, 18)];
    [c3 addSubview:self.psciSleepLabel];
    self.etaSummaryLabel = [self makeLabel:@"续航 / 充电估算: 采样中..." font:[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, 16, cw - 32, 16)];
    [c3 addSubview:self.etaSummaryLabel];

    // Card 4: One-Click Tablet Actions
    CGFloat c4H = 120.0, y4 = y3 - gap - c4H;
    NSView *c4 = [self makeGlassCard:NSMakeRect(20, y4, fullW, c4H)];
    [v addSubview:c4];
    [c4 addSubview:[self makeLabel:@"一键快捷操作" font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, c4H - 26, 200, 16)]];
    self.widgetHintLabel = [self makeLabel:@"" font:[NSFont systemFontOfSize:11 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, c4H - 48, cw - 122, 16)];
    [c4 addSubview:self.widgetHintLabel];
    self.authTouchBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(cw - 100, c4H - 52, 84, 24)];
    self.authTouchBtn.title = @"授权长按";
    self.authTouchBtn.target = self; self.authTouchBtn.action = @selector(onRequestTouchAuth:);
    [c4 addSubview:self.authTouchBtn];

    CGFloat btnGap = 10.0;
    CGFloat btnW = floor((cw - 32.0 - btnGap * 3.0) / 4.0);
    self.hudToggleBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(16, 20, btnW, 38)];
    self.hudToggleBtn.title = [self effectiveHudRunning] ? @"关闭悬浮 HUD" : @"开启悬浮 HUD";
    self.hudToggleBtn.target = self; self.hudToggleBtn.action = @selector(onToggleFpsHud:);
    [c4 addSubview:self.hudToggleBtn];

    PadGlassButton *sleepBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(16 + (btnW + btnGap), 20, btnW, 38)];
    sleepBtn.title = @"立即熄屏休眠";
    sleepBtn.target = self; sleepBtn.action = @selector(onSleepNow:);
    [c4 addSubview:sleepBtn];

    self.diagCopyBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(16 + (btnW + btnGap) * 2.0, 20, btnW, 38)];
    self.diagCopyBtn.title = @"复制诊断快照";
    self.diagCopyBtn.target = self; self.diagCopyBtn.action = @selector(onCopyDiagSnapshot:);
    [c4 addSubview:self.diagCopyBtn];

    PadGlassButton *androidBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(16 + (btnW + btnGap) * 3.0, 20, btnW, 38)];
    androidBtn.title = @"切换回 Android";
    androidBtn.destructive = YES;
    androidBtn.target = self; androidBtn.action = @selector(onSwitchToAndroid:);
    [c4 addSubview:androidBtn];

    [self syncAutoPowerUI];
    return v;
}

// ============================================================================
// App Lifecycle & Unified Liquid-Glass Window
// ============================================================================
- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    [NSApp disableRelaunchOnLogin];
    NSString *myBid = [[NSBundle mainBundle] bundleIdentifier];
    if (myBid.length > 0) {
        pid_t me = getpid();
        for (NSRunningApplication *other in [NSRunningApplication runningApplicationsWithBundleIdentifier:myBid]) {
            if (other.processIdentifier != me) {
                [other activateWithOptions:0];
                [NSApp terminate:nil];
                return;
            }
        }
    }
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    NSString *iconPath = [[NSBundle mainBundle] pathForResource:@"AppIcon" ofType:@"icns"];
    if (iconPath) {
        NSImage *appImg = [[NSImage alloc] initWithContentsOfFile:iconPath];
        if (appImg) [NSApp setApplicationIconImage:appImg];
    }
    NSMenu *mainMenu = [[NSMenu alloc] init];
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    NSMenu *appMenu = [[NSMenu alloc] initWithTitle:@"一加平板3Pro控制台"];
    [appMenu addItemWithTitle:@"最小化到程序坞" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [appMenu addItemWithTitle:@"隐藏窗口" action:@selector(hideWindow:) keyEquivalent:@"w"];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"退出一加平板3Pro控制台" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    [mainMenu addItem:appItem];
    NSApp.mainMenu = mainMenu;
    [self loadInitialAudioConfig];

    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.statusItem.button.font = [NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightMedium];
    self.statusItem.button.title = @"⚡ --W  C--° G--°";
    PadStatusTouchView *tv = [[PadStatusTouchView alloc] initWithFrame:self.statusItem.button.bounds];
    tv.autoresizingMask = (NSViewWidthSizable | NSViewHeightSizable);
    tv.hostButton = self.statusItem.button;
    __weak typeof(self) weakSelf = self;
    tv.onShortClick = ^{
        if (gHidTouchObserverActive) {
            [weakSelf toggleWindow:nil];
        } else {
            [weakSelf toggleFloatingWidget];
        }
    };
    tv.onLongPress  = ^{ [weakSelf toggleFloatingWidget]; };
    tv.onRightClick = ^{ [weakSelf showStatusBarMenu]; };
    [self.statusItem.button addSubview:tv];
    self.statusTouchView = tv;
    __weak PadStatusTouchView *weakTv = tv;
    gHidTouchLiftBlock = ^(uint64_t endedSeq) { [weakTv handleTouchLifted:endedSeq]; };
    startHidTouchObserver();
    gPointerChangedBlock = ^(int count) {
        (void)count;
        dispatch_async(dispatch_get_main_queue(), ^{ [weakSelf syncAutoHideCursor]; });
    };
    startPointerHidObserver();
    self.lastExternalState = -1;
    self.hudPendingTarget = -1;
    self.widgetPinned = [[NSUserDefaults standardUserDefaults] boolForKey:@"WidgetPinned"];
    NSNotificationCenter *wnc = [NSWorkspace sharedWorkspace].notificationCenter;
    [wnc addObserver:self selector:@selector(onScreenPower:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [wnc addObserver:self selector:@selector(onScreenPower:) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [wnc addObserver:self selector:@selector(onWorkspaceAppChanged:) name:NSWorkspaceDidLaunchApplicationNotification object:nil];
    [wnc addObserver:self selector:@selector(onWorkspaceAppChanged:) name:NSWorkspaceDidTerminateApplicationNotification object:nil];

    NSRect winFrame = NSMakeRect(0, 0, 880, 936);
    self.window = [[NSWindow alloc] initWithContentRect:winFrame
                                              styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                         NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskFullSizeContentView)
                                                backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"一加平板3Pro控制台";
    self.window.titleVisibility = NSWindowTitleHidden;
    self.window.titlebarAppearsTransparent = YES;
    self.window.movableByWindowBackground = YES;
    self.window.delegate = self;
    self.window.restorable = NO;
    self.window.releasedWhenClosed = NO;
    [self.window center];

    NSVisualEffectView *rootBg = [[NSVisualEffectView alloc] initWithFrame:winFrame];
    rootBg.material = NSVisualEffectMaterialHUDWindow;
    rootBg.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    rootBg.state = NSVisualEffectStateActive;
    self.window.contentView = rootBg;

    // Left Translucent Sidebar (210 px)
    CGFloat sideW = 210.0;
    NSVisualEffectView *sidebar = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, sideW, winFrame.size.height)];
    sidebar.material = NSVisualEffectMaterialSidebar;
    sidebar.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    sidebar.state = NSVisualEffectStateActive;
    [rootBg addSubview:sidebar];

    NSBox *sep = [[NSBox alloc] initWithFrame:NSMakeRect(sideW, 0, 1, winFrame.size.height)];
    sep.boxType = NSBoxCustom; sep.borderWidth = 0; sep.fillColor = [[NSColor whiteColor] colorWithAlphaComponent:0.12];
    [rootBg addSubview:sep];

    // Brand Logo + Title with generous spacing from traffic lights and nav pills!
    BrandBadgeView *logo = [[BrandBadgeView alloc] initWithFrame:NSMakeRect(16, winFrame.size.height - 84, 36, 36)];
    [sidebar addSubview:logo];
    [sidebar addSubview:[self makeLabel:@"一加平板3Pro" font:[NSFont systemFontOfSize:14.5 weight:NSFontWeightBold] color:[NSColor labelColor] frame:NSMakeRect(60, winFrame.size.height - 68, sideW - 70, 20)]];
    [sidebar addSubview:[self makeLabel:@"SM8850P 控制台" font:[NSFont systemFontOfSize:11 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(60, winFrame.size.height - 85, sideW - 70, 16)]];

    NSBox *topDiv = [[NSBox alloc] initWithFrame:NSMakeRect(16, winFrame.size.height - 102, sideW - 32, 1)];
    topDiv.boxType = NSBoxCustom; topDiv.borderWidth = 0; topDiv.fillColor = [[NSColor whiteColor] colorWithAlphaComponent:0.09];
    [sidebar addSubview:topDiv];

    // 2 Custom Properly-Padded Nav Pills (plenty of breathing room below brand header!)
    PadNavPill *n0 = [[PadNavPill alloc] initWithFrame:NSMakeRect(12, winFrame.size.height - 156, sideW - 24, 40)];
    n0.label = @"硬件监控"; n0.symbolName = @"cpu"; n0.tag = 0; n0.target = self; n0.action = @selector(onSelectNav:);
    [sidebar addSubview:n0];

    PadNavPill *n1 = [[PadNavPill alloc] initWithFrame:NSMakeRect(12, winFrame.size.height - 204, sideW - 24, 40)];
    n1.label = @"调音台"; n1.symbolName = @"hifispeaker.2.fill"; n1.tag = 1; n1.target = self; n1.action = @selector(onSelectNav:);
    [sidebar addSubview:n1];

    PadNavPill *n2 = [[PadNavPill alloc] initWithFrame:NSMakeRect(12, winFrame.size.height - 252, sideW - 24, 40)];
    n2.label = @"快捷工具"; n2.symbolName = @"wrench.and.screwdriver.fill"; n2.tag = 2; n2.target = self; n2.action = @selector(onSelectNav:);
    [sidebar addSubview:n2];
    self.navPills = @[n0, n1, n2];

    // Sidebar Bottom Utilities (modern switches + glass buttons!)
    NSBox *hsep = [[NSBox alloc] initWithFrame:NSMakeRect(16, 134, sideW - 32, 1)];
    hsep.boxType = NSBoxCustom; hsep.borderWidth = 0; hsep.fillColor = [[NSColor whiteColor] colorWithAlphaComponent:0.10];
    [sidebar addSubview:hsep];

    [sidebar addSubview:[self makeLabel:@"窗口置顶" font:[NSFont systemFontOfSize:12.5 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, 100, 100, 18)]];
    self.pinSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(sideW - 56, 98, 40, 22)];
    self.pinSwitch.target = self; self.pinSwitch.action = @selector(togglePin:);
    [sidebar addSubview:self.pinSwitch];

    [sidebar addSubview:[self makeLabel:@"开机自启" font:[NSFont systemFontOfSize:12.5 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(16, 68, 100, 18)]];
    self.autoStartSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(sideW - 56, 66, 40, 22)];
    self.autoStartSwitch.on = [[NSFileManager defaultManager] fileExistsAtPath:launchAgentPath()];
    self.autoStartSwitch.target = self; self.autoStartSwitch.action = @selector(toggleAutoStart:);
    [sidebar addSubview:self.autoStartSwitch];

    PadGlassButton *hideBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(16, 20, 110, 30)];
    hideBtn.title = @"收起至菜单栏"; hideBtn.target = self; hideBtn.action = @selector(hideWindow:);
    [sidebar addSubview:hideBtn];

    PadGlassButton *quitBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(134, 20, 60, 30)];
    quitBtn.title = @"退出"; quitBtn.destructive = YES; quitBtn.target = self; quitBtn.action = @selector(quitApp:);
    [sidebar addSubview:quitBtn];

    // Right Content Pages
    NSRect contentFrame = NSMakeRect(sideW + 1, 0, winFrame.size.width - sideW - 1, winFrame.size.height);
    NSView *p0 = [self buildHardwarePage:contentFrame];
    NSView *p1 = [self buildAudioPage:contentFrame];
    NSView *p2 = [self buildToolsPage:contentFrame];
    [rootBg addSubview:p0]; [rootBg addSubview:p1]; [rootBg addSubview:p2];
    self.pages = @[p0, p1, p2];

    [self syncAudioUIFromConfig];
    [self pushAudioConfigLive];
    [self selectPage:0]; // Open on 硬件监控 (CPU / GPU / VPU / Power / Storage)

    CGDisplayRegisterReconfigurationCallback(displayReconfigCallback, (__bridge void *)self);
    NSUserDefaults *udInit = [NSUserDefaults standardUserDefaults];
    if ([udInit objectForKey:@"IcelandPerfMode"] != nil) {
        NSInteger savedMode = [udInit integerForKey:@"IcelandPerfMode"];
        if (savedMode >= 0 && savedMode <= 3) writePerfMode((uint32_t)savedMode);
    }
    // Preserve a saved selection. Apply the balanced daily default only on
    // first launch at stock 120 Hz, never when an external display is primary.
    uint32_t liveHz = readLiveRefreshRateHz();
    NSInteger savedHz = [udInit integerForKey:@"IcelandRefreshHz"];
    BOOL firstRun = ![udInit objectForKey:@"IcelandRefreshHz"] &&
                    ![udInit objectForKey:@"IcelandPerfMode"] &&
                    ![udInit boolForKey:@"IcelandPanelInitialized"];
    if (firstRun && liveHz == 120 && CGMainDisplayID() == builtinPanelID()) savedHz = 90;
    if (liveHz) [udInit setBool:YES forKey:@"IcelandPanelInitialized"];
    if ((savedHz == 60 || savedHz == 90 || savedHz == 120 || savedHz == 144) &&
        savedHz != liveHz && writeRefreshRateHz((uint32_t)savedHz)) {
        liveHz = readLiveRefreshRateHz() ?: (uint32_t)savedHz;
        if (firstRun && liveHz == savedHz) [udInit setInteger:savedHz forKey:@"IcelandRefreshHz"];
    }
    if (liveHz) {
        self.targetRefreshHz = liveHz;
        self.refreshRateSelector.selectedIndex = hzToSelectorIndex(liveHz);
    }
    [self syncTouchAuthHint];
    [self syncAutoHideCursor];
    [self refreshHardware];
    [self pollAudioStatus];

    BOOL startBg = [[[NSProcessInfo processInfo] arguments] containsObject:@"--background"];
    if (!startBg) {
        [self.window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }
    [self syncTimersForVisibility];
}

- (void)syncTimersForVisibility {
    BOOL winVis = !self.screensAsleep && windowNeedsUpdates(self.window);
    BOOL widVis = !self.screensAsleep && windowNeedsUpdates(self.widgetPanel);
    BOOL wantSlow = !(winVis || widVis);
    if (!self.hwTimer || self.hwTimerSlow != wantSlow) {
        [self.hwTimer invalidate];
        self.hwTimerSlow = wantSlow;
        NSTimeInterval iv = wantSlow ? 5.0 : 1.0;
        self.hwTimer = [NSTimer scheduledTimerWithTimeInterval:iv target:self selector:@selector(refreshHardware) userInfo:nil repeats:YES];
        self.hwTimer.tolerance = wantSlow ? 1.5 : 0.25;
    }
    BOOL wantAudio = winVis && (self.activePage == 1);
    if (wantAudio && !self.audioTimer) {
        self.audioTimer = [NSTimer scheduledTimerWithTimeInterval:0.25 target:self selector:@selector(pollAudioStatus) userInfo:nil repeats:YES];
        self.audioTimer.tolerance = 0.08;
    } else if (!wantAudio && self.audioTimer) {
        [self.audioTimer invalidate];
        self.audioTimer = nil;
    }
}

- (void)selectPage:(NSInteger)idx {
    self.activePage = idx;
    for (NSInteger i = 0; i < (NSInteger)self.pages.count; ++i) {
        self.pages[i].hidden = (i != idx);
        self.navPills[i].active = (i == idx);
        [self.navPills[i] setNeedsDisplay:YES];
    }
    [self syncTimersForVisibility];
    if (idx == 0 || idx == 2) [self refreshHardware];
    if (idx == 1) [self pollAudioStatus];
}
- (void)onSelectNav:(PadNavPill *)sender { [self selectPage:sender.tag]; }

// ============================================================================
// Audio Studio Actions
// ============================================================================
- (void)onAudioMasterToggle:(id)s { (void)s; _eqCfg.enabled = self.audioMasterSwitch.on ? 1 : 0; [self syncAudioUIFromConfig]; [self pushAudioConfigLive]; }
- (void)onPresetChanged:(id)s {
    (void)s; NSInteger idx = self.presetSelector.selectedIndex;
    if (idx < 0 || idx >= 6) return;
    const AudioPreset *p = &kPresets[idx];
    _eqCfg.enabled = 1; _eqCfg.preampDb = p->preampDb;
    for (int i = 0; i < PAD_AUDIO_BANDS; ++i) _eqCfg.bandDb[i] = p->bands[i];
    _eqCfg.hpfHz = p->hpfHz; _eqCfg.stereoWidth = p->width; _eqCfg.presetIndex = (int)idx;
    [self syncAudioUIFromConfig]; [self pushAudioConfigLive];
}
- (void)onBandFader:(PadEqFader *)f {
    NSInteger i = f.bandIndex;
    if (i < 0 || i >= PAD_AUDIO_BANDS) return;
    _eqCfg.bandDb[i] = (float)f.val; _eqCfg.presetIndex = -1; self.presetSelector.selectedIndex = -1;
    self.bandValLabels[i].stringValue = [NSString stringWithFormat:@"%+.1f", _eqCfg.bandDb[i]];
    self.bandValLabels[i].textColor = (_eqCfg.bandDb[i] >= 0) ? [NSColor systemCyanColor] : [NSColor systemOrangeColor];
    [self pushAudioConfigLive];
}
- (void)onPreampChanged:(id)s {
    (void)s; _eqCfg.preampDb = (float)self.preampSlider.val; _eqCfg.presetIndex = -1; self.presetSelector.selectedIndex = -1;
    self.preampLabel.stringValue = [NSString stringWithFormat:@"%+.1f dB", _eqCfg.preampDb];
    [self pushAudioConfigLive];
}
- (void)onWidthChanged:(id)s {
    (void)s; _eqCfg.stereoWidth = (float)(self.widthSlider.val / 100.0); _eqCfg.presetIndex = -1; self.presetSelector.selectedIndex = -1;
    self.widthLabel.stringValue = [NSString stringWithFormat:@"%.0f%%", self.widthSlider.val];
    [self pushAudioConfigLive];
}
- (void)onHpfChanged:(id)s {
    (void)s; static const float kHpfVals[5] = { 0.0f, 35.0f, 50.0f, 70.0f, 100.0f };
    NSInteger idx = self.hpfSelector.selectedIndex;
    if (idx >= 0 && idx < 5) _eqCfg.hpfHz = kHpfVals[idx];
    [self pushAudioConfigLive];
}
- (void)onAudioFlagsChanged:(id)s {
    (void)s; _eqCfg.limiterOn = self.limiterSwitch.on ? 1 : 0; _eqCfg.standbyOn = self.standbySwitch.on ? 1 : 0;
    [self pushAudioConfigLive];
}
- (void)onResetAudio:(id)s { (void)s; padAudioDefaultConfig(&_eqCfg); [self syncAudioUIFromConfig]; [self pushAudioConfigLive]; }
- (void)onTestSound:(id)s {
    (void)s; NSTask *t = [[NSTask alloc] init]; t.launchPath = @"/usr/bin/afplay"; t.arguments = @[@"/System/Library/Sounds/Glass.aiff"];
    @try { [t launch]; } @catch (NSException *e) { (void)e; }
}

- (void)pollAudioStatus {
    if (!self.window.isVisible || self.activePage != 1) return;
    if (_audioDevId == kAudioObjectUnknown) _audioDevId = findShengDevice();
    if (_audioDevId == kAudioObjectUnknown) { self.audioStatusBadge.stringValue = @"⚠️ 未检测到内建 6 扬声器驱动"; self.audioPeakMeter.progress = 0.0; return; }
    AudioObjectPropertyAddress addr = { PAD_AUDIO_PROP_STATUS, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    CFStringRef cf = NULL; UInt32 sz = sizeof(cf);
    if (AudioObjectGetPropertyData(_audioDevId, &addr, 0, NULL, &sz, &cf) == noErr && cf) {
        char buf[128] = {0};
        if (CFStringGetCString(cf, buf, sizeof(buf), kCFStringEncodingUTF8)) {
            int io = 0, amp = 0; unsigned pk = 0;
            if (sscanf(buf, "io=%d,amp=%d,peak=%u", &io, &amp, &pk) == 3) {
                if (amp) { self.audioStatusBadge.stringValue = @"🟢 6 扬声器功放工作中 · 实时 DSP 生效"; self.audioStatusBadge.textColor = [NSColor systemGreenColor]; }
                else if (io) { self.audioStatusBadge.stringValue = @"💤 静音待机 · 6 颗功放已断电防底噪"; self.audioStatusBadge.textColor = [NSColor systemCyanColor]; }
                else { self.audioStatusBadge.stringValue = @"⚪ 空闲待机 · 功放已断电"; self.audioStatusBadge.textColor = [NSColor secondaryLabelColor]; }
                self.audioPeakMeter.progress = pk > 0 ? fmin(1.0, log10(1.0 + (double)pk / 15.0) * 0.55) : 0.0;
            }
        }
        CFRelease(cf);
    } else {
        // coreaudiod may have restarted (changing AudioDeviceID); re-discover on next tick
        _audioDevId = kAudioObjectUnknown;
    }
}

// ============================================================================
// Floating Quick Control Widget (Long-press Menu Bar)
// ============================================================================
- (void)removeWidgetOutsideMonitor {
    if (self.widgetOutsideMonitor) {
        [NSEvent removeMonitor:self.widgetOutsideMonitor];
        self.widgetOutsideMonitor = nil;
    }
}

- (void)installWidgetOutsideMonitor {
    [self removeWidgetOutsideMonitor];
    if (self.widgetPinned || !self.widgetPanel || !self.widgetPanel.isVisible) return;
    __weak typeof(self) weakSelf = self;
    self.widgetOutsideMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown)
                                                                       handler:^(NSEvent *ev) {
        (void)ev;
        typeof(self) s = weakSelf;
        if (!s || s.widgetPinned || !s.widgetPanel || !s.widgetPanel.isVisible) return;
        NSPoint mouse = [NSEvent mouseLocation];
        if (NSPointInRect(mouse, s.widgetPanel.frame)) return;
        NSWindow *btnWin = s.statusItem.button.window;
        if (btnWin && NSPointInRect(mouse, btnWin.frame)) return;
        [s hideFloatingWidget];
    }];
}

- (void)buildFloatingWidget {
    if (self.widgetPanel) return;
    const CGFloat W = 336.0, H = 458.0;
    NSRect frame = NSMakeRect(0, 0, W, H);
    PadQuickWidgetPanel *panel = [[PadQuickWidgetPanel alloc] initWithContentRect:frame
                                                                        styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                                                                          backing:NSBackingStoreBuffered
                                                                            defer:NO];
    panel.level = NSStatusWindowLevel;
    panel.opaque = NO;
    panel.backgroundColor = [NSColor clearColor];
    panel.hasShadow = YES;
    panel.movableByWindowBackground = YES;
    panel.releasedWhenClosed = NO;
    panel.delegate = self;
    panel.collectionBehavior = (NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary);

    NSVisualEffectView *bg = [[NSVisualEffectView alloc] initWithFrame:frame];
    bg.material = NSVisualEffectMaterialHUDWindow;
    bg.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    bg.state = NSVisualEffectStateActive;
    bg.wantsLayer = YES;
    bg.layer.cornerRadius = 18.0;
    bg.layer.masksToBounds = YES;
    bg.layer.borderWidth = 1.0;
    bg.layer.borderColor = [[NSColor whiteColor] colorWithAlphaComponent:0.18].CGColor;
    panel.contentView = bg;

    // Header (y = 414..458)
    BrandBadgeView *logo = [[BrandBadgeView alloc] initWithFrame:NSMakeRect(14, H - 39, 26, 26)];
    [bg addSubview:logo];
    [bg addSubview:[self makeLabel:@"快捷控制台" font:[NSFont systemFontOfSize:13.5 weight:NSFontWeightBold] color:[NSColor labelColor] frame:NSMakeRect(46, H - 28, 120, 17)]];
    self.wHeaderSub = [self makeLabel:@"SM8850P · --Hz" font:[NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(46, H - 41, 146, 13)];
    [bg addSubview:self.wHeaderSub];

    self.wPinBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(W - 128, H - 37, 40, 24)];
    self.wPinBtn.title = self.widgetPinned ? @"已钉" : @"置顶";
    self.wPinBtn.target = self; self.wPinBtn.action = @selector(onWidgetPinToggle:);
    [bg addSubview:self.wPinBtn];

    PadGlassButton *openBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(W - 83, H - 37, 42, 24)];
    openBtn.title = @"主屏";
    openBtn.target = self; openBtn.action = @selector(onWidgetOpenMain:);
    [bg addSubview:openBtn];

    PadGlassButton *closeBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(W - 36, H - 37, 24, 24)];
    closeBtn.title = @"×";
    closeBtn.target = self; closeBtn.action = @selector(hideFloatingWidget);
    [bg addSubview:closeBtn];

    // Card 1: Power & Battery (y = 322..406, h = 84)
    CGFloat cw = W - 24.0;
    NSView *cPwr = [self makeGlassCard:NSMakeRect(12, 322, cw, 84)];
    [bg addSubview:cPwr];
    self.wPowerBig = [self makeLabel:@"0.00 W" font:[NSFont monospacedDigitSystemFontOfSize:26 weight:NSFontWeightBold] color:[NSColor labelColor] frame:NSMakeRect(12, 46, 150, 30)];
    [cPwr addSubview:self.wPowerBig];
    self.wProtoBadge = [self makeLabel:@"检测中" font:[NSFont systemFontOfSize:11 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(cw - 150, 54, 138, 16)];
    self.wProtoBadge.alignment = NSTextAlignmentRight;
    [cPwr addSubview:self.wProtoBadge];
    self.wBattBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(12, 32, cw - 24, 6)];
    self.wBattBar.startColor = [NSColor systemGreenColor]; self.wBattBar.endColor = [NSColor systemMintColor];
    [cPwr addSubview:self.wBattBar];
    self.wBattSub = [self makeLabel:@"--% · --V · --mA · 电池 --.-°C" font:[NSFont monospacedDigitSystemFontOfSize:10.5 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(12, 10, cw - 24, 15)];
    [cPwr addSubview:self.wBattSub];

    // Card 2: CPU / GPU / RAM / Net Telemetry (y = 216..314, h = 98)
    NSView *cHw = [self makeGlassCard:NSMakeRect(12, 216, cw, 98)];
    [bg addSubview:cHw];
    self.wCpuMLabel = [self makeLabel:@"中核 ----MHz --%" font:[NSFont monospacedDigitSystemFontOfSize:10.8 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(12, 74, 148, 14)];
    [cHw addSubview:self.wCpuMLabel];
    self.wCpuMBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(156, 78, cw - 220, 5)];
    [cHw addSubview:self.wCpuMBar];
    self.wCpuMTemp = [self makeLabel:@"--°" font:[NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(cw - 58, 74, 46, 14)];
    self.wCpuMTemp.alignment = NSTextAlignmentRight;
    [cHw addSubview:self.wCpuMTemp];

    self.wCpuPLabel = [self makeLabel:@"大核 ----MHz --%" font:[NSFont monospacedDigitSystemFontOfSize:10.8 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(12, 52, 148, 14)];
    [cHw addSubview:self.wCpuPLabel];
    self.wCpuPBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(156, 56, cw - 220, 5)];
    self.wCpuPBar.startColor = [NSColor systemIndigoColor]; self.wCpuPBar.endColor = [NSColor systemCyanColor];
    [cHw addSubview:self.wCpuPBar];
    self.wCpuPTemp = [self makeLabel:@"--°" font:[NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(cw - 58, 52, 46, 14)];
    self.wCpuPTemp.alignment = NSTextAlignmentRight;
    [cHw addSubview:self.wCpuPTemp];

    self.wGpuLabel = [self makeLabel:@"GPU  ----MHz --%" font:[NSFont monospacedDigitSystemFontOfSize:10.8 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(12, 30, 148, 14)];
    [cHw addSubview:self.wGpuLabel];
    self.wGpuBar = [[PadGlowBar alloc] initWithFrame:NSMakeRect(156, 34, cw - 220, 5)];
    self.wGpuBar.startColor = [NSColor systemTealColor]; self.wGpuBar.endColor = [NSColor systemGreenColor];
    [cHw addSubview:self.wGpuBar];
    self.wGpuTemp = [self makeLabel:@"--°" font:[NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightBold] color:[NSColor systemGreenColor] frame:NSMakeRect(cw - 58, 30, 46, 14)];
    self.wGpuTemp.alignment = NSTextAlignmentRight;
    [cHw addSubview:self.wGpuTemp];

    self.wMetaLabel = [self makeLabel:@"内存 --/--G · ↓-- ↑-- · PSCI --" font:[NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightRegular] color:[NSColor secondaryLabelColor] frame:NSMakeRect(12, 9, cw - 24, 14)];
    [cHw addSubview:self.wMetaLabel];

    // Card 3: Controls (Mode, Hz, Brightness, Toggles) (y = 58..208, h = 150)
    NSView *cCtl = [self makeGlassCard:NSMakeRect(12, 58, cw, 150)];
    [bg addSubview:cCtl];
    [cCtl addSubview:[self makeLabel:@"调度" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(12, 118, 36, 16)]];
    self.wModeSelector = [[PadPillSelector alloc] initWithFrame:NSMakeRect(50, 112, cw - 62, 28) items:@[@"省电", @"均衡", @"性能", @"极致"]];
    self.wModeSelector.target = self; self.wModeSelector.action = @selector(onWidgetModeChanged:);
    [cCtl addSubview:self.wModeSelector];

    [cCtl addSubview:[self makeLabel:@"刷新" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(12, 82, 36, 16)]];
    self.wHzSelector = [[PadPillSelector alloc] initWithFrame:NSMakeRect(50, 76, cw - 62, 28) items:@[@"60Hz", @"90Hz", @"120Hz", @"144Hz"]];
    self.wHzSelector.target = self; self.wHzSelector.action = @selector(onWidgetHzChanged:);
    [cCtl addSubview:self.wHzSelector];

    [cCtl addSubview:[self makeLabel:@"亮度" font:[NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium] color:[NSColor secondaryLabelColor] frame:NSMakeRect(12, 48, 36, 16)]];
    self.wBrightSlider = [[PadHorizSlider alloc] initWithFrame:NSMakeRect(48, 44, cw - 102, 24)];
    self.wBrightSlider.minVal = 2.0; self.wBrightSlider.maxVal = 100.0; self.wBrightSlider.defaultVal = 35.0; self.wBrightSlider.step = 1.0;
    self.wBrightSlider.target = self; self.wBrightSlider.action = @selector(onWidgetBrightnessChanged:);
    [cCtl addSubview:self.wBrightSlider];
    self.wBrightLabel = [self makeLabel:@"--%" font:[NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightSemibold] color:[NSColor labelColor] frame:NSMakeRect(cw - 48, 48, 38, 16)];
    self.wBrightLabel.alignment = NSTextAlignmentRight;
    [cCtl addSubview:self.wBrightLabel];

    NSBox *wDiv = [[NSBox alloc] initWithFrame:NSMakeRect(12, 38, cw - 24, 1)];
    wDiv.boxType = NSBoxCustom; wDiv.borderWidth = 0; wDiv.fillColor = [[NSColor whiteColor] colorWithAlphaComponent:0.08];
    [cCtl addSubview:wDiv];

    CGFloat colW = cw / 3.0;
    [cCtl addSubview:[self makeLabel:@"防休眠" font:[NSFont systemFontOfSize:11 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(12, 12, 40, 16)]];
    self.wKeepAwakeSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(54, 10, 36, 20)];
    self.wKeepAwakeSwitch.onColor = [NSColor systemOrangeColor];
    self.wKeepAwakeSwitch.target = self; self.wKeepAwakeSwitch.action = @selector(onWidgetToggleKeepAwake:);
    [cCtl addSubview:self.wKeepAwakeSwitch];

    [cCtl addSubview:[self makeLabel:@"精简栏" font:[NSFont systemFontOfSize:11 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(colW + 8, 12, 40, 16)]];
    self.wCompactSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(colW + 50, 10, 36, 20)];
    self.wCompactSwitch.target = self; self.wCompactSwitch.action = @selector(onWidgetToggleCompact:);
    [cCtl addSubview:self.wCompactSwitch];

    [cCtl addSubview:[self makeLabel:@"解温墙" font:[NSFont systemFontOfSize:11 weight:NSFontWeightMedium] color:[NSColor labelColor] frame:NSMakeRect(colW * 2.0 + 4, 12, 40, 16)]];
    self.wThermalSwitch = [[PadCapsuleSwitch alloc] initWithFrame:NSMakeRect(colW * 2.0 + 46, 10, 36, 20)];
    self.wThermalSwitch.onColor = [NSColor systemOrangeColor];
    self.wThermalSwitch.target = self; self.wThermalSwitch.action = @selector(onWidgetToggleThermal:);
    [cCtl addSubview:self.wThermalSwitch];

    // Footer Buttons (y = 14..48, h = 34)
    CGFloat bgap = 8.0, bw = floor((cw - bgap * 3.0) / 4.0);
    self.wHudBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(12, 14, bw, 34)];
    self.wHudBtn.title = [self effectiveHudRunning] ? @"关 HUD" : @"开 HUD";
    self.wHudBtn.target = self; self.wHudBtn.action = @selector(onToggleFpsHud:);
    [bg addSubview:self.wHudBtn];

    PadGlassButton *slBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(12 + (bw + bgap), 14, bw, 34)];
    slBtn.title = @"休眠";
    slBtn.target = self; slBtn.action = @selector(onSleepNow:);
    [bg addSubview:slBtn];

    self.wDiagBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(12 + (bw + bgap) * 2.0, 14, bw, 34)];
    self.wDiagBtn.title = @"快照";
    self.wDiagBtn.target = self; self.wDiagBtn.action = @selector(onCopyDiagSnapshot:);
    [bg addSubview:self.wDiagBtn];

    PadGlassButton *andBtn = [[PadGlassButton alloc] initWithFrame:NSMakeRect(12 + (bw + bgap) * 3.0, 14, bw, 34)];
    andBtn.title = @"安卓";
    andBtn.destructive = YES;
    andBtn.target = self; andBtn.action = @selector(onSwitchToAndroid:);
    [bg addSubview:andBtn];

    self.widgetPanel = panel;
}

- (void)positionFloatingWidget {
    if (!self.widgetPanel) return;
    NSSize wsz = self.widgetPanel.frame.size;
    NSScreen *screen = self.statusItem.button.window.screen ?: [NSScreen mainScreen];
    NSRect vf = screen ? screen.visibleFrame : NSMakeRect(0, 0, 1696, 1200);

    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    if (self.widgetPinned && [ud objectForKey:@"WidgetPosX"] != nil && [ud objectForKey:@"WidgetPosY"] != nil) {
        CGFloat x = [ud doubleForKey:@"WidgetPosX"];
        CGFloat y = [ud doubleForKey:@"WidgetPosY"];
        x = fmax(NSMinX(vf) + 8.0, fmin(NSMaxX(vf) - wsz.width - 8.0, x));
        y = fmax(NSMinY(vf) + 8.0, fmin(NSMaxY(vf) - wsz.height - 8.0, y));
        [self.widgetPanel setFrameOrigin:NSMakePoint(x, y)];
        return;
    }

    NSWindow *btnWin = self.statusItem.button.window;
    if (btnWin) {
        NSRect br = btnWin.frame;
        CGFloat x = round(NSMidX(br) - wsz.width * 0.5);
        CGFloat y = round(NSMinY(br) - wsz.height - 6.0);
        x = fmax(NSMinX(vf) + 8.0, fmin(NSMaxX(vf) - wsz.width - 8.0, x));
        y = fmax(NSMinY(vf) + 8.0, fmin(NSMaxY(vf) - wsz.height - 6.0, y));
        [self.widgetPanel setFrameOrigin:NSMakePoint(x, y)];
    } else {
        [self.widgetPanel setFrameOrigin:NSMakePoint(NSMaxX(vf) - wsz.width - 12.0, NSMaxY(vf) - wsz.height - 12.0)];
    }
}

- (void)showFloatingWidget {
    [self buildFloatingWidget];
    [self positionFloatingWidget];
    self.wPinBtn.title = self.widgetPinned ? @"已钉" : @"置顶";
    [self.widgetPanel orderFrontRegardless];
    [self syncTimersForVisibility];
    [self refreshHardware];
    [self installWidgetOutsideMonitor];
}

- (void)hideFloatingWidget {
    [self removeWidgetOutsideMonitor];
    if (self.widgetPanel) {
        if (self.widgetPinned) {
            NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
            [ud setDouble:self.widgetPanel.frame.origin.x forKey:@"WidgetPosX"];
            [ud setDouble:self.widgetPanel.frame.origin.y forKey:@"WidgetPosY"];
        }
        [self.widgetPanel orderOut:nil];
    }
    [self syncTimersForVisibility];
}

- (void)toggleFloatingWidget {
    if (self.widgetPanel && self.widgetPanel.isVisible) {
        [self hideFloatingWidget];
    } else {
        [self showFloatingWidget];
    }
}

- (void)windowDidMove:(NSNotification *)n {
    if (n.object == self.widgetPanel && self.widgetPinned) {
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        [ud setDouble:self.widgetPanel.frame.origin.x forKey:@"WidgetPosX"];
        [ud setDouble:self.widgetPanel.frame.origin.y forKey:@"WidgetPosY"];
    }
}

- (void)onWidgetPinToggle:(id)s {
    (void)s;
    self.widgetPinned = !self.widgetPinned;
    [[NSUserDefaults standardUserDefaults] setBool:self.widgetPinned forKey:@"WidgetPinned"];
    self.wPinBtn.title = self.widgetPinned ? @"已钉" : @"置顶";
    if (self.widgetPinned) {
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        [ud setDouble:self.widgetPanel.frame.origin.x forKey:@"WidgetPosX"];
        [ud setDouble:self.widgetPanel.frame.origin.y forKey:@"WidgetPosY"];
        [self removeWidgetOutsideMonitor];
    } else {
        [self installWidgetOutsideMonitor];
    }
}

- (void)onWidgetOpenMain:(id)s {
    (void)s;
    if (!self.widgetPinned) [self hideFloatingWidget];
    if (self.window.isMiniaturized) [self.window deminiaturize:nil];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [self syncTimersForVisibility];
    [self refreshHardware];
}

- (void)applyPerfModeIndex:(NSInteger)idx {
    if (idx < 0 || idx > 3) return;
    if (writePerfMode((uint32_t)idx)) {
        [[NSUserDefaults standardUserDefaults] setInteger:idx forKey:@"IcelandPerfMode"];
    }
    [self refreshHardware];
}

- (void)onWidgetModeChanged:(id)s { (void)s; [self applyPerfModeIndex:self.wModeSelector.selectedIndex]; }

- (void)onWidgetHzChanged:(id)s {
    (void)s;
    static const uint32_t kHzList[4] = { 60u, 90u, 120u, 144u };
    NSInteger idx = self.wHzSelector.selectedIndex;
    if (idx < 0 || idx > 3) return;
    uint32_t hz = kHzList[idx];
    if (writeRefreshRateHz(hz)) {
        self.targetRefreshHz = hz;
        [[NSUserDefaults standardUserDefaults] setInteger:(NSInteger)hz forKey:@"IcelandRefreshHz"];
    }
    uint32_t liveHz = readLiveRefreshRateHz();
    if (liveHz) self.targetRefreshHz = liveHz;
    self.refreshRateSelector.selectedIndex = hzToSelectorIndex(self.targetRefreshHz);
    self.wHzSelector.selectedIndex = hzToSelectorIndex(self.targetRefreshHz);
    [self refreshHardware];
}

- (void)onWidgetBrightnessChanged:(id)s {
    (void)s;
    double pct = self.wBrightSlider.val;
    self.wBrightLabel.stringValue = [NSString stringWithFormat:@"%.0f%%", pct];
    NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
    if (now - self.wLastBrightWriteAt < 0.03) return;
    self.wLastBrightWriteAt = now;
    (void)writeBacklightPercent(pct);
}

- (void)onWidgetToggleKeepAwake:(id)s { (void)s; [self setKeepAwakeEnabled:self.wKeepAwakeSwitch.on]; }
- (void)onWidgetToggleCompact:(id)s {
    (void)s;
    self.compactMenuSwitch.on = self.wCompactSwitch.on;
    [[NSUserDefaults standardUserDefaults] setBool:self.wCompactSwitch.on forKey:@"CompactMenuBar"];
    [self refreshHardware];
}
- (void)onWidgetToggleThermal:(id)s {
    (void)s;
    BOOL want = self.wThermalSwitch.on;
    if (!writeThermalUnlock(want)) self.wThermalSwitch.on = !want;
    [self refreshHardware];
}

- (void)updateWidgetUIWithTelemetry:(const BattTelemetry *)t
                      displayPowerW:(double)displayPowerW
                          battPowerW:(double)battPowerW
                             maxCpuT:(double)maxCpuT
                              etaStr:(NSString *)etaStr {
    (void)battPowerW; (void)maxCpuT;
    if (!windowNeedsUpdates(self.widgetPanel)) return;
    NSString *sign = displayPowerW >= 0.05 ? @"+" : @"";
    self.wHeaderSub.stringValue = [NSString stringWithFormat:@"SM8850P · %uHz%@", self.targetRefreshHz, self.widgetPinned ? @" · 已置顶" : @""];
    self.wPowerBig.stringValue = [NSString stringWithFormat:@"%@%.2f W", sign, displayPowerW];
    self.wPowerBig.textColor = (t->svoocMode >= 2) ? [NSColor systemGreenColor] : (displayPowerW >= 0.5 ? [NSColor systemCyanColor] : [NSColor labelColor]);
    NSColor *pCol = [NSColor secondaryLabelColor];
    self.wProtoBadge.stringValue = protocolLabel(t, &pCol);
    self.wProtoBadge.textColor = pCol;
    self.wBattBar.progress = (double)t->soc / 100.0;
    self.wBattBar.startColor = (t->soc < 20) ? [NSColor systemRedColor] : [NSColor systemGreenColor];
    self.wBattBar.endColor = (t->soc < 20) ? [NSColor systemOrangeColor] : [NSColor systemMintColor];
    NSString *etaShort = etaStr.length ? [NSString stringWithFormat:@" · %@", etaStr] : @"";
    self.wBattSub.stringValue = [NSString stringWithFormat:@"%d%% · %.2fV · %lldmA · %.1f°C%@",
                                 t->soc, (double)t->voltageMv / 1000.0, t->amperageMa, t->tempC, etaShort];

    if (t->hasHwTelemetry) {
        uint32_t mMax = t->cpuMMaxMHz ?: 3630, pMax = t->cpuPMaxMHz ?: 4230, gMax = t->gpuMaxMHz ?: 1200;
        self.wCpuMLabel.stringValue = [NSString stringWithFormat:@"中核 %4uMHz %2u%%", t->cpuMMHz, t->cpuMUtilPct];
        self.wCpuMBar.progress = (double)t->cpuMMHz / (double)mMax;
        self.wCpuMTemp.stringValue = t->cpuMTempValid ? [NSString stringWithFormat:@"%.0f°C", t->cpuMTempC] : @"--°";
        self.wCpuMTemp.textColor = t->cpuMTempValid ? socTempColor(t->cpuMTempC) : [NSColor secondaryLabelColor];

        self.wCpuPLabel.stringValue = [NSString stringWithFormat:@"大核 %4uMHz %2u%%", t->cpuPMHz, t->cpuPUtilPct];
        self.wCpuPBar.progress = (double)t->cpuPMHz / (double)pMax;
        self.wCpuPTemp.stringValue = t->cpuPTempValid ? [NSString stringWithFormat:@"%.0f°C", t->cpuPTempC] : @"--°";
        self.wCpuPTemp.textColor = t->cpuPTempValid ? socTempColor(t->cpuPTempC) : [NSColor secondaryLabelColor];

        self.wGpuLabel.stringValue = [NSString stringWithFormat:@"GPU  %4uMHz %2u%%", t->gpuMHz, t->gpuBusyPct];
        self.wGpuBar.progress = (double)t->gpuMHz / (double)gMax;
        self.wGpuTemp.stringValue = t->gpuTempValid ? [NSString stringWithFormat:@"%.0f°C", t->gpuTempC] : @"--°";
        self.wGpuTemp.textColor = t->gpuTempValid ? socTempColor(t->gpuTempC) : [NSColor secondaryLabelColor];
    }

    double usedGB = 0, totalGB = 0;
    readMemoryGB(&usedGB, &totalGB);
    NSString *sleepTag = t->hasPsciTelemetry ? [NSString stringWithFormat:@"深睡 %@", t->sleepPsciDepth >= 3u ? @"APPS-PC" : (t->sleepPsciDepth == 2u ? @"CL5" : (t->sleepPsciDepth == 1u ? @"C4" : @"待机"))] : @"PSCI --";
    self.wMetaLabel.stringValue = [NSString stringWithFormat:@"内存 %.1f/%.0fG  ·  L%u·BW%u  ·  %@", usedGB, totalGB, t->gpuPerfLevel, t->gpuBwLevel, sleepTag];

    if (t->hasPerfMode) {
        self.wModeSelector.dimmed = NO;
        self.wModeSelector.selectedIndex = (NSInteger)t->perfMode;
    } else {
        self.wModeSelector.dimmed = YES;
    }
    self.wHzSelector.selectedIndex = hzToSelectorIndex(self.targetRefreshHz);

    if (([NSDate timeIntervalSinceReferenceDate] - self.wLastBrightWriteAt) >= 0.5) {
        int32_t curB = 0, minB = 0, maxB = 3542;
        if (readBacklightBrightness(&curB, &minB, &maxB) && maxB > minB) {
            double pct = fmax(0.0, fmin(100.0, ((double)(curB - minB) * 100.0) / (double)(maxB - minB)));
            self.wBrightSlider.val = pct;
            self.wBrightLabel.stringValue = [NSString stringWithFormat:@"%.0f%%", pct];
        }
    }

    self.wKeepAwakeSwitch.on = self.keepAwakeOn;
    self.wCompactSwitch.on = self.compactMenuSwitch.on;
    self.wThermalSwitch.dimmed = !t->hasThermalUnlock;
    self.wThermalSwitch.on = t->hasThermalUnlock ? t->thermalUnlock : NO;
    [self syncHudButtons];
}

// ============================================================================
// Window, Status Bar Quick Menu, Quick Tools & Clamshell Actions
// ============================================================================
- (void)cancelStatusLongPress {
    if (self.statusTouchView) [self.statusTouchView cancelHold];
}

- (void)showStatusBarMenu {
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"一加平板3Pro控制台"];
    const BattTelemetry *t = &_lastTelemetry;
    double w = ((double)t->voltageMv * (double)t->amperageMa) / 1000000.0;
    NSString *hdr = [NSString stringWithFormat:@"%@ %@%.1fW · %d%% · 电池 %.1f°C%@",
                     t->externalConnected ? @"⚡" : @"🔋", w >= 0.05 ? @"+" : @"", w, t->soc, t->tempC,
                     self.lastEtaText.length ? [NSString stringWithFormat:@" · %@", self.lastEtaText] : @""];
    NSMenuItem *hi = [[NSMenuItem alloc] initWithTitle:hdr action:nil keyEquivalent:@""];
    hi.enabled = NO;
    [m addItem:hi];

    NSMenuItem *wi = [[NSMenuItem alloc] initWithTitle:(self.widgetPanel && self.widgetPanel.isVisible) ? @"关闭悬浮小工具" : @"打开悬浮小工具（也可长按）"
                                                action:@selector(toggleFloatingWidget)
                                         keyEquivalent:@""];
    wi.target = self;
    [m addItem:wi];
    [m addItem:[NSMenuItem separatorItem]];

    static NSString *const kModeNames[4] = { @"省电模式", @"均衡模式", @"性能模式", @"极致模式" };
    for (int i = 0; i < 4; ++i) {
        NSMenuItem *mi = [[NSMenuItem alloc] initWithTitle:kModeNames[i] action:@selector(onMenuSelectPerfMode:) keyEquivalent:@""];
        mi.target = self; mi.tag = i;
        mi.state = (t->hasPerfMode && (int)t->perfMode == i) ? NSControlStateValueOn : NSControlStateValueOff;
        [m addItem:mi];
    }
    [m addItem:[NSMenuItem separatorItem]];

    static const uint32_t kHzList[4] = { 60u, 90u, 120u, 144u };
    NSMenuItem *hzRoot = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"屏幕刷新率 (%u Hz)", self.targetRefreshHz] action:nil keyEquivalent:@""];
    NSMenu *hzSub = [[NSMenu alloc] initWithTitle:@"刷新率"];
    for (int i = 0; i < 4; ++i) {
        NSMenuItem *hi2 = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"%u Hz", kHzList[i]] action:@selector(onMenuSelectRefreshRate:) keyEquivalent:@""];
        hi2.target = self; hi2.tag = (NSInteger)kHzList[i];
        hi2.state = (self.targetRefreshHz == kHzList[i]) ? NSControlStateValueOn : NSControlStateValueOff;
        [hzSub addItem:hi2];
    }
    hzRoot.submenu = hzSub;
    [m addItem:hzRoot];
    [m addItem:[NSMenuItem separatorItem]];

    NSMenuItem *ka = [[NSMenuItem alloc] initWithTitle:@"保持亮屏防休眠" action:@selector(onMenuToggleKeepAwake:) keyEquivalent:@""];
    ka.target = self; ka.state = self.keepAwakeOn ? NSControlStateValueOn : NSControlStateValueOff;
    [m addItem:ka];

    NSMenuItem *hc = [[NSMenuItem alloc] initWithTitle:@"无鼠标时自动隐藏指针" action:@selector(onMenuToggleHideCursor:) keyEquivalent:@""];
    hc.target = self; hc.state = self.hideCursorSwitch.on ? NSControlStateValueOn : NSControlStateValueOff;
    [m addItem:hc];

    BOOL hudOn = [self effectiveHudRunning];
    NSMenuItem *hud = [[NSMenuItem alloc] initWithTitle:(hudOn ? @"关闭悬浮帧率监控 HUD" : @"开启悬浮帧率监控 HUD") action:@selector(onToggleFpsHud:) keyEquivalent:@""];
    hud.target = self; hud.state = hudOn ? NSControlStateValueOn : NSControlStateValueOff;
    [m addItem:hud];

    NSMenuItem *cp = [[NSMenuItem alloc] initWithTitle:@"复制硬件诊断快照" action:@selector(onCopyDiagSnapshot:) keyEquivalent:@""];
    cp.target = self;
    [m addItem:cp];

    NSMenuItem *sl = [[NSMenuItem alloc] initWithTitle:@"立即熄屏休眠" action:@selector(onSleepNow:) keyEquivalent:@""];
    sl.target = self;
    [m addItem:sl];

    NSMenuItem *an = [[NSMenuItem alloc] initWithTitle:@"切换回 Android..." action:@selector(onSwitchToAndroid:) keyEquivalent:@""];
    an.target = self;
    [m addItem:an];
    [m addItem:[NSMenuItem separatorItem]];

    NSMenuItem *op = [[NSMenuItem alloc] initWithTitle:self.window.isVisible ? @"收起主窗口" : @"打开控制台" action:@selector(toggleWindow:) keyEquivalent:@""];
    op.target = self;
    [m addItem:op];

    NSMenuItem *qt = [[NSMenuItem alloc] initWithTitle:@"退出控制台" action:@selector(quitApp:) keyEquivalent:@""];
    qt.target = self;
    [m addItem:qt];

    if (self.statusItem.button) {
        [m popUpMenuPositioningItem:nil atLocation:NSMakePoint(0, -4) inView:self.statusItem.button];
    }
}

- (void)onMenuSelectPerfMode:(NSMenuItem *)sender {
    [self applyPerfModeIndex:sender.tag];
}

- (void)onMenuSelectRefreshRate:(NSMenuItem *)sender {
    uint32_t hz = (uint32_t)sender.tag;
    if (writeRefreshRateHz(hz)) {
        self.targetRefreshHz = hz;
        [[NSUserDefaults standardUserDefaults] setInteger:(NSInteger)hz forKey:@"IcelandRefreshHz"];
    }
    uint32_t liveHz = readLiveRefreshRateHz();
    if (liveHz) self.targetRefreshHz = liveHz;
    self.refreshRateSelector.selectedIndex = hzToSelectorIndex(self.targetRefreshHz);
    [self refreshHardware];
}

- (void)onRefreshRateChanged:(id)sender {
    (void)sender;
    static const uint32_t kHzList[4] = { 60u, 90u, 120u, 144u };
    NSInteger idx = self.refreshRateSelector.selectedIndex;
    if (idx < 0 || idx > 3) return;
    uint32_t hz = kHzList[idx];
    if (writeRefreshRateHz(hz)) {
        self.targetRefreshHz = hz;
        [[NSUserDefaults standardUserDefaults] setInteger:(NSInteger)hz forKey:@"IcelandRefreshHz"];
    } else {
        uint32_t liveHz = readLiveRefreshRateHz();
        if (liveHz) self.targetRefreshHz = liveHz;
        self.refreshRateSelector.selectedIndex = hzToSelectorIndex(self.targetRefreshHz);
        if (self.refreshRateBadge) {
            self.refreshRateBadge.stringValue = [NSString stringWithFormat:@"当前内核暂不支持 %u Hz", hz];
            self.refreshRateBadge.textColor = [NSColor systemOrangeColor];
        }
        return;
    }
    if (self.refreshRateBadge) self.refreshRateBadge.textColor = [NSColor systemCyanColor];
    [self refreshHardware];
}

- (void)setKeepAwakeEnabled:(BOOL)on {
    if (on == self.keepAwakeOn) return;
    if (on) {
        IOPMAssertionID aid = 0;
        IOReturn r = IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                                 kIOPMAssertionLevelOn,
                                                 CFSTR("一加平板3Pro控制台保持亮屏防休眠"),
                                                 &aid);
        if (r == kIOReturnSuccess) {
            self.keepAwakeAssertion = aid;
            self.keepAwakeOn = YES;
        }
    } else {
        if (self.keepAwakeAssertion) {
            IOPMAssertionRelease(self.keepAwakeAssertion);
            self.keepAwakeAssertion = 0;
        }
        self.keepAwakeOn = NO;
    }
    self.keepAwakeSwitch.on = self.keepAwakeOn;
    self.keepAwakeBadge.stringValue = self.keepAwakeOn
        ? @"☕ 防休眠已开启（系统不会自动息屏休眠）"
        : @"保持亮屏防休眠（下载大文件 / 当副屏时防自动息屏）";
    self.keepAwakeBadge.textColor = self.keepAwakeOn ? [NSColor systemOrangeColor] : [NSColor labelColor];
    [self refreshHardware];
}

- (void)toggleKeepAwake:(id)s { (void)s; [self setKeepAwakeEnabled:self.keepAwakeSwitch.on]; }
- (void)onMenuToggleKeepAwake:(id)s { (void)s; [self setKeepAwakeEnabled:!self.keepAwakeOn]; }

- (void)syncAutoHideCursor {
    BOOL enabled = self.hideCursorSwitch ? self.hideCursorSwitch.on : [[NSUserDefaults standardUserDefaults] boolForKey:@"AutoHideCursorNoMouse"];
    BOOL wantHide = (enabled && gExternalPointerCount == 0);
    applySystemCursorHidden(wantHide);
    if (self.hideCursorBadge) {
        if (gExternalPointerCount > 0) {
            self.hideCursorBadge.stringValue = [NSString stringWithFormat:@"无鼠标时自动隐藏指针（已检测到 %d 个外接指针 · 已显示）", gExternalPointerCount];
        } else if (enabled) {
            self.hideCursorBadge.stringValue = @"无鼠标时自动隐藏指针（当前无外接指针 · 已隐藏）";
        } else {
            self.hideCursorBadge.stringValue = @"无鼠标时自动隐藏指针（当前无外接指针 · 已关闭）";
        }
    }
}

- (void)toggleAutoHideCursor:(id)s {
    (void)s;
    [[NSUserDefaults standardUserDefaults] setBool:self.hideCursorSwitch.on forKey:@"AutoHideCursorNoMouse"];
    [self syncAutoHideCursor];
}

- (void)onMenuToggleHideCursor:(id)s {
    (void)s;
    self.hideCursorSwitch.on = !self.hideCursorSwitch.on;
    [[NSUserDefaults standardUserDefaults] setBool:self.hideCursorSwitch.on forKey:@"AutoHideCursorNoMouse"];
    [self syncAutoHideCursor];
}

- (void)toggleCompactMenu:(id)s {
    (void)s;
    [[NSUserDefaults standardUserDefaults] setBool:self.compactMenuSwitch.on forKey:@"CompactMenuBar"];
    [self refreshHardware];
}

- (void)syncAutoPowerUI {
    BOOL en = self.autoPowerSwitch.on;
    self.acModeSelector.dimmed = !en;
    self.battModeSelector.dimmed = !en;
    self.autoPowerBadge.stringValue = en ? @"已开启 · 插拔电自动切换" : @"未开启";
    self.autoPowerBadge.textColor = en ? [NSColor systemGreenColor] : [NSColor secondaryLabelColor];
}

- (void)onAutoPowerChanged:(id)s {
    (void)s;
    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    [ud setBool:self.autoPowerSwitch.on forKey:@"AutoPowerProfile"];
    [ud setInteger:self.acModeSelector.selectedIndex forKey:@"AutoAcModeIdx"];
    [ud setInteger:self.battModeSelector.selectedIndex forKey:@"AutoBattModeIdx"];
    [self syncAutoPowerUI];
}

- (void)onChargeLimitChanged:(id)s {
    (void)s;
    [[NSUserDefaults standardUserDefaults] setInteger:self.chargeLimitSelector.selectedIndex forKey:@"ChargeLimitAlertIdx"];
    self.chargeLimitAlerted = NO;
    [self refreshHardware];
}

- (BOOL)effectiveHudRunning {
    BOOL live = isAppBundleRunning(@"com.unixnu.padfpshud");
    if (self.hudPendingTarget >= 0) {
        if (live == (BOOL)self.hudPendingTarget || [NSDate timeIntervalSinceReferenceDate] >= self.hudPendingUntil) {
            self.hudPendingTarget = -1;
            return live;
        }
        return (BOOL)self.hudPendingTarget;
    }
    return live;
}

- (void)syncHudButtons {
    BOOL hudOn = [self effectiveHudRunning];
    if (self.hudToggleBtn) self.hudToggleBtn.title = hudOn ? @"关闭悬浮 HUD" : @"开启悬浮 HUD";
    if (self.wHudBtn) self.wHudBtn.title = hudOn ? @"关 HUD" : @"开 HUD";
}

- (void)onWorkspaceAppChanged:(NSNotification *)note {
    NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
    if (!app || ![app.bundleIdentifier isEqualToString:@"com.unixnu.padfpshud"]) return;
    self.hudPendingTarget = -1;
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{ [weakSelf syncHudButtons]; });
}

- (void)syncTouchAuthHint {
    if (!self.widgetHintLabel) return;
    if (gHidTouchObserverActive) {
        self.widgetHintLabel.frame = NSMakeRect(16, self.widgetHintLabel.frame.origin.y, self.widgetHintLabel.superview.bounds.size.width - 32, 16);
        self.widgetHintLabel.stringValue = @"提示：长按顶部菜单栏弹出悬浮小工具；短按打开主窗口；右键打开快捷菜单";
        if (self.authTouchBtn) self.authTouchBtn.hidden = YES;
    } else {
        self.widgetHintLabel.frame = NSMakeRect(16, self.widgetHintLabel.frame.origin.y, self.widgetHintLabel.superview.bounds.size.width - 122, 16);
        self.widgetHintLabel.stringValue = @"提示：未授「输入监控」前，点击菜单栏直接开悬浮小工具（点「主屏」进窗口）";
        if (self.authTouchBtn) self.authTouchBtn.hidden = NO;
    }
}

- (void)onRequestTouchAuth:(id)s {
    (void)s;
    (void)IOHIDRequestAccess(kIOHIDRequestTypeListenEvent);
    startHidTouchObserver();
    [self syncTouchAuthHint];
    if (!gHidTouchObserverActive) {
        NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ListenEvent"];
        if (url) [[NSWorkspace sharedWorkspace] openURL:url];
    }
}

- (void)onToggleFpsHud:(id)s {
    (void)s;
    NSArray<NSRunningApplication *> *apps = runningAppsForBundleId(@"com.unixnu.padfpshud");
    BOOL wantOn = (apps.count == 0);
    self.hudPendingTarget = wantOn ? 1 : 0;
    self.hudPendingUntil = [NSDate timeIntervalSinceReferenceDate] + 2.0;
    [self syncHudButtons];

    if (!wantOn) {
        for (NSRunningApplication *a in apps) (void)[a terminate];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(600 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
            for (NSRunningApplication *a in runningAppsForBundleId(@"com.unixnu.padfpshud")) {
                if (!a.terminated) (void)[a forceTerminate];
            }
        });
    } else {
        BOOL ok = launchAppByBundleOrPaths(@"com.unixnu.padfpshud", @[@"/Applications/帧率浮窗.app", @"/Applications/PadFpsHud.app"]);
        if (!ok) {
            self.hudPendingTarget = -1;
            [self syncHudButtons];
            return;
        }
    }

    __weak typeof(self) weakSelf = self;
    static const int64_t kDelaysMs[3] = { 250, 700, 1500 };
    for (int i = 0; i < 3; ++i) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, kDelaysMs[i] * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            [weakSelf syncHudButtons];
        });
    }
}

- (void)onSleepNow:(id)s {
    (void)s;
    if (self.keepAwakeOn) [self setKeepAwakeEnabled:NO];
    NSTask *t = [[NSTask alloc] init];
    t.launchPath = @"/usr/bin/pmset";
    t.arguments = @[@"sleepnow"];
    @try { [t launch]; } @catch (NSException *e) { (void)e; }
}

- (void)onCopyDiagSnapshot:(id)s {
    (void)s;
    const BattTelemetry *t = &_lastTelemetry;
    double battW = ((double)t->voltageMv * (double)t->amperageMa) / 1000000.0;
    static NSString *const kModeShort[4] = { @"省电", @"均衡", @"性能", @"极致" };
    NSString *modeStr = t->hasPerfMode ? kModeShort[t->perfMode < 4u ? t->perfMode : 1u] : @"未知";
    NSString *snap = [NSString stringWithFormat:
        @"[OPD2513 诊断快照]\n"
        @"模式: %@ | 刷新率: %u Hz | 温度墙解锁: %@\n"
        @"电源: %@ | %d%% (%d/%d mAh) | %.3fV %lldmA (%@%.2fW) | 电池 %.1f°C\n"
        @"CPU: M=%uMHz(%u%% %.1f°C) P=%uMHz(%u%% %.1f°C)\n"
        @"GPU: %uMHz(%u%% L%u·BW%u %.1f°C) %@\n"
        @"PSCI: 核级掉电 %u 次 (失败 %u) | 深睡 %u 次 (%@)",
        modeStr, self.targetRefreshHz, t->thermalUnlock ? @"开" : @"关",
        t->externalConnected ? @"外接供电" : @"电池供电", t->soc, t->rawCap, t->maxCap,
        (double)t->voltageMv / 1000.0, t->amperageMa, battW >= 0 ? @"+" : @"", battW, t->tempC,
        t->cpuMMHz, t->cpuMUtilPct, t->cpuMTempC, t->cpuPMHz, t->cpuPUtilPct, t->cpuPTempC,
        t->gpuMHz, t->gpuBusyPct, t->gpuPerfLevel, t->gpuBwLevel, t->gpuTempC,
        gpuCapDetail(t),
        t->psciIdleTotal, t->psciIdleFails, t->sleepPsciEntries, sleepDepthName(t->sleepPsciDepth)];
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    [pb setString:snap forType:NSPasteboardTypeString];
    self.diagCopyBtn.title = @"已复制 ✓";
    if (self.wDiagBtn) self.wDiagBtn.title = @"已复制";
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1800 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        self.diagCopyBtn.title = @"复制诊断快照";
        if (self.wDiagBtn) self.wDiagBtn.title = @"快照";
    });
}

- (void)onSwitchToAndroid:(id)s {
    (void)s;
    NSAlert *al = [[NSAlert alloc] init];
    al.messageText = @"打开「一键切换安卓」？";
    al.informativeText = @"将启动系统自带的「一键切换安卓」工具进行安全校验并重启回 Android。";
    [al addButtonWithTitle:@"打开切换工具"];
    [al addButtonWithTitle:@"取消"];
    if ([al runModal] == NSAlertFirstButtonReturn) {
        (void)launchAppByBundleOrPaths(@"com.unixnu.padswitchandroid", @[@"/Applications/一键切换安卓.app", @"/Applications/PadSwitchAndroid.app"]);
    }
}

- (void)toggleWindow:(id)s {
    (void)s;
    if (self.window.isMiniaturized) {
        [self.window deminiaturize:nil];
        [self.window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    } else if (self.window.isVisible) {
        [self.window orderOut:nil];
    } else {
        [self.window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }
    [self syncTimersForVisibility];
    if (self.window.isVisible) [self refreshHardware];
}
- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)flag {
    (void)sender; (void)flag;
    if (self.window.isMiniaturized) [self.window deminiaturize:nil];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [self syncTimersForVisibility];
    [self refreshHardware];
    return YES;
}
- (void)hideWindow:(id)s   { (void)s; [self.window orderOut:nil]; [self syncTimersForVisibility]; }
- (void)quitApp:(id)s      { (void)s; [NSApp terminate:nil]; }
- (BOOL)windowShouldClose:(NSWindow *)s { (void)s; [self.window orderOut:nil]; [self syncTimersForVisibility]; return NO; }
- (void)windowDidMiniaturize:(NSNotification *)n { (void)n; [self syncTimersForVisibility]; }
- (void)windowDidChangeOcclusionState:(NSNotification *)n {
    [self syncTimersForVisibility];
    if (!self.screensAsleep && windowNeedsUpdates(n.object)) [self refreshHardware];
}
- (void)windowDidDeminiaturize:(NSNotification *)n { (void)n; [self syncTimersForVisibility]; [self refreshHardware]; }
- (void)togglePin:(id)s    { (void)s; self.window.level = self.pinSwitch.on ? NSFloatingWindowLevel : NSNormalWindowLevel; }
- (void)toggleThermalUnlock:(id)s {
    (void)s;
    BOOL want = self.thermalUnlockSwitch.on;
    if (!writeThermalUnlock(want)) {
        self.thermalUnlockSwitch.on = !want;
    }
    [self refreshHardware];
}
- (void)onPerfModeChanged:(id)s {
    (void)s;
    [self applyPerfModeIndex:self.perfModeSelector.selectedIndex];
}

- (void)toggleAutoStart:(id)s {
    (void)s; NSString *path = launchAgentPath();
    if (self.autoStartSwitch.on) {
        [[NSFileManager defaultManager] createDirectoryAtPath:[path stringByDeletingLastPathComponent] withIntermediateDirectories:YES attributes:nil error:nil];
        [@{ @"Label": @"com.unixnu.padmonitor", @"ProgramArguments": @[[[NSBundle mainBundle] executablePath]], @"RunAtLoad": @YES, @"KeepAlive": @NO } writeToFile:path atomically:YES];
    } else [[NSFileManager defaultManager] removeItemAtPath:path error:nil];
}

- (BOOL)setBuiltinID:(CGDirectDisplayID)tid enabled:(BOOL)enabled {
    if (!padCanConfigurePanel(tid, self.hiddenBuiltinID, enabled, self.screensAsleep,
                              self.configuringPanel, displayChangePending())) return NO;
    ConfigureDisplayEnabledFn fn = resolveConfigureDisplayEnabled();
    if (!fn) return NO;
    self.configuringPanel = YES;
    BOOL success = NO;
    CGDisplayConfigRef cfg = NULL;
    if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
        if (fn(cfg, tid, enabled) == kCGErrorSuccess) {
            success = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession) == kCGErrorSuccess;
            if (success && !enabled) self.hiddenBuiltinID = tid;
        } else CGCancelDisplayConfiguration(cfg);
    }
    self.configuringPanel = NO;
    return success;
}
- (void)restoreBuiltinIfHidden {
    const CGDirectDisplayID tid = self.hiddenBuiltinID;
    if (tid && !displayIsActuallyActive(tid)) [self setBuiltinID:tid enabled:YES];
}
- (void)cancelDisplayRecovery {
    if (!self.restoreTimer && !self.restoreAttempts && self.nextRestoreTime == 0) return;
    [self.restoreTimer invalidate];
    self.restoreTimer = nil;
    self.restoreAttempts = 0;
    self.nextRestoreTime = 0;
}
- (void)onScreenPower:(NSNotification *)notification {
    self.screensAsleep = [notification.name isEqualToString:NSWorkspaceScreensDidSleepNotification];
    self.externalFirstSeenAt = 0;
    [self cancelDisplayRecovery];
    [self syncTimersForVisibility];
    if (!self.screensAsleep) [self refreshHardware];
}
- (void)retryDisplayRecovery:(NSTimer *)timer {
    if (timer != self.restoreTimer) return;
    self.restoreTimer = nil;
    [self syncExternalClamshell];
}
- (void)syncExternalClamshell {
    if (self.screensAsleep || self.configuringPanel || displayChangePending()) return;
    BOOL wantHide = self.autoHideSwitch.on;
    if (!wantHide && !self.hiddenBuiltinID) return;
    CGDirectDisplayID online[16]; uint32_t count = 0;
    if (CGGetOnlineDisplayList(16, online, &count) != kCGErrorSuccess) return;
    CGDirectDisplayID builtinID = self.hiddenBuiltinID;
    for (uint32_t i = 0; i < count; ++i) {
        if (isBuiltinDisplayID(online[i])) {
            if (builtinID && builtinID != online[i]) return;
            builtinID = online[i];
        }
    }
    if (!builtinID) return;
    int realExt = 0; BOOL knownStill = NO;
    for (uint32_t i = 0; i < count; ++i) {
        CGDirectDisplayID d = online[i];
        if (d == builtinID || isBuiltinDisplayID(d)) continue;
        if (CGDisplayIsAsleep(d)) return;
        if (!displayIsActuallyActive(d)) continue;
        if (self.knownRealExternalID && d == self.knownRealExternalID) { realExt++; knownStill = YES; }
        else if (isRealExternalDisplayID(d, builtinID)) { self.knownRealExternalID = d; realExt++; knownStill = YES; }
    }
    if (!knownStill) self.knownRealExternalID = 0;
    if (!wantHide || realExt == 0) {
        self.externalFirstSeenAt = 0;
        self.hideBuiltinFailed = NO;
        // Do not enter CGCompleteDisplayConfiguration on an ordinary sleep,
        // even if the display callback precedes NSWorkspaceScreensDidSleep.
        if (!self.hiddenBuiltinID) return;
        if (displayIsActuallyActive(builtinID)) {
            self.hiddenBuiltinID = 0;
            [self cancelDisplayRecovery];
            return;
        }
        // Only one retry may be pending, even if a display callback and the
        // hardware timer both observe the same failed restore.
        if (self.restoreTimer || CACurrentMediaTime() < self.nextRestoreTime) return;
        // A failed configuration can itself trigger display notifications.
        // After the three short retries, let normal polling try at most every 5s.
        static const NSTimeInterval delays[] = {0.25, 0.45, 0.80};
        if (self.restoreAttempts >= sizeof(delays) / sizeof(delays[0]))
            self.nextRestoreTime = CACurrentMediaTime() + 5.0;
        [self setBuiltinID:builtinID enabled:YES];
        if (displayIsActuallyActive(builtinID)) {
            self.hiddenBuiltinID = 0;
            [self cancelDisplayRecovery];
            return;
        }
        if (self.restoreAttempts < sizeof(delays) / sizeof(delays[0])) {
            NSTimeInterval delay = delays[self.restoreAttempts++];
            self.restoreTimer = [NSTimer scheduledTimerWithTimeInterval:delay target:self
                selector:@selector(retryDisplayRecovery:) userInfo:nil repeats:NO];
        }
        return;
    }
    [self cancelDisplayRecovery];
    NSTimeInterval now = CACurrentMediaTime();
    if (self.externalFirstSeenAt == 0) {
        self.externalFirstSeenAt = now;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1100 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{ [self syncExternalClamshell]; });
        return;
    }
    if (now - self.externalFirstSeenAt < 1.0) return;
    if (!self.hiddenBuiltinID && displayIsActuallyActive(builtinID) &&
        !CGDisplayIsAsleep(builtinID) && !self.hideBuiltinFailed) {
        self.hideBuiltinFailed = ![self setBuiltinID:builtinID enabled:NO];
    }
}
- (void)toggleAutoHide:(id)s {
    (void)s; [[NSUserDefaults standardUserDefaults] setBool:self.autoHideSwitch.on forKey:@"AutoHideBuiltinOnExternal"];
    self.hideBuiltinFailed = NO; [self cancelDisplayRecovery]; [self refreshHardware];
}
- (void)applicationWillTerminate:(NSNotification *)n {
    (void)n;
    stopHidTouchObserver();
    stopPointerHidObserver();
    applySystemCursorHidden(NO);
    [self cancelStatusLongPress];
    [self removeWidgetOutsideMonitor];
    [self cancelDisplayRecovery];
    if (self.widgetPanel && self.widgetPinned) {
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        [ud setDouble:self.widgetPanel.frame.origin.x forKey:@"WidgetPosX"];
        [ud setDouble:self.widgetPanel.frame.origin.y forKey:@"WidgetPosY"];
    }
    if (self.keepAwakeAssertion) { IOPMAssertionRelease(self.keepAwakeAssertion); self.keepAwakeAssertion = 0; }
    [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:self];
    CGDisplayRemoveReconfigurationCallback(displayReconfigCallback, (__bridge void *)self);
    if (!self.screensAsleep) [self restoreBuiltinIfHidden];
}

// ============================================================================
// Live Hardware, Power, Automation & Storage Refresh
// ============================================================================
- (void)refreshHardware {
    [self syncExternalClamshell];
    BattTelemetry t = readBatteryTelemetry();
    if (!t.valid) return;
    self.lastTelemetry = t;

    // 1) Plug / unplug automatic power profile switching
    int curExt = t.externalConnected ? 1 : 0;
    if (self.lastExternalState >= 0 && curExt != self.lastExternalState && self.autoPowerSwitch.on) {
        NSInteger acIdx = self.acModeSelector.selectedIndex;
        NSInteger battIdx = self.battModeSelector.selectedIndex;
        uint32_t mode = curExt ? ((acIdx >= 0 && acIdx <= 2) ? (uint32_t)acIdx + 1u : 1u)
                               : (battIdx == 1 ? 1u : 0u);
        if (writePerfMode(mode))
            [[NSUserDefaults standardUserDefaults] setInteger:(NSInteger)mode forKey:@"IcelandPerfMode"];
    }
    if (curExt == 0) self.chargeLimitAlerted = NO;
    self.lastExternalState = curExt;

    // 2) Charge limit alert (80% / 90%)
    static const int kChargeLimits[3] = { 0, 80, 90 };
    NSInteger limIdx = self.chargeLimitSelector.selectedIndex;
    int limPct = (limIdx >= 0 && limIdx < 3) ? kChargeLimits[limIdx] : 0;
    if (limPct > 0 && t.externalConnected && t.soc >= limPct) {
        if (!self.chargeLimitAlerted) {
            self.chargeLimitAlerted = YES;
            NSTask *snd = [[NSTask alloc] init];
            snd.launchPath = @"/usr/bin/afplay";
            snd.arguments = @[@"/System/Library/Sounds/Glass.aiff"];
            @try { [snd launch]; } @catch (NSException *e) { (void)e; }
        }
    } else if (limPct > 0 && t.soc <= limPct - 3) {
        self.chargeLimitAlerted = NO;
    }

    // Keep charging and power profiles active without updating status windows in sleep.
    if (self.screensAsleep) return;

    // 3) Smooth battery current EWMA & ETA estimation
    if (self.smoothBattMa == 0.0 || ((self.smoothBattMa > 0.0) != (t.amperageMa > 0))) {
        self.smoothBattMa = (double)t.amperageMa;
    } else {
        self.smoothBattMa = self.smoothBattMa * 0.78 + (double)t.amperageMa * 0.22;
    }
    NSString *etaStr = @"";
    if (t.externalConnected && self.smoothBattMa > 150.0 && t.rawCap > 0 && t.maxCap > t.rawCap) {
        etaStr = formatEtaMinutes(((double)(t.maxCap - t.rawCap) * 60.0) / self.smoothBattMa, YES);
    } else if (!t.externalConnected && self.smoothBattMa < -80.0 && t.rawCap > 0) {
        etaStr = formatEtaMinutes(((double)t.rawCap * 60.0) / (-self.smoothBattMa), NO);
    }
    self.lastEtaText = etaStr;

    double maxCpuT = -100.0;
    if (t.cpuMTempValid) maxCpuT = t.cpuMTempC;
    if (t.cpuPTempValid && t.cpuPTempC > maxCpuT) maxCpuT = t.cpuPTempC;

    double battPowerW = ((double)t.voltageMv * (double)t.amperageMa) / 1000000.0;
    double cpPowerW = ((double)t.svoocVbusMv * (double)t.svoocIbusMa) / 1000000.0;
    double displayPowerW = (t.svoocMode >= 2 && (t.svoocWatts > 0 || cpPowerW > 5.0) && cpPowerW > fabs(battPowerW)) ? cpPowerW : battPowerW;
    NSString *sign = displayPowerW >= 0.05 ? @"+" : @"";
    NSString *icon = t.externalConnected ? @"⚡" : @"🔋";
    NSString *vpuTag = (t.hasVpuTelemetry && t.vpuActive) ? @" 🎬" : @"";
    NSString *kaTag = self.keepAwakeOn ? @" ☕" : @"";
    NSString *bellTag = (self.chargeLimitAlerted && t.externalConnected) ? @" 🔔" : @"";
    NSString *title;
    if (self.compactMenuSwitch.on) {
        title = [NSString stringWithFormat:@"%@ %@%.1fW  %d%%%@%@", icon, sign, displayPowerW, t.soc, kaTag, bellTag];
    } else {
        title = (t.hasHwTelemetry && maxCpuT > 0.0 && t.gpuTempValid)
            ? [NSString stringWithFormat:@"%@ %@%.1fW  C%.0f° G%.0f°%@  %d%%%@%@", icon, sign, displayPowerW, maxCpuT, t.gpuTempC, vpuTag, t.soc, kaTag, bellTag]
            : [NSString stringWithFormat:@"%@ %@%.1fW  %.1f°C  %d%%%@%@", icon, sign, displayPowerW, t.tempC, t.soc, kaTag, bellTag];
    }
    if (![self.statusItem.button.title isEqualToString:title]) self.statusItem.button.title = title;
    if (self.statusTouchView && !NSEqualRects(self.statusTouchView.frame, self.statusItem.button.bounds))
        self.statusTouchView.frame = self.statusItem.button.bounds;
    // Update Floating Quick Widget whenever visible (regardless of main window page/visibility)
    [self updateWidgetUIWithTelemetry:&t displayPowerW:displayPowerW battPowerW:battPowerW maxCpuT:maxCpuT etaStr:etaStr];

    // Update Page 2 (Quick Tools) when visible
    if (!windowNeedsUpdates(self.window)) return;
    if (self.activePage == 2) {
        self.refreshRateBadge.stringValue = [NSString stringWithFormat:@"DPU 动态刷新率 · 当前 %u Hz", self.targetRefreshHz];
        if (t.hasPsciTelemetry) {
            self.psciSummaryLabel.stringValue = [NSString stringWithFormat:@"PSCI 核级掉电 (C4): 累计 %u 次  |  失败 %u 次", t.psciIdleTotal, t.psciIdleFails];
            self.psciSleepLabel.stringValue = [NSString stringWithFormat:@"上次深睡层级: %@  |  累计深睡 %u 次", sleepDepthName(t.sleepPsciDepth), t.sleepPsciEntries];
            self.psciSleepLabel.textColor = (t.sleepPsciDepth >= 3u) ? [NSColor systemGreenColor]
                                          : (t.sleepPsciDepth >= 1u ? [NSColor systemCyanColor] : [NSColor secondaryLabelColor]);
        } else {
            self.psciSummaryLabel.stringValue = @"PSCI 核级掉电: 等待新版内核遥测";
            self.psciSleepLabel.stringValue = @"上次深睡层级: --";
        }
        self.etaSummaryLabel.stringValue = etaStr.length
            ? [NSString stringWithFormat:@"实时估算: %@（平滑电流 %.0f mA）", etaStr, self.smoothBattMa]
            : [NSString stringWithFormat:@"实时估算: %@（平滑电流 %.0f mA）", t.fullyCharged ? @"已充满" : @"等待稳定采样", self.smoothBattMa];
        [self syncHudButtons];
        if (limPct > 0 && self.chargeLimitAlerted && t.externalConnected) {
            self.chargeLimitBadge.stringValue = [NSString stringWithFormat:@"🔔 电量已达 %d%% 上限，可拔掉充电器", limPct];
            self.chargeLimitBadge.textColor = [NSColor systemOrangeColor];
        } else {
            self.chargeLimitBadge.stringValue = @"充电上限提醒（到达设定电量提示音 + 菜单栏铃铛）";
            self.chargeLimitBadge.textColor = [NSColor labelColor];
        }
        return;
    }

    // Skip hidden window layout/disk/UI redraws to minimize idle CPU & WindowServer wakeups!
    if (self.activePage != 0) return;

    double cpuPct = readCpuUsagePercent(), usedGB = 0, totalGB = 0;
    readMemoryGB(&usedGB, &totalGB);

    if (t.hasHwTelemetry) {
        uint32_t mMax = t.cpuMMaxMHz ?: 3630, pMax = t.cpuPMaxMHz ?: 4230, gMax = t.gpuMaxMHz ?: 1200;
        self.cpuMFreq.stringValue = [NSString stringWithFormat:@"CPU 中核 (6×M): %4u / %u MHz   负载 %2u%%", t.cpuMMHz, mMax, t.cpuMUtilPct];
        self.cpuMBar.progress = (double)t.cpuMMHz / (double)mMax;
        self.cpuMTemp.stringValue = t.cpuMTempValid ? [NSString stringWithFormat:@"%.1f°C", t.cpuMTempC] : @"--.-°C";
        self.cpuMTemp.textColor = t.cpuMTempValid ? socTempColor(t.cpuMTempC) : [NSColor secondaryLabelColor];

        self.cpuPFreq.stringValue = [NSString stringWithFormat:@"CPU 大核 (2×P): %4u / %u MHz   负载 %2u%%", t.cpuPMHz, pMax, t.cpuPUtilPct];
        self.cpuPBar.progress = (double)t.cpuPMHz / (double)pMax;
        self.cpuPTemp.stringValue = t.cpuPTempValid ? [NSString stringWithFormat:@"%.1f°C", t.cpuPTempC] : @"--.-°C";
        self.cpuPTemp.textColor = t.cpuPTempValid ? socTempColor(t.cpuPTempC) : [NSColor secondaryLabelColor];

        self.gpuFreq.stringValue = [NSString stringWithFormat:@"GPU Adreno 840: %4u / %u MHz   占用 %2u%% (L%u·BW%u)", t.gpuMHz, gMax, t.gpuBusyPct, t.gpuPerfLevel, t.gpuBwLevel];
        self.gpuFreq.toolTip = t.gpuCapMHz ? gpuCapDetail(&t) : nil;
        self.gpuBar.progress = (double)t.gpuMHz / (double)gMax;
        self.gpuTemp.stringValue = t.gpuTempValid ? [NSString stringWithFormat:@"%.1f°C", t.gpuTempC] : @"--.-°C";
        self.gpuTemp.textColor = t.gpuTempValid ? socTempColor(t.gpuTempC) : [NSColor secondaryLabelColor];

        // A clock ratio does not measure 3D throughput. Report the live
        // policy cap separately from the current clock and busy percentage.
        if (t.gpuCapMHz && t.gpuPanelHz) {
            self.gpuCapLabel.stringValue = [NSString stringWithFormat:
                @"GPU 调频上限   %u / %u MHz    内屏 %u Hz", t.gpuCapMHz, gMax, t.gpuPanelHz];
            self.gpuCapBadge.stringValue = gpuCapReason(&t);
            self.gpuCapBadge.toolTip = self.gpuCapLabel.toolTip = gpuCapDetail(&t);
            self.gpuCapBadge.textColor = t.gpuCapReason >= 3 ? NSColor.systemOrangeColor : NSColor.systemGreenColor;
            self.gpuCapBar.progress = fmin(1.0, (double)t.gpuCapMHz / gMax);
        } else {
            self.gpuCapLabel.stringValue = @"GPU 调频上限   暂无内核遥测";
            self.gpuCapBadge.stringValue = @"—";
            self.gpuCapBadge.toolTip = self.gpuCapLabel.toolTip = nil;
            self.gpuCapBar.progress = 0;
        }

        double peakSoc = fmax(maxCpuT, t.gpuTempValid ? t.gpuTempC : -100.0);
        NSString *uTag = t.thermalUnlock ? @" · 🔥已解锁" : @"";
        if (t.gpuCapReason >= 3 && t.gpuCapReason <= 5) { self.socBadge.stringValue = [NSString stringWithFormat:@"%@ · %u 秒%@", gpuCapReason(&t), t.gpuThermalSeconds, uTag]; self.socBadge.textColor = NSColor.systemOrangeColor; }
        else if (peakSoc >= (t.thermalUnlock ? 98.0 : 88.0)) { self.socBadge.stringValue = [NSString stringWithFormat:@"芯片高温 (%.1f°C)%@", peakSoc, uTag]; self.socBadge.textColor = [NSColor systemRedColor]; }
        else if (peakSoc >= 70.0) { self.socBadge.stringValue = [NSString stringWithFormat:@"高负载运行 (%.1f°C)%@", peakSoc, uTag]; self.socBadge.textColor = [NSColor systemOrangeColor]; }
        else if (peakSoc > 0.0) { self.socBadge.stringValue = [NSString stringWithFormat:@"凉爽省电 (%.1f°C)%@", peakSoc, uTag]; self.socBadge.textColor = [NSColor systemGreenColor]; }
        else { self.socBadge.stringValue = t.thermalUnlock ? @"SM8850P · 🔥软温控墙已解锁" : @"SM8850P 实时遥测"; self.socBadge.textColor = [NSColor systemCyanColor]; }
    }
    if (t.hasPerfMode) {
        self.perfModeSelector.dimmed = NO;
        self.perfModeSelector.selectedIndex = (NSInteger)t.perfMode;
        static NSString *const kModeDesc[4] = {
            @"调度模式：省电（续航优先 · 低温限频）",
            @"调度模式：均衡（日常推荐 · 动态调频）",
            @"调度模式：性能（高频响应 · 满血带宽）",
            @"极致模式（高负载优先，保留温控）"
        };
        NSColor *mCol = (t.perfMode == 0u) ? [NSColor systemGreenColor]
                      : (t.perfMode == 1u) ? [NSColor labelColor]
                      : (t.perfMode == 2u) ? [NSColor systemCyanColor]
                                           : [NSColor systemOrangeColor];
        self.perfModeLabel.stringValue = kModeDesc[t.perfMode < 4u ? t.perfMode : 1u];
        self.perfModeLabel.textColor = mCol;
    } else {
        self.perfModeSelector.dimmed = YES;
        self.perfModeLabel.stringValue = @"调度模式（当前内核不支持）";
        self.perfModeLabel.textColor = [NSColor secondaryLabelColor];
    }
    if (t.hasThermalUnlock) {
        self.thermalUnlockSwitch.dimmed = NO;
        self.thermalUnlockSwitch.on = t.thermalUnlock;
        if (t.thermalUnlock) {
            if (t.tempC >= 40.5) {
                self.thermalUnlockLabel.stringValue = @"🔥 已解锁 CPU/GPU 温度墙（电池温控保护生效中）";
                self.thermalUnlockLabel.textColor = [NSColor systemRedColor];
            } else {
                self.thermalUnlockLabel.stringValue = @"🔥 已解锁 CPU/GPU 温度墙（性能释放模式 · 保留硬件安全保护）";
                self.thermalUnlockLabel.textColor = [NSColor systemOrangeColor];
            }
        } else {
            self.thermalUnlockLabel.stringValue = @"解锁 CPU/GPU 温度墙（标准温控模式）";
            self.thermalUnlockLabel.textColor = [NSColor labelColor];
        }
    } else {
        self.thermalUnlockSwitch.dimmed = YES;
        self.thermalUnlockSwitch.on = NO;
        self.thermalUnlockLabel.stringValue = @"解锁 CPU/GPU 温度墙（当前内核不支持）";
        self.thermalUnlockLabel.textColor = [NSColor secondaryLabelColor];
    }

    NSTimeInterval vpuNowTs = [NSDate timeIntervalSinceReferenceDate];
    double vpuFps = 0.0;
    if (t.hasVpuTelemetry) {
        if (gPrevVpuTs > 0.0 && vpuNowTs > gPrevVpuTs && t.vpuFrames >= gPrevVpuFrames) {
            vpuFps = (double)(t.vpuFrames - gPrevVpuFrames) / (vpuNowTs - gPrevVpuTs);
        }
        gPrevVpuFrames = t.vpuFrames;
        gPrevVpuTs = vpuNowTs;
        uint32_t vw = (t.vpuResolution >> 16) & 0xffffu;
        uint32_t vh = t.vpuResolution & 0xffffu;
        NSString *resStr = (vw > 0 && vh > 0) ? [NSString stringWithFormat:@" · %u×%u", vw, vh] : @"";
        if (!t.vpuReady) {
            self.vpuFreq.stringValue = @"VPU Iris 4.0:   未就绪";
            self.vpuState.stringValue = @"离线";
            self.vpuState.textColor = [NSColor secondaryLabelColor];
            self.vpuBar.progress = 0.0;
        } else if (t.vpuActive) {
            self.vpuFreq.stringValue = [NSString stringWithFormat:@"VPU Iris 4.0:   %3u MHz · %.0f fps · %u 路%@  (累计 %u 帧)", t.vpuMHz ?: 666u, vpuFps, t.vpuSessions, resStr, t.vpuFrames];
            self.vpuState.stringValue = @"硬件解码";
            self.vpuState.textColor = [NSColor systemPurpleColor];
            self.vpuBar.progress = fmax(0.28, fmin(1.0, vpuFps > 0.5 ? (vpuFps / 120.0) : 0.45));
        } else {
            self.vpuFreq.stringValue = [NSString stringWithFormat:@"VPU Iris 4.0:     0 MHz · H.264/HEVC 就绪%@  (累计 %u 帧 · 休眠 %u 次)", resStr, t.vpuFrames, t.vpuSuspends];
            self.vpuState.stringValue = @"深度休眠";
            self.vpuState.textColor = [NSColor systemGreenColor];
            self.vpuBar.progress = 0.0;
        }
    } else {
        self.vpuFreq.stringValue = @"VPU Iris 4.0:   等待内核遥测";
        self.vpuState.stringValue = @"--";
        self.vpuState.textColor = [NSColor secondaryLabelColor];
        self.vpuBar.progress = 0.0;
    }

    NSColor *pColor = [NSColor labelColor];
    self.protoBadge.stringValue = protocolLabel(&t, &pColor);
    self.protoBadge.textColor = pColor;

    self.powerBig.stringValue = [NSString stringWithFormat:@"%@%.2f W", sign, displayPowerW];
    self.powerBig.textColor = (t.svoocMode >= 2) ? [NSColor systemGreenColor] : (displayPowerW >= 0.5 ? [NSColor systemCyanColor] : [NSColor labelColor]);
    self.powerSub.stringValue = [NSString stringWithFormat:@"电池端: %.3f V  |  %lld mA  |  净功率 %@%.2f W", (double)t.voltageMv / 1000.0, t.amperageMa, battPowerW >= 0 ? @"+" : @"", battPowerW];
    self.inputDetail.stringValue = t.externalConnected
        ? [NSString stringWithFormat:@"Vbus %.2f V  |  Ibus %d mA  |  协商 %dW (%.2fV / %.2fA)", (double)(t.svoocVbusMv ?: t.adapterVoltageMv) / 1000.0, t.svoocIbusMa, t.svoocWatts ?: t.adapterWatts, (double)t.adapterVoltageMv / 1000.0, (double)t.adapterCurrentMa / 1000.0]
        : @"未连接外部电源（USB-C 空闲）";

    self.tempBig.stringValue = [NSString stringWithFormat:@"%.1f °C", t.tempC];
    NSString *tBand; NSColor *tColor;
    if (t.tempC < 16.0) { tBand = @"低温限流"; tColor = [NSColor systemCyanColor]; }
    else if (t.tempC < 39.0) { tBand = @"最佳温区"; tColor = [NSColor systemGreenColor]; }
    else if (t.tempC < 42.0) { tBand = @"温热降功"; tColor = [NSColor systemOrangeColor]; }
    else { tBand = @"高温保护"; tColor = [NSColor systemRedColor]; }
    self.tempStatus.stringValue = tBand; self.tempStatus.textColor = tColor; self.tempBig.textColor = tColor;
    self.cpDetail.stringValue = [NSString stringWithFormat:@"SC8547D 双泵 (0x%02x/0x%02x): %@\nVac %.2fV  ·  Vbat %.3fV", t.svoocMasterId, t.svoocSlaveId, svoocStageName(t.svoocStage), (double)t.svoocVacMv / 1000.0, (double)t.svoocVbatMv / 1000.0];

    VolumeUsage sysV = readVolumeUsage("/System/Volumes/Data");
    self.sysVolLabel.stringValue = sysV.mounted ? [NSString stringWithFormat:@"系统盘 (macOS Data): 已用 %.1f / %.1f GB  ·  可用 %.1f GB (%.0f%%)", sysV.usedGB, sysV.totalGB, sysV.freeGB, sysV.usedPct] : @"系统盘: 未挂载";
    self.sysVolBar.progress = sysV.mounted ? (sysV.usedPct / 100.0) : 0.0;

    VolumeUsage dataV = readVolumeUsage("/Volumes/MacData");
    self.dataVolLabel.stringValue = dataV.mounted ? [NSString stringWithFormat:@"数据盘 (MacData):    已用 %.1f / %.1f GB  ·  可用 %.1f GB (%.0f%%)", dataV.usedGB, dataV.totalGB, dataV.freeGB, dataV.usedPct] : @"数据盘 (MacData): 未挂载";
    self.dataVolBar.progress = dataV.mounted ? (dataV.usedPct / 100.0) : 0.0;

    DiskIoTotals dio = readDiskIoTotals();
    NSTimeInterval nowTs = [NSDate timeIntervalSinceReferenceDate];
    double rdMBs = 0.0, wrMBs = 0.0;
    if (gPrevDiskTs > 0.0 && nowTs > gPrevDiskTs) {
        double dt = nowTs - gPrevDiskTs;
        if (dio.bytesRead >= gPrevDiskRead) rdMBs = (double)(dio.bytesRead - gPrevDiskRead) / (1024.0 * 1024.0) / dt;
        if (dio.bytesWrite >= gPrevDiskWrite) wrMBs = (double)(dio.bytesWrite - gPrevDiskWrite) / (1024.0 * 1024.0) / dt;
    }
    gPrevDiskRead = dio.bytesRead; gPrevDiskWrite = dio.bytesWrite; gPrevDiskTs = nowTs;
    self.diskHealthBadge.stringValue = (dio.errors == 0) ? [NSString stringWithFormat:@"UFS 4.0 固态 (%u LUN) · 健康正常 (0 错)", dio.driveCount] : [NSString stringWithFormat:@"UFS 4.0 固态 · 异常 (%llu 错)", (unsigned long long)dio.errors];
    self.diskHealthBadge.textColor = (dio.errors == 0) ? [NSColor systemGreenColor] : [NSColor systemRedColor];
    const double kGiB = 1024.0 * 1024.0 * 1024.0;
    self.diskIoLabel.stringValue = [NSString stringWithFormat:@"实时吞吐: 读 %.1f MB/s · 写 %.1f MB/s   |   累计: 读 %.2f GB · 写 %.2f GB   |   重试 %llu", rdMBs, wrMBs, (double)dio.bytesRead / kGiB, (double)dio.bytesWrite / kGiB, (unsigned long long)dio.retries];

    self.battDetail.stringValue = etaStr.length
        ? [NSString stringWithFormat:@"电量 %d%% (%d / %d mAh)  ·  %@  |  健康 %@", t.soc, t.rawCap, t.maxCap, etaStr, t.health]
        : [NSString stringWithFormat:@"电量 %d%% (%d / %d mAh)  |  健康 %@", t.soc, t.rawCap, t.maxCap, t.health];
    self.battBar.progress = (double)t.soc / 100.0;

    NetIoTotals nio = readNetIoTotals();
    double rxBps = 0.0, txBps = 0.0;
    if (gPrevNetTs > 0.0 && nowTs > gPrevNetTs) {
        double dt = nowTs - gPrevNetTs;
        if (nio.rxBytes >= gPrevNetRx) rxBps = (double)(nio.rxBytes - gPrevNetRx) / dt;
        if (nio.txBytes >= gPrevNetTx) txBps = (double)(nio.txBytes - gPrevNetTx) / dt;
    }
    gPrevNetRx = nio.rxBytes; gPrevNetTx = nio.txBytes; gPrevNetTs = nowTs;
    NSString *ifStr = nio.ifName[0] ? [NSString stringWithUTF8String:nio.ifName] : @"en0";
    if (nio.up && nio.ipAddr[0]) {
        self.netBadge.stringValue = [NSString stringWithFormat:@"Wi-Fi 已连 (%@ · %s)", ifStr, nio.ipAddr];
        self.netBadge.textColor = [NSColor systemGreenColor];
    } else if (nio.up) {
        self.netBadge.stringValue = [NSString stringWithFormat:@"网卡活跃 (%@)", ifStr];
        self.netBadge.textColor = [NSColor systemCyanColor];
    } else {
        self.netBadge.stringValue = @"网络未连接";
        self.netBadge.textColor = [NSColor secondaryLabelColor];
    }
    self.netDownLabel.stringValue = [NSString stringWithFormat:@"↓ 下载速率: %@", formatNetRate(rxBps)];
    self.netUpLabel.stringValue   = [NSString stringWithFormat:@"↑ 上传速率: %@", formatNetRate(txBps)];
    self.netTotalLabel.stringValue = [NSString stringWithFormat:@"累计接收: %.2f GB   |   累计发送: %.2f GB   |   接口: %@",
                                      (double)nio.rxBytes / kGiB, (double)nio.txBytes / kGiB, ifStr];
    double totMBs = (rxBps + txBps) / (1024.0 * 1024.0);
    self.netBar.progress = (totMBs > 0.001) ? fmin(1.0, log10(1.0 + totMBs * 2.0) / 2.2) : 0.0;

    self.sysDetail.stringValue = t.hasPsciTelemetry
        ? [NSString stringWithFormat:@"CPU 总占用 %.1f%%  |  内存 %.1f / %.1f GB  |  PSCI 核掉电 %u · 深睡 %@ (%u次)", cpuPct, usedGB, totalGB, t.psciIdleTotal, sleepDepthName(t.sleepPsciDepth), t.sleepPsciEntries]
        : [NSString stringWithFormat:@"CPU 总占用 %.1f%%  |  内存 %.1f / %.1f GB  |  8 核 SM8850P", cpuPct, usedGB, totalGB];

    NSMutableArray *ds = [NSMutableArray array];
    for (NSScreen *sc in [NSScreen screens]) {
        CGDirectDisplayID did = (CGDirectDisplayID)[sc.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
        size_t pw = mode ? CGDisplayModeGetPixelWidth(mode) : (size_t)sc.frame.size.width;
        size_t ph = mode ? CGDisplayModeGetPixelHeight(mode) : (size_t)sc.frame.size.height;
        double rr = mode ? CGDisplayModeGetRefreshRate(mode) : (double)sc.maximumFramesPerSecond;
        if (mode) CGDisplayModeRelease(mode);
        [ds addObject:[NSString stringWithFormat:@"%@ %zux%zu@%.0fHz", sc.localizedName, pw, ph, rr]];
    }
    NSString *dispStr = [ds componentsJoinedByString:@" + "];
    if (self.hiddenBuiltinID) dispStr = [dispStr stringByAppendingString:@" (内建副屏已隐藏)"];
    self.dispDetail.stringValue = [NSString stringWithFormat:@"屏幕: %@", dispStr];
}
@end

int main(int argc, const char *argv[]) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        PadConsoleDelegate *del = [[PadConsoleDelegate alloc] init];
        app.delegate = del;
        [app run];
    }
    return 0;
}
