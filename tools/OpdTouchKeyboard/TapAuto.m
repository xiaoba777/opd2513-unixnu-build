// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from bobsixsixsix-boop/legion-y700-macos userland/keyboard/KbAuto.m (2026-12-30).
// The facts for TapAutoRules.h: the fingers outside the panel, the window under them, the text focus and the field query.
//
// OPD2513: the fingers come from NativeHidInput's Report 3. AppKit makes the mouse of a touch inside the program that is touched
// (__NSPostClickFromRecognizer puts it into that program's own queue), so an event monitor sees nothing of it. The console user may read
// this device: a touch screen does not have RequiresTCCAuthorization, which IOHIDDevice::start gives to keyboards and mice. It is
// only listened to, never seized, and not even that while a real keyboard is attached.
//
//   defaults write org.unixnu.inputmethod.touchkeyboard AutoShow -bool false                   only the menu bar icon brings it up
//   defaults write org.unixnu.inputmethod.touchkeyboard AutoLog -int 1                         a log line for each tap; 2: also asks the field helper
//                                                                                              where the rules would not
//   defaults write org.unixnu.inputmethod.touchkeyboard AutoKinds -dict-add BUNDLE KIND        native, page, editor, chat or off
// All three are read at each tap. A line has the time, the application, the answers and the decision; never text or a place.
#import "TapAuto.h"
#import <Carbon/Carbon.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/QuartzCore.h>
#include <IOKit/hid/IOHIDManager.h>
#include <dlfcn.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include "TapAutoRules.h"

// ---- the small surface the Y700 keyboard's Kb.h supplied

enum { KbStageField = 0 };

static double KbNow(void)
{
	return CACurrentMediaTime() * 1000.0;
}

static void KbLog(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
static void KbLog(NSString *format, ...)
{
	va_list args;

	va_start(args, format);
	NSString *message = [[NSString alloc] initWithFormat:format arguments:args];
	va_end(args);
	NSLog(@"[osk-tap] %@", message);
}

static void KbTime(int stage, double ms) { (void)stage; (void)ms; }
static void KbPointerAgain(void) {}

static id axValue(AXUIElementRef element, NSString *name)
{
	CFTypeRef value = NULL;

	return AXUIElementCopyAttributeValue(element, (__bridge CFStringRef)name, &value) ? nil : CFBridgingRelease(value);
}

// The field under the finger, through the accessibility API. The keyboard has the accessibility entitlement itself, so
// this is the work the Y700 keyboard gave its separate helper.
static void KbKeysAt(double x, double y, void (^answer)(bool field, bool secure, int pid))
{
	static dispatch_queue_t queue;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		queue = dispatch_queue_create("org.unixnu.osk.auto.at", DISPATCH_QUEUE_SERIAL_WITH_AUTORELEASE_POOL);
	});
	dispatch_async(queue, ^{
		AXUIElementRef system = AXUIElementCreateSystemWide();
		AXUIElementRef hit = NULL;
		bool editable = false, secure = false;
		pid_t pid = 0;

		if (system && !AXUIElementCopyElementAtPosition(system, (float)x, (float)y, &hit) && hit) {
			id element = CFBridgingRelease(hit);
			AXUIElementRef field = (__bridge AXUIElementRef)element;
			id ancestor = axValue(field, @"AXEditableAncestor");
			if (ancestor)
				field = (__bridge AXUIElementRef)ancestor;
			AXUIElementGetPid((__bridge AXUIElementRef)element, &pid);
			editable = [@[ @"AXTextField", @"AXTextArea", @"AXComboBox" ] containsObject:axValue(field, @"AXRole") ?: @""];
			secure = [axValue(field, @"AXSubrole") isEqual:@"AXSecureTextField"];
			hit = NULL;
		}
		if (hit)
			CFRelease(hit);
		if (system)
			CFRelease(system);
		dispatch_async(dispatch_get_main_queue(), ^{ answer(editable, secure, pid); });
	});
}

