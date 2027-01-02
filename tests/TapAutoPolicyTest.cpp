// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from bobsixsixsix-boop/legion-y700-macos userland/keyboard/tests/auto_rules.cpp (2026-12-30).
// TapAutoRules.h: OPD2513 NativeHidInput Report 3 (ten slots, report id 3) and whole taps with what the field query and the
// text focus say over time.
#include "../tools/OpdTouchKeyboard/TapAutoRules.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static int bad;
static void is(const std::string &what, const std::string &got, const std::string &want)
{
	if (got != want) { bad++; printf("NO  %s: %s, not %s\n", what.c_str(), got.c_str(), want.c_str()); }
}

// ---- fingers

struct Finger { double x, y; int flags = 3; };		// tip switch + touch valid
struct Screen {
	ka_fingers f = {};
	ka_touch put(double ms, std::vector<std::pair<int, Finger>> on, double w = 1000, double h = 500) {
		uint8_t b[62] = { 3 };
		for (auto &[slot, p] : on) {
			uint8_t *s = b + 1 + 6 * slot;
			const int x = int(p.x / w * 32767 + .5), y = int(p.y / h * 32767 + .5);
			s[0] = uint8_t(p.flags); s[1] = uint8_t(slot + 1);
			s[2] = uint8_t(x); s[3] = uint8_t(x >> 8); s[4] = uint8_t(y); s[5] = uint8_t(y >> 8);
		}
		b[61] = uint8_t(on.size());
		return ka_report(&f, b, sizeof b, ms, w, h);
	}
};

static void fingers()
{
	auto end = [](std::vector<std::pair<double, std::vector<std::pair<int, Finger>>>> reports) {
		Screen s; std::string said;
		for (auto &[ms, on] : reports) said += "-dte"[s.put(ms, on)];
		return said;
	};
	is("a tap", end({ { 0, { { 0, { 100, 100 } } } }, { 60, { { 0, { 104, 103 } } } }, { 80, {} } }), "d-t");
	is("nothing down", end({ { 0, {} }, { 10, {} } }), "--");
	is("a drag", end({ { 0, { { 0, { 100, 100 } } } }, { 60, { { 0, { 100, 114 } } } }, { 80, {} } }), "d-e");
	is("a drag that comes back", end({ { 0, { { 0, { 100, 100 } } } }, { 30, { { 0, { 100, 140 } } } }, { 60, { { 0, { 100, 100 } } } }, { 80, {} } }), "d--e");
	is("a hold", end({ { 0, { { 0, { 100, 100 } } } }, { 801, {} } }), "de");
	is("not quite a hold", end({ { 0, { { 0, { 100, 100 } } } }, { 799, {} } }), "dt");
	is("two fingers at once", end({ { 0, { { 0, { 100, 100 } }, { 1, { 200, 100 } } } }, { 50, {} } }), "de");
	is("a second finger", end({ { 0, { { 0, { 100, 100 } } } }, { 20, { { 0, { 100, 100 } }, { 1, { 200, 100 } } } }, { 40, { { 0, { 100, 100 } } } }, { 60, {} } }), "d--e");
	is("a second finger in a place before", end({ { 0, { { 1, { 100, 100 } } } }, { 20, { { 0, { 200, 100 } }, { 1, { 100, 100 } } } }, { 40, { { 1, { 100, 100 } } } }, { 60, {} } }), "d--e");
	Screen replaced;
	(void)replaced.put(0, {{0, {100, 100}}});
	uint8_t next[62] = {3, 3, 2, 205, 12, 153, 25}; // Same slot and point, new contact ID.
	next[61] = 1;
	ka_report(&replaced.f, next, sizeof next, 20, 1000, 500);
	is("a contact replaced in the same slot", std::to_string(replaced.put(40, {})), std::to_string(KA_END));
	is("another finger in the report the first one left", end({ { 0, { { 0, { 100, 100 } } } }, { 20, { { 1, { 100, 100 } } } }, { 60, {} } }), "d-e");
	Screen s; uint8_t small[8] = { 3 }, other[62] = { 2 };
	is("a short report", std::to_string(ka_report(&s.f, small, sizeof small, 0, 1, 1)), "0");
	is("another report", std::to_string(ka_report(&s.f, other, sizeof other, 0, 1, 1)), "0");

	auto turned = [](int rotation, double x, double y) { ka_turn(rotation, &x, &y); char t[40]; snprintf(t, sizeof t, "%.2f %.2f", x, y); return std::string(t); };
	is("0", turned(0, .1, .2), "0.10 0.20"); is("90", turned(90, .1, .2), "0.80 0.10");
	is("180", turned(180, .1, .2), "0.90 0.80"); is("270", turned(270, .1, .2), "0.20 0.90");
}

