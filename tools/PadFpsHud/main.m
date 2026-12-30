// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-injection external floating FPS & SoC HUD for OnePlus Pad 3 Pro (macOS 27.3).
// Reads confirmed panel flips from IOPMPowerSource, with legacy IOMFB swapId fallback,
// and live GPU/CPU/Power telemetry from IOPMPowerSource without injecting into any game process.
#import <Cocoa/Cocoa.h>
#import <IOKit/IOKitLib.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "HudPolicy.h"

// Read live uncapped render FPS from /tmp/mc_real_fps.log if updated within the last 2s.
static BOOL readLiveAppFps(double *outFps, double *outFrameMs) {
    struct stat st;
    if (stat("/tmp/mc_real_fps.log", &st) != 0 || st.st_size <= 0) return NO;
    time_t nowSec = time(NULL);
    if (nowSec < st.st_mtime || (nowSec - st.st_mtime) > 2) return NO;
    FILE *fp = fopen("/tmp/mc_real_fps.log", "rb");
    if (!fp) return NO;
    long readLen = st.st_size < 512 ? (long)st.st_size : 512;
    if (fseek(fp, -readLen, SEEK_END) != 0) { fclose(fp); return NO; }
    char buf[513];
    size_t n = fread(buf, 1, (size_t)readLen, fp);
    fclose(fp);
    if (n == 0) return NO;
    buf[n] = '\0';
    char *p = buf + n;
    while (p > buf) {
        p--;
        if (p == buf || *(p - 1) == '\n') {
            const char *fpos = strstr(p, "fps=");
            if (fpos) {
                double f = strtod(fpos + 4, NULL);
                if (isfinite(f) && f > 0.0 && f < 100000.0) {
                    if (outFps) *outFps = f;
                    if (outFrameMs) {
                        const char *mpos = strstr(p, "frame_ms=");
                        *outFrameMs = mpos ? strtod(mpos + 9, NULL) : (1000.0 / f);
                    }
                    return YES;
                }
            }
        }
    }
    return NO;
}

static double monoNowSec(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return ((double)t * (double)tb.numer / (double)tb.denom) / 1e9;
}

static uint32_t dictU32(NSDictionary *d, NSString *k, uint32_t def) {
    id v = d[k];
    return [v isKindOfClass:[NSNumber class]] ? [v unsignedIntValue] : def;
}

static int32_t dictS32(NSDictionary *d, NSString *k, int32_t def) {
    id v = d[k];
    return [v isKindOfClass:[NSNumber class]] ? [v intValue] : def;
}

// Read current IOMFB hardware swapId and physical swap resolution from the primary built-in display (width >= 2000).
static BOOL readIomfbSwapInfo(io_service_t *iomfbSvc, uint64_t *outSwapId, uint32_t *outDispW, uint32_t *outDispH) {
    if (!*iomfbSvc || !outSwapId) return NO;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(*iomfbSvc, CFSTR("IOMFB Debug Info"), kCFAllocatorDefault, 0);
    if (!prop) {
        IOObjectRelease(*iomfbSvc);
        *iomfbSvc = 0;
        return NO;
    }
    BOOL ok = NO;
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        NSDictionary *info = (__bridge NSDictionary *)prop;
        if (outDispW && outDispH) {
            NSDictionary *glob = info[@"Global"];
            if ([glob isKindOfClass:[NSDictionary class]]) {
                uint32_t gw = dictU32(glob, @"width", 0);
                uint32_t gh = dictU32(glob, @"height", 0);
                if (gw > 0 && gh > 0) {
                    *outDispW = gw;
                    *outDispH = gh;
                }
            }
        }
        NSArray *queue = info[@"Swap Queue"];
        if ([queue isKindOfClass:[NSArray class]] && queue.count > 0) {
            NSDictionary *entry = queue[0];
            if ([entry isKindOfClass:[NSDictionary class]]) {
                id sid = entry[@"swapId"];
                if ([sid isKindOfClass:[NSNumber class]]) {
                    *outSwapId = [sid unsignedLongLongValue];
                    ok = YES;
                }
            }
        }
    }
    CFRelease(prop);
    return ok;
}

typedef struct {
    uint32_t renderW;
    uint32_t renderH;
    uint32_t baseW;
    uint32_t baseH;
    uint32_t resQualityPct;
    int32_t mobileResTier; // -1 unknown, 0=低, 1=中, 2=高, 3=极高
    BOOL metalFx;
    BOOL isGame;
} ActiveResInfo;