// ---------------------------------------- windows ----------------------------------------
// Numbers, owners, levels and frames of all windows, from SkyLight. CGWindowListCopyWindowInfo has them too, but asks for the right to
// record the screen on its way (_SLWindowListCopyWindowInfo, SLSTCCService::requestAccess).

struct window { uint32_t number; pid_t pid; int level; CGRect frame; };

static struct {
	int (*connection)(void);
	CFTypeRef (*query)(int, CFArrayRef, uint64_t);	// the last: 1 the titles too, which take the screen recording right; 0 none of the extras
	CFTypeRef (*windows)(CFTypeRef);
	bool (*advance)(CFTypeRef);
	uint32_t (*number)(CFTypeRef);
	pid_t (*pid)(CFTypeRef);
	int (*level)(CFTypeRef);
	CGRect (*frame)(CFTypeRef);
} gSky;

static bool sky(void)
{
	static dispatch_once_t once;
	static bool all;

	dispatch_once(&once, ^{
		void *lib = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
		const struct { void *to; const char *name; } names[] = {
			{ &gSky.connection, "SLSMainConnectionID" }, { &gSky.query, "SLSWindowQueryWindows" },
			{ &gSky.windows, "SLSWindowQueryResultCopyWindows" }, { &gSky.advance, "SLSWindowIteratorAdvance" },
			{ &gSky.number, "SLSWindowIteratorGetWindowID" }, { &gSky.pid, "SLSWindowIteratorGetPID" },
			{ &gSky.level, "SLSWindowIteratorGetLevel" }, { &gSky.frame, "SLSWindowIteratorGetBounds" },
		};
		all = lib;
		for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			void *f = lib ? dlsym(lib, names[i].name) : NULL;
			memcpy(names[i].to, &f, sizeof(f));
			if (!f) {
				KbLog(@"by itself: SkyLight has no %s", names[i].name);
				all = false;
			}
		}
	});
	return all;
}

static void look(NSArray<NSNumber *> *numbers, void (NS_NOESCAPE ^each)(const struct window *))
{
	if (!numbers.count || !sky())
		return;
	id query = CFBridgingRelease(gSky.query(gSky.connection(), (__bridge CFArrayRef)numbers, 0));
	id all = query ? CFBridgingRelease(gSky.windows((__bridge CFTypeRef)query)) : nil;
	CFTypeRef at = (__bridge CFTypeRef)all;

	while (at && gSky.advance(at)) {
		const struct window w = { gSky.number(at), gSky.pid(at), gSky.level(at), gSky.frame(at) };
		each(&w);
	}
}

// Secure input, by the program in front. One that forgot to turn it off, or keeps it on in the background, would else count as a field for ever.
static bool secure_input(void)
{
	if (!IsSecureEventInputEnabled())
		return false;
	NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
	const pid_t by = [session[@"kCGSSessionSecureInputPID"] intValue];
	return !by || by == NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
}

static NSArray<NSNumber *> *numbers_of(CGWindowListOption which)
{
	NSArray *raw = CFBridgingRelease(CGWindowListCreate(which, kCGNullWindowID));
	NSMutableArray<NSNumber *> *numbers = [NSMutableArray new];

	// The array holds the numbers themselves, no objects.
	for (CFIndex i = 0, n = raw ? CFArrayGetCount((__bridge CFArrayRef)raw) : 0; i < n; i++)
		[numbers addObject:@((uint32_t)(uintptr_t)CFArrayGetValueAtIndex((__bridge CFArrayRef)raw, i))];
	return numbers;
}

// Is another window of the same program before this one? Then a tap on it brings it to the front, and its field may only have the focus back.
// One that lies over the place of the tap and was not hit lets fingers through: an overlay, no rival.
static bool behind(const struct window *tapped, CGPoint at_tap)
{
	NSArray<NSNumber *> *front = numbers_of(kCGWindowListOptionOnScreenOnly);	// from front to back
	const NSUInteger at = [front indexOfObject:@(tapped->number)];
	__block bool is = false;

	if (at == NSNotFound)
		return false;
	look([front subarrayWithRange:NSMakeRange(0, at)], ^(const struct window *w) {
		is = is || (w->pid == tapped->pid && w->level == tapped->level && !CGRectContainsPoint(w->frame, at_tap) &&
			    ka_rival(CGRectGetWidth(w->frame), CGRectGetHeight(w->frame), CGRectGetWidth(tapped->frame), CGRectGetHeight(tapped->frame)));
	});
	return is;
}