// ---- taps

using Focus = std::map<double, std::vector<uint32_t>>;	// from that ms on; before the press: 0
struct Tap {
	ka_app app; ka_tap tap = {}; Focus focus; double at = -1; bool secure = false;	// at: when the helper finds a field, else it says no after 15 ms
	int asked = 0; bool dead = false; double slow = 15;	// the helper: never answers; takes so long
	double leaves = 1e9;					// when the window tapped is no longer on the screen
	ka_focus now(double ms) const {
		ka_focus f = {}; auto i = focus.upper_bound(ms);
		if (i != focus.begin()) for (uint32_t w : std::prev(i)->second) f.window[f.n++] = w;
		f.secure = secure && ms > 0;
		return f;
	}
	// The loop of KbAuto.m: judge:, ask:, step:.
	std::string run() {
		std::vector<double> answers;
		tap.before = now(-1);
		if (ka_ask(&tap, &app, &tap.before, -1)) { asked++; if (!dead) answers.push_back(at == 0 ? slow : -slow); }
		auto answer = [&](double ms) {		// the helper's, if it came by now
			for (double &a : answers) if (a && std::fabs(a) <= ms) { tap.asked = true; tap.field = a > 0; const double t = std::fabs(a); a = 0; if (tap.field) return t; }
			return 0.;
		};
		for (size_t i = 0; i < KA_STEPS; i++) {
			const double ms = ka_steps[i];
			if (double t = answer(ms); t && t < leaves) return "show " + std::to_string(int(t));
			tap.gone = ms >= leaves;
			ka_focus f = now(ms);
			if (tap.active) { app.works |= ka_came(&tap.before, &f); app.leaves |= tap.before.n && !ka_there(&f); }
			if (ka_ask(&tap, &app, &f, int(i))) { asked++; if (!dead) answers.push_back(at >= 0 && at <= ms ? ms + slow : -ms - slow); }
			if (ka_show(&tap, &app, &f, ms)) return "show " + std::to_string(int(ms));
		}
		if (!dead) if (double t = answer(KA_LATE)) return "show " + std::to_string(int(t));
		const ka_focus last = now(600);
		return ka_hide(&tap, &app, &last) ? "hide" : "stays";
	}
};

static Tap make(ka_app app, ka_tap tap, Focus focus, double fieldAt = -1, bool dead = false, double slow = 15)
{
	Tap t;
	t.app = app;
	t.tap = tap;
	t.focus = focus;
	t.at = fieldAt;
	t.dead = dead;
	t.slow = slow;
	return t;
}

// As they are once a field in them was seen to get the focus and to lose it; HALF: where the window of a focus that left stays.
static const ka_app NATIVE = { KA_NATIVE, true, true, true }, PAGE = { KA_PAGE, true, true, false }, EDITOR = { KA_EDITOR, true, true, false },
		    CHAT = { KA_CHAT, true, false, false }, HALF = { KA_PAGE, true, false, false };
static ka_app fresh(ka_kind k) { return { k, false, false, false }; }
static ka_tap at(bool active, bool same = true, bool near = false, bool low = false) { ka_tap t = {}; t.active = active; t.same = same; t.near = near; t.low = low; return t; }