static void readWutheringWavesDbMeta(int32_t *outMobileRes, BOOL *outMetalFx) {
    typedef int (*fn_open_v2)(const char *, void **, int, const char *);
    typedef int (*fn_prepare_v2)(void *, const char *, int, void **, const char **);
    typedef int (*fn_step)(void *);
    typedef const unsigned char *(*fn_col_text)(void *, int);
    typedef int (*fn_finalize)(void *);
    typedef int (*fn_close)(void *);

    static void *sLib = NULL;
    static fn_open_v2 pOpen = NULL;
    static fn_prepare_v2 pPrep = NULL;
    static fn_step pStep = NULL;
    static fn_col_text pText = NULL;
    static fn_finalize pFin = NULL;
    static fn_close pClose = NULL;
    static BOOL sInit = NO;

    if (!sInit) {
        sInit = YES;
        sLib = dlopen("/usr/lib/libsqlite3.dylib", RTLD_LAZY);
        if (sLib) {
            pOpen = (fn_open_v2)dlsym(sLib, "sqlite3_open_v2");
            pPrep = (fn_prepare_v2)dlsym(sLib, "sqlite3_prepare_v2");
            pStep = (fn_step)dlsym(sLib, "sqlite3_step");
            pText = (fn_col_text)dlsym(sLib, "sqlite3_column_text");
            pFin = (fn_finalize)dlsym(sLib, "sqlite3_finalize");
            pClose = (fn_close)dlsym(sLib, "sqlite3_close");
        }
    }
    if (!pOpen || !pPrep || !pStep || !pText || !pFin || !pClose) return;

    const char *dbPath = "/Volumes/MacData/PlayCover/Containers/com.kurogame.mingchao/Library_Client/Saved/LocalStorage/LocalStorage.db";
    void *db = NULL;
    // SQLITE_OPEN_READONLY = 1
    if (pOpen(dbPath, &db, 1, NULL) != 0 || !db) {
        if (db) pClose(db);
        return;
    }
    void *stmt = NULL;
    const char *sql = "SELECT key, value FROM LocalStorage WHERE key IN ('MobileResolution','MetalFxEnable');";
    if (pPrep(db, sql, -1, &stmt, NULL) == 0 && stmt) {
        // SQLITE_ROW = 100
        while (pStep(stmt) == 100) {
            const unsigned char *k = pText(stmt, 0);
            const unsigned char *v = pText(stmt, 1);
            if (!k || !v) continue;
            if (strcmp((const char *)k, "MobileResolution") == 0) {
                *outMobileRes = atoi((const char *)v);
            } else if (strcmp((const char *)k, "MetalFxEnable") == 0) {
                *outMetalFx = (atoi((const char *)v) != 0);
            }
        }
        pFin(stmt);
    }
    pClose(db);
}