// The first ordinary window of a program from the front, 0: none.
static uint32_t first_of(pid_t pid)
{
	__block uint32_t first = 0;
	NSArray<NSNumber *> *front = numbers_of(kCGWindowListOptionOnScreenOnly);
	__block NSUInteger at = NSNotFound;

	look(front, ^(const struct window *w) {
		const NSUInteger i = w->pid == pid && !w->level ? [front indexOfObject:@(w->number)] : NSNotFound;
		if (i < at)
			at = i, first = w->number;
	});
	return first;
}

// The windows of CursorUIViewService, on the screen or not: KbAutoRules.h, "The text focus".
static struct ka_focus focus_in(CGWindowListOption which)
{
	static NSMutableDictionary<NSNumber *, NSNumber *> *services;		// process: is it one
	NSMutableDictionary *seen = [NSMutableDictionary new];
	__block struct ka_focus f = { .secure = secure_input() };

	look(numbers_of(which), ^(const struct window *w) {
		NSNumber *pid = @(w->pid), *is = seen[pid] ?: services[pid];
		if (!is) {
			char name[64] = "";
			proc_name(w->pid, name, sizeof(name));
			is = @(!strcmp(name, "CursorUIViewService"));
		}
		seen[pid] = is;
		if (is.boolValue && f.n < KA_WINDOWS)
			f.window[f.n++] = w->number;
	});
	services = seen;			// a process that ended is forgotten, its number may come again
	return f;
}

static struct ka_focus focus(void) { return focus_in(kCGWindowListOptionAll); }

// ---------------------------------------- applications ----------------------------------------

@interface KbKnown : NSObject {
@public
	struct ka_app app;
	NSString *name;
	int own;		// what kind_of says, -1: not asked yet
}
@end
@implementation KbKnown
@end

// By what it is made of; by name where that does not tell. The names are of the programs' own makers.
static enum ka_kind kind_of(NSString *name, NSURL *bundle)
{
	static NSDictionary<NSString *, NSNumber *> *names;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		names = @{
			@"com.tencent.xinWeChat": @(KA_CHAT), @"com.tencent.qq": @(KA_CHAT), @"com.tencent.WeWorkMac": @(KA_CHAT),
			@"ru.keepcoder.Telegram": @(KA_CHAT), @"org.telegram.desktop": @(KA_CHAT), @"com.tdesktop.Telegram": @(KA_CHAT),
			@"net.whatsapp.WhatsApp": @(KA_CHAT),
			@"com.anthropic.claudefordesktop": @(KA_EDITOR), @"com.openai.chat": @(KA_EDITOR), @"com.openai.codex": @(KA_EDITOR),
			@"com.apple.Safari": @(KA_PAGE), @"com.apple.SafariTechnologyPreview": @(KA_PAGE), @"com.apple.mail": @(KA_PAGE),
			@"com.google.Chrome": @(KA_PAGE), @"com.microsoft.edgemac": @(KA_PAGE), @"org.chromium.Chromium": @(KA_PAGE),
			@"com.brave.Browser": @(KA_PAGE), @"com.vivaldi.Vivaldi": @(KA_PAGE), @"company.thebrowser.Browser": @(KA_PAGE),
			@"com.operasoftware.Opera": @(KA_PAGE), @"org.mozilla.firefox": @(KA_PAGE),
		};
	});
	if (names[name])
		return (enum ka_kind)names[name].intValue;
	if ([name hasPrefix:@"com.google.Chrome."])		// its beta, and the pages it made into applications
		return KA_PAGE;
	for (NSString *part in @[ @"Electron Framework", @"Chromium Embedded Framework", @"QtGui", @"FlutterMacOS" ])
		if ([[bundle URLByAppendingPathComponent:[NSString stringWithFormat:@"Contents/Frameworks/%@.framework", part]] checkResourceIsReachableAndReturnError:NULL])
			return KA_PAGE;
	return KA_NATIVE;
}

