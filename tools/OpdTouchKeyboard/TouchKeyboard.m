// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from yzddmr6/onepluspad-2pro-macos for OnePlus Pad 3 Pro (OPD2513).
// The on-screen keyboard, one in each login session and one at the login window, started by launchd. It types as a HID keyboard.
// On a desktop it is an input method of the palette kind as well, which works beside the user's own and hears whenever the focus
// enters or leaves a client. Whether there is a real keyboard, or a locked screen, is opd2513-osk's business: it sets the mode.
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <InputMethodKit/InputMethodKit.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hidsystem/IOHIDUserDevice.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <notify.h>
#include "OskPolicy.h"
#include "TouchKeys.h"
#import "TapAuto.h"

// From one field to the next the focus leaves and enters, up to 0.26 s apart on this tablet: the keyboard waits that long to lower.
static const NSTimeInterval kNextField = 0.3;
// Debounce focus-enter rise so transient activate->deactivate flashes from button clicks never pop the keyboard.
static const NSTimeInterval kRiseDebounce = 0.12;
static const NSTimeInterval kHideReopenGuard = 0.18;
static const NSTimeInterval kPointerRaceDelay = 0.025;
static const NSTimeInterval kDismissTapDelay = 0.12;
// Tap-to-focus correlation windows and drag threshold so passive focus and scroll gestures never pop the keyboard.
static const CFTimeInterval kTapFocusWindow = 0.75;
static const CFTimeInterval kDirectTapFallbackWindow = 0.45;
static const CFTimeInterval kClickTouchRaceTolerance = 0.08;
static const CGFloat kWindowChromeHeight = 56.0;
static const CGFloat kDragThreshold = 14.0;
// The system ignores a caps lock shorter than 75 ms (IOHIDFamily IOHIDKeyboardFilter.mm, kCapsLockDelayMS).
static const NSTimeInterval kCapsLockHold = 0.1;
static const CGFloat kBarHeight = 32.0;
static const CGFloat kCornerRadius = 12.0;
static const CGFloat kMinWholeWidth = 480.0;
static const CGFloat kMinKeyHeight = 170.0;

static BOOL cycleKeyboardInputSource(void) {
    CFDictionaryRef filter = (__bridge CFDictionaryRef)@{
        (__bridge id)kTISPropertyInputSourceCategory: (__bridge id)kTISCategoryKeyboardInputSource,
        (__bridge id)kTISPropertyInputSourceIsEnabled: @YES,
        (__bridge id)kTISPropertyInputSourceIsSelectCapable: @YES,
    };
    NSArray *raw = CFBridgingRelease(TISCreateInputSourceList(filter, false));
    NSMutableArray *sources = [NSMutableArray arrayWithCapacity:raw.count];
    for (id item in raw) {
        TISInputSourceRef src = (__bridge TISInputSourceRef)item;
        CFTypeRef bidObj = TISGetInputSourceProperty(src, kTISPropertyBundleID);
        if (bidObj && CFGetTypeID(bidObj) == CFStringGetTypeID() &&
            [(__bridge NSString *)bidObj isEqualToString:@TOUCH_KEYBOARD_ID]) {
            continue;
        }
        [sources addObject:item];
    }
    if (!sources.count) return NO;

    NSString *curId = nil;
    TISInputSourceRef cur = TISCopyCurrentKeyboardInputSource();
    if (cur) {
        CFTypeRef idObj = TISGetInputSourceProperty(cur, kTISPropertyInputSourceID);
        if (idObj && CFGetTypeID(idObj) == CFStringGetTypeID()) {
            curId = [(__bridge NSString *)idObj copy];
        }
        CFRelease(cur);
    }

    NSUInteger curIdx = NSNotFound;
    if (curId) {
        for (NSUInteger i = 0; i < sources.count; ++i) {
            TISInputSourceRef src = (__bridge TISInputSourceRef)sources[i];
            CFTypeRef idObj = TISGetInputSourceProperty(src, kTISPropertyInputSourceID);
            if (idObj && CFGetTypeID(idObj) == CFStringGetTypeID() &&
                [(__bridge NSString *)idObj isEqualToString:curId]) {
                curIdx = i;
                break;
            }
        }
    }
    // An enabled source can be unavailable for the current text field.
    // Try each alternative once, preserving the user's input source order.
    const NSUInteger first = curIdx == NSNotFound ? 0 : curIdx + 1;
    for (NSUInteger i = 0; i < sources.count; ++i) {
        const NSUInteger idx = (first + i) % sources.count;
        if (idx == curIdx) break;
        if (TISSelectInputSource((__bridge TISInputSourceRef)sources[idx]) == noErr) return YES;
    }
    return NO;
}

static NSString *currentInputSourceBadge(void) {
    TISInputSourceRef cur = TISCopyCurrentKeyboardInputSource();
    if (!cur) return @"输入";
    NSString *srcId = nil;
    NSString *locName = nil;
    CFTypeRef idObj = TISGetInputSourceProperty(cur, kTISPropertyInputSourceID);
    if (idObj && CFGetTypeID(idObj) == CFStringGetTypeID()) {
        srcId = [(__bridge NSString *)idObj copy];
    }
    CFTypeRef nameObj = TISGetInputSourceProperty(cur, kTISPropertyLocalizedName);
    if (nameObj && CFGetTypeID(nameObj) == CFStringGetTypeID()) {
        locName = [(__bridge NSString *)nameObj copy];
    }
    CFRelease(cur);

    if (srcId) {
        for (NSString *tok in @[@"SCIM", @"Pinyin", @"Wubi", @"Shuangpin", @"Cangjie", @"Zhuyin", @"TCIM"]) {
            if ([srcId rangeOfString:tok options:NSCaseInsensitiveSearch].location != NSNotFound) {
                return @"中";
            }
        }
        for (NSString *tok in @[@"ABC", @".US", @"British", @"English"]) {
            if ([srcId rangeOfString:tok options:NSCaseInsensitiveSearch].location != NSNotFound) {
                return @"EN";
            }
        }
    }
    if (locName.length > 0) {
        const NSUInteger maxLen = locName.length > 3 ? 3 : locName.length;
        const NSRange range = [locName rangeOfComposedCharacterSequencesForRange:NSMakeRange(0, maxLen)];
        return [locName substringWithRange:range];
    }
    return @"输入";
}

static AXUIElementRef copyFocusedAxElement(void) {
    AXUIElementRef sys = AXUIElementCreateSystemWide();
    if (!sys) return NULL;
    CFTypeRef focused = NULL;
    const AXError err = AXUIElementCopyAttributeValue(sys, kAXFocusedUIElementAttribute, &focused);
    CFRelease(sys);
    if (err != kAXErrorSuccess || !focused) return NULL;
    if (CFGetTypeID(focused) != AXUIElementGetTypeID()) {
        CFRelease(focused);
        return NULL;
    }
    return (AXUIElementRef)focused;
}

static BOOL elementBlocksOsk(AXUIElementRef el) {
    if (!el) return NO;
    CFTypeRef roleObj = NULL;
    BOOL blocks = NO;
    if (AXUIElementCopyAttributeValue(el, kAXRoleAttribute, &roleObj) == kAXErrorSuccess && roleObj) {
        if (CFGetTypeID(roleObj) == CFStringGetTypeID()) {
            NSString *role = (__bridge NSString *)roleObj;
            static NSSet<NSString *> *kBlockedRoles;
            static dispatch_once_t once;
            dispatch_once(&once, ^{
                kBlockedRoles = [NSSet setWithArray:@[
                    @"AXButton", @"AXCheckBox", @"AXRadioButton", @"AXPopUpButton",
                    @"AXMenuButton", @"AXMenuItem", @"AXMenuBarItem", @"AXDockItem",
                    @"AXDisclosureTriangle", @"AXSlider",
                    @"AXIncrementor", @"AXTabGroup", @"AXTab", @"AXToolbar", @"AXScrollBar",
                    @"AXLink", @"AXImage", @"AXCloseButton", @"AXZoomButton", @"AXMinimizeButton"
                ]];
            });
            blocks = [kBlockedRoles containsObject:role];
        }
        CFRelease(roleObj);
    }
    return blocks;
}

static BOOL elementIsDiscreteTextRole(AXUIElementRef el) {
    if (!el) return NO;
    CFTypeRef roleObj = NULL;
    BOOL isDiscrete = NO;
    if (AXUIElementCopyAttributeValue(el, kAXRoleAttribute, &roleObj) == kAXErrorSuccess && roleObj) {
        if (CFGetTypeID(roleObj) == CFStringGetTypeID()) {
            NSString *role = (__bridge NSString *)roleObj;
            isDiscrete = [role isEqualToString:@"AXTextField"] ||
                         [role isEqualToString:@"AXTextArea"] ||
                         [role isEqualToString:@"AXComboBox"] ||
                         [role isEqualToString:@"AXSearchField"];
        }
        CFRelease(roleObj);
    }
    return isDiscrete;
}

static BOOL elementIsTextInput(AXUIElementRef el) {
    if (!el || elementBlocksOsk(el)) return NO;
    if (elementIsDiscreteTextRole(el)) return YES;
    BOOL isText = NO;
    CFTypeRef editableObj = NULL;
    if (AXUIElementCopyAttributeValue(el, CFSTR("AXEditable"), &editableObj) == kAXErrorSuccess && editableObj) {
        if (CFGetTypeID(editableObj) == CFBooleanGetTypeID()) {
            isText = CFBooleanGetValue((CFBooleanRef)editableObj);
        }
        CFRelease(editableObj);
    }
    if (!isText) {
        CFTypeRef rangeObj = NULL;
        if (AXUIElementCopyAttributeValue(el, kAXSelectedTextRangeAttribute, &rangeObj) == kAXErrorSuccess && rangeObj) {
            isText = YES;
            CFRelease(rangeObj);
        }
    }
    return isText;
}

static BOOL copyElementFrame(AXUIElementRef el, CGRect *outRect) {
    if (!el || !outRect) return NO;
    CFTypeRef posVal = NULL, sizeVal = NULL;
    BOOL ok = NO;
    if (AXUIElementCopyAttributeValue(el, kAXPositionAttribute, &posVal) == kAXErrorSuccess && posVal &&
        AXUIElementCopyAttributeValue(el, kAXSizeAttribute, &sizeVal) == kAXErrorSuccess && sizeVal) {
        CGPoint pos = CGPointZero;
        CGSize sz = CGSizeZero;
        if (CFGetTypeID(posVal) == AXValueGetTypeID() && CFGetTypeID(sizeVal) == AXValueGetTypeID() &&
            AXValueGetValue((AXValueRef)posVal, kAXValueCGPointType, &pos) &&
            AXValueGetValue((AXValueRef)sizeVal, kAXValueCGSizeType, &sz) &&
            sz.width > 0.0 && sz.height > 0.0) {
            *outRect = CGRectMake(pos.x, pos.y, sz.width, sz.height);
            ok = YES;
        }
    }
    if (posVal) CFRelease(posVal);
    if (sizeVal) CFRelease(sizeVal);
    return ok;
}