static BOOL readWutheringWavesResolution(ActiveResInfo *outInfo) {
    if (!outInfo) return NO;
    pid_t clientPid = 0;
    for (NSRunningApplication *app in [[NSWorkspace sharedWorkspace] runningApplications]) {
        if ([app.bundleIdentifier isEqualToString:@"com.kurogame.mingchao"] ||
            [app.localizedName isEqualToString:@"Client"]) {
            clientPid = app.processIdentifier;
            break;
        }
    }
    if (clientPid <= 0) return NO;

    // Prefer real Client window physical pixel size via CGWindowList
    uint32_t winW = 0, winH = 0;
    CGFloat scale = [NSScreen mainScreen] ? [NSScreen mainScreen].backingScaleFactor : 2.0;
    if (scale <= 0.0) scale = 2.0;
    CFArrayRef winList = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (winList) {
        NSArray *wins = (__bridge_transfer NSArray *)winList;
        for (NSDictionary *w in wins) {
            NSNumber *pidNum = w[(id)kCGWindowOwnerPID];
            if (!pidNum || [pidNum intValue] != clientPid) continue;
            NSNumber *layer = w[(id)kCGWindowLayer];
            if (!layer || [layer intValue] != 0) continue;
            NSDictionary *bounds = w[(id)kCGWindowBounds];
            if (![bounds isKindOfClass:[NSDictionary class]]) continue;
            double bw = [bounds[@"Width"] doubleValue];
            double bh = [bounds[@"Height"] doubleValue];
            if (bw >= 300.0 && bh >= 200.0) {
                winW = (uint32_t)llround(bw * scale);
                winH = (uint32_t)llround(bh * scale);
                break;
            }
        }
    }

    NSArray<NSString *> *paths = @[
        @"/Volumes/MacData/PlayCover/Containers/com.kurogame.mingchao/Library_Client/Saved/Config/IOS/GameUserSettings.ini",
        [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Containers/com.kurogame.mingchao/Data/Library/Client/Saved/Config/IOS/GameUserSettings.ini"]
    ];
    NSString *text = nil;
    for (NSString *p in paths) {
        text = [NSString stringWithContentsOfFile:p encoding:NSUTF8StringEncoding error:nil];
        if (text.length > 0) break;
    }

    uint32_t rx = 0, ry = 0;
    double rq = 100.0;
    if (text.length > 0) {
        for (NSString *rawLine in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
            NSString *line = [rawLine stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            if ([line hasPrefix:@"ResolutionSizeX="]) {
                rx = (uint32_t)[[line substringFromIndex:16] intValue];
            } else if ([line hasPrefix:@"ResolutionSizeY="]) {
                ry = (uint32_t)[[line substringFromIndex:16] intValue];
            } else if ([line hasPrefix:@"sg.ResolutionQuality="]) {
                double v = [[line substringFromIndex:21] doubleValue];
                if (v >= 25.0 && v <= 200.0) rq = v;
            }
        }
    }
    if (winW > 0 && winH > 0) {
        rx = winW;
        ry = winH;
    }
    if (rx == 0 || ry == 0) return NO;

    int32_t mRes = -1;
    BOOL mfx = NO;
    readWutheringWavesDbMeta(&mRes, &mfx);

    outInfo->baseW = rx;
    outInfo->baseH = ry;
    outInfo->resQualityPct = (uint32_t)llround(rq);
    outInfo->renderW = (uint32_t)llround((double)rx * rq / 100.0);
    outInfo->renderH = (uint32_t)llround((double)ry * rq / 100.0);
    outInfo->mobileResTier = mRes;
    outInfo->metalFx = mfx;
    outInfo->isGame = YES;
    return YES;
}

static ActiveResInfo readActiveResolution(uint32_t dispW, uint32_t dispH) {
    ActiveResInfo res = {0};
    if (readWutheringWavesResolution(&res)) {
        return res;
    }
    // Fallback: inspect frontmost normal window bounds in physical pixels.
    CGFloat scale = [NSScreen mainScreen] ? [NSScreen mainScreen].backingScaleFactor : 2.0;
    if (scale <= 0.0) scale = 2.0;
    NSRunningApplication *front = [[NSWorkspace sharedWorkspace] frontmostApplication];
    pid_t frontPid = front ? front.processIdentifier : 0;
    CFArrayRef winList = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (winList) {
        NSArray *wins = (__bridge_transfer NSArray *)winList;
        for (NSDictionary *w in wins) {
            NSNumber *layer = w[(id)kCGWindowLayer];
            if (!layer || [layer intValue] != 0) continue;
            NSNumber *pidNum = w[(id)kCGWindowOwnerPID];
            if (frontPid > 0 && pidNum && [pidNum intValue] != frontPid) continue;
            NSDictionary *bounds = w[(id)kCGWindowBounds];
            if (![bounds isKindOfClass:[NSDictionary class]]) continue;
            double bw = [bounds[@"Width"] doubleValue];
            double bh = [bounds[@"Height"] doubleValue];
            if (bw >= 200.0 && bh >= 150.0) {
                res.baseW = (uint32_t)llround(bw * scale);
                res.baseH = (uint32_t)llround(bh * scale);
                res.renderW = res.baseW;
                res.renderH = res.baseH;
                res.resQualityPct = 100;
                res.isGame = NO;
                return res;
            }
        }
    }
    res.baseW = dispW;
    res.baseH = dispH;
    res.renderW = dispW;
    res.renderH = dispH;
    res.resQualityPct = 100;
    res.isGame = NO;
    return res;
}

static io_service_t findPrimaryIomfbService(void) {
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOMobileFramebufferLegacy"), &iter) != KERN_SUCCESS || !iter) {
        return 0;
    }
    io_service_t chosen = 0;
    io_service_t fallback = 0;
    io_service_t obj = 0;
    while ((obj = IOIteratorNext(iter)) != 0) {
        CFTypeRef prop = IORegistryEntryCreateCFProperty(obj, CFSTR("IOMFB Debug Info"), kCFAllocatorDefault, 0);
        BOOL isPrimary = NO;
        if (prop && CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
            NSDictionary *info = (__bridge NSDictionary *)prop;
            NSDictionary *glob = info[@"Global"];
            if ([glob isKindOfClass:[NSDictionary class]]) {
                uint32_t w = dictU32(glob, @"width", 0);
                if (w >= 2000) isPrimary = YES;
            }
        }
        if (prop) CFRelease(prop);
        if (isPrimary && !chosen) {
            chosen = obj;
        } else if (!fallback) {
            fallback = obj;
        } else {
            IOObjectRelease(obj);
        }
    }
    IOObjectRelease(iter);
    if (chosen) {
        if (fallback) IOObjectRelease(fallback);
        return chosen;
    }
    return fallback;
}

typedef struct {
    uint32_t gpuMHz;
    uint32_t gpuBusyPct;
    double gpuTempC;
    double cpuTempC;
    double watts;
    BOOL valid;
    BOOL hasPanel;
    uint64_t panelSample;
} SocTelemetry;

static SocTelemetry readSocTelemetry(io_service_t pwrSvc, BOOL details) {
    SocTelemetry t = {0};
    if (!pwrSvc) return t;
    if (!details) {
        id sample = CFBridgingRelease(IORegistryEntryCreateCFProperty(
            pwrSvc, CFSTR("GpuPanelFlipSample"), kCFAllocatorDefault, 0));
        t.hasPanel = [sample isKindOfClass:[NSNumber class]];
        if (t.hasPanel) t.panelSample = [sample unsignedLongLongValue];
        return t;
    }
    CFMutableDictionaryRef cfProps = NULL;
    if (IORegistryEntryCreateCFProperties(pwrSvc, &cfProps, kCFAllocatorDefault, 0) != KERN_SUCCESS || !cfProps) {
        return t;
    }
    NSDictionary *p = (__bridge_transfer NSDictionary *)cfProps;
    t.hasPanel = [p[@"GpuPanelFlipSample"] isKindOfClass:[NSNumber class]];
    if (t.hasPanel) t.panelSample = [p[@"GpuPanelFlipSample"] unsignedLongLongValue];
    t.gpuMHz = dictU32(p, @"GpuMHz", 0);
    t.gpuBusyPct = dictU32(p, @"GpuBusyPct", 0);
    int32_t gTemp = dictS32(p, @"GpuTempDeciC", -1000);
    int32_t cTemp = dictS32(p, @"CpuPTempDeciC", dictS32(p, @"CpuMTempDeciC", -1000));
    if (gTemp > -200 && gTemp < 1500) t.gpuTempC = gTemp / 10.0;
    if (cTemp > -200 && cTemp < 1500) t.cpuTempC = cTemp / 10.0;
    int32_t mv = dictS32(p, @"Voltage", 0);
    int32_t ma = dictS32(p, @"InstantAmperage", 0);
    if (mv > 0) {
        t.watts = fabs((double)mv * (double)ma / 1e6);
    }
    t.valid = YES;
    return t;
}

static NSColor *fpsColor(double fps) {
    if (fps >= 55.0) return [NSColor colorWithSRGBRed:0.25 green:0.93 blue:0.48 alpha:1.0];
    if (fps >= 40.0) return [NSColor colorWithSRGBRed:0.98 green:0.84 blue:0.24 alpha:1.0];
    if (fps >= 25.0) return [NSColor colorWithSRGBRed:1.00 green:0.56 blue:0.20 alpha:1.0];
    return [NSColor colorWithSRGBRed:1.00 green:0.32 blue:0.32 alpha:1.0];
}

// Compact live sparkline view (44 samples)
@interface FpsSparklineView : NSView
@property (nonatomic, assign) double maxScale;
- (void)pushFps:(double)fps;
@end

@implementation FpsSparklineView {
    double _samples[44];
    int _count;
}

- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _maxScale = 60.0;
    }
    return self;
}