static KbKnown *known(NSRunningApplication *a)
{
	static NSMutableDictionary<NSString *, KbKnown *> *all;
	NSString *name = a.bundleIdentifier ?: a.executableURL.lastPathComponent ?: @"?";
	KbKnown *k = all[name];

	if (!k) {
		k = [KbKnown new];
		k->name = name;
		k->own = -1;
		// What was learned lasts: else the first tap in each application after a login would be one too little.
		const NSInteger bits = [[NSUserDefaults.standardUserDefaults dictionaryForKey:@"AutoLearned"][name] integerValue];
		k->app.works = bits & 1, k->app.leaves = bits & 2, k->app.answers = bits & 4;
		all = all ?: [NSMutableDictionary new];
		all[name] = k;
	}
	NSString *said = [[NSUserDefaults.standardUserDefaults dictionaryForKey:@"AutoKinds"][name] description];
	const NSUInteger kind = said ? [@[ @"native", @"page", @"editor", @"chat", @"off" ] indexOfObject:said] : NSNotFound;
	if (kind == NSNotFound && k->own < 0)
		k->own = kind_of(name, a.bundleURL);		// it looks for files: once, not at every finger
	k->app.kind = kind == NSNotFound ? (enum ka_kind)k->own : (enum ka_kind)kind;
	return k;
}

static void learn(KbKnown *k, bool works, bool leaves, bool answers)
{
	struct ka_app *a = &k->app;

	if (a->works >= works && a->leaves >= leaves && a->answers >= answers)
		return;
	a->works |= works, a->leaves |= leaves, a->answers |= answers;
	NSMutableDictionary *all = [[NSUserDefaults.standardUserDefaults dictionaryForKey:@"AutoLearned"] mutableCopy] ?: [NSMutableDictionary new];
	all[k->name] = @(a->works | a->leaves << 1 | a->answers << 2);
	[NSUserDefaults.standardUserDefaults setObject:all forKey:@"AutoLearned"];
}

// ---------------------------------------- the taps ----------------------------------------

// Reports come on the queue; what follows from them is done on main.
static dispatch_queue_t gQueue;
static struct ka_fingers gFingers;		// queue
static double gWide, gHigh, gTick;		// queue
static void (^gTouched)(enum ka_touch, double x, double y, double ms);

static void report(void *context, IOReturn result, void *device, IOHIDReportType type, uint32_t number, uint8_t *bytes, CFIndex length, uint64_t stamp)
{
	static bool first;
	(void)context, (void)device, (void)type;
	if (!first) {
		first = true;
		KbLog(@"by itself: first HID report id=%u length=%ld head=%02x", number, (long)length, length > 0 ? bytes[0] : 0);
	}
	const double ms = stamp * gTick;
	const enum ka_touch what = result || !bytes || length <= 0 ? KA_NOTHING : ka_report(&gFingers, bytes, (size_t)length, ms, gWide, gHigh);
	const double x = gFingers.x, y = gFingers.y;

	if (what != KA_NOTHING)
		dispatch_async(dispatch_get_main_queue(), ^{ gTouched(what, x, y, ms); });
}

// One touch of another program's window, from the press to the decision.
@interface KbTap : NSObject {
@public
	struct ka_tap facts;
	struct window window;
	KbKnown *app;
	uint32_t stands;		// the window that has to be there still: the one tapped, or for a menu the one it was opened over
	pid_t front;			// the program in front at the press
	double x, y, lift;		// points from the top left; ms, the report's
	int waiting;			// questions the helper has not answered
	NSMutableString *line;		// AutoLog
	int focused;			// the line's last word on the focus: how many windows, whether a new one
	bool came;
}
@end
@implementation KbTap
- (void)note:(NSString *)format, ...
{
	va_list a;

	if (!line)
		return;
	va_start(a, format);
	[line appendString:[[NSString alloc] initWithFormat:format arguments:a]];
	va_end(a);
}
@end

