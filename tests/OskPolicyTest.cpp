// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../tools/OpdTouchKeyboard/OskPolicy.h"
#include <cassert>
#include <cstdio>

int main() {
    ErhaiOskRise k = {};
    erhai_osk_set_mode(&k, ERHAI_OSK_AUTO);
    assert(!k.up && !k.text && !k.pointer);

    // Passive/programmatic focus in AUTO must NOT raise a closed keyboard.
    erhai_osk_focused(&k, true, false);
    assert(k.text && !k.up);

    // Explicit user touch tap in AUTO DOES raise the keyboard.
    erhai_osk_pressed(&k, false);
    erhai_osk_focused(&k, true, true);
    assert(k.up);

    // Switching fields while already open keeps keyboard open even without userTap.
    erhai_osk_focused(&k, true, false);
    assert(k.up);

    // Leaving text lowers it.
    erhai_osk_focused(&k, false, false);
    assert(!k.up && !k.text);

    // Mouse click (pointer=true) with userTap=true must NOT raise.
    erhai_osk_pressed(&k, true);
    erhai_osk_focused(&k, true, true);
    assert(!k.up);

    // Entering ALWAYS raises; transitioning back to AUTO while text=true lowers (no auto-pop).
    erhai_osk_set_mode(&k, ERHAI_OSK_ALWAYS);
    assert(k.up);
    erhai_osk_set_mode(&k, ERHAI_OSK_AUTO);
    assert(!k.up);

    // Transitioning from MANUAL to AUTO while text=true also stays closed.
    erhai_osk_set_mode(&k, ERHAI_OSK_MANUAL);
    erhai_osk_focused(&k, true, true);
    assert(!k.up);
    erhai_osk_set_mode(&k, ERHAI_OSK_AUTO);
    assert(!k.up);

    // --- erhai_osk_should_raise_for_tap tests ---
    auto baseTap = []() {
        ErhaiOskTapContext c = {};
        c.recentTouch = true;
        c.tapInFrontApp = true;
        c.fallbackWindowOk = true;
        return c;
    };

    // 1. Passive/programmatic focus (no recent touch) -> false.
    {
        ErhaiOskTapContext c = baseTap();
        c.recentTouch = false;
        c.fromFocusChange = true;
        assert(!erhai_osk_should_raise_for_tap(c));
    }

    // 2. Scroll or drag gesture on both enter: and already-focused -> false.
    {
        ErhaiOskTapContext c = baseTap();
        c.draggedOrScrolled = true;
        c.fromFocusChange = true;
        c.hitIsText = true;
        c.hasFreshTapPoint = true;
        assert(!erhai_osk_should_raise_for_tap(c));

        c.fromFocusChange = false;
        c.clientEmpty = true;
        assert(!erhai_osk_should_raise_for_tap(c));
    }

    // 3. Clicking Dock item / blocked button -> false.
    {
        ErhaiOskTapContext c = baseTap();
        c.fromFocusChange = true;
        c.hasFreshTapPoint = true;
        c.hitBlocks = true;
        assert(!erhai_osk_should_raise_for_tap(c));

        c.hitBlocks = false;
        c.tapInFrontApp = false;
        assert(!erhai_osk_should_raise_for_tap(c));
    }

    // 4. Tapping Applications/Spotlight search box (discrete text field) -> true.
    {
        ErhaiOskTapContext c = baseTap();
        c.fromFocusChange = true;
        c.hasFreshTapPoint = true;
        c.focusedIsDiscreteText = true;
        c.tapInFocusedRect = true;
        c.focusedIsText = true;
        assert(erhai_osk_should_raise_for_tap(c));
    }

    // 5. Tapping app icon / category pill in Applications (outside discrete search field) -> false.
    {
        ErhaiOskTapContext c = baseTap();
        c.fromFocusChange = true;
        c.hasFreshTapPoint = true;
        c.focusedIsDiscreteText = true;
        c.tapInFocusedRect = false;
        c.focusedIsText = true;
        assert(!erhai_osk_should_raise_for_tap(c));
    }

    // 6. AX-opaque app (DeepSeek Harness / Electron / Chromium) with no caret rect:
    {
        ErhaiOskTapContext c = baseTap();
        c.hasFreshTapPoint = true;
        c.focusedIsDiscreteText = false;
        c.hasCaretRect = false;

        // Newly focused after stationary tap inside content -> true.
        c.fromFocusChange = true;
        assert(erhai_osk_should_raise_for_tap(c));

        // Already focused empty chat box after stationary tap -> true.
        c.fromFocusChange = false;
        c.clientEmpty = true;
        assert(erhai_osk_should_raise_for_tap(c));

        // Tap in titlebar/chrome -> false.
        c.tapInWindowChrome = true;
        assert(!erhai_osk_should_raise_for_tap(c));
        c.tapInWindowChrome = false;

        // Tap in another app -> false.
        c.tapInFrontApp = false;
        assert(!erhai_osk_should_raise_for_tap(c));
        c.tapInFrontApp = true;

        // Non-empty field with no caret move -> false.
        c.clientEmpty = false;
        c.caretMoved = false;
        assert(!erhai_osk_should_raise_for_tap(c));

        // Non-empty field with caret move -> true.
        c.caretMoved = true;
        assert(erhai_osk_should_raise_for_tap(c));

        // Text selection -> false.
        c.hasSelection = true;
        assert(!erhai_osk_should_raise_for_tap(c));
    }

    // 7. Electron/Web with live caret rect:
    {
        ErhaiOskTapContext c = baseTap();
        c.hasFreshTapPoint = true;
        c.fromFocusChange = true;
        c.hasCaretRect = true;
        c.tapNearCaret = true;
        assert(erhai_osk_should_raise_for_tap(c));

        c.tapNearCaret = false;
        assert(!erhai_osk_should_raise_for_tap(c));

        // Already-focused multi-line/wide editor: caret move bypasses stale caret rect.
        c.fromFocusChange = false;
        c.caretMoved = true;
        assert(erhai_osk_should_raise_for_tap(c));

        // Re-tapping same cursor position after manual hide inside caret region raises.
        c.caretMoved = false;
        c.clientEmpty = false;
        c.tapNearCaret = true;
        assert(erhai_osk_should_raise_for_tap(c));

        // Selection still suppresses OSK raise even when caret moved.
        c.caretMoved = true;
        c.hasSelection = true;
        assert(!erhai_osk_should_raise_for_tap(c));
    }

    // 7b. erhai_osk_should_dismiss_for_tap tests:
    {
        auto baseDismiss = []() {
            ErhaiOskDismissContext d = {};
            d.isAutoMode = true;
            d.keyboardUp = true;
            d.tapInFrontApp = true;
            return d;
        };

        // Never dismiss on keyboard, during drag/scroll, or when manually pinned / non-AUTO.
        ErhaiOskDismissContext d = baseDismiss();
        d.hitBlocks = true;
        d.tapOnKeyboard = true;
        assert(!erhai_osk_should_dismiss_for_tap(d));

        d = baseDismiss();
        d.hitBlocks = true;
        d.draggedOrScrolled = true;
        assert(!erhai_osk_should_dismiss_for_tap(d));

        d = baseDismiss();
        d.hitBlocks = true;
        d.manualPinned = true;
        assert(!erhai_osk_should_dismiss_for_tap(d));

        d = baseDismiss();
        d.hitBlocks = true;
        d.isAutoMode = false;
        assert(!erhai_osk_should_dismiss_for_tap(d));

        d = baseDismiss();
        d.hitBlocks = true;
        d.keyboardUp = false;
        assert(!erhai_osk_should_dismiss_for_tap(d));

        // Never dismiss on text input or inside discrete focused field rect.
        d = baseDismiss();
        d.hitIsText = true;
        d.tapInWindowChrome = true;
        assert(!erhai_osk_should_dismiss_for_tap(d));

        d = baseDismiss();
        d.focusedIsDiscreteText = true;
        d.tapInFocusedRect = true;
        assert(!erhai_osk_should_dismiss_for_tap(d));

        // Dismiss on blocked control, window chrome, outside front app, or outside discrete text field.
        d = baseDismiss();
        d.hitBlocks = true;
        assert(erhai_osk_should_dismiss_for_tap(d));

        d = baseDismiss();
        d.tapInWindowChrome = true;
        assert(erhai_osk_should_dismiss_for_tap(d));

        d = baseDismiss();
        d.tapInFrontApp = false;
        assert(erhai_osk_should_dismiss_for_tap(d));

        d = baseDismiss();
        d.focusedIsDiscreteText = true;
        d.tapInFocusedRect = false;
        assert(erhai_osk_should_dismiss_for_tap(d));

        // AX-opaque content area with no blocked hit stays open.
        d = baseDismiss();
        assert(!erhai_osk_should_dismiss_for_tap(d));
    }

    // 8. Direct-touch fallback without fresh LeftMouseDown:
    {
        ErhaiOskTapContext c = baseTap();
        c.hasFreshTapPoint = false;
        c.fromFocusChange = true;
        c.fallbackWindowOk = true;
        assert(erhai_osk_should_raise_for_tap(c));

        c.fallbackWindowOk = false;
        assert(!erhai_osk_should_raise_for_tap(c));

        c.fallbackWindowOk = true;
        c.draggedOrScrolled = true;
        assert(!erhai_osk_should_raise_for_tap(c));
    }

    // 9. Scale & origin clamp helpers.
    {
        assert(erhai_osk_clamp_scale(-5) == ERHAI_OSK_SCALE_COMPACT);
        assert(erhai_osk_clamp_scale(1) == ERHAI_OSK_SCALE_MEDIUM);
        assert(erhai_osk_clamp_scale(9) == ERHAI_OSK_SCALE_FULL);
        assert(erhai_osk_scale_factor(0) > 0.60f && erhai_osk_scale_factor(0) < 0.65f);
        assert(erhai_osk_scale_factor(1) > 0.78f && erhai_osk_scale_factor(1) < 0.82f);
        assert(erhai_osk_scale_factor(2) == 1.00f);

        double x = -50.0, y = 2000.0;
        erhai_osk_clamp_origin(&x, &y, 600.0, 300.0, 0.0, 20.0, 1696.0, 1200.0);
        assert(x == 0.0 && y == 900.0);

        x = 1500.0; y = -10.0;
        erhai_osk_clamp_origin(&x, &y, 600.0, 300.0, 0.0, 20.0, 1696.0, 1200.0);
        assert(x == 1096.0 && y == 20.0);

        // Panel wider than bounds pins to minX/minY.
        x = 100.0; y = 100.0;
        erhai_osk_clamp_origin(&x, &y, 2000.0, 1500.0, 10.0, 20.0, 1696.0, 1200.0);
        assert(x == 10.0 && y == 20.0);
    }

    std::puts("OSK tap-gated focus policy tests passed");
    return 0;
}