- (void)pushFps:(double)fps {
    if (fps == 0.0 && _count && _samples[_count - 1] == 0.0) return;
    if (_count < 44) {
        _samples[_count++] = fps;
    } else {
        memmove(&_samples[0], &_samples[1], 43 * sizeof(double));
        _samples[43] = fps;
    }
    double maxVal = 60.0;
    for (int i = 0; i < _count; i++) {
        if (_samples[i] > maxVal) maxVal = _samples[i];
    }
    if (maxVal <= 65.0) {
        _maxScale = 60.0;
    } else if (maxVal <= 125.0) {
        _maxScale = 120.0;
    } else if (maxVal <= 148.0) {
        _maxScale = 144.0;
    } else {
        _maxScale = ceil((maxVal * 1.15) / 60.0) * 60.0;
    }
    [self setNeedsDisplay:YES];
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    [[NSColor colorWithWhite:1.0 alpha:0.08] setFill];
    [[NSBezierPath bezierPathWithRoundedRect:b xRadius:4 yRadius:4] fill];

    // 60 FPS reference line
    double refY = b.origin.y + (60.0 / _maxScale) * (b.size.height - 4.0) + 2.0;
    NSBezierPath *ref = [NSBezierPath bezierPath];
    [ref moveToPoint:NSMakePoint(b.origin.x + 2, refY)];
    [ref lineToPoint:NSMakePoint(NSMaxX(b) - 2, refY)];
    CGFloat dash[2] = {2.0, 2.0};
    [ref setLineDash:dash count:2 phase:0];
    [[NSColor colorWithWhite:1.0 alpha:0.18] setStroke];
    [ref setLineWidth:0.75];
    [ref stroke];

    if (_count < 2) return;
    double stepX = (b.size.width - 4.0) / 43.0;
    NSBezierPath *line = [NSBezierPath bezierPath];
    for (int i = 0; i < _count; i++) {
        double v = _samples[i];
        if (v < 0.0) v = 0.0;
        if (v > _maxScale) v = _maxScale;
        double x = b.origin.x + 2.0 + (44 - _count + i) * stepX;
        double y = b.origin.y + 2.0 + (v / _maxScale) * (b.size.height - 4.0);
        if (i == 0) [line moveToPoint:NSMakePoint(x, y)];
        else [line lineToPoint:NSMakePoint(x, y)];
    }
    [fpsColor(_samples[_count - 1]) setStroke];
    [line setLineWidth:1.6];
    [line setLineJoinStyle:NSLineJoinStyleRound];
    [line stroke];
}
@end