static BOOL copyFrontWindowFrame(pid_t pid, CGRect *outRect) {
    if (pid <= 0 || !outRect) return NO;
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) return NO;
    CFTypeRef win = NULL;
    AXError err = AXUIElementCopyAttributeValue(app, kAXFocusedWindowAttribute, &win);
    if (err != kAXErrorSuccess || !win) {
        if (win) { CFRelease(win); win = NULL; }
        err = AXUIElementCopyAttributeValue(app, kAXMainWindowAttribute, &win);
    }
    CFRelease(app);
    if (err != kAXErrorSuccess || !win) {
        if (win) CFRelease(win);
        return NO;
    }
    BOOL ok = NO;
    if (CFGetTypeID(win) == AXUIElementGetTypeID()) {
        ok = copyElementFrame((AXUIElementRef)win, outRect);
    }
    CFRelease(win);
    return ok;
}

static BOOL isValidCaretRect(NSRect r) {
    return isfinite(r.origin.x) && isfinite(r.origin.y) &&
           isfinite(r.size.width) && isfinite(r.size.height) &&
           r.size.height >= 2.0 && r.size.height <= 400.0 &&
           (r.origin.x != 0.0 || r.origin.y != 0.0 || r.size.width > 0.0);
}

static NSRect queryClientCaretRect(id<IMKTextInput> client) {
    if (!client) return NSZeroRect;
    const NSRange sel = client.selectedRange;
    const NSUInteger idx = (sel.location != NSNotFound) ? sel.location : 0;
    id clientObj = (id)client;
    if ([clientObj respondsToSelector:@selector(firstRectForCharacterRange:actualRange:)]) {
        const NSRect r = [(id<NSTextInputClient>)clientObj firstRectForCharacterRange:NSMakeRange(idx, 0) actualRange:NULL];
        if (isValidCaretRect(r)) return r;
    }
    NSRect lineRect = NSZeroRect;
    [client attributesForCharacterIndex:idx lineHeightRectangle:&lineRect];
    return isValidCaretRect(lineRect) ? lineRect : NSZeroRect;
}

static CGPoint appKitPointToQuartz(NSPoint pt) {
    NSScreen *primary = NSScreen.screens.firstObject;
    const CGFloat h = primary ? primary.frame.size.height : 0.0;
    return CGPointMake(pt.x, h - pt.y);
}

static AXUIElementRef copyAxElementAtQuartzPoint(CGPoint qPt) {
    AXUIElementRef sys = AXUIElementCreateSystemWide();
    if (!sys) return NULL;
    AXUIElementRef hit = NULL;
    const AXError err = AXUIElementCopyElementAtPosition(sys, (float)qPt.x, (float)qPt.y, &hit);
    CFRelease(sys);
    if (err != kAXErrorSuccess || !hit) return NULL;
    return hit;
}

@interface NSEvent (OpdTouchKeyboard)
// Tells when a finger comes down in another process.
+ (id)addBackgroundTouchMonitorWithHandler:(void (^)(void))handler;
@end

// HIToolbox private symbol on macOS 27.3: option 2 enables an input method without prompting the user.
// Resolved dynamically so both macOS 15.x and macOS 26.x SDKs link cleanly.
typedef OSStatus (*TISEnableInputSourceWithOptionsFn)(TISInputSourceRef source, uint32_t options);

// SkyLight's.
extern int SLSMainConnectionID(void);
extern uint64_t SLSSpaceCreate(int connection, int one, int zero);
extern CGError SLSSpaceSetAbsoluteLevel(int connection, uint64_t space, int level);
extern CGError SLSShowSpaces(int connection, CFArrayRef spaces);
extern CGError SLSSpaceAddWindowsAndRemoveFromSpaces(int connection, uint64_t space, CFArrayRef windows, int kinds);

// The lock screen is in a space at absolute level 300 (loginwindow, kSLSSpaceAbsoluteLevelScreenLock), before every window of
// the desktop's, whatever that window's own level.
static void putAboveLockScreen(NSArray<NSWindow *> *windows) {
    const int connection = SLSMainConnectionID();
    const uint64_t space = SLSSpaceCreate(connection, 1, 0);
    SLSSpaceSetAbsoluteLevel(connection, space, 400);
    SLSShowSpaces(connection, (__bridge CFArrayRef)@[@(space)]);
    SLSSpaceAddWindowsAndRemoveFromSpaces(connection, space, (__bridge CFArrayRef)[windows valueForKey:@"windowNumber"], 7);
}

static OSStatus selectAsInputMethod(void) {
    CFDictionaryRef ours = (__bridge CFDictionaryRef)@{(__bridge id)kTISPropertyBundleID: @TOUCH_KEYBOARD_ID};
    NSArray *sources = CFBridgingRelease(TISCreateInputSourceList(ours, true));
    if (!sources.count) {
        TISRegisterInputSource((__bridge CFURLRef)[NSURL fileURLWithPath:@TOUCH_KEYBOARD_APP]);
        sources = CFBridgingRelease(TISCreateInputSourceList(ours, true));
    }
    TISInputSourceRef source = (__bridge TISInputSourceRef)sources.firstObject;
    if (!source) return paramErr;
    TISEnableInputSourceWithOptionsFn enableWithOpts =
        (TISEnableInputSourceWithOptionsFn)dlsym(RTLD_DEFAULT, "TISEnableInputSourceWithOptions");
    const OSStatus error = enableWithOpts ? enableWithOpts(source, 2) : TISEnableInputSource(source);
    return error ? error : TISSelectInputSource(source);
}

static const UCKeyboardLayout *layoutData(TISInputSourceRef source) {
    if (!source) return NULL;
    CFDataRef data = TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData);
    if (!data || CFGetTypeID(data) != CFDataGetTypeID() ||
        CFDataGetLength(data) < (CFIndex)sizeof(UCKeyboardLayout)) return NULL;
    return (const UCKeyboardLayout *)CFDataGetBytePtr(data);
}

// Last resort for the ANSI keys on the login screen, before TIS is ready.
static NSString *fallbackLegend(uint8_t usage, UInt32 modifiers) {
    const BOOL shift = (modifiers & shiftKey) != 0;
    if (usage >= 0x04 && usage <= 0x1d) {
        const BOOL upper = shift != ((modifiers & alphaLock) != 0);
        return [NSString stringWithFormat:@"%c", (upper ? 'A' : 'a') + usage - 0x04];
    }
    if (usage >= 0x1e && usage <= 0x27)
        return [NSString stringWithFormat:@"%c", (shift ? "!@#$%^&*()" : "1234567890")[usage - 0x1e]];
    if (usage >= 0x2d && usage <= 0x38)
        return [NSString stringWithFormat:@"%c", (shift ? "_+{}|~:\"~<>?" : "-=[]\\#;'`,./")[usage - 0x2d]];
    return @"";
}

// An input method change can temporarily leave us without layout data.
// The fallback only supplies key labels. It never changes the selected IME.
static NSArray<NSString *> *legendsWith(UInt32 modifiers) {
    TISInputSourceRef source = TISCopyCurrentKeyboardLayoutInputSource();
    const UCKeyboardLayout *layout = layoutData(source);
    if (!layout) {
        if (source) CFRelease(source);
        source = TISCopyCurrentASCIICapableKeyboardLayoutInputSource();
        layout = layoutData(source);
    }
    const UInt32 keyboardType = LMGetKbdType();
    NSMutableArray *legends = [NSMutableArray new];
    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
        UniChar text[4];
        UniCharCount length = 0;
        UInt32 dead = 0;
        if (layout && kTouchKeys[key].mac != kTouchNoCode &&
            UCKeyTranslate(layout, kTouchKeys[key].mac, kUCKeyActionDown, modifiers >> 8,
                           keyboardType, kUCKeyTranslateNoDeadKeysMask, &dead, 4, &length, text) != noErr)
            length = 0;
        NSString *label = kTouchKeys[key].name ? @(kTouchKeys[key].name) :
            (length ? [NSString stringWithCharacters:text length:length] : fallbackLegend(kTouchKeys[key].usage, modifiers));
        [legends addObject:label];
    }
    if (source) CFRelease(source);
    return legends;
}

typedef NS_ENUM(NSInteger, BarAction) {
    BarActionNone = 0,
    BarActionGrip,
    BarActionInputSource,
    BarActionShrink,
    BarActionGrow,
    BarActionSplit,
    BarActionResetPos,
    BarActionHide,
};

@interface KeyView : NSView
@property TouchPart part;
- (void)touches:(NSEvent *)event;
- (void)forgetFingers;
- (BOOL)hasActiveTouch;
@end

@interface KeyTouches : NSGestureRecognizer
@end

@interface KeyboardBarView : NSView
@property NSUInteger panelIndex;
@property BOOL halves;
@property (nonatomic, copy) NSString *inputBadge;
@property unsigned scaleIndex;
- (void)touches:(NSEvent *)event;
- (void)cancelTracking;
- (BOOL)hasActiveTouch;
@end

@interface BarTouches : NSGestureRecognizer
@end

@interface Keyboard : NSObject <CAAnimationDelegate>
- (void)press:(unsigned)key at:(NSTimeInterval)time;
- (void)lift:(unsigned)key at:(NSTimeInterval)time cancelled:(BOOL)cancelled;
- (void)enter:(id)controller client:(id<IMKTextInput>)client;
- (void)leave:(id)controller;
- (BOOL)isOn:(unsigned)key;
- (NSString *)legend:(unsigned)key;
- (void)switchInputSource;
- (void)stepScale:(int)delta;
- (void)toggleSplit;
- (void)hideKeyboard;
- (void)resetPosition;
- (void)dragPanel:(NSUInteger)panelIndex fromOrigin:(NSPoint)startOrigin byDelta:(NSPoint)delta;
- (void)savePosition;
- (BOOL)allowsDrag;
@end

static Keyboard *keyboard;

@interface TouchKeyboardController : IMKInputController
@end

@implementation TouchKeyboardController
- (void)activateServer:(id)sender {
    [keyboard enter:self client:sender];
}

- (void)deactivateServer:(id)sender {
    (void)sender;
    [keyboard leave:self];
}
@end

// AppKit gives a finger to gesture recognizers only, and to a view without one the clicks it makes of it.
@implementation KeyTouches
- (void)touchesBeganWithEvent:(NSEvent *)event {
    [(KeyView *)self.view touches:event];
    if (self.state == NSGestureRecognizerStatePossible) self.state = NSGestureRecognizerStateBegan;
}

- (void)touchesEndedWithEvent:(NSEvent *)event {
    [(KeyView *)self.view touches:event];
    if (![event touchesMatchingPhase:NSTouchPhaseTouching inView:self.view].count) self.state = NSGestureRecognizerStateEnded;
}

- (void)touchesCancelledWithEvent:(NSEvent *)event {
    [self touchesEndedWithEvent:event];
}
@end