@implementation KbAuto {
	IOHIDManagerRef _touch;
	BOOL _opened;
	NSRect _screen;
	int _rotation;
	KbTap *_press, *_open;		// under the finger; lifted and not decided
	double _finger;			// ms: the last touch of a program's window
	struct window _field;		// the one tapped last; number 0: any of the process
	double _x, _y;			// the tap's place in it: it may be moved
	bool _found;			// by the helper
	pid_t _host;			// in front of a field whose program does not come to the front (a save panel, Spotlight); 0: none
	pid_t _came;			// the program that came to the front last, and when
	double _cameAt;
	uint32_t _rolled;		// the window of the last drag, and when that ended
	double _rolledAt;
	bool _drifted;			// a drag in the field's window: the field may have scrolled away
}

- (instancetype)init
{
	mach_timebase_info_data_t t;

	self = [super init];
	mach_timebase_info(&t);
	gTick = t.numer / (double)t.denom / 1e6;
	gQueue = dispatch_queue_create("org.baldur.keyboard.touch",
				       dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL_WITH_AUTORELEASE_POOL, QOS_CLASS_USER_INTERACTIVE, 0));
	[NSUserDefaults.standardUserDefaults registerDefaults:@{ @"AutoShow": @YES }];
	return self;
}

- (void)place:(NSRect)screen
{
	const int rotation = (int)lround(CGDisplayRotation(CGMainDisplayID()));

	if (rotation != _rotation || !NSEqualRects(screen, _screen))
		[self drop];			// a place on the screen that was
	_screen = screen;
	_rotation = rotation;
	const bool turned = _rotation % 180 != 0;
	const double w = turned ? NSHeight(screen) : NSWidth(screen), h = turned ? NSWidth(screen) : NSHeight(screen);
	dispatch_async(gQueue, ^{ gWide = w, gHigh = h; });
}

- (BOOL)listening { return _touch && _opened; }

- (void)drop { _press = _open = nil; }

- (void)setAway:(BOOL)away
{
	_away = away;
	[self drop];
}

- (void)listen:(BOOL)on
{
	if (on == (_touch != NULL))
		return;
	[self drop];
	if (!on) {
		IOHIDManagerCancel(_touch);
		_touch = NULL;
		return;
	}
	__weak KbAuto *weak = self;
	gTouched = ^(enum ka_touch what, double x, double y, double ms) { [weak touched:what x:x y:y at:ms]; };
	dispatch_async(gQueue, ^{ gFingers = (struct ka_fingers){}; });
	IOHIDManagerRef m = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
	// OPD2513 with touch-split=1 touch-hid=1: NativeHidInput's separate digitizer (PrimaryUsagePage 0x0d, usage 4) carries
	// Report 3. The combined "Offline HID input probe" has no touch collection in this configuration.
	IOHIDManagerSetDeviceMatching(m, (__bridge CFDictionaryRef)@{ @kIOHIDProductKey: @"Offline touch digitizer" });
	IOHIDManagerRegisterInputReportWithTimeStampCallback(m, report, NULL);
	IOHIDManagerSetDispatchQueue(m, gQueue);
	IOHIDManagerSetCancelHandler(m, ^{ CFRelease(m); });	// all handlers before Activate: after it IOKit aborts
	const IOReturn e = IOHIDManagerOpen(m, kIOHIDOptionsTypeNone);
	NSSet *devices = CFBridgingRelease(IOHIDManagerCopyDevices(m));
	IOHIDManagerActivate(m);
	_touch = m;
	_opened = devices.count && !e;
	KbLog(@"by itself: %lu touch screen, open 0x%x", (unsigned long)devices.count, e);
}

// ---- a touch