static void taps()
{
	const Focus none, had = { { -1, { 7 } } }, blurs = { { -1, { 7 } }, { 50, {} } }, comes = { { -1, {} }, { 40, { 8 } } };

	// programs that answer
	is("a field", Tap{ NATIVE, at(true), none, 0 }.run(), "show 15");
	is("a field in a window behind: the finger is on it", Tap{ NATIVE, at(false), none, 0 }.run(), "show 15");
	is("a button", Tap{ NATIVE, at(true), had }.run(), "stays");
	is("a window comes to the front and its field has the focus again", Tap{ NATIVE, at(false, false), { { -1, { 7 } }, { 80, { 9 } } } }.run(), "hide");
	is("the Dock", Tap{ NATIVE, [] { ka_tap t = at(true); t.shell = true; return t; }(), comes, 0 }.run(), "stays");
	is("a menu", Tap{ NATIVE, [] { ka_tap t = at(true, false); t.aside = true; return t; }(), had }.run(), "stays");
	is("a button that turns into a field, by the focus", Tap{ NATIVE, at(true), { { -1, {} }, { 200, { 8 } } } }.run(), "show 420");
	is("sooner where the field comes to lie under the finger", Tap{ NATIVE, at(true), { { -1, {} }, { 200, { 8 } } }, 200 }.run(), "show 275");
	is("and where the focus is not known", Tap{ fresh(KA_NATIVE), at(true), none, 200 }.run(), "show 275");
	is("a program told never to", Tap{ fresh(KA_OFF), at(true), comes, 0 }.run(), "stays");
	is("another window of the program", Tap{ NATIVE, at(true, false), had }.run(), "hide");

	// pages
	is("a field of a page", Tap{ PAGE, at(true), comes }.run(), "show 60");
	is("from field to field", Tap{ PAGE, at(true), { { -1, { 7 } }, { 20, { 8 } } } }.run(), "show 30");
	is("beside the field", Tap{ PAGE, at(true), blurs }.run(), "hide");
	is("beside it, close by", Tap{ PAGE, at(true, true, true), blurs }.run(), "hide");
	is("the hide key, then the same field: what he reported", Tap{ PAGE, at(true, true, true), had }.run(), "show 100");
	is("a field the page itself had chosen", Tap{ PAGE, at(true, false), had }.run(), "show 260");
	is("nothing there, nothing comes", Tap{ PAGE, at(true, false), none }.run(), "hide");
	is("the browser comes to the front, its field has the focus again", Tap{ PAGE, at(false, false), comes }.run(), "hide");
	is("the same when it had never lost it", Tap{ PAGE, at(false, false), had }.run(), "hide");
	is("low in a page is no place", Tap{ PAGE, at(false, true, false, true), had }.run(), "stays");
	is("it comes to the front by a tap on the last field", Tap{ PAGE, at(false, true, true), comes }.run(), "show 100");
	is("a search button of a page", Tap{ PAGE, at(true), { { -1, {} }, { 230, { 8 } } } }.run(), "show 260");
	is("a password", Tap{ PAGE, at(true), none, -1, true }.run(), "show 30");
	is("where a focus is never seen to go: a field", Tap{ HALF, at(true), comes }.run(), "show 60");
	is("the last field after the hide key", Tap{ HALF, at(true, true, true), had }.run(), "show 100");
	is("beside it", Tap{ HALF, at(true), had }.run(), "hide");
	is("elsewhere in it when it is down", Tap{ HALF, at(true, false), had }.run(), "hide");
	is("the first time: the helper says it", Tap{ fresh(KA_PAGE), at(true, false), none, 0 }.run(), "show 15");
	is("the first time: the helper says it late", Tap{ fresh(KA_PAGE), at(true, false), none, 100 }.run(), "show 275");
	is("neither knows: beside the field", Tap{ fresh(KA_PAGE), at(true), none }.run(), "hide");
	Tap quiet{ PAGE, at(true), comes }; quiet.run(); is("a page is not asked once the focus is known", std::to_string(quiet.asked), "0");
	Tap vague{ HALF, at(true), had, 0 }; is("it is where the focus was never seen to go", vague.run(), "show 15");
	Tap twice{ fresh(KA_NATIVE), at(true), none }; twice.run(); is("a program is asked twice at most", std::to_string(twice.asked), "2");
	Tap once{ NATIVE, at(true), none }; once.run(); is("and once where the focus is known", std::to_string(once.asked), "1");

	// Claude, ChatGPT: measured 151 to 335 ms after a tap that opens another page
	is("the writing line of an editor", Tap{ EDITOR, at(true), comes }.run(), "show 60");
	is("another page that takes the focus", Tap{ EDITOR, at(true), { { -1, { 7 } }, { 60, {} }, { 151, { 8 } } } }.run(), "stays");
	is("the same without a word between", Tap{ EDITOR, at(true), { { -1, { 7 } }, { 163, { 8 } } } }.run(), "stays");
	is("the writing line that had the focus", Tap{ EDITOR, at(true, false), had }.run(), "show 260");

	// Telegram, WeChat
	is("a chat's writing line", Tap{ CHAT, at(true, true, false, true), had }.run(), "show 100");
	is("its history", Tap{ CHAT, at(true), had }.run(), "stays");
	is("a name in the list, 40 ms later the writing line has the focus", Tap{ CHAT, at(true), { { -1, { 7 } }, { 40, { 8 } } } }.run(), "stays");
	is("the chat comes to the front: 2026-10-14", Tap{ CHAT, at(false, false), comes }.run(), "hide");
	is("the last field of a chat", Tap{ CHAT, at(true, true, true), had }.run(), "show 100");
	is("low in a chat without a line to write in", Tap{ { KA_CHAT, true, true, false }, at(true, true, false, true), none }.run(), "hide");
	is("a chat that says nothing at all", Tap{ fresh(KA_CHAT), at(true, true, false, true), none }.run(), "show 100");
	is("a chat that answers: a button low in it", Tap{ { KA_CHAT, true, true, true }, at(true, true, false, true), had }.run(), "stays");

	is("a chat behind, low", Tap{ CHAT, at(false, false, false, true), comes }.run(), "show 100");
	is("a native program's last field: the helper's word counts", Tap{ NATIVE, at(true, true, true), had }.run(), "stays");

	// what the review of 2026-12-23 added
	auto with = [](ka_tap t, auto set) { set(t); return t; };
	const ka_app KNOWN = { KA_PAGE, true, true, true };
	is("a button that leaves a page's field the focus", Tap{ KNOWN, at(true), had }.run(), "stays");
	Tap kept{ KNOWN, at(true), had, 0 }; is("a field that kept it", kept.run(), "show 175"); is("one question", std::to_string(kept.asked), "1");
	Tap up{ KNOWN, with(at(true), [](ka_tap &t) { t.up = true; }), had, 0 }; is("up: it stays", up.run(), "stays"); is("and nobody is asked", std::to_string(up.asked), "0");
	is("the helper is dead: rather up", make(KNOWN, at(true), had, -1, true).run(), "show 600");
	is("reload, beside an address that has the focus", Tap{ PAGE, with(at(true, true, true), [](ka_tap &t) { t.bar = true; }), had }.run(), "stays");
	is("the address itself, after the hide key", Tap{ PAGE, with(at(true, true, true), [](ka_tap &t) { t.bar = true; }), had, 0 }.run(), "show 15");
	Tap reload{ PAGE, with(at(true), [](ka_tap &t) { t.bar = true; }), had }; reload.run(); is("one question there", std::to_string(reload.asked), "1");
	Tap tab{ PAGE, with(at(true), [](ka_tap &t) { t.bar = true; }), none }; tab.run(); is("none without a focus", std::to_string(tab.asked), "0");
	is("the last field of a page, once found by the helper", Tap{ PAGE, with(at(true, true, true), [](ka_tap &t) { t.found = true; }), had }.run(), "show 100");
	is("a new tab", Tap{ PAGE, with(at(true), [](ka_tap &t) { t.bar = true; }), comes }.run(), "show 60");
	is("a tap that stops the scrolling", Tap{ PAGE, with(at(true, true, true), [](ka_tap &t) { t.rolled = true; }), had }.run(), "stays");
	is("a field right after scrolling", Tap{ PAGE, with(at(true), [](ka_tap &t) { t.rolled = true; }), comes }.run(), "show 60");
	is("Claude's writing line right after scrolling", Tap{ EDITOR, with(at(true, true, true), [](ka_tap &t) { t.rolled = true; }), had }.run(), "show 100");
	is("Claude is slow, the finger is on the line", Tap{ EDITOR, at(true), { { -1, {} }, { 130, { 8 } } }, 0 }.run(), "show 175");
	is("a page behind: a field under the finger", Tap{ PAGE, at(false, false), comes, 0 }.run(), "show 175");
	is("a button near a field the helper had found", Tap{ HALF, with(at(true, true, true), [](ka_tap &t) { t.found = true; }), had }.run(), "hide");
	is("the same field, but no answer this time", make(HALF, with(at(true, true, true), [](ka_tap &t) { t.found = true; }), had, -1, true).run(), "show 600");
	is("a slow program", make(NATIVE, at(true), none, 0, false, 700).run(), "show 700");
	ka_tap stale = at(true);
	stale.field = true;
	ka_focus empty = {};
	is("stale answer after main queue stall", ka_show(&stale, &NATIVE, &empty, KA_LATE + 1) ? "show" : "ignore", "ignore");
	is("field at the deadline", ka_show(&stale, &NATIVE, &empty, KA_LATE) ? "show" : "ignore", "show");
	is("one that says no late", make(NATIVE, at(true, false), none, -1, false, 700).run(), "hide");
	Tap silent = make(NATIVE, at(true), none, -1, true); silent.run(); is("no answer: asked again", std::to_string(silent.asked), "2");
	is("suggestions in a window of their own", Tap{ PAGE, with(at(true, false), [](ka_tap &t) { t.kin = t.up = true; }), had }.run(), "stays");
	is("another window of it without a field", Tap{ PAGE, with(at(false, false), [](ka_tap &t) { t.kin = t.up = true; }), blurs }.run(), "hide");
	is("another window of it, whose field has the focus again", Tap{ PAGE, with(at(false, false), [](ka_tap &t) { t.kin = t.up = true; }), { { -1, { 7 } }, { 40, { 8 } } } }.run(), "hide");
	is("OK in a dialog", Tap{ NATIVE, with(at(true), [](ka_tap &t) { t.closed = true; }), had }.run(), "hide");
	is("Close in a menu", Tap{ NATIVE, with(at(true, false), [](ka_tap &t) { t.closed = t.aside = true; }), had }.run(), "hide");

	// what he reported on 2026-12-25: Photo Booth closed, and the program behind it had the focus again in a field nobody touched
	const Focus back = { { -1, {} }, { 40, { 8 } } }, swapped = { { -1, { 7 } }, { 40, { 8 } } };
	auto sent = [](Tap t, double leaves) { t.leaves = leaves; return t.run(); };
	is("the red button", sent({ NATIVE, at(true, false), back }, 20), "hide");
	is("of a program not known yet", sent({ fresh(KA_NATIVE), at(true, false), back }, 20), "hide");
	is("of a browser", sent({ PAGE, with(at(true, false), [](ka_tap &t) { t.bar = true; }), back }, 20), "hide");
	is("of a chat", sent({ CHAT, at(true, false, false, true), swapped }, 20), "hide");
	is("the yellow one: the window is on its way for a while", sent({ NATIVE, at(true, false), back }, 350), "hide");
	is("OK in a dialog, over a field", sent({ NATIVE, at(true, false), swapped }, 20), "hide");
	is("a field in a window that goes", sent({ NATIVE, at(true, false), back, 0 }, 10), "hide");
	is("a window that stays", sent({ NATIVE, at(true, false), back }, 1e9), "show 420");

	is("a chat's line", std::to_string(ka_low(600, 680, 1000, 700)), "1");
	is("a name low in its list", std::to_string(ka_low(200, 680, 1000, 700)), "0");
	is("its history", std::to_string(ka_low(600, 500, 1000, 700)), "0");
	is("a chat in a narrow window has no list", std::to_string(ka_low(100, 680, 500, 700)), "1");
	is("a list of suggestions is no rival", std::to_string(ka_rival(600, 300, 1200, 700)), "0");
	is("a second window is", std::to_string(ka_rival(1000, 700, 1200, 700)), "1");
	const ka_app a = PAGE, b = fresh(KA_NATIVE);
	const ka_focus there = { false, 1, { 3 } }, gone = {};
	is("Command-Tab to a field", std::to_string(ka_gone(&a, &there, 5000)), "0");
	is("Command-Tab to none", std::to_string(ka_gone(&a, &gone, 5000)), "1");
	is("a finger brought it", std::to_string(ka_gone(&a, &there, 400)), "1");
	is("a program not known yet", std::to_string(ka_gone(&b, &there, 5000)), "1");
}

int main()
{
	int last = 0;
	is("first program", std::to_string(ka_change_client(&last, 10, true)), "0");
	is("a panel", std::to_string(ka_change_client(&last, 20, false)), "0");
	is("no process", std::to_string(ka_change_client(&last, -1, true)), "0");
	is("return to same program", std::to_string(ka_change_client(&last, 10, true)), "0");
	is("another program", std::to_string(ka_change_client(&last, 30, true)), "1");
	is("another activation there", std::to_string(ka_change_client(&last, 30, true)), "0");
	is("back to first", std::to_string(ka_change_client(&last, 10, true)), "1");
	fingers();
	taps();
	puts(bad ? "FAILED" : "auto rules: as they should be");
	return bad != 0;
}