@implementation KeyView {
    NSMutableDictionary<id<NSCopying>, NSNumber *> *fingers;  // the key under each
    NSEvent *seen;
}

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    fingers = [NSMutableDictionary new];
    self.wantsLayer = YES;
    self.clipsToBounds = YES;
    KeyTouches *touches = [[KeyTouches alloc] initWithTarget:nil action:nil];
    touches.allowedTouchTypes = NSTouchTypeMaskDirect;
    [self addGestureRecognizer:touches];
    self.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    return self;
}

- (BOOL)isFlipped {
    return YES;
}

- (void)forgetFingers {
    [fingers removeAllObjects];
}

- (BOOL)hasActiveTouch {
    return fingers.count > 0;
}

- (void)lift:(id<NSCopying>)finger at:(NSTimeInterval)time cancelled:(BOOL)cancelled {
    NSNumber *key = fingers[finger];
    if (!key) return;
    [fingers removeObjectForKey:finger];
    [keyboard lift:key.unsignedIntValue at:time cancelled:cancelled];
}

- (void)press:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time {
    const NSSize size = self.bounds.size;
    const unsigned key = touch_hit((float)p.x, (float)p.y, self.part, (float)size.width, (float)size.height);
    [self lift:finger at:time cancelled:YES];
    if (key == kTouchKeyCount) return;
    fingers[finger] = @(key);
    [keyboard press:key at:time];
}

// One event can carry a finger that lifts and one that lands, and then comes twice.
- (void)touches:(NSEvent *)event {
    if (event == seen) return;
    seen = event;
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseEnded | NSTouchPhaseCancelled inView:self])
        [self lift:(id<NSCopying>)t.identity at:event.timestamp cancelled:t.phase == NSTouchPhaseCancelled];
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseBegan inView:self])
        [self press:(id<NSCopying>)t.identity point:[t locationInView:self] at:event.timestamp];
}

- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    (void)event;
    return YES;
}

// A pen comes as a mouse, and a mouse may type as well.
- (void)mouseDown:(NSEvent *)event {
    [self press:@"mouse" point:[self convertPoint:event.locationInWindow fromView:nil] at:event.timestamp];
}

- (void)mouseUp:(NSEvent *)event {
    [self lift:@"mouse" at:event.timestamp cancelled:NO];
}

- (void)drawRect:(NSRect)dirty {
    dirty = NSIntersectionRect(dirty, self.bounds);
    if (NSIsEmptyRect(dirty)) return;
    const float width = (float)self.bounds.size.width, height = (float)self.bounds.size.height;
    const CGFloat unit = height / kTouchRows;
    [NSColor.unemphasizedSelectedContentBackgroundColor setFill];
    NSRectFill(dirty);
    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
        const TouchRect r = touch_rect(key, self.part, width, height);
        if (!r.w) continue;
        const NSRect cap = NSInsetRect(NSMakeRect(r.x, r.y, r.w, r.h), unit * 0.05, unit * 0.05);
        if (!NSIntersectsRect(cap, dirty)) continue;
        const BOOL on = [keyboard isOn:key];
        [on ? NSColor.controlAccentColor : NSColor.controlColor setFill];
        [[NSBezierPath bezierPathWithRoundedRect:cap xRadius:unit * 0.12 yRadius:unit * 0.12] fill];
        if (kTouchKeys[key].usage == kTouchSpace) continue;

        NSColor *ink = on ? NSColor.alternateSelectedControlTextColor : NSColor.controlTextColor;
        const CGFloat size = unit * (kTouchKeys[key].name ? 0.24 : 0.4);
        if (touch_is_symbol(key)) {
            NSImageSymbolConfiguration *look = [[NSImageSymbolConfiguration configurationWithPointSize:size weight:NSFontWeightRegular]
                configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:ink]];
            NSImage *image = [[NSImage imageWithSystemSymbolName:[keyboard legend:key] accessibilityDescription:nil]
                imageWithSymbolConfiguration:look];
            const NSSize extent = image.size;
            [image drawInRect:NSMakeRect(NSMidX(cap) - extent.width / 2, NSMidY(cap) - extent.height / 2, extent.width, extent.height)
                     fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1 respectFlipped:YES hints:nil];
        } else {
            NSDictionary *look = @{NSFontAttributeName: [NSFont systemFontOfSize:size], NSForegroundColorAttributeName: ink};
            const NSSize extent = [[keyboard legend:key] sizeWithAttributes:look];
            [[keyboard legend:key] drawAtPoint:NSMakePoint(NSMidX(cap) - extent.width / 2, NSMidY(cap) - extent.height / 2)
                                withAttributes:look];
        }
    }
}
@end

@implementation BarTouches
- (void)touchesBeganWithEvent:(NSEvent *)event {
    [(KeyboardBarView *)self.view touches:event];
    if (self.state == NSGestureRecognizerStatePossible) self.state = NSGestureRecognizerStateBegan;
}

- (void)touchesMovedWithEvent:(NSEvent *)event {
    [(KeyboardBarView *)self.view touches:event];
    if (self.state == NSGestureRecognizerStateBegan) self.state = NSGestureRecognizerStateChanged;
}

- (void)touchesEndedWithEvent:(NSEvent *)event {
    [(KeyboardBarView *)self.view touches:event];
    if (![event touchesMatchingPhase:NSTouchPhaseTouching inView:self.view].count) self.state = NSGestureRecognizerStateEnded;
}

- (void)touchesCancelledWithEvent:(NSEvent *)event {
    [self touchesEndedWithEvent:event];
}
@end

typedef struct {
    NSRect rect;
    BarAction action;
} BarHitItem;

@implementation KeyboardBarView {
    id activeTouch;
    NSEvent *seen;
    BarAction downAction;
    BOOL dragging;
    NSPoint dragStartScreenPt;
    NSPoint dragStartOrigin;
    NSTimeInterval lastGripTapAt;
}

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    self.wantsLayer = YES;
    self.clipsToBounds = YES;
    BarTouches *touches = [[BarTouches alloc] initWithTarget:nil action:nil];
    touches.allowedTouchTypes = NSTouchTypeMaskDirect;
    [self addGestureRecognizer:touches];
    return self;
}

- (BOOL)isFlipped {
    return NO;
}

- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    (void)event;
    return YES;
}

- (BOOL)hasActiveTouch {
    return activeTouch != nil;
}

- (unsigned)layoutButtons:(BarHitItem *)items maxItems:(unsigned)maxItems outGripRect:(NSRect *)outGrip {
    const CGFloat w = self.bounds.size.width;
    const CGFloat h = self.bounds.size.height;
    const CGFloat padX = 6.0;
    const CGFloat gap = 4.0;
    const CGFloat btnY = 4.0;
    const CGFloat btnH = h - 8.0;
    unsigned n = 0;
    CGFloat leftEdge = padX;
    CGFloat rightEdge = w - padX;

    if (!self.halves) {
        if (n < maxItems) {
            items[n++] = (BarHitItem){NSMakeRect(leftEdge, btnY, 64.0, btnH), BarActionInputSource};
            leftEdge += 64.0 + gap;
        }
        const struct { BarAction action; CGFloat bw; } rights[] = {
            {BarActionHide, 42.0},
            {BarActionResetPos, 42.0},
            {BarActionSplit, 52.0},
            {BarActionGrow, 40.0},
            {BarActionShrink, 40.0},
        };
        for (size_t i = 0; i < sizeof(rights) / sizeof(rights[0]) && n < maxItems; ++i) {
            rightEdge -= rights[i].bw;
            items[n++] = (BarHitItem){NSMakeRect(rightEdge, btnY, rights[i].bw, btnH), rights[i].action};
            rightEdge -= gap;
        }
    } else if (self.panelIndex == 0) {
        if (n < maxItems) {
            items[n++] = (BarHitItem){NSMakeRect(leftEdge, btnY, 62.0, btnH), BarActionInputSource};
            leftEdge += 62.0 + gap;
        }
        const struct { BarAction action; CGFloat bw; } rights[] = {
            {BarActionGrow, 38.0},
            {BarActionShrink, 38.0},
        };
        for (size_t i = 0; i < sizeof(rights) / sizeof(rights[0]) && n < maxItems; ++i) {
            rightEdge -= rights[i].bw;
            items[n++] = (BarHitItem){NSMakeRect(rightEdge, btnY, rights[i].bw, btnH), rights[i].action};
            rightEdge -= gap;
        }
    } else {
        if (n < maxItems) {
            items[n++] = (BarHitItem){NSMakeRect(leftEdge, btnY, 40.0, btnH), BarActionResetPos};
            leftEdge += 40.0 + gap;
        }
        const struct { BarAction action; CGFloat bw; } rights[] = {
            {BarActionHide, 40.0},
            {BarActionSplit, 52.0},
        };
        for (size_t i = 0; i < sizeof(rights) / sizeof(rights[0]) && n < maxItems; ++i) {
            rightEdge -= rights[i].bw;
            items[n++] = (BarHitItem){NSMakeRect(rightEdge, btnY, rights[i].bw, btnH), rights[i].action};
            rightEdge -= gap;
        }
    }

    const CGFloat gripW = rightEdge > leftEdge ? (rightEdge - leftEdge) : 0.0;
    if (outGrip) *outGrip = NSMakeRect(leftEdge, 0.0, gripW, h);
    return n;
}

- (BarAction)hitTestAction:(NSPoint)localPt {
    BarHitItem items[8];
    NSRect grip = NSZeroRect;
    const unsigned n = [self layoutButtons:items maxItems:8 outGripRect:&grip];
    for (unsigned i = 0; i < n; ++i) {
        if (NSPointInRect(localPt, items[i].rect)) return items[i].action;
    }
    if (NSPointInRect(localPt, grip)) return BarActionGrip;
    return BarActionNone;
}

- (NSPoint)screenPointForLocal:(NSPoint)localPt {
    const NSPoint inWin = [self convertPoint:localPt toView:nil];
    const NSPoint winOrig = self.window.frame.origin;
    return NSMakePoint(winOrig.x + inWin.x, winOrig.y + inWin.y);
}

- (void)beginAt:(NSPoint)localPt id:(id<NSCopying>)finger {
    if (activeTouch) return;
    activeTouch = finger;
    downAction = [self hitTestAction:localPt];
    dragging = NO;
    if (downAction == BarActionGrip && [keyboard allowsDrag]) {
        dragStartScreenPt = [self screenPointForLocal:localPt];
        dragStartOrigin = self.window.frame.origin;
    }
    self.needsDisplay = YES;
}

- (void)moveAt:(NSPoint)localPt id:(id<NSCopying>)finger {
    if (!activeTouch || ![activeTouch isEqual:finger]) return;
    if (downAction != BarActionGrip || ![keyboard allowsDrag]) return;
    const NSPoint screenPt = [self screenPointForLocal:localPt];
    const NSPoint delta = NSMakePoint(screenPt.x - dragStartScreenPt.x, screenPt.y - dragStartScreenPt.y);
    if (!dragging && (delta.x * delta.x + delta.y * delta.y) < 9.0) return;
    dragging = YES;
    [keyboard dragPanel:self.panelIndex fromOrigin:dragStartOrigin byDelta:delta];
}

