// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from bobsixsixsix-boop/legion-y700-macos userland/keyboard/Kb.h (2026-12-30).
// The tap-only auto-show engine for OpdTouchKeyboard. It replaces the IMK/focus-based automatic raise in AUTO mode and
// keeps the existing keyboard window, layout and manual/login modes.
#import <AppKit/AppKit.h>

// Finds the taps on text fields (TapAutoRules.h has the rules) and says when such a field is left. Main only.
@interface KbAuto : NSObject
- (instancetype)init;
- (void)place:(NSRect)screen;                       // NSScreen.frame, before the first touch and after every change
- (void)listen:(BOOL)on;                            // on only while the desktop automatic mode is wanted
@property (readonly) BOOL listening;                 // the touch screen could be opened
@property BOOL up;                                  // the keyboard shows
@property (copy) BOOL (^ours)(double x, double y);   // is this place the keyboard's now?
@property (copy) void (^onField)(void);              // a field was tapped; also when the keyboard is up
@property (copy) void (^onLeft)(void);               // only when up, and after an onField
- (void)activated:(NSRunningApplication *)application; // another application came to the front
- (void)entered;                                    // Enter or Escape was typed
- (void)drop;                                       // a tap not decided yet is forgotten: somebody else decided
@property (nonatomic) BOOL away;                    // the screen is locked: no touch counts
@end

NSArray<NSNumber *> *KbFocusWindows(BOOL ordered);  // CursorUIViewService's windows now, all or those on the screen