- (void)touched:(enum ka_touch)what x:(double)u y:(double)v at:(double)ms
{
	static bool any;

	if (!_touch || _away)		// what was still on its way to main
		return;
	if (!any) {
		any = true;
		KbLog(@"by itself: the first touch has come");
	}
	if ([NSUserDefaults.standardUserDefaults boolForKey:@"TapAutoDebug"])
		KbLog(@"by itself: touch %d %.3f %.3f at %.1f", (int)what, u, v, ms);
	if (what == KA_DOWN) {
		ka_turn(_rotation, &u, &v);
		u *= NSWidth(_screen), v *= NSHeight(_screen);
		_press = self.ours && self.ours(u, v) ? nil : [self press:u y:v at:ms];
		return;
	}
	KbTap *t = _press;
	_press = nil;
	KbPointerAgain();
	if (!t)
		return;
	if (t->facts.shell) {
		[self later];		// what came to the front under the finger was left alone until now
		return;
	}
	_finger = KbNow();
	// Another tap takes the place of one that is not decided yet; a drag, a key and the Dock do not.
	if (what == KA_TAP) {
		[self judge:t from:ms];
		return;
	}
	_rolled = t->window.number, _rolledAt = ms;
	_drifted = _drifted || _rolled == _field.number;
	[self later];
}

- (KbTap *)press:(double)x y:(double)y at:(double)ms
{
	NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
	KbTap *t = [KbTap new];
	KbTap *__unsafe_unretained to = t;

	t->x = x, t->y = y;
	const NSInteger n = [NSWindow windowNumberAtPoint:NSMakePoint(NSMinX(_screen) + x, NSMaxY(_screen) - y) belowWindowWithWindowNumber:0];
	if (n > 0)
		look(@[ @((int)n) ], ^(const struct window *w) { to->window = *w; });
	NSRunningApplication *a = t->window.pid ? [NSRunningApplication runningApplicationWithProcessIdentifier:t->window.pid] : nil;
	NSArray *shells = @[ @"com.apple.dock", @"com.apple.WindowManager", @"com.apple.controlcenter", @"com.apple.systemuiserver",
			     @"com.apple.notificationcenterui", @"com.apple.loginwindow", @"org.erhai.osk" ];
	// The menu bar's window is WindowServer's, which is no application. A finger on a dark screen only wakes it.
	t->facts.shell = !a || t->window.level < 0 || t->window.pid == getpid() || [shells containsObject:a.bundleIdentifier ?: @""] ||
			 CGDisplayIsAsleep(CGMainDisplayID());
	if (t->facts.shell)
		return t;
	t->app = known(a);
	// AppKit may have brought it to the front with this very finger before main came to read about it.
	t->facts.active = a.processIdentifier == front.processIdentifier && !(_came == a.processIdentifier && _cameAt >= ms) &&
			  !behind(&t->window, CGPointMake(x, y));
	t->facts.aside = t->window.level >= 24;		// NSMainMenuWindowLevel and above: menus, and what hangs from the menu bar
	t->front = front.processIdentifier;
	t->stands = t->facts.aside ? first_of(t->front) : t->window.number;
	t->facts.before = focus();
	t->focused = t->facts.before.n;
	const CGRect f = t->window.frame;
	t->facts.low = ka_low(x - CGRectGetMinX(f), y - CGRectGetMinY(f), CGRectGetWidth(f), CGRectGetHeight(f));
	t->facts.bar = t->app->app.kind == KA_PAGE && ka_bar(y - CGRectGetMinY(f));
	t->facts.rolled = _rolled == t->window.number && ms - _rolledAt < KA_ROLL;
	return t;
}

- (BOOL)inField:(const struct window *)w { return _field.number ? w->number == _field.number : w->pid == _field.pid; }

// ---- the decision