- (void)cancelTracking {
    activeTouch = nil;
    downAction = BarActionNone;
    dragging = NO;
    lastGripTapAt = 0;
    self.needsDisplay = YES;
}

- (void)endAt:(NSPoint)localPt id:(id<NSCopying>)finger at:(NSTimeInterval)time cancelled:(BOOL)cancelled {
    if (!activeTouch || ![activeTouch isEqual:finger]) return;
    const BarAction act = downAction;
    const BOOL wasDragging = dragging;
    activeTouch = nil;
    downAction = BarActionNone;
    dragging = NO;
    self.needsDisplay = YES;
    if (cancelled) {
        if (wasDragging) [keyboard savePosition];
        return;
    }
    if (act == BarActionGrip) {
        if (wasDragging) {
            [keyboard savePosition];
        } else if ([keyboard allowsDrag]) {
            if (lastGripTapAt > 0.0 && (time - lastGripTapAt) < 0.35) {
                lastGripTapAt = 0.0;
                [keyboard resetPosition];
            } else {
                lastGripTapAt = time;
            }
        }
        return;
    }
    if (act != BarActionNone && [self hitTestAction:localPt] == act) {
        switch (act) {
            case BarActionInputSource: [keyboard switchInputSource]; break;
            case BarActionShrink: [keyboard stepScale:-1]; break;
            case BarActionGrow: [keyboard stepScale:1]; break;
            case BarActionSplit: [keyboard toggleSplit]; break;
            case BarActionResetPos: [keyboard resetPosition]; break;
            case BarActionHide: [keyboard hideKeyboard]; break;
            default: break;
        }
    }
}

- (void)touches:(NSEvent *)event {
    if (event == seen) return;
    seen = event;
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseBegan inView:self])
        [self beginAt:[t locationInView:self] id:(id<NSCopying>)t.identity];
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseMoved inView:self])
        [self moveAt:[t locationInView:self] id:(id<NSCopying>)t.identity];
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseEnded inView:self])
        [self endAt:[t locationInView:self] id:(id<NSCopying>)t.identity at:event.timestamp cancelled:NO];
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseCancelled inView:self])
        [self endAt:[t locationInView:self] id:(id<NSCopying>)t.identity at:event.timestamp cancelled:YES];
}

- (void)mouseDown:(NSEvent *)event {
    [self beginAt:[self convertPoint:event.locationInWindow fromView:nil] id:@"mouse"];
}

- (void)mouseDragged:(NSEvent *)event {
    [self moveAt:[self convertPoint:event.locationInWindow fromView:nil] id:@"mouse"];
}

- (void)mouseUp:(NSEvent *)event {
    [self endAt:[self convertPoint:event.locationInWindow fromView:nil] id:@"mouse" at:event.timestamp cancelled:NO];
}

- (void)drawRect:(NSRect)dirty {
    dirty = NSIntersectionRect(dirty, self.bounds);
    if (NSIsEmptyRect(dirty)) return;
    [NSColor.windowBackgroundColor setFill];
    NSRectFill(dirty);

    // Subtle hairline separator between control bar and key area.
    [NSColor.separatorColor setFill];
    NSRectFill(NSMakeRect(0.0, 0.0, self.bounds.size.width, 1.0));

    BarHitItem items[8];
    NSRect grip = NSZeroRect;
    const unsigned n = [self layoutButtons:items maxItems:8 outGripRect:&grip];

    // Center drag handle pill (visible when dragging is allowed on desktop).
    if (grip.size.width >= 44.0) {
        const CGFloat pillW = grip.size.width > 96.0 ? 56.0 : (grip.size.width - 16.0);
        const CGFloat pillH = 5.0;
        const NSRect pill = NSMakeRect(NSMidX(grip) - pillW * 0.5, NSMidY(grip) - pillH * 0.5, pillW, pillH);
        [(dragging ? NSColor.controlAccentColor : NSColor.tertiaryLabelColor) setFill];
        [[NSBezierPath bezierPathWithRoundedRect:pill xRadius:2.5 yRadius:2.5] fill];
    }

    NSString *badge = self.inputBadge.length ? self.inputBadge : @"输入";
    for (unsigned i = 0; i < n; ++i) {
        const BarAction act = items[i].action;
        const NSRect r = items[i].rect;
        const BOOL enabled = !((act == BarActionShrink && self.scaleIndex == ERHAI_OSK_SCALE_COMPACT) ||
                               (act == BarActionGrow && self.scaleIndex == ERHAI_OSK_SCALE_FULL));
        const BOOL active = (downAction == act && enabled);
        [active ? NSColor.controlAccentColor : NSColor.controlColor setFill];
        [[NSBezierPath bezierPathWithRoundedRect:r xRadius:6.0 yRadius:6.0] fill];

        NSColor *ink = !enabled ? NSColor.disabledControlTextColor
                                : (active ? NSColor.alternateSelectedControlTextColor : NSColor.controlTextColor);
        if (act == BarActionInputSource) {
            NSImageSymbolConfiguration *cfg = [[NSImageSymbolConfiguration configurationWithPointSize:12.0 weight:NSFontWeightMedium]
                configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:ink]];
            NSImage *globe = [[NSImage imageWithSystemSymbolName:@"globe" accessibilityDescription:nil]
                imageWithSymbolConfiguration:cfg];
            NSDictionary *attrs = @{NSFontAttributeName: [NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium],
                                    NSForegroundColorAttributeName: ink};
            const NSSize txtSz = [badge sizeWithAttributes:attrs];
            const CGFloat iconW = globe ? globe.size.width : 0.0;
            const CGFloat totalW = iconW + 3.0 + txtSz.width;
            const CGFloat startX = NSMidX(r) - totalW * 0.5;
            if (globe) {
                [globe drawInRect:NSMakeRect(startX, NSMidY(r) - globe.size.height * 0.5, globe.size.width, globe.size.height)
                         fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
            }
            [badge drawAtPoint:NSMakePoint(startX + iconW + 3.0, NSMidY(r) - txtSz.height * 0.5) withAttributes:attrs];
        } else if (act == BarActionSplit) {
            NSString *label = self.halves ? @"合并" : @"分体";
            NSDictionary *attrs = @{NSFontAttributeName: [NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium],
                                    NSForegroundColorAttributeName: ink};
            const NSSize txtSz = [label sizeWithAttributes:attrs];
            [label drawAtPoint:NSMakePoint(NSMidX(r) - txtSz.width * 0.5, NSMidY(r) - txtSz.height * 0.5) withAttributes:attrs];
        } else {
            NSString *symName = nil;
            switch (act) {
                case BarActionShrink: symName = @"minus"; break;
                case BarActionGrow: symName = @"plus"; break;
                case BarActionResetPos: symName = @"arrow.down.to.line"; break;
                case BarActionHide: symName = @"keyboard.chevron.compact.down"; break;
                default: break;
            }
            if (symName) {
                NSImageSymbolConfiguration *cfg = [[NSImageSymbolConfiguration configurationWithPointSize:12.5 weight:NSFontWeightMedium]
                    configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:ink]];
                NSImage *img = [[NSImage imageWithSystemSymbolName:symName accessibilityDescription:nil]
                    imageWithSymbolConfiguration:cfg];
                if (img) {
                    [img drawInRect:NSMakeRect(NSMidX(r) - img.size.width * 0.5, NSMidY(r) - img.size.height * 0.5,
                                               img.size.width, img.size.height)
                           fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
                }
            }
        }
    }
}
@end

@interface Keyboard ()
- (void)tapEngineShow;
- (void)tapEngineHide;
- (BOOL)tapEngineActive;
- (BOOL)tapEngineAllowed;
- (BOOL)isKeyboardAtTopLeftX:(double)x y:(double)y;
- (void)appActivated:(NSNotification *)notification;
@end

@implementation Keyboard {
    IMKServer *server;
    IOHIDUserDeviceRef device;
    id fingers, mice, dragMonitor, scrollMonitor;  // the monitors of presses/scrolls in other applications
    int modeToken, seenToken;
    TouchState state;
    NSTimeInterval since[kTouchKeyCount];
    BOOL capsLock, globeDown;
    NSArray<NSString *> *legends;
    NSString *inputBadge;

    NSStatusItem *item;
    // The whole keyboard or its left half, and the right half.
    NSArray<NSPanel *> *panels;
    NSArray<KeyView *> *views;
    NSArray<KeyboardBarView *> *bars;
    BOOL split;  // wanted; in portrait it is whole all the same
    unsigned scaleIndex;
    BOOL hasCustomPos, hasCustomSplitPos;
    double customOriginX, customOriginY, splitOffsetY;
    BOOL shown, atTop;

    ErhaiOskRise rise;
    __weak id focus;  // the controller of the client that has it
    NSRect caret;     // where, empty when the client does not tell
    unsigned looks;   // still to come after a finger
    NSUInteger enterSeq;    // cancels pending rise debounce on leave/re-enter
    NSUInteger touchSeq;    // cancels pending AppleEvent/lookups when superseded or scrolled
    NSUInteger leaveSeq;    // cancels pending deferred hide when re-entering a text field
    NSUInteger animSeq;     // drops stale CAAnimation completion callbacks
    NSUInteger pointerSeq;  // cancels deferred pointer=true if a touch arrives right after LeftMouseDown
    BOOL pendingLeave;
    BOOL manualPinned;
    CFTimeInterval lastTouchAt, lastClickAt, lastScrollAt, lastHideAt;
    NSPoint lastClickScreenPt;
    BOOL lastClickValid, lastGestureDragged;
    KbAuto *tapAuto;
}

