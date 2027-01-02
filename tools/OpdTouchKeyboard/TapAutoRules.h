// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from bobsixsixsix-boop/legion-y700-macos userland/keyboard/KbAutoRules.h (2026-12-30).
// When the keyboard comes up by itself, and when it goes. The owner's rule, 2026-10-14: "only when I tap a text field, not because of
// which app it is". Plain C without the system, for the host tests; TapAuto.m brings the facts.
//
// A show needs a tap: one finger, short, hardly moved, on another program's window. And one of these:
//   - the key helper finds a text field under the finger. Most programs answer that; a browser's page and Electron often do not;
//   - the text focus came with the tap. Not when the tap also brought the application to the front: then the application may only have
//     given its field the focus back;
//   - in a program that draws its own fields: the field had the focus and kept it. A tap beside a field in a page takes the focus away
//     within 70 ms, but a button may leave it there: so the helper is asked once, and its "none" counts where it has found such a field
//     before. Not in the bars at the top of the window, whose buttons all leave it, and not for the tap that stops a page's scrolling;
//   - in a chat, where the writing line has the focus whatever is tapped: the tap was where one writes, or where the last field was. The
//     focus that comes there with a tap on a name in the list says nothing: that was his complaint of 2026-10-14.
// And the window tapped still has to be there: a tap that closes it, puts it in the Dock or ends its program gives the window behind it the
// focus back, in a field nobody touched. That was his complaint of 2026-12-25 (Photo Booth closed, the keyboard came).
// A drag, a hold, an activation, a button by itself show nothing. Up, it goes when the field has lost the focus, when its window is gone, or
// a tap went to another window; a tap beside the field that leaves it the focus (a chat's history, Send, a list of suggestions) changes
// nothing.
//
// The text focus: whenever a text input context becomes active, in any program, AppKit has the process CursorUIViewService make a window for
// it (-[TUINSCursorUIController activate:]). So a new window of that process means that a field has just got the focus: no right is needed to
// see it and the application is not asked. Whether the window goes when the field loses the focus is not certain from the code: deactivate:
// takes it out of its host, which may keep it for the next one. "None" is therefore believed only in an application in which one was seen to go.
//
// The numbers are those of linux/osk in Y700-Next (gate.cpp, osk.cpp), measured on this tablet. Its lengths are in Linux's points,
// 1600 across the screen; here 1277 are, so they are 0.8 of those.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KA_TRAVEL 13.		// points: a finger that moved further was dragging
#define KA_HOLD 800.		// ms: a longer press is a hold
#define KA_NEAR_Y 38.		// from the field tapped last, points
#define KA_NEAR_X 560.
#define KA_DIRECT 120.		// ms: an editor's focus that came later came with another page, not with the finger (his 100, and a late timer)
#define KA_BLUR 100.		// ms: a field that was left has lost the focus by now
#define KA_KEPT 250.		// ms: and nothing took it up again since (his 200 after the last change)
#define KA_ROLL 700.		// ms after a drag in the same window: a tap may only stop what still scrolls
#define KA_LATE 1000.		// ms: a helper that has not answered at the last step is waited for until then
#define KA_LEFT 300.		// ms from another application's coming to the front to the question whether anything has the focus
#define KA_LAST 600.		// ms: his window for a slow program
#define KA_LEAVES 420.		// ms: a window that a tap sent to the Dock may be on the screen for so long, while the focus is elsewhere already

// When the evidence is looked at, ms after the lift. The last is the end. What is up stays until then.
static const double ka_steps[] = { 30, 60, 100, 160, 260, 420, KA_LAST };
#define KA_STEPS (sizeof(ka_steps) / sizeof(ka_steps[0]))
#define KA_ONCE 3		// a page whose focus is understood is asked here, if at all
#define KA_AGAIN 4		// the helper is asked once more here, for a button that turns into a field

// ---------------------------------------- fingers ----------------------------------------
// OPD2513 NativeHidInput Report 3: report id 3, then ten slots of six bytes (tip switch + touch valid, contact id, x, y, each
// 0 to 32767 along the panel's own axes), then the contact count byte. This replaces the Y700 TouchScreenHid.h layout: report id 1
// and eight slots. Track contact identity too: a report slot may be reused between samples.

struct ka_fingers {
	bool down, hard;	// hard: never a tap
	int slot;
	uint8_t contact;
	double at, x, y;	// of the press: ms; 0 to 1
	double far;		// points from it, the most
};