- (void)judge:(KbTap *)t from:(double)lift
{
	const NSInteger log = [NSUserDefaults.standardUserDefaults integerForKey:@"AutoLog"];
	static const char *const kinds[] = { "native", "page", "editor", "chat", "off" };

	_open = t;
	t->lift = lift;
	t->facts.same = _field.pid && [self inField:&t->window];
	t->facts.kin = _field.pid && !t->facts.same && t->window.pid == _field.pid;
	t->facts.found = _found;
	t->facts.near = t->facts.same && _field.number && !(_drifted && t->app->app.kind == KA_PAGE && ka_sure(&t->app->app)) &&
			fabs(t->x - CGRectGetMinX(t->window.frame) - _x) <= KA_NEAR_X && fabs(t->y - CGRectGetMinY(t->window.frame) - _y) <= KA_NEAR_Y;
	t->line = log ? [NSMutableString new] : nil;
	[t note:@"tap: %@ (%s%s%s%s), %s, level %d%s%s%s%s%s; focus %d%s", t->app->name, kinds[t->app->app.kind], t->app->app.works ? " works" : "",
		t->app->app.leaves ? " leaves" : "", t->app->app.answers ? " answers" : "", t->facts.active ? "in front" : "behind", t->window.level,
		t->facts.near ? ", near the last field" : "", t->facts.low ? ", low" : "", t->facts.bar ? ", in the bars" : "",
		t->facts.rolled ? ", after a drag" : "", self.up ? ", keyboard up" : "", t->facts.before.n, t->facts.before.secure ? " secure" : ""];
	if (![NSUserDefaults.standardUserDefaults boolForKey:@"AutoShow"])
		t->app->app.kind = KA_OFF;
	t->facts.up = self.up;
	[self ask:t step:-1 focus:&t->facts.before log:log];
	for (int i = 0; i < (int)KA_STEPS; i++)
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ka_steps[i] * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
			if (self->_open != t)
				return;
			t->facts.up = self.up;
			const struct ka_focus now = [self focusFor:t];
			[self ask:t step:i focus:&now log:log];
			[self step:i of:t focus:&now];
		});
}

- (struct ka_focus)focusFor:(KbTap *)t
{
	const struct ka_focus *before = &t->facts.before, now = focus();

	if (t->facts.active && NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier == t->window.pid)
		learn(t->app, ka_came(before, &now), before->n > 0 && !ka_there(&now), false);
	return now;
}

- (void)ask:(KbTap *)t step:(int)step focus:(const struct ka_focus *)now log:(NSInteger)log
{
	const bool counts = ka_ask(&t->facts, &t->app->app, now, step);
	const double from = KbNow();

	if (!counts && !(log == 2 && (step < 0 || step == KA_AGAIN)))
		return;
	// Later only if the tap has not put another window there.
	if (step >= 0 && [NSWindow windowNumberAtPoint:NSMakePoint(NSMinX(_screen) + t->x, NSMaxY(_screen) - t->y) belowWindowWithWindowNumber:0] != t->window.number)
		return;
	t->waiting += counts;
	KbKeysAt(t->x, t->y, ^(bool field, bool secure, int pid) {
		t->waiting -= counts;
		[t note:@"; at %.0f ms%s: %s%s in %.1f ms", from - t->lift, counts ? "" : " (only asked)", field ? "a field" : pid ? "none" : "no answer",
			secure ? ", secure" : "", KbNow() - from];
		// A reply can race a new tap, a window transition or the timeout block.
		// Never teach the per-app cache from a superseded hit test.
		if (self->_open != t || KbNow() - t->lift > KA_LATE || t->facts.gone)
			return;
		// A chat's search field, a browser's address, say nothing of the fields that matter.
		if (field && !t->facts.bar && (t->app->app.kind != KA_CHAT || t->facts.low))
			learn(t->app, false, false, true);
		if (!counts)
			return;
		t->facts.asked = t->facts.asked || pid;		// 0: it does not run, or the program did not answer it
		t->facts.field = field;
		if (field)
			[self step:-1 of:t focus:&t->facts.before];
	});
}

