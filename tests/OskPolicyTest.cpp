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

    std::puts("OSK tap-gated focus policy tests passed");
    return 0;
}