enum ka_touch { KA_NOTHING, KA_DOWN, KA_TAP, KA_END };	// the first finger went down; all are up again, after a tap or after anything else

// w, h: the panel in points as it lies at rotation 0.
static inline enum ka_touch ka_report(struct ka_fingers *f, const uint8_t *b, size_t n, double ms, double w, double h)
{
	int on = 0, slot = -1;

	if (n < 62 || b[0] != 3)
		return KA_NOTHING;
	for (int i = 0; i < 10; i++) {
		const uint8_t *p = b + 1 + 6 * i;

		if (p[0] & 1)		// Tip Switch (bit 0); Touch Valid (bit 1) is set for lift reports too
			on++, slot = i;
	}
	if (!on) {
		if (!f->down)
			return KA_NOTHING;
		f->down = false;
		return !f->hard && f->far <= KA_TRAVEL && ms - f->at <= KA_HOLD ? KA_TAP : KA_END;
	}
	const uint8_t *p = b + 1 + 6 * slot;
	const double x = (p[2] | p[3] << 8) / 32767., y = (p[4] | p[5] << 8) / 32767.;

	if (!f->down) {
		f->down = true;
		f->hard = on > 1;
		f->slot = slot;
		f->contact = p[1];
		f->at = ms;
		f->x = x;
		f->y = y;
		f->far = 0;
		return KA_DOWN;
	}
	if (on > 1 || slot != f->slot || p[1] != f->contact)
		f->hard = true;
	f->far = fmax(f->far, hypot((x - f->x) * w, (y - f->y) * h));
	return KA_NOTHING;
}

// The panel's 0 to 1 to the screen's, by CGDisplayRotation.
static inline void ka_turn(int rotation, double *x, double *y)
{
	const double u = *x, v = *y;

	switch (rotation) {
	case 90: *x = 1 - v, *y = u; break;
	case 180: *x = 1 - u, *y = 1 - v; break;
	case 270: *x = v, *y = 1 - u; break;
	}
}

// ---------------------------------------- the text focus ----------------------------------------

enum { KA_WINDOWS = 64 };	// one an application, at most a few; those beyond are not counted

struct ka_focus {
	bool secure;		// secure input is on: a password field
	int n;
	uint32_t window[KA_WINDOWS];	// CursorUIViewService's
};

static inline bool ka_there(const struct ka_focus *f) { return f->n > 0 || f->secure; }

static inline bool ka_came(const struct ka_focus *before, const struct ka_focus *now)
{
	if (now->secure && !before->secure)
		return true;
	for (int i = 0, k; i < now->n; i++) {
		for (k = 0; k < before->n && before->window[k] != now->window[i]; k++)
			;
		if (k == before->n)
			return true;
	}
	return false;
}

// ---------------------------------------- a tap ----------------------------------------

enum ka_kind {
	KA_NATIVE,	// AppKit's fields: the helper knows them
	KA_PAGE,	// a browser, Electron, Qt: draws its own, and a tap beside a field takes the focus away
	KA_EDITOR,	// a page that also gives its writing line the focus when a tap opens another page (Claude, ChatGPT)
	KA_CHAT,	// the writing line, at the window's lower edge, has the focus whatever is tapped
	KA_OFF,		// never by itself
};

struct ka_app {
	enum ka_kind kind;
	bool works;		// a field in it was seen to get the focus
	bool leaves;		// and to lose it: only then does it say anything that there is one, or none
	bool answers;		// the helper has found a field in it: in a page itself, in a chat's writing line
};

struct ka_tap {
	bool shell;		// the desktop, the Dock, the menu bar, our own: no tap on a program
	bool up;		// the keyboard is there
	bool active;		// its application was in front before the finger came, and no other window of it before this one
	bool aside;		// a menu: may lie over the field, takes no focus
	bool near;		// close to the field tapped last, in the same window
	bool found;		// that one was found by the helper, which would find it again
	bool low;		// where a chat's writing line is
	bool bar;		// where a browser has its tabs and buttons
	bool rolled;		// less than KA_ROLL after a drag in this window
	bool same;		// the window of the field tapped last
	bool kin;		// another one of the same program
	bool closed;		// at the last step: the window of the field tapped last is no longer on the screen
	bool gone;		// the window tapped is not, or the one a menu was opened over; or another program than before has come to the front
	struct ka_focus before;	// at the press
	bool asked, field;	// the helper has answered; with a field
};

// x, y from the window's top left. The lowest part of a chat, but not its list of names, where a tap on one low down is no wish to write.
static inline bool ka_low(double x, double y, double w, double h)
{
	return h - y <= fmin(200, fmax(80, .22 * h)) && (w < 620 || x > 310);
}