- (instancetype)init {
    self = [super init];
    const BOOL desktop = getuid() != 0;  // launchd runs the login window's as root
    if (desktop) {
        server = [[IMKServer alloc] initWithName:@TOUCH_KEYBOARD_ID "_Connection" bundleIdentifier:@TOUCH_KEYBOARD_ID];
        const OSStatus error = selectAsInputMethod();
        if (error) {
            // Without a device opd2513-osk takes the system's keyboard, and launchd tries again.
            NSLog(@"not an input method: %d", (int)error);
            exit(1);
        }
    }
    [self publish];
    panels = @[[self newPanel:0], [self newPanel:1]];
    views = @[panels[0].contentView.subviews[0], panels[1].contentView.subviews[0]];
    bars = @[panels[0].contentView.subviews[1], panels[1].contentView.subviews[1]];
    putAboveLockScreen(panels);
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    split = [defaults boolForKey:@"split"];
    if ([defaults objectForKey:@"scaleIndex"] != nil) {
        scaleIndex = erhai_osk_clamp_scale((int)[defaults integerForKey:@"scaleIndex"]);
    } else {
        scaleIndex = ERHAI_OSK_SCALE_FULL;
    }
    hasCustomPos = [defaults boolForKey:@"hasCustomPos"];
    customOriginX = [defaults doubleForKey:@"customOriginX"];
    customOriginY = [defaults doubleForKey:@"customOriginY"];
    hasCustomSplitPos = [defaults boolForKey:@"hasCustomSplitPos"];
    splitOffsetY = [defaults doubleForKey:@"splitOffsetY"];

    if (desktop) {
        NSString *name = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleDisplayName"];
        item = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
        item.button.image = [NSImage imageWithSystemSymbolName:@"keyboard" accessibilityDescription:name];
        item.button.toolTip = name;
        item.button.target = self;
        item.button.action = @selector(toggle);
    }

    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(screenChanged)
                                               name:NSApplicationDidChangeScreenParametersNotification object:nil];
    NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    [workspace addObserver:self selector:@selector(cancelInput:) name:NSWorkspaceWillSleepNotification object:nil];
    [workspace addObserver:self selector:@selector(cancelInput:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [workspace addObserver:self selector:@selector(cancelInput:) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [workspace addObserver:self selector:@selector(tellSeen) name:NSWorkspaceScreensDidWakeNotification object:nil];
    // AppKit holds these back from an application that is not active, and this one never is.
    [NSDistributedNotificationCenter.defaultCenter addObserver:self selector:@selector(relabel)
                                                          name:(__bridge NSString *)kTISNotifySelectedKeyboardInputSourceChanged object:nil
                                            suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
    [self relabel];
    if ([NSEvent respondsToSelector:@selector(addBackgroundTouchMonitorWithHandler:)]) {
        fingers = [NSEvent addBackgroundTouchMonitorWithHandler:^{ [self touchedElsewhere]; }];
    }
    // A pen comes as a mouse. Defer pointer=true briefly so touch-synthesized clicks racing ahead of the touch monitor
    // are not misclassified as physical mouse clicks.
    mice = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown handler:^(NSEvent *event) {
        const NSPoint pt = event.locationInWindow;
        if ([self isPointInVisiblePanels:pt]) return;
        const CFTimeInterval now = CACurrentMediaTime();
        self->lastClickAt = now;
        self->lastClickScreenPt = pt;
        self->lastClickValid = YES;
        self->lastGestureDragged = NO;
        if (event.subtype == NSEventSubtypeTabletPoint) {
            ++self->pointerSeq;
            [self touchedElsewhere];
        } else {
            const NSUInteger pSeq = ++self->pointerSeq;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kPointerRaceDelay * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{
                if (self->pointerSeq == pSeq && !self->looks && (CACurrentMediaTime() - self->lastTouchAt) > 0.12) {
                    erhai_osk_pressed(&self->rise, true);
                }
            });
        }
    }];
    dragMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDragged handler:^(NSEvent *event) {
        if (!self->lastClickValid || self->lastGestureDragged) return;
        const NSPoint pt = event.locationInWindow;
        const CGFloat dx = pt.x - self->lastClickScreenPt.x;
        const CGFloat dy = pt.y - self->lastClickScreenPt.y;
        if (dx * dx + dy * dy > kDragThreshold * kDragThreshold) {
            self->lastGestureDragged = YES;
            ++self->touchSeq;
            if (!self->rise.up) ++self->enterSeq;
        }
    }];
    const NSEventMask gestureMask = NSEventMaskScrollWheel | NSEventMaskMagnify | NSEventMaskSwipe | NSEventMaskRotate;
    scrollMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:gestureMask handler:^(NSEvent *event) {
        BOOL active = YES;
        if (event.type == NSEventTypeScrollWheel) {
            if (event.momentumPhase != NSEventPhaseNone) {
                if (!self->rise.up) ++self->enterSeq;
                return;
            }
            active = event.phase == NSEventPhaseBegan ||
                     event.phase == NSEventPhaseChanged ||
                     event.phase == NSEventPhaseMayBegin ||
                     (event.phase == NSEventPhaseNone &&
                      (fabs(event.scrollingDeltaX) > 0.25 || fabs(event.scrollingDeltaY) > 0.25));
        }
        if (!active) return;
        self->lastScrollAt = CACurrentMediaTime();
        self->lastGestureDragged = YES;
        ++self->touchSeq;
        if (!self->rise.up) ++self->enterSeq;
    }];
    if (desktop) {
        // The Y700 tap-only automatic raise, for AUTO mode. The existing IMK/focus logic remains the fallback when its
        // touch digitizer cannot be opened.
        [NSUserDefaults.standardUserDefaults registerDefaults:@{ @"TapAutoEnabled": @YES }];
        tapAuto = [KbAuto new];
        __weak Keyboard *weakSelf = self;
        tapAuto.ours = ^BOOL(double x, double y) { return [weakSelf isKeyboardAtTopLeftX:x y:y]; };
        tapAuto.onField = ^{ [weakSelf tapEngineShow]; };
        tapAuto.onLeft = ^{ [weakSelf tapEngineHide]; };
        [workspace addObserver:self selector:@selector(appActivated:) name:NSWorkspaceDidActivateApplicationNotification object:nil];
    }
    notify_register_check([NSString stringWithFormat:@ERHAI_OSK_SEEN_FORMAT, getuid()].UTF8String, &seenToken);
    notify_register_dispatch([NSString stringWithFormat:@ERHAI_OSK_MODE_FORMAT, getuid()].UTF8String, &modeToken, dispatch_get_main_queue(), ^(int token) {
        (void)token;
        [self readMode];
    });
    [self readMode];
    return self;
}

- (NSPanel *)newPanel:(NSUInteger)idx {
    NSPanel *panel = [[NSPanel alloc] initWithContentRect:NSZeroRect styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                                  backing:NSBackingStoreBuffered defer:NO];
    panel.level = kCGAssistiveTechHighWindowLevel;
    panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary |
                               NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
    panel.hidesOnDeactivate = NO;
    panel.canBecomeVisibleWithoutLogin = YES;
    panel.animationBehavior = NSWindowAnimationBehaviorNone;
    panel.opaque = NO;
    panel.backgroundColor = NSColor.clearColor;
    panel.contentView.wantsLayer = YES;
    panel.contentView.autoresizesSubviews = NO;
    panel.contentView.layer.cornerRadius = kCornerRadius;
    panel.contentView.layer.masksToBounds = YES;
    KeyView *kv = [[KeyView alloc] initWithFrame:NSZeroRect];
    KeyboardBarView *bar = [[KeyboardBarView alloc] initWithFrame:NSZeroRect];
    bar.panelIndex = idx;
    [panel.contentView addSubview:kv];
    [panel.contentView addSubview:bar];
    return panel;
}

#pragma mark Keys

- (void)publish {
    NSDictionary *properties = @{
        @kIOHIDReportDescriptorKey: [NSData dataWithBytes:kTouchDescriptor length:sizeof(kTouchDescriptor)],
        @kIOHIDProductKey: @TOUCH_KEYBOARD_PRODUCT,
        // Every login session has a keyboard, and all of them see each other's.
        @kIOHIDSerialNumberKey: @(getuid()).stringValue,
        @kIOHIDBuiltInKey: @YES,
        // IOHIDEventDriver::parseKeyboardElement takes the Globe key only from a keyboard with this property.
        @"AppleVendorSupported": @YES,
    };
    device = IOHIDUserDeviceCreateWithProperties(NULL, (__bridge CFDictionaryRef)properties, IOHIDUserDeviceOptionsCreateOnActivate);
    if (!device) {
        NSLog(@"the system refused the HID keyboard");
        exit(1);
    }
    IOHIDUserDeviceRegisterSetReportBlock(device, ^(IOHIDReportType type, uint32_t identifier, const uint8_t *report, CFIndex length) {
        (void)type, (void)identifier;
        const BOOL lit = length > 0 && report[0] & 1;
        dispatch_async(dispatch_get_main_queue(), ^{
            self->capsLock = lit;
            [self relabel];
        });
        return kIOReturnSuccess;
    });
    // Not the main queue: the system waits for the answer to a report, and the main thread may be waiting for an application.
    IOHIDUserDeviceSetDispatchQueue(device, dispatch_queue_create(TOUCH_KEYBOARD_ID, DISPATCH_QUEUE_SERIAL));
    IOHIDUserDeviceActivate(device);
}

- (void)send:(TouchReports)out {
    for (unsigned i = 0; i < out.count; ++i)
        IOHIDUserDeviceHandleReportWithTimeStamp(device, mach_absolute_time(), (const uint8_t *)&out.report[i], sizeof(TouchReport));
}

- (void)press:(unsigned)key at:(NSTimeInterval)time {
    since[key] = time;
    const uint8_t usage = kTouchKeys[key].usage;
    if (usage == kTouchHide) return;
    if (usage == kTouchGlobe) {
        globeDown = YES;
        [self redraw:key from:state.now.modifiers];
        return;
    }
    const uint8_t before = state.now.modifiers;
    [self send:touch_down(&state, key)];
    [self redraw:key from:before];
}

- (void)lift:(unsigned)key at:(NSTimeInterval)time cancelled:(BOOL)cancelled {
    const NSTimeInterval held = time - since[key];
    // The time after which AppKit's press gesture takes a press for more than a click.
    const BOOL tapped = !cancelled && held < NSEvent.doubleClickInterval;
    const uint8_t usage = kTouchKeys[key].usage;
    if (!cancelled && tapAuto && (usage == 0x28 || usage == 0x29)) [tapAuto entered];
    if (usage == kTouchHide) {
        if (cancelled) return;
        if (tapped) {
            [self hideKeyboard];
        } else {
            [self toggleSplit];
        }
        return;
    }
    if (usage == kTouchGlobe) {
        globeDown = NO;
        [self redraw:key from:state.now.modifiers];
        if (!cancelled) [self switchInputSource];
        return;
    }
    if (!cancelled && usage == kTouchCapsLock && held < kCapsLockHold)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((kCapsLockHold - held) * NSEC_PER_SEC)), dispatch_get_main_queue(),
                       ^{ [self up:key tapped:tapped]; });
    else
        [self up:key tapped:tapped];
}

- (void)switchInputSource {
    (void)cycleKeyboardInputSource();
    [self relabel];
}

- (void)stepScale:(int)delta {
    const unsigned next = erhai_osk_clamp_scale((int)scaleIndex + delta);
    if (next == scaleIndex) return;
    scaleIndex = next;
    [NSUserDefaults.standardUserDefaults setInteger:(NSInteger)scaleIndex forKey:@"scaleIndex"];
    [self settleAfter:0];
}

- (void)toggleSplit {
    split = !split;
    [NSUserDefaults.standardUserDefaults setBool:split forKey:@"split"];
    [self letGo];
    [self settleAfter:0];
}

- (BOOL)isPointInVisiblePanels:(NSPoint)screenPt {
    if (!shown) return NO;
    if (NSPointInRect(screenPt, NSInsetRect(panels[0].frame, -8.0, -8.0))) return YES;
    if (views[0].part == kTouchLeftHalf &&
        NSPointInRect(screenPt, NSInsetRect(panels[1].frame, -8.0, -8.0))) {
        return YES;
    }
    return NO;
}

- (BOOL)isKeyboardAtTopLeftX:(double)x y:(double)y {
    NSScreen *screen = [self targetScreen];
    if (!screen) return NO;
    return [self isPointInVisiblePanels:NSMakePoint(NSMinX(screen.frame) + x, NSMaxY(screen.frame) - y)];
}