- (void)step:(int)i of:(KbTap *)t focus:(const struct ka_focus *)now
{
	const double ms = KbNow() - t->lift;

	if (now->n != t->focused || (!t->came && ka_came(&t->facts.before, now) && (t->came = true)))
		[t note:@"; focus %d%s at %.0f ms", t->focused = now->n, ka_came(&t->facts.before, now) ? ", a new one" : "", ms];
	const pid_t front = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
	const bool gone = (t->stands && ![numbers_of(kCGWindowListOptionOnScreenOnly) containsObject:@(t->stands)]) ||
			  (front && front != t->front && front != t->window.pid);
	if (gone && !t->facts.gone)
		[t note:@"; its window is gone at %.0f ms", ms];
	t->facts.gone = gone;
	const char *why = ka_show(&t->facts, &t->app->app, now, ms);
	if (why) {
		_open = nil;
		_field = t->window, _x = t->x - CGRectGetMinX(t->window.frame), _y = t->y - CGRectGetMinY(t->window.frame);
		_found = t->facts.field;
		_drifted = false;
		_host = front == t->window.pid ? 0 : front;
		if (!self.up)
			KbTime(KbStageField, ms);
		if (self.onField)
			self.onField();
		[t note:@"; SHOW after %.0f ms: %s", KbNow() - t->lift, why];
	} else if (i == (int)KA_STEPS - 1 && t->waiting && ms < KA_LATE) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((KA_LATE - ms) * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
			if (self->_open != t)
				return;
			const struct ka_focus last = [self focusFor:t];
			[self step:i of:t focus:&last];
		});
		return;
	} else if (i == (int)KA_STEPS - 1) {
		_open = nil;
		t->facts.closed = self.up && [self closed];
		why = self.up && _field.pid ? ka_hide(&t->facts, &t->app->app, now) : NULL;
		[t note:why ? @"; hide: %s" : @"; nothing", why];
		if (why)
			[self left];
		else
			[self elsewhere];
	} else {
		return;
	}
	if (t->line)
		KbLog(@"%@", t->line);
}

- (void)left
{
	if (self.onLeft)
		self.onLeft();
}

// ---- without a tap

- (void)activated:(NSRunningApplication *)a
{
	_came = a.processIdentifier, _cameAt = KbNow();
	if (_came == _field.pid)
		_host = 0;
	[self later];
}

- (void)later
{
	if (self.up && _field.pid)
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(KA_LEFT * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{ [self elsewhere]; });
}

- (BOOL)closed { return _field.number && ![numbers_of(kCGWindowListOptionOnScreenOnly) containsObject:@(_field.number)]; }

// The field's application is no longer the one in front.
- (void)elsewhere
{
	NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;

	// Not under a finger, nor before its tap is decided: up again a moment later would be a flicker.
	if (_open || _press || !self.up || !_field.pid || !front || front.processIdentifier == _field.pid || front.processIdentifier == _host)
		return;
	const struct ka_focus now = focus();
	KbKnown *k = known(front);
	const bool gone = ka_gone(&k->app, &now, KbNow() - _finger);
	if ([NSUserDefaults.standardUserDefaults integerForKey:@"AutoLog"])
		KbLog(@"in front now: %@; %s", k->name, gone ? "hide" : "a field there has the focus");
	if (gone)
		[self left];
	else
		_field = (struct window){ .pid = front.processIdentifier }, _host = 0;
}

// A search takes the focus off its field and another page comes; a dialog closes.
- (void)entered
{
	const struct window field = _field;

	if (!self.up || !field.pid)
		return;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
		if (self->_open || self->_press || !self.up || field.number != self->_field.number || field.pid != self->_field.pid)
			return;
		if (![self closed]) {
			if (front.processIdentifier != field.pid || !ka_sure(&known(front)->app))
				return;
			const struct ka_focus now = focus();
			if (ka_there(&now))
				return;
		}
		if ([NSUserDefaults.standardUserDefaults integerForKey:@"AutoLog"])
			KbLog(@"after Enter or Escape no field has the focus: hide");
		[self left];
	});
}
@end

// ---------------------------------------- for the self-test ----------------------------------------

NSArray<NSNumber *> *KbFocusWindows(BOOL ordered)
{
	NSMutableArray *all = [NSMutableArray new];
	const struct ka_focus f = sky() ? focus_in(ordered ? kCGWindowListOptionOnScreenOnly : kCGWindowListOptionAll) : (struct ka_focus){};

	for (int i = 0; i < f.n; i++)
		[all addObject:@(f.window[i])];
	return all;
}