// Chrome's tabs, address and bookmarks take 110 points, Safari's 80.
static inline bool ka_bar(double y) { return y < 112; }

// A second window of the program before the one tapped? Not what belongs to that one: a list of suggestions, a search bar.
static inline bool ka_rival(double w, double h, double tapped_w, double tapped_h) { return w * h * 2 >= tapped_w * tapped_h; }

static inline bool ka_page(const struct ka_app *a) { return a->kind == KA_PAGE || a->kind == KA_EDITOR; }
static inline bool ka_sure(const struct ka_app *a) { return a->works && a->leaves; }

// Is the helper to be asked, at the lift (step -1) or at this step? A page builds its accessibility tree when somebody asks, and keeps it up
// to date from then on, which costs power: not where the text focus says it as well, and never while the keyboard is up there.
static inline bool ka_ask(const struct ka_tap *t, const struct ka_app *a, const struct ka_focus *now, int step)
{
	if (t->shell || t->field || a->kind == KA_OFF || (step >= 0 && step != KA_ONCE && step != KA_AGAIN))
		return false;
	if (!ka_page(a))
		return step < 0 || (step == KA_AGAIN && (!a->works || !t->asked || ka_came(&t->before, now)));
	if (!ka_sure(a))
		return step != KA_ONCE;
	// Only what had the focus before, or came to the front: a focus that comes speaks for itself.
	if (t->up || t->asked || !(step < 0 ? t->bar && ka_there(&t->before) : step == KA_ONCE && ka_there(now)))
		return false;
	return step < 0 || !t->active || a->kind == KA_EDITOR || !ka_came(&t->before, now);
}

// Why the keyboard is to come up, ms after the lift; NULL: nothing says so (yet).
static inline const char *ka_show(const struct ka_tap *t, const struct ka_app *a, const struct ka_focus *now, double ms)
{
	const bool sure = ka_sure(a), none = sure && !ka_there(now), late = ms >= KA_LAST;

	// A delayed main queue can run an old helper reply before its timeout block.
	if (ms > KA_LATE || t->shell || t->gone || a->kind == KA_OFF)
		return NULL;
	if (t->field)
		return "a field under the finger";
	if (ka_came(&t->before, now)) {
		// The helper found no field there: a button that turns into one, or one that sends the window away.
		if (t->active && a->kind != KA_CHAT && (ms <= KA_DIRECT || a->kind != KA_EDITOR) && (!t->asked || ka_page(a) || ms >= KA_LEAVES))
			return "the focus came with the tap";
	} else if (ka_page(a) && t->active && sure && !none && !t->up && !t->bar && !t->rolled && ms >= KA_KEPT && (!a->answers || (late && !t->asked))) {
		return "the field kept the focus";
	}
	if (ms < KA_BLUR || none || (t->rolled && a->kind == KA_PAGE) || !(ka_page(a) || (a->kind == KA_CHAT && !a->answers)))
		return NULL;
	if (t->near && !t->bar && (sure || !t->found || (late && !t->asked)))
		return "the place of the last field";
	return a->kind == KA_CHAT && t->low ? "where a chat is written" : NULL;
}

// Why it is to go, once the last step showed nothing; NULL: it stays.
static inline const char *ka_hide(const struct ka_tap *t, const struct ka_app *a, const struct ka_focus *now)
{
	if (t->shell)
		return NULL;
	if (t->closed)
		return "its window is gone";
	if (t->aside)
		return NULL;
	if (!t->same)
		return t->kin && ka_sure(a) && ka_there(now) && !ka_came(&t->before, now) ? NULL : "another window";
	if (ka_sure(a))
		return ka_there(now) ? NULL : "the field lost the focus";
	return ka_page(a) ? "beside the field" : NULL;
}

// A hidden panel can still have open letters. A menu, the keyboard itself, or a transient
// absence of focus does not give those letters to another application.
static inline bool ka_change_client(int *last, int pid, bool regular)
{
	if (!regular || pid <= 0)
		return false;
	const bool changed = *last && *last != pid;
	*last = pid;
	return changed;
}

// Another application is in front since KA_LEFT ms. Without a finger on a window (Command-Tab, the Dock, a program that ended) it stays if
// a field there has the focus.
static inline bool ka_gone(const struct ka_app *a, const struct ka_focus *now, double since_finger)
{
	return !(ka_sure(a) && ka_there(now) && since_finger > 800 + KA_LEFT);
}