- (BOOL)tapEngineActive {
    return [self tapEngineAllowed] && tapAuto != nil && rise.mode == ERHAI_OSK_AUTO && tapAuto.listening;
}

- (BOOL)tapEngineAllowed {
    return [NSUserDefaults.standardUserDefaults boolForKey:@"TapAutoEnabled"];
}

- (void)tapEngineShow {
    if (![self tapEngineAllowed] || rise.mode != ERHAI_OSK_AUTO) return;
    pendingLeave = NO;
    ++leaveSeq;
    rise.up = YES;
    if (tapAuto) tapAuto.up = YES;
    [self settleAfter:0];
}

- (void)tapEngineHide {
    if (![self tapEngineAllowed] || rise.mode != ERHAI_OSK_AUTO || manualPinned || !rise.up) return;
    pendingLeave = NO;
    ++leaveSeq;
    rise.up = NO;
    if (tapAuto) tapAuto.up = NO;
    [self settleAfter:0];
}

- (void)appActivated:(NSNotification *)notification {
    if (!tapAuto || !tapAuto.listening) return;
    NSRunningApplication *application = notification.userInfo[NSWorkspaceApplicationKey];
    if (application && ![application isEqual:NSRunningApplication.currentApplication])
        [tapAuto activated:application];
}

- (BOOL)isTouchingKeyboardNow {
    for (KeyView *view in views) {
        if ([view hasActiveTouch]) return YES;
    }
    for (KeyboardBarView *bar in bars) {
        if ([bar hasActiveTouch]) return YES;
    }
    return NO;
}

- (void)hideKeyboard {
    manualPinned = NO;
    pendingLeave = NO;
    ++leaveSeq;
    rise.up = false;
    lastHideAt = CACurrentMediaTime();
    [self invalidateTap];
    if (tapAuto) {
        [tapAuto drop];
        tapAuto.up = NO;
    }
    [self settleAfter:0];
}

- (void)invalidateTap {
    lastTouchAt = 0;
    lastClickValid = NO;
    lastGestureDragged = NO;
    ++enterSeq;
    ++touchSeq;
    ++pointerSeq;
}

- (void)cancelInput:(NSNotification *)notification {
    (void)notification;
    pendingLeave = NO;
    ++leaveSeq;
    [self invalidateTap];
    if (tapAuto) [tapAuto drop];
    [self letGo];
}

- (NSScreen *)targetScreen {
    NSScreen *screen = nil;
    for (NSScreen *s in NSScreen.screens)
        if (CGDisplayIsBuiltin([s.deviceDescription[@"NSScreenNumber"] unsignedIntValue])) screen = s;
    return screen ?: (NSScreen.mainScreen ?: NSScreen.screens.firstObject);
}

- (BOOL)allowsDrag {
    return rise.mode != ERHAI_OSK_ALWAYS;
}

- (void)resetPosition {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    if (views[0].part != kTouchWhole) {
        hasCustomSplitPos = NO;
        splitOffsetY = 0.0;
        [defaults setBool:NO forKey:@"hasCustomSplitPos"];
        [defaults removeObjectForKey:@"splitOffsetY"];
    } else {
        hasCustomPos = NO;
        customOriginX = 0.0;
        customOriginY = 0.0;
        [defaults setBool:NO forKey:@"hasCustomPos"];
        [defaults removeObjectForKey:@"customOriginX"];
        [defaults removeObjectForKey:@"customOriginY"];
    }
    [self settleAfter:0];
}

- (void)dragPanel:(NSUInteger)panelIndex fromOrigin:(NSPoint)startOrigin byDelta:(NSPoint)delta {
    if (![self allowsDrag]) return;
    NSScreen *screen = [self targetScreen];
    if (!screen) return;
    const NSRect vis = screen.visibleFrame;
    const BOOL halves = (views[0].part != kTouchWhole);
    if (!halves && panelIndex == 0) {
        const NSSize sz = panels[0].frame.size;
        double x = startOrigin.x + delta.x;
        double y = startOrigin.y + delta.y;
        erhai_osk_clamp_origin(&x, &y, sz.width, sz.height,
                               vis.origin.x, vis.origin.y, NSMaxX(vis), NSMaxY(vis));
        [panels[0] setFrameOrigin:NSMakePoint(x, y)];
        hasCustomPos = YES;
        customOriginX = x;
        customOriginY = y;
    } else if (halves) {
        const NSSize sz0 = panels[0].frame.size;
        double x0 = panels[0].frame.origin.x;
        double y = startOrigin.y + delta.y;
        erhai_osk_clamp_origin(&x0, &y, sz0.width, sz0.height,
                               vis.origin.x, vis.origin.y, NSMaxX(vis), NSMaxY(vis));
        [panels[0] setFrameOrigin:NSMakePoint(panels[0].frame.origin.x, y)];
        [panels[1] setFrameOrigin:NSMakePoint(panels[1].frame.origin.x, y)];
        hasCustomSplitPos = YES;
        splitOffsetY = y;
    }
}

- (void)savePosition {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    if (views[0].part != kTouchWhole && hasCustomSplitPos) {
        [defaults setBool:YES forKey:@"hasCustomSplitPos"];
        [defaults setDouble:splitOffsetY forKey:@"splitOffsetY"];
    } else if (views[0].part == kTouchWhole && hasCustomPos) {
        [defaults setBool:YES forKey:@"hasCustomPos"];
        [defaults setDouble:customOriginX forKey:@"customOriginX"];
        [defaults setDouble:customOriginY forKey:@"customOriginY"];
    }
}

- (void)up:(unsigned)key tapped:(BOOL)tapped {
    const uint8_t before = state.now.modifiers;
    [self send:touch_up(&state, key, tapped)];
    [self redraw:key from:before];
}

- (void)letGo {
    for (KeyView *view in views) [view forgetFingers];
    for (KeyboardBarView *bar in bars) [bar cancelTracking];
    globeDown = NO;
    [self send:touch_release(&state)];
    [self relabel];
}

- (void)redraw:(unsigned)key from:(uint8_t)modifiers {
    if (modifiers != state.now.modifiers) {
        [self relabel];
        return;
    }
    for (KeyView *view in views) {
        const TouchRect r = touch_rect(key, view.part, (float)view.bounds.size.width, (float)view.bounds.size.height);
        [view setNeedsDisplayInRect:NSMakeRect(r.x, r.y, r.w, r.h)];
    }
}

- (void)relabel {
    const uint8_t down = state.now.modifiers;
    // Bits 1 and 5, 2 and 6: the left and right shift and option.
    legends = legendsWith((down & 0x22 ? shiftKey : 0) | (down & 0x44 ? optionKey : 0) | (capsLock ? alphaLock : 0));
    inputBadge = currentInputSourceBadge();
    for (KeyView *view in views) view.needsDisplay = YES;
    for (KeyboardBarView *bar in bars) {
        bar.inputBadge = inputBadge;
        bar.needsDisplay = YES;
    }
}

- (BOOL)isOn:(unsigned)key {
    return state.fingers[key] || state.now.modifiers & touch_modifier(key) ||
           (capsLock && kTouchKeys[key].usage == kTouchCapsLock) ||
           (globeDown && kTouchKeys[key].usage == kTouchGlobe);
}

- (NSString *)legend:(unsigned)key {
    return legends[key];
}

#pragma mark Coming and going

// AppKit looks for a new text field after an event of the application's queue, and what a finger does never passes through that:
// a web page, one view with many fields, would keep the focus change to itself until the next key. An event without a meaning, the
// one a script launches a running application with, makes AppKit look. A tap ends before the press gesture takes it for more than
// a click, most of them long before that.
- (BOOL)shouldRaiseForClient:(id<IMKTextInput>)client
             fromFocusChange:(BOOL)fromFocusChange
                  caretMoved:(BOOL)caretMoved {
    if ([self tapEngineActive]) return NO;
    const CFTimeInterval now = CACurrentMediaTime();
    const BOOL recentTouch = (lastTouchAt > 0.0) && ((now - lastTouchAt) <= kTapFocusWindow);
    const BOOL scrolledSinceTouch = (lastScrollAt > 0.0) && (lastScrollAt >= lastTouchAt - 0.05);
    if (!recentTouch || lastGestureDragged || scrolledSinceTouch || rise.pointer) return NO;

    ErhaiOskTapContext ctx = {};
    ctx.fromFocusChange = fromFocusChange;
    ctx.recentTouch = true;
    ctx.draggedOrScrolled = false;
    ctx.fallbackWindowOk = (now - lastTouchAt) <= kDirectTapFallbackWindow;
    ctx.caretMoved = caretMoved;
    if (client) {
        const NSRange sel = client.selectedRange;
        ctx.hasSelection = (sel.location != NSNotFound && sel.length > 0);
        ctx.clientEmpty = (client.length == 0);
        const NSRect liveCaret = queryClientCaretRect(client);
        if (!NSEqualRects(liveCaret, NSZeroRect)) caret = liveCaret;
    }

    const BOOL hasFreshTap = lastClickValid &&
                             (lastClickAt >= lastTouchAt - kClickTouchRaceTolerance) &&
                             ((now - lastClickAt) <= kTapFocusWindow);
    ctx.hasFreshTapPoint = hasFreshTap;

    AXUIElementRef focused = copyFocusedAxElement();
    ctx.focusedBlocks = (focused && elementBlocksOsk(focused));
    if (ctx.focusedBlocks) {
        CFRelease(focused);
        return NO;
    }
    ctx.focusedIsText = (focused && elementIsTextInput(focused));

    const pid_t frontPid = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
    ctx.tapInFrontApp = true;
    if (hasFreshTap) {
        const CGPoint qPt = appKitPointToQuartz(lastClickScreenPt);
        AXUIElementRef hit = copyAxElementAtQuartzPoint(qPt);
        if (hit) {
            pid_t hitPid = 0;
            AXUIElementGetPid(hit, &hitPid);
            if (hitPid > 0 && frontPid > 0 && hitPid != frontPid) ctx.tapInFrontApp = false;
            ctx.hitBlocks = elementBlocksOsk(hit);
            ctx.hitIsText = !ctx.hitBlocks && elementIsTextInput(hit);
            CFRelease(hit);
        }
        if (focused) {
            CGRect axRect = CGRectZero;
            if (copyElementFrame(focused, &axRect)) {
                NSScreen *scr = NSScreen.mainScreen ?: NSScreen.screens.firstObject;
                const CGFloat screenArea = scr ? (scr.frame.size.width * scr.frame.size.height) : 0.0;
                const BOOL discrete = elementIsDiscreteTextRole(focused) ||
                                      (ctx.focusedIsText && screenArea > 0.0 &&
                                       axRect.size.width * axRect.size.height < screenArea * 0.80);
                if (discrete) {
                    ctx.focusedIsDiscreteText = true;
                    ctx.tapInFocusedRect = CGRectContainsPoint(CGRectInset(axRect, -28.0, -28.0), qPt);
                }
            }
        }
        if (!NSEqualRects(caret, NSZeroRect)) {
            ctx.hasCaretRect = true;
            ctx.tapNearCaret = NSPointInRect(lastClickScreenPt, NSInsetRect(caret, -760.0, -140.0));
        }
        if (!ctx.hitIsText && !ctx.focusedIsDiscreteText && ctx.tapInFrontApp && frontPid > 0) {
            CGRect winRect = CGRectZero;
            if (copyFrontWindowFrame(frontPid, &winRect)) {
                if (!CGRectContainsPoint(CGRectInset(winRect, -8.0, -8.0), qPt)) {
                    ctx.tapInFrontApp = false;
                } else if (qPt.y < winRect.origin.y + kWindowChromeHeight) {
                    ctx.tapInWindowChrome = true;
                }
            }
        }
    }
    if (focused) CFRelease(focused);
    return erhai_osk_should_raise_for_tap(ctx) ? YES : NO;
}