// Draggable non-activating floating HUD panel
@interface FpsHudPanel : NSPanel
@end

@implementation FpsHudPanel
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

@interface FpsHudContentView : NSView
@property (nonatomic, copy) void (^onDoubleClick)(void);
@end

@implementation FpsHudContentView
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5) xRadius:12 yRadius:12];
    [[NSColor colorWithSRGBRed:0.06 green:0.07 blue:0.09 alpha:0.78] setFill];
    [bg fill];
    [[NSColor colorWithWhite:1.0 alpha:0.18] setStroke];
    [bg setLineWidth:1.0];
    [bg stroke];
}

- (void)mouseDown:(NSEvent *)event {
    if (event.clickCount == 2 && self.onDoubleClick) {
        self.onDoubleClick();
        return;
    }
    [self.window performWindowDragWithEvent:event];
}
@end

typedef struct {
    double t;
    uint64_t swapId;
} SwapSample;

static void setLabel(NSTextField *field, NSString *text) {
    if (![field.stringValue isEqualToString:text]) field.stringValue = text;
}

@interface AppDelegate : NSObject <NSApplicationDelegate>
@property (strong) FpsHudPanel *panel;
@property (strong) FpsHudContentView *hudView;
@property (strong) NSTextField *fpsLabel;
@property (strong) NSTextField *unitLabel;
@property (strong) NSTextField *msLabel;
@property (strong) NSTextField *resLabel;
@property (strong) NSTextField *subLabel;
@property (strong) FpsSparklineView *sparkline;
@property (strong) NSStatusItem *statusItem;
@property (strong) NSMenuItem *toggleHudItem;
@property (strong) NSMenuItem *clickThroughItem;
@property (strong) NSMenuItem *compactItem;
@end