- (void)scheduleDeferredHide {
    if (!rise.up || manualPinned || rise.mode != ERHAI_OSK_AUTO) {
        if (!rise.up) erhai_osk_focused(&rise, false, false);
        return;
    }
    pendingLeave = YES;
    const NSUInteger myLeave = ++leaveSeq;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kNextField * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        if (self->leaveSeq != myLeave || !self->pendingLeave ||
            self->manualPinned || self->rise.mode != ERHAI_OSK_AUTO) {
            return;
        }
        self->pendingLeave = NO;
        erhai_osk_focused(&self->rise, false, false);
        [self settleAfter:0];
    });
}

- (BOOL)shouldDismissForFreshTap {
    if (!lastClickValid) return NO;
    const NSPoint pt = lastClickScreenPt;
    if ([self isPointInVisiblePanels:pt]) return NO;

    ErhaiOskDismissContext ctx = {};
    ctx.isAutoMode = (rise.mode == ERHAI_OSK_AUTO);
    ctx.keyboardUp = rise.up;
    ctx.manualPinned = manualPinned;
    ctx.tapOnKeyboard = false;
    ctx.draggedOrScrolled = lastGestureDragged;
    ctx.tapInFrontApp = true;

    const pid_t frontPid = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
    const CGPoint qPt = appKitPointToQuartz(pt);
    AXUIElementRef hit = copyAxElementAtQuartzPoint(qPt);
    if (hit) {
        pid_t hitPid = 0;
        AXUIElementGetPid(hit, &hitPid);
        if (hitPid > 0 && frontPid > 0 && hitPid != frontPid) ctx.tapInFrontApp = false;
        ctx.hitBlocks = elementBlocksOsk(hit);
        ctx.hitIsText = !ctx.hitBlocks && elementIsTextInput(hit);
        CFRelease(hit);
    }
    AXUIElementRef focused = copyFocusedAxElement();
    if (focused) {
        const BOOL focusedIsText = elementIsTextInput(focused);
        CGRect axRect = CGRectZero;
        if (copyElementFrame(focused, &axRect)) {
            NSScreen *scr = NSScreen.mainScreen ?: NSScreen.screens.firstObject;
            const CGFloat screenArea = scr ? (scr.frame.size.width * scr.frame.size.height) : 0.0;
            const BOOL discrete = elementIsDiscreteTextRole(focused) ||
                                  (focusedIsText && screenArea > 0.0 &&
                                   axRect.size.width * axRect.size.height < screenArea * 0.80);
            if (discrete) {
                ctx.focusedIsDiscreteText = true;
                ctx.tapInFocusedRect = CGRectContainsPoint(CGRectInset(axRect, -28.0, -28.0), qPt);
            }
        }
        CFRelease(focused);
    }
    if (!ctx.hitIsText && !ctx.focusedIsDiscreteText && ctx.tapInFrontApp && frontPid > 0) {
        CGRect winRect = CGRectZero;
        if (copyFrontWindowFrame(frontPid, &winRect)) {
            if (!CGRectContainsPoint(CGRectInset(winRect, -8.0, -8.0), qPt)) {
                ctx.tapInFrontApp = false;
            } else if (qPt.y < winRect.origin.y + kWindowChromeHeight) {
                ctx.tapInWindowChrome = true;
            }
        }
    }
    return erhai_osk_should_dismiss_for_tap(ctx) ? YES : NO;
}

- (void)touchedElsewhere {
    if ([self tapEngineActive]) return;
    const CFTimeInterval myTouchAt = CACurrentMediaTime();
    if (lastHideAt > 0.0 && (myTouchAt - lastHideAt) < kHideReopenGuard) return;
    if ([self isTouchingKeyboardNow]) return;
    if (lastClickValid && (myTouchAt - lastClickAt) < 0.08 && [self isPointInVisiblePanels:lastClickScreenPt]) return;

    ++pointerSeq;
    lastTouchAt = myTouchAt;
    lastGestureDragged = NO;
    const NSUInteger myTouchSeq = ++touchSeq;
    erhai_osk_pressed(&rise, false);
    if (rise.up != shown) [self settleAfter:0];
    if (rise.mode != ERHAI_OSK_AUTO) return;
    if (rise.up) {
        if (!manualPinned) {
            const NSUInteger enterAtTouch = enterSeq;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kDismissTapDelay * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{
                if (self->touchSeq != myTouchSeq || self->enterSeq != enterAtTouch ||
                    !self->rise.up || self->manualPinned || self->lastGestureDragged ||
                    (self->lastScrollAt > 0.0 && self->lastScrollAt >= myTouchAt - 0.05) ||
                    [self isTouchingKeyboardNow]) {
                    return;
                }
                if (self->lastClickValid &&
                    self->lastClickAt >= myTouchAt - kClickTouchRaceTolerance &&
                    (CACurrentMediaTime() - self->lastClickAt) <= kTapFocusWindow &&
                    [self shouldDismissForFreshTap]) {
                    [self hideKeyboard];
                }
            });
        }
        return;
    }

    // A delayed focus probe must never follow a switch to another app.
    NSRunningApplication *target = NSWorkspace.sharedWorkspace.frontmostApplication;
    if (target.processIdentifier <= 0) return;
    IMKInputController *controller = focus;
    const BOOL asks = controller && !rise.up && rise.text;
    const NSRange before = asks ? controller.client.selectedRange : NSMakeRange(NSNotFound, 0);
    for (NSNumber *after in @[@0.09, @0.24, @(NSEvent.doubleClickInterval + 0.08)]) {
        ++looks;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(after.doubleValue * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            --self->looks;
            if (self->touchSeq != myTouchSeq || self->lastGestureDragged || self->rise.up || self->rise.pointer ||
                self->rise.mode != ERHAI_OSK_AUTO || target.terminated ||
                (self->lastScrollAt > 0.0 && self->lastScrollAt >= myTouchAt - 0.05)) {
                return;
            }
            const pid_t front = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
            if (front != target.processIdentifier) return;
            NSAppleEventDescriptor *nothing = [NSAppleEventDescriptor
                appleEventWithEventClass:kASAppleScriptSuite eventID:kASLaunchEvent
                        targetDescriptor:[NSAppleEventDescriptor descriptorWithProcessIdentifier:front]
                                returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
            [nothing sendEventWithOptions:NSAppleEventSendNoReply | NSAppleEventSendNeverInteract timeout:0 error:nil];
            if (!asks || self->rise.up || self->rise.pointer || self->focus != controller) return;
            const NSRange nowRange = controller.client.selectedRange;
            const BOOL moved = !NSEqualRanges(nowRange, before);
            if (![self shouldRaiseForClient:controller.client fromFocusChange:NO caretMoved:moved]) return;
            self->rise.up = true;
            [self settleAfter:0];
        });
    }
}

- (void)enter:(id)controller client:(id<IMKTextInput>)client {
    focus = controller;
    const NSUInteger seq = ++enterSeq;
    if ([self tapEngineActive]) {
        // The tap engine owns AUTO visibility. Keep the caret for a later fallback, but do not run the IMK show/hide rules.
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self->focus != controller || self->enterSeq != seq) return;
            self->caret = queryClientCaretRect(client);
        });
        return;
    }
    // The client is still busy with the focus change it reports.
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self->focus != controller || self->enterSeq != seq) return;
        self->caret = queryClientCaretRect(client);
        // Without a field in the focus the length is INT_MAX. The Finder's icons take text too, to select a file by its name.
        const BOOL isText = client.length != INT_MAX &&
                            ![client.validAttributesForMarkedText containsObject:@"__NSUsesFloatingInputWindow"];
        if (!isText) {
            if (self->rise.up && !self->manualPinned && self->rise.mode == ERHAI_OSK_AUTO) {
                [self scheduleDeferredHide];
            } else {
                erhai_osk_focused(&self->rise, false, false);
                if (!self->manualPinned) [self settleAfter:0];
            }
            return;
        }
        self->pendingLeave = NO;
        ++self->leaveSeq;
        if (self->rise.up) {
            erhai_osk_focused(&self->rise, true, false);
            [self settleAfter:0];
            return;
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kRiseDebounce * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            if (self->enterSeq != seq || self->focus != controller) return;
            const BOOL userTap = [self shouldRaiseForClient:client fromFocusChange:YES caretMoved:NO];
            erhai_osk_focused(&self->rise, true, userTap);
            if (self->rise.up) [self settleAfter:0];
        });
    });
}

- (void)leave:(id)controller {
    // The next client may enter before this one leaves.
    if (focus != controller) return;
    ++enterSeq;
    focus = nil;
    caret = NSZeroRect;
    if ([self tapEngineActive]) return;
    if (rise.up && !manualPinned && rise.mode == ERHAI_OSK_AUTO) {
        [self scheduleDeferredHide];
    } else {
        erhai_osk_focused(&rise, false, false);
        if (!manualPinned) [self settleAfter:0];
    }
}

- (void)toggle {
    if (rise.up) {
        [self hideKeyboard];
        return;
    }
    pendingLeave = NO;
    ++leaveSeq;
    ++enterSeq;
    ++touchSeq;
    ++pointerSeq;
    manualPinned = (rise.mode != ERHAI_OSK_ALWAYS);
    rise.pointer = false;
    rise.up = true;
    if (tapAuto) [tapAuto drop];
    [self settleAfter:0];
}

- (void)readMode {
    uint64_t asked = 0;
    notify_get_state(modeToken, &asked);
    if (rise.mode != (asked & ERHAI_OSK_MODE_BITS)) [self invalidateTap];
    manualPinned = NO;
    pendingLeave = NO;
    ++leaveSeq;
    erhai_osk_set_mode(&rise, (enum ErhaiOskMode)(asked & ERHAI_OSK_MODE_BITS));
    if (tapAuto) {
        [tapAuto drop];
        if (rise.mode == ERHAI_OSK_AUTO && [self tapEngineAllowed]) {
            NSScreen *screen = [self targetScreen];
            if (screen) [tapAuto place:screen.frame];
            [tapAuto listen:YES];
        } else {
            [tapAuto listen:NO];
        }
    }
    [self letGo];
    [self settleAfter:0];
    // The slide up, and the lock screen's own coming.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self tellSeen]; });
}