@implementation AppDelegate {
    io_service_t _iomfbSvc;
    io_service_t _pwrSvc;
    SwapSample _ring[32];
    HudPanelRate _panelRate;
    unsigned _misses;
    double _nextLegacyCheck;
    unsigned _lastSource;
    NSTimer *_uiTimer;
    BOOL _screensAsleep;
    double _nextDetails;
    int _ringCount;
    double _lastNewSwapTime;
    uint64_t _lastSwapId;
    BOOL _hasSwap;
    double _displayFps;
    uint32_t _dispW;
    uint32_t _dispH;
    ActiveResInfo _resInfo;
    double _lastResCheckTime;
    BOOL _compact;
    BOOL _clickThrough;
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    _dispW = 3392;
    _dispH = 2400;

    [self buildStatusBar];
    [self buildHudPanel];
    [self resetPosition];
    [self.panel orderFrontRegardless];

    NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    [workspace addObserver:self selector:@selector(screenPowerChanged:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [workspace addObserver:self selector:@selector(screenPowerChanged:) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [self startUiTimer];
}

- (void)startUiTimer {
    [_uiTimer invalidate];
    _uiTimer = nil;
    if (_screensAsleep) return;
    _uiTimer = [NSTimer scheduledTimerWithTimeInterval:self.panel.isVisible ? 0.50 : 1.0
                                              target:self selector:@selector(refreshUiTick:) userInfo:nil repeats:YES];
    _uiTimer.tolerance = 0.08;
    [_uiTimer fire];
}

- (void)releaseTelemetryServices {
    if (_iomfbSvc) { IOObjectRelease(_iomfbSvc); _iomfbSvc = 0; }
    if (_pwrSvc) { IOObjectRelease(_pwrSvc); _pwrSvc = 0; }
}

- (void)screenPowerChanged:(NSNotification *)note {
    _screensAsleep = [note.name isEqualToString:NSWorkspaceScreensDidSleepNotification];
    // mach_absolute_time excludes sleep. Never average a pre-sleep counter
    // with a post-wake one, even when their timestamps appear adjacent.
    [self releaseTelemetryServices];
    _panelRate = (HudPanelRate){0};
    _hasSwap = NO;
    _ringCount = 0;
    _misses = 0;
    _displayFps = _nextDetails = _nextLegacyCheck = _lastResCheckTime = 0;
    [self startUiTimer];
}

- (void)sampleLegacySwap:(double)now {
    if (now < _nextLegacyCheck) return;
    if (!_iomfbSvc) _iomfbSvc = findPrimaryIomfbService();
    uint64_t sid = 0;
    uint32_t dw = _dispW, dh = _dispH;
    BOOL got = readIomfbSwapInfo(&_iomfbSvc, &sid, &dw, &dh);
    if (dw > 0 && dh > 0) {
        _dispW = dw;
        _dispH = dh;
    }
    const BOOL advanced = got && (!_hasSwap || sid != _lastSwapId);
    _nextLegacyCheck = now + hudLegacyDelay(&_misses, advanced);
    if (advanced) {
        if (!_hasSwap || sid < _lastSwapId || now - _lastNewSwapTime > 1.6) {
            _hasSwap = YES;
            _lastSwapId = sid;
            _lastNewSwapTime = now;
            _ringCount = 1;
            _ring[0] = (SwapSample){now, sid};
        } else if (sid > _lastSwapId) {
            _lastSwapId = sid;
            _lastNewSwapTime = now;
            if (_ringCount < 32) {
                _ring[_ringCount++] = (SwapSample){now, sid};
            } else {
                memmove(&_ring[0], &_ring[1], 31 * sizeof(SwapSample));
                _ring[31] = (SwapSample){now, sid};
            }
        }
    }
}

- (void)applicationWillTerminate:(NSNotification *)note {
    (void)note;
    [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:self];
    [_uiTimer invalidate];
    [self releaseTelemetryServices];
}

- (void)buildStatusBar {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.statusItem.button.title = @"FPS --";
    self.statusItem.button.font = [NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightSemibold];

    NSMenu *menu = [[NSMenu alloc] init];
    self.toggleHudItem = [[NSMenuItem alloc] initWithTitle:@"隐藏浮窗" action:@selector(toggleHud:) keyEquivalent:@""];
    self.clickThroughItem = [[NSMenuItem alloc] initWithTitle:@"穿透锁定（防误触）" action:@selector(toggleClickThrough:) keyEquivalent:@""];
    self.compactItem = [[NSMenuItem alloc] initWithTitle:@"极简模式（帧率+分辨率）" action:@selector(toggleCompact:) keyEquivalent:@""];
    NSMenuItem *resetItem = [[NSMenuItem alloc] initWithTitle:@"重置位置到右上角" action:@selector(resetPosition) keyEquivalent:@""];
    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:@"退出帧率浮窗" action:@selector(terminate:) keyEquivalent:@"q"];
    quitItem.target = NSApp;

    for (NSMenuItem *it in @[self.toggleHudItem, self.clickThroughItem, self.compactItem, resetItem]) {
        it.target = self;
    }
    [menu addItem:self.toggleHudItem];
    [menu addItem:self.clickThroughItem];
    [menu addItem:self.compactItem];
    [menu addItem:resetItem];
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItem:quitItem];
    self.statusItem.menu = menu;
}

- (void)buildHudPanel {
    NSRect frame = NSMakeRect(0, 0, 284, 82);
    self.panel = [[FpsHudPanel alloc] initWithContentRect:frame
                                                styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    self.panel.opaque = NO;
    self.panel.backgroundColor = [NSColor clearColor];
    self.panel.hasShadow = YES;
    self.panel.hidesOnDeactivate = NO;
    self.panel.floatingPanel = YES;
    self.panel.level = CGShieldingWindowLevel();
    self.panel.collectionBehavior = (NSWindowCollectionBehaviorCanJoinAllSpaces |
                                     NSWindowCollectionBehaviorFullScreenAuxiliary |
                                     NSWindowCollectionBehaviorStationary |
                                     NSWindowCollectionBehaviorIgnoresCycle);
    self.panel.ignoresMouseEvents = NO;

    self.hudView = [[FpsHudContentView alloc] initWithFrame:frame];
    __weak typeof(self) weakSelf = self;
    self.hudView.onDoubleClick = ^{ [weakSelf toggleCompact:nil]; };
    self.panel.contentView = self.hudView;

    self.fpsLabel = [NSTextField labelWithString:@"--"];
    self.fpsLabel.font = [NSFont monospacedDigitSystemFontOfSize:28 weight:NSFontWeightBold];
    self.fpsLabel.textColor = fpsColor(60.0);
    self.fpsLabel.frame = NSMakeRect(10, 42, 78, 34);
    [self.hudView addSubview:self.fpsLabel];

    self.unitLabel = [NSTextField labelWithString:@"FPS"];
    self.unitLabel.font = [NSFont systemFontOfSize:10 weight:NSFontWeightBold];
    self.unitLabel.textColor = [NSColor colorWithWhite:1.0 alpha:0.65];
    self.unitLabel.frame = NSMakeRect(86, 60, 28, 14);
    [self.hudView addSubview:self.unitLabel];

    self.msLabel = [NSTextField labelWithString:@"-- ms"];
    self.msLabel.font = [NSFont monospacedDigitSystemFontOfSize:10 weight:NSFontWeightMedium];
    self.msLabel.textColor = [NSColor colorWithWhite:1.0 alpha:0.65];
    self.msLabel.frame = NSMakeRect(86, 45, 46, 14);
    [self.hudView addSubview:self.msLabel];

    self.sparkline = [[FpsSparklineView alloc] initWithFrame:NSMakeRect(136, 43, 138, 30)];
    [self.hudView addSubview:self.sparkline];

    self.resLabel = [NSTextField labelWithString:@"窗 --×-- · 屏 3392×2400"];
    self.resLabel.font = [NSFont monospacedDigitSystemFontOfSize:10 weight:NSFontWeightSemibold];
    self.resLabel.textColor = [NSColor colorWithSRGBRed:0.64 green:0.86 blue:1.0 alpha:0.95];
    self.resLabel.frame = NSMakeRect(10, 23, 264, 15);
    [self.hudView addSubview:self.resLabel];

    self.subLabel = [NSTextField labelWithString:@"GPU --M --% --° · CPU --° · --W"];
    self.subLabel.font = [NSFont monospacedDigitSystemFontOfSize:10 weight:NSFontWeightMedium];
    self.subLabel.textColor = [NSColor colorWithWhite:0.88 alpha:0.85];
    self.subLabel.frame = NSMakeRect(10, 6, 264, 15);
    [self.hudView addSubview:self.subLabel];
}

- (void)applyLayout {
    NSRect cur = self.panel.frame;
    CGFloat topY = NSMaxY(cur);
    CGFloat rightX = NSMaxX(cur);
    if (_compact) {
        NSRect nf = NSMakeRect(rightX - 202, topY - 40, 202, 40);
        [self.panel setFrame:nf display:YES];
        self.hudView.frame = NSMakeRect(0, 0, 202, 40);
        self.fpsLabel.font = [NSFont monospacedDigitSystemFontOfSize:24 weight:NSFontWeightBold];
        self.fpsLabel.frame = NSMakeRect(10, 6, 68, 28);
        self.unitLabel.frame = NSMakeRect(78, 21, 30, 13);
        self.msLabel.frame = NSMakeRect(78, 7, 42, 13);
        self.resLabel.frame = NSMakeRect(122, 12, 74, 15);
        self.resLabel.hidden = NO;
        self.sparkline.hidden = YES;
        self.subLabel.hidden = YES;
    } else {
        NSRect nf = NSMakeRect(rightX - 284, topY - 82, 284, 82);
        [self.panel setFrame:nf display:YES];
        self.hudView.frame = NSMakeRect(0, 0, 284, 82);
        self.fpsLabel.font = [NSFont monospacedDigitSystemFontOfSize:28 weight:NSFontWeightBold];
        self.fpsLabel.frame = NSMakeRect(10, 42, 78, 34);
        self.unitLabel.frame = NSMakeRect(86, 60, 28, 14);
        self.msLabel.frame = NSMakeRect(86, 45, 46, 14);
        self.resLabel.frame = NSMakeRect(10, 23, 264, 15);
        self.resLabel.hidden = NO;
        self.sparkline.hidden = NO;
        self.subLabel.hidden = NO;
    }
    [self.hudView setNeedsDisplay:YES];
}

- (void)resetPosition {
    NSScreen *scr = [NSScreen mainScreen];
    NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1696, 1200);
    NSSize sz = self.panel.frame.size;
    [self.panel setFrameOrigin:NSMakePoint(NSMaxX(vf) - sz.width - 14, NSMaxY(vf) - sz.height - 14)];
}

- (void)toggleHud:(id)sender {
    (void)sender;
    if (self.panel.isVisible) {
        [self.panel orderOut:nil];
        self.toggleHudItem.title = @"显示浮窗";
    } else {
        [self.panel orderFrontRegardless];
        self.toggleHudItem.title = @"隐藏浮窗";
        _lastResCheckTime = _nextDetails = 0;
    }
    [self startUiTimer];
}

- (void)toggleClickThrough:(id)sender {
    (void)sender;
    _clickThrough = !_clickThrough;
    self.panel.ignoresMouseEvents = _clickThrough;
    self.clickThroughItem.state = _clickThrough ? NSControlStateValueOn : NSControlStateValueOff;
}

- (void)toggleCompact:(id)sender {
    (void)sender;
    _compact = !_compact;
    self.compactItem.state = _compact ? NSControlStateValueOn : NSControlStateValueOff;
    [self applyLayout];
    _nextDetails = 0;
    [_uiTimer fire];
}

- (void)refreshUiTick:(NSTimer *)timer {
    (void)timer;
    BOOL visible = self.panel.isVisible;
    if (!_pwrSvc) {
        _pwrSvc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMPowerSource"));
        if (!_pwrSvc) _pwrSvc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    }
    double fps = 0.0, liveMs = 0.0;
    BOOL useLiveAppFps = readLiveAppFps(&fps, &liveMs);
    BOOL details = visible && !_compact && monoNowSec() >= _nextDetails;
    SocTelemetry soc = readSocTelemetry(_pwrSvc, details);
    double now = monoNowSec();
    unsigned source = useLiveAppFps ? 1 : 0;
    const BOOL hadPanel = _panelRate.primed;
    if (soc.hasPanel) {
        BOOL valid = hudReadPanelRate(&_panelRate, soc.panelSample, (uint32_t)(uint64_t)(now * 1000.0));
        if (!useLiveAppFps && valid) { fps = _panelRate.fps; source = 2; }
        if (_panelRate.primed) _hasSwap = NO;
        else soc.hasPanel = NO; // stale kernel sample
    }
    // Compact and menu-bar-only polls never request details. A disappearing
    // or stale counter must drop the cached service in those modes too.
    if (!soc.hasPanel) {
        _panelRate = (HudPanelRate){0};
        if (_pwrSvc && (hadPanel || (details && !soc.valid))) {
            IOObjectRelease(_pwrSvc);
            _pwrSvc = 0;
        }
    }
    if (!soc.hasPanel && !useLiveAppFps) {
        [self sampleLegacySwap:now];
    }

    if (!soc.hasPanel && !useLiveAppFps && _hasSwap && _ringCount >= 2 && (now - _lastNewSwapTime) < 1.6) {
        // Pick oldest sample within ~1.2s window (at least 0.35s span for stability)
        SwapSample latest = _ring[_ringCount - 1];
        SwapSample base = _ring[0];
        for (int i = _ringCount - 2; i >= 0; i--) {
            double dt = latest.t - _ring[i].t;
            base = _ring[i];
            if (dt >= 0.95) break;
        }
        double dt = latest.t - base.t;
        if (dt >= 0.15 && latest.swapId >= base.swapId) {
            fps = (double)(latest.swapId - base.swapId) / dt;
            if (fps <= 160.0) source = 3;
            else fps = 0.0;
        }
    }

    if (source != _lastSource || !self.statusItem.button.toolTip) {
        _displayFps = 0.0;
        _lastSource = source;
        setLabel(self.unitLabel, source == 1 ? @"应用" : (source == 2 ? @"内屏" : (source == 3 ? @"交换" : @"FPS")));
        self.statusItem.button.toolTip = source == 1 ? @"应用渲染帧率" :
            (source == 2 ? @"内屏确认翻页率" : (source == 3 ? @"显示交换率" : @"等待有效帧数据"));
    }
    if (fps <= 0.1) _displayFps = 0.0;
    else if (_displayFps <= 0.1) _displayFps = fps;
    else _displayFps = _displayFps * 0.35 + fps * 0.65;

    NSString *value = source ? [NSString stringWithFormat:@"%d", (int)llround(_displayFps)] : @"--";
    NSString *title = [@"FPS " stringByAppendingString:value];
    if (![self.statusItem.button.title isEqualToString:title]) self.statusItem.button.title = title;
    if (!visible) return;

    setLabel(self.fpsLabel, value);
    NSColor *color = fpsColor(_displayFps);
    if (![self.fpsLabel.textColor isEqual:color]) self.fpsLabel.textColor = color;
    NSString *ms = (useLiveAppFps && liveMs > 0.0 && isfinite(liveMs))
        ? [NSString stringWithFormat:@"%.2fms", liveMs]
        : (_displayFps >= 1.0 ? [NSString stringWithFormat:@"%.1fms", 1000.0 / _displayFps] : @"-- ms");
    setLabel(self.msLabel, ms);
    if (!_compact && source) [self.sparkline pushFps:_displayFps];

    if (_lastResCheckTime <= 0.0 || (now - _lastResCheckTime) >= (fps < 5.0 ? 5.0 : 2.0)) {
        _lastResCheckTime = now;
        _resInfo = readActiveResolution(_dispW, _dispH);
    }

    NSString *resolution;
    if (_compact) {
        resolution = [NSString stringWithFormat:@"%u×%u", _resInfo.renderW, _resInfo.renderH];
    } else if (_resInfo.isGame) {
        NSString *tier = nil;
        if (_resInfo.mobileResTier == 0) tier = @"低";
        else if (_resInfo.mobileResTier == 1) tier = @"中";
        else if (_resInfo.mobileResTier == 2) tier = @"高";
        else if (_resInfo.mobileResTier >= 3) tier = @"极高";
        if (tier) {
            NSString *tag = _resInfo.metalFx ? [tier stringByAppendingString:@"/MFX"] : tier;
            resolution = [NSString stringWithFormat:@"窗 %u×%u (%@) · 屏 %u×%u",
                                         _resInfo.renderW, _resInfo.renderH, tag, _dispW, _dispH];
        } else {
            resolution = [NSString stringWithFormat:@"窗 %u×%u · 屏 %u×%u",
                                         _resInfo.renderW, _resInfo.renderH, _dispW, _dispH];
        }
    } else {
        resolution = [NSString stringWithFormat:@"窗口 %u×%u · 屏 %u×%u",
                                     _resInfo.renderW, _resInfo.renderH, _dispW, _dispH];
    }

    setLabel(self.resLabel, resolution);
    if (soc.valid) {
        _nextDetails = now + (fps < 5.0 ? 1.8 : 0.0);
        setLabel(self.subLabel, [NSString stringWithFormat:@"GPU %uM %u%% %.0f° · CPU %.0f° · %.1fW",
                                     soc.gpuMHz, soc.gpuBusyPct, soc.gpuTempC, soc.cpuTempC, soc.watts]);
    }
}
@end

int main(int argc, const char *argv[]) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        AppDelegate *delegate = [[AppDelegate alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