// To opd2513-osk, which takes the system's keyboard for one that does not show: the window list is in order from the front.
- (void)tellSeen {
    uint64_t asked = 0;
    notify_get_state(modeToken, &asked);
    if (rise.mode != ERHAI_OSK_ALWAYS || rise.mode != (asked & ERHAI_OSK_MODE_BITS)) return;
    for (NSDictionary *window in CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID))) {
        if ([window[(__bridge id)kCGWindowOwnerName] isEqual:@"loginwindow"]) return;
        if ([window[(__bridge id)kCGWindowNumber] integerValue] != panels[0].windowNumber) continue;
        notify_set_state(seenToken, asked);
        notify_post([NSString stringWithFormat:@ERHAI_OSK_SEEN_FORMAT, getuid()].UTF8String);
        return;
    }
}

- (void)screenChanged {
    [self invalidateTap];
    if (tapAuto) {
        NSScreen *screen = [self targetScreen];
        if (screen) [tapAuto place:screen.frame];
    }
    [self letGo];
    [self settleAfter:0];
}

- (void)settleAfter:(NSTimeInterval)delay {
    NSScreen *screen = [self targetScreen];
    const BOOL raise = screen && rise.up;
    if (tapAuto) tapAuto.up = raise;
    if (raise) {
        const NSRect vis = screen.visibleFrame;
        const NSRect full = screen.frame;
        const CGFloat across = full.size.width, tall = full.size.height;
        const BOOL halves = split && across > tall;
        const float factor = erhai_osk_scale_factor(scaleIndex);
        // Only place at top on Lock Screen (ERHAI_OSK_ALWAYS) so the bottom-center password box stays visible.
        // On desktop, always default to bottom placement (fixes DeepSeek Harness bottom input teleporting to top).
        atTop = (rise.mode == ERHAI_OSK_ALWAYS);

        CGFloat keyH = 0.0, w0 = 0.0, w1 = 0.0;
        if (halves) {
            const CGFloat scaledBase = tall * factor;
            keyH = touch_height((float)scaledBase, (float)tall);
            if (keyH < kMinKeyHeight) keyH = kMinKeyHeight;
            const CGFloat maxHalfW = across * 0.48;
            w0 = scaledBase * kTouchPartQuarters[kTouchLeftHalf] / kTouchRowQuarters;
            w1 = scaledBase * kTouchPartQuarters[kTouchRightHalf] / kTouchRowQuarters;
            if (w0 > maxHalfW) w0 = maxHalfW;
            if (w1 > maxHalfW) w1 = maxHalfW;
        } else {
            w0 = across * factor;
            if (w0 < kMinWholeWidth) w0 = kMinWholeWidth;
            if (w0 > across) w0 = across;
            keyH = touch_height((float)w0, (float)tall);
            if (keyH < kMinKeyHeight) keyH = kMinKeyHeight;
            w1 = w0;
        }
        const CGFloat totalH = keyH + kBarHeight;

        double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
        if (atTop) {
            y0 = y1 = NSMaxY(vis) - totalH;
            x0 = halves ? vis.origin.x : (vis.origin.x + (vis.size.width - w0) * 0.5);
            x1 = NSMaxX(full) - w1;
        } else if (halves) {
            x0 = full.origin.x;
            x1 = NSMaxX(full) - w1;
            y0 = y1 = hasCustomSplitPos ? splitOffsetY : (vis.origin.y + 6.0);
            erhai_osk_clamp_origin(&x0, &y0, w0, totalH, vis.origin.x, vis.origin.y, NSMaxX(vis), NSMaxY(vis));
            y1 = y0;
        } else {
            if (hasCustomPos) {
                x0 = customOriginX;
                y0 = customOriginY;
            } else {
                x0 = vis.origin.x + (vis.size.width - w0) * 0.5;
                y0 = vis.origin.y + 6.0;
            }
            erhai_osk_clamp_origin(&x0, &y0, w0, totalH, vis.origin.x, vis.origin.y, NSMaxX(vis), NSMaxY(vis));
            x1 = NSMaxX(full) - w1;
            y1 = y0;
        }

        views[0].part = halves ? kTouchLeftHalf : kTouchWhole;
        views[1].part = kTouchRightHalf;
        bars[0].halves = halves;
        bars[1].halves = halves;
        bars[0].scaleIndex = scaleIndex;
        bars[1].scaleIndex = scaleIndex;
        bars[0].inputBadge = inputBadge;
        bars[1].inputBadge = inputBadge;

        for (NSUInteger i = 0; i < (halves ? 2u : 1u); ++i) {
            const CGFloat w = i ? w1 : w0;
            const NSRect frame = NSMakeRect(i ? x1 : x0, i ? y1 : y0, w, totalH);
            const NSRect keys = NSMakeRect(0, 0, w, keyH);
            const NSRect bar = NSMakeRect(0, keyH, w, kBarHeight);
            if (!NSEqualRects(panels[i].frame, frame)) [panels[i] setFrame:frame display:NO];
            if (!NSEqualRects(views[i].frame, keys)) views[i].frame = keys;
            if (!NSEqualRects(bars[i].frame, bar)) bars[i].frame = bar;
            views[i].needsDisplay = YES;
            bars[i].needsDisplay = YES;
        }
        if (!halves && panels[1].isVisible) {
            [panels[1].contentView.layer removeAnimationForKey:@"slide"];
            [panels[1] orderOut:nil];
        } else if (shown && halves && !panels[1].isVisible) {
            [panels[1] orderFrontRegardless];
        }
    }
    if (raise == shown) return;
    shown = raise;
    const NSUInteger myAnim = ++animSeq;
    const BOOL halves = (views[0].part == kTouchLeftHalf);

    for (NSUInteger i = 0; i < panels.count; ++i) {
        NSPanel *panel = panels[i];
        CALayer *layer = panel.contentView.layer;
        if (i == 1 && !halves) {
            [layer removeAnimationForKey:@"slide"];
            if (panel.isVisible) [panel orderOut:nil];
            continue;
        }
        if (!shown && !panel.isVisible) {
            [layer removeAnimationForKey:@"slide"];
            continue;
        }
        const CGFloat height = panel.contentView.frame.size.height;
        const CGFloat below = layer.superlayer.contentsAreFlipped ? height : -height;
        const CGFloat away = atTop ? -below : below;
        CABasicAnimation *slide = [CABasicAnimation animationWithKeyPath:@"transform.translation.y"];
        slide.fromValue = [layer animationForKey:@"slide"] ? [layer.presentationLayer valueForKeyPath:slide.keyPath] : @(shown ? away : 0);
        slide.toValue = @(shown ? 0 : away);
        slide.duration = NSAnimationContext.currentContext.duration;
        slide.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
        slide.beginTime = [layer convertTime:CACurrentMediaTime() fromLayer:nil] + delay;
        slide.fillMode = kCAFillModeBoth;
        slide.removedOnCompletion = shown;
        // Only the primary panel finishes a hide, even with a split keyboard.
        if (i == 0 && !shown) slide.delegate = self;
        [slide setValue:@(myAnim) forKey:@"seq"];
        [layer addAnimation:slide forKey:@"slide"];
        // Before the slide is there, the window would show the keyboard already up.
        if (shown) [panel orderFrontRegardless];
    }
}

- (void)animationDidStop:(CAAnimation *)slide finished:(BOOL)finished {
    // Only the slide down stays when it is over.
    if (!finished || slide.removedOnCompletion || shown) return;
    NSNumber *seqObj = [slide valueForKey:@"seq"];
    if (seqObj && seqObj.unsignedIntegerValue != animSeq) return;
    for (NSPanel *panel in panels) {
        if (panel.isVisible) [panel orderOut:nil];
        [panel.contentView.layer removeAnimationForKey:@"slide"];
    }
    [self letGo];
}
@end

// Where the running keyboard has its keys, in points from the top left corner of the main display, for a test to touch them. The
// halves are two windows.
static int printLayout(void) {
    CGDirectDisplayID displays[8];
    uint32_t count = 0;
    CGGetActiveDisplayList(8, displays, &count);
    BOOL foundDisplay = NO;
    for (uint32_t i = 0; i < count; ++i) {
        if (!CGDisplayIsBuiltin(displays[i])) continue;
        const CGRect r = CGDisplayBounds(displays[i]);
        printf("display %g %g %g %g rotation %g\n", r.origin.x, r.origin.y, r.size.width, r.size.height,
               CGDisplayRotation(displays[i]));
        foundDisplay = YES;
    }
    if (!foundDisplay) {
        const CGDirectDisplayID mainId = CGMainDisplayID();
        const CGRect r = CGDisplayBounds(mainId);
        printf("display %g %g %g %g rotation %g\n", r.origin.x, r.origin.y, r.size.width, r.size.height,
               CGDisplayRotation(mainId));
    }
    NSArray *plain = legendsWith(0), *shifted = legendsWith(shiftKey);
    unsigned found = 0;
    CGRect at[2] = {CGRectZero, CGRectZero};
    for (NSDictionary *window in CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID))) {
        const pid_t owner = [window[(__bridge id)kCGWindowOwnerPID] intValue];
        if (found < 2 && [window[(__bridge id)kCGWindowLayer] intValue] == kCGAssistiveTechHighWindowLevel &&
            [[NSRunningApplication runningApplicationWithProcessIdentifier:owner].bundleIdentifier isEqual:@TOUCH_KEYBOARD_ID])
            CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)window[(__bridge id)kCGWindowBounds], &at[found++]);
    }
    for (unsigned i = 0; i < found; ++i) {
        const TouchPart part = found == 1 ? kTouchWhole : at[i].origin.x < at[1 - i].origin.x ? kTouchLeftHalf : kTouchRightHalf;
        printf("keyboard %g %g %g %g\n", at[i].origin.x, at[i].origin.y, at[i].size.width, at[i].size.height);
        const CGFloat keyH = at[i].size.height > kBarHeight ? (at[i].size.height - kBarHeight) : at[i].size.height;
        const CGFloat keyTop = at[i].origin.y + (at[i].size.height > kBarHeight ? kBarHeight : 0.0);
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            const TouchRect r = touch_rect(key, part, (float)at[i].size.width, (float)keyH);
            if (!r.w) continue;
            printf("key %#x %.1f %.1f %s %s\n", kTouchKeys[key].usage, at[i].origin.x + r.x + r.w / 2, keyTop + r.y + r.h / 2,
                   [plain[key] UTF8String], [shifted[key] UTF8String]);
        }
    }
    if (found) return 0;
    puts("keyboard hidden");
    return 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--layout")) return printLayout();
        // launchd starts it, and the text input system may have before: the second waits here, to take over when the first ends.
        NSString *lock = [NSTemporaryDirectory() stringByAppendingPathComponent:@TOUCH_KEYBOARD_ID];
        open(lock.fileSystemRepresentation, O_CREAT | O_EXLOCK | O_CLOEXEC, 0600);
        [NSApplication sharedApplication];
        keyboard = [Keyboard new];
        [NSApp run];
    }
}
