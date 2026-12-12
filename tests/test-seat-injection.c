/*
 * gowl - GObject Wayland Compositor
 * Copyright (C) 2026  Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * test-seat-injection.c - Synthetic keys as a real client receives them.
 *
 * A real Wayland client (tests/macro-test-client.h) records every key
 * with the modifiers, the locks and the keymap it arrived under, so
 * each case checks what an application would actually have typed.
 *
 * Covers:
 *   - gowl_seat_send_key() takes the XKB keycode it documents (9 is
 *     Escape) and refuses one below 8;
 *   - gowl_seat_send_text() types shifted characters with Shift in
 *     wl_keyboard.modifiers, never as a raw KEY_LEFTSHIFT, and without
 *     a locked Caps Lock;
 *   - targeted delivery (gowl_compositor_send_key_to_client()) does not
 *     inherit the real keyboard's Caps Lock;
 *   - a virtual keyboard that is not the input method's (wtype) has its
 *     keys forwarded in its OWN keymap, and its modifiers requests
 *     reach the client; destroyed with keys down, nothing stays down;
 *   - the embedder's key intercept (cmacs's prefix keys and sticky ESC)
 *     still runs while the focused surface inhibits shortcuts;
 *   - a release whose press went to the client goes to the client even
 *     after an input method has grabbed the keyboard in between;
 *   - and a press whose release never came through (the lock took it)
 *     leaves no record behind: the key's next press and release both
 *     go to the grab.
 */

#include <linux/input-event-codes.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_input_method_v2.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>

#include "macro-test-client.h"
#include "gowl-wlroots-compat.h"

static const gchar * const one_window[] = { "target", NULL };

/*
 * Keys handed to an input method's grab, counted.  libgowl calls
 * wlr_input_method_keyboard_grab_v2_send_key() through its PLT, so this
 * definition in the test program wins over wlroots' own -- which a
 * hand-made grab with no client resource could not survive.
 */
static gint grab_keys;

void
wlr_input_method_keyboard_grab_v2_send_key(
	struct wlr_input_method_keyboard_grab_v2 *grab,
	uint32_t                                  time,
	uint32_t                                  key,
	uint32_t                                  state
){
	(void)grab; (void)time; (void)key; (void)state;
	grab_keys++;
}

static struct wlr_keyboard_impl fake_keyboard_impl;

/* The client's view of the keys so far, under the lock. */
static KeySeen
key_at(
	Rig  *r,
	gint  i
){
	KeySeen k;

	g_mutex_lock(&r->client.lock);
	g_assert_cmpint(i, <, r->client.n_keys);
	k = r->client.keys[i];
	g_mutex_unlock(&r->client.lock);
	return k;
}

static guint32
group_mask(
	Rig         *r,
	const gchar *name
){
	struct xkb_keymap *keymap;
	xkb_mod_index_t idx;

	keymap = r->compositor->wlr_kb_group->keyboard.keymap;
	idx = xkb_keymap_mod_get_index(keymap, name);
	g_assert_cmpuint(idx, !=, XKB_MOD_INVALID);
	return (guint32)1 << idx;
}

static gboolean
rig_one(Rig *r)
{
	if (!rig_up(r, one_window, NULL, NULL)) {
		rig_down(r);
		return FALSE;
	}
	focus_window(r, 0);
	reset_keys(r);
	return TRUE;
}

/* ── gowl_seat_send_key: XKB in, evdev out ──────────────────────── */

static void
test_send_key_is_xkb(void)
{
	Rig r;
	GowlSeat *seat;

	if (!rig_one(&r))
		return;
	seat = gowl_compositor_get_seat(r.compositor);

	/* What cmacs-gowl-focus.el sends for ESC.  It used to reach the
	   client as evdev 9: the `8' key. */
	gowl_seat_send_key(seat, 9, TRUE);
	gowl_seat_send_key(seat, 9, FALSE);
	g_assert_cmpint(await_keys(&r, 2), ==, 2);
	g_assert_cmpuint(key_at(&r, 0).key, ==, KEY_ESC);
	g_assert_cmpuint(key_at(&r, 0).state, ==, WL_KEYBOARD_KEY_STATE_PRESSED);
	g_assert_cmpuint(key_at(&r, 1).key, ==, KEY_ESC);

	/* Below 8 there is no evdev code: nothing is sent. */
	reset_keys(&r);
	gowl_seat_send_key(seat, 7, TRUE);
	g_assert_cmpint(await_keys(&r, 1), ==, 0);
	rig_down(&r);
}

/* ── gowl_seat_send_text: shifted, and Caps Lock off ────────────── */

static void
test_send_text_shifts_through_modifiers(void)
{
	Rig r;
	GowlSeat *seat;
	guint32 shift;
	guint32 caps;
	gint i;

	if (!rig_one(&r))
		return;
	seat = gowl_compositor_get_seat(r.compositor);
	shift = group_mask(&r, XKB_MOD_NAME_SHIFT);
	caps = group_mask(&r, XKB_MOD_NAME_CAPS);

	/* Caps Lock on, on the real keyboard: injected text must not
	   inherit it. */
	gowl_compositor_set_lock_state(r.compositor, 1, -1);
	pump(&r, 20);
	reset_keys(&r);

	gowl_seat_send_text(seat, "Hi!");
	g_assert_cmpint(await_keys(&r, 6), ==, 6);
	for (i = 0; i < 6; i++) {
		/* never a raw Shift key: modifiers come from the event */
		g_assert_cmpuint(key_at(&r, i).key, !=, KEY_LEFTSHIFT);
		g_assert_cmpuint(key_at(&r, i).locked & caps, ==, 0);
	}
	g_assert_cmpuint(key_at(&r, 0).key, ==, KEY_H);
	g_assert_cmpuint(key_at(&r, 0).mods & shift, ==, shift);
	g_assert_cmpuint(key_at(&r, 2).key, ==, KEY_I);
	g_assert_cmpuint(key_at(&r, 2).mods & shift, ==, 0);
	g_assert_cmpuint(key_at(&r, 4).key, ==, KEY_1);
	g_assert_cmpuint(key_at(&r, 4).mods & shift, ==, shift);

	/* ...and the client is given the real modifiers back: Caps Lock
	   locked again, nothing depressed. */
	pump(&r, 20);
	g_mutex_lock(&r.client.lock);
	g_assert_cmpuint(r.client.mods, ==, 0);
	g_assert_cmpuint(r.client.locked & caps, ==, caps);
	g_mutex_unlock(&r.client.lock);

	gowl_compositor_set_lock_state(r.compositor, 0, -1);
	rig_down(&r);
}

/* ── targeted delivery: no inherited Caps Lock ──────────────────── */

static void
test_targeted_key_ignores_caps_lock(void)
{
	Rig r;
	guint32 caps;

	if (!rig_one(&r))
		return;
	caps = group_mask(&r, XKB_MOD_NAME_CAPS);
	gowl_compositor_set_lock_state(r.compositor, 1, -1);
	pump(&r, 20);
	reset_keys(&r);

	g_assert_true(gowl_compositor_send_key_to_client(r.compositor,
		r.win[0], KEY_A, 0));
	g_assert_cmpint(await_keys(&r, 2), ==, 2);
	g_assert_cmpuint(key_at(&r, 0).key, ==, KEY_A);
	g_assert_cmpuint(key_at(&r, 0).locked & caps, ==, 0);

	gowl_compositor_set_lock_state(r.compositor, 0, -1);
	rig_down(&r);
}

/* ── a virtual keyboard's own keymap and modifiers ──────────────── */

static struct wlr_virtual_keyboard_v1 *
virtual_keyboard_new(
	Rig         *r,
	const gchar *layout
){
	struct wlr_virtual_keyboard_manager_v1 *mgr;
	struct wlr_virtual_keyboard_v1 *vkb;
	struct xkb_rule_names names;
	struct xkb_context *ctx;
	struct xkb_keymap *keymap;

	mgr = gowl_text_input_virtual_keyboard_manager(r->compositor);
	g_assert_nonnull(mgr);
	vkb = g_new0(struct wlr_virtual_keyboard_v1, 1);
	fake_keyboard_impl.name = "gowl-test-virtual-keyboard";
	wlr_keyboard_init(&vkb->keyboard, &fake_keyboard_impl, "wtype");
	vkb->seat = r->compositor->wlr_seat;
	wl_list_init(&vkb->link);

	/* The keymap the client uploaded, which is not the group's */
	memset(&names, 0, sizeof names);
	names.layout = layout;
	ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	keymap = xkb_keymap_new_from_names(ctx, &names,
	                                   XKB_KEYMAP_COMPILE_NO_FLAGS);
	g_assert_nonnull(keymap);
	wlr_keyboard_set_keymap(&vkb->keyboard, keymap);
	xkb_keymap_unref(keymap);
	xkb_context_unref(ctx);

	wl_signal_emit_mutable(&mgr->events.new_virtual_keyboard, vkb);
	return vkb;
}

static void
virtual_keyboard_key(
	struct wlr_virtual_keyboard_v1 *vkb,
	guint32                         keycode,
	gboolean                        pressed
){
	struct wlr_keyboard_key_event ev;

	memset(&ev, 0, sizeof ev);
	ev.time_msec = (guint32)(g_get_monotonic_time() / 1000);
	ev.keycode = keycode;
	ev.update_state = true;
	ev.state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
	                   : WL_KEYBOARD_KEY_STATE_RELEASED;
	wlr_keyboard_notify_key(&vkb->keyboard, &ev);
}

static void
virtual_keyboard_free(struct wlr_virtual_keyboard_v1 *vkb)
{
	wlr_keyboard_finish(&vkb->keyboard);
	g_free(vkb);
}

static void
test_virtual_keyboard_own_keymap(void)
{
	struct wlr_virtual_keyboard_v1 *vkb;
	KeySeen k;
	gchar *keymap;
	Rig r;

	if (!rig_one(&r))
		return;
	vkb = virtual_keyboard_new(&r, "fr");
	pump(&r, 20);
	reset_keys(&r);

	virtual_keyboard_key(vkb, KEY_Q, TRUE);
	virtual_keyboard_key(vkb, KEY_Q, FALSE);
	g_assert_cmpint(await_keys(&r, 2), ==, 2);
	k = key_at(&r, 0);
	g_assert_cmpuint(k.key, ==, KEY_Q);

	/* The keymap the client read it in is the virtual keyboard's
	   (French), not the group's (us): through the group, KEY_Q would
	   have been `q', where the French keyboard's is `a'. */
	g_mutex_lock(&r.client.lock);
	keymap = g_strdup(r.client.keymap);
	g_mutex_unlock(&r.client.lock);
	g_assert_nonnull(keymap);
	g_assert_nonnull(strstr(keymap, "xkb_symbols \"pc_fr"));
	g_free(keymap);

	virtual_keyboard_free(vkb);
	pump(&r, 20);
	rig_down(&r);
}

static void
test_virtual_keyboard_modifiers(void)
{
	struct wlr_virtual_keyboard_v1 *vkb;
	struct xkb_keymap *keymap;
	guint32 ctrl;
	Rig r;

	if (!rig_one(&r))
		return;
	vkb = virtual_keyboard_new(&r, "us");
	keymap = vkb->keyboard.keymap;
	ctrl = (guint32)1 << xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_CTRL);
	pump(&r, 20);
	reset_keys(&r);

	/* `wtype -M ctrl c': Ctrl as a modifiers request, then the key */
	wlr_keyboard_notify_modifiers(&vkb->keyboard, ctrl, 0, 0, 0);
	virtual_keyboard_key(vkb, KEY_C, TRUE);
	virtual_keyboard_key(vkb, KEY_C, FALSE);
	g_assert_cmpint(await_keys(&r, 2), ==, 2);
	g_assert_cmpuint(key_at(&r, 0).key, ==, KEY_C);
	g_assert_cmpuint(key_at(&r, 0).mods & ctrl, ==, ctrl);

	/* Gone with Ctrl and a key still down: the key comes up, and the
	   client is given the real keyboard's modifiers back. */
	reset_keys(&r);
	virtual_keyboard_key(vkb, KEY_X, TRUE);
	virtual_keyboard_free(vkb);
	g_assert_cmpint(await_keys(&r, 2), ==, 2);
	g_assert_cmpuint(key_at(&r, 1).key, ==, KEY_X);
	g_assert_cmpuint(key_at(&r, 1).state, ==,
	                 WL_KEYBOARD_KEY_STATE_RELEASED);
	pump(&r, 20);
	g_mutex_lock(&r.client.lock);
	g_assert_cmpuint(r.client.mods, ==, 0);
	g_mutex_unlock(&r.client.lock);
	g_assert_cmpuint(
		wlr_keyboard_get_modifiers(&r.compositor->wlr_kb_group->keyboard)
		& WLR_MODIFIER_CTRL, ==, 0);
	rig_down(&r);
}

/* ── the embedder's intercept is outside the inhibitor ──────────── */

static gint intercepted;

static gboolean
intercept_escape(
	GowlCompositor *compositor,
	guint           modifiers,
	guint           keysym,
	guint           keycode,
	gboolean        pressed,
	gpointer        user_data
){
	(void)compositor; (void)modifiers; (void)keycode; (void)pressed;
	(void)user_data;
	if (keysym != XKB_KEY_Escape)
		return FALSE;
	intercepted++;
	return TRUE;
}

static void
test_intercept_outside_inhibitor(void)
{
	struct wlr_keyboard_shortcuts_inhibitor_v1 inh;
	Rig r;

	if (!rig_one(&r))
		return;
	g_assert_nonnull(r.compositor->shortcuts_inhibit_mgr);

	/* The focused window holds an active inhibitor, as a VM console
	   or an RDP viewer would. */
	memset(&inh, 0, sizeof inh);
	inh.surface = gowl_client_get_wlr_surface(r.win[0]);
	inh.active = true;
	wl_list_insert(&r.compositor->shortcuts_inhibit_mgr->inhibitors,
	               &inh.link);
	g_assert_true(gowl_shortcuts_inhibited(r.compositor));

	intercepted = 0;
	gowl_compositor_set_key_intercept(r.compositor, intercept_escape, NULL);
	gowl_compositor_inject_key(r.compositor, KEY_ESC, TRUE);
	gowl_compositor_inject_key(r.compositor, KEY_ESC, FALSE);
	/* Sticky ESC and the prefix keys still reach the embedder... */
	g_assert_cmpint(intercepted, ==, 2);
	/* ...and the key it took went nowhere else. */
	g_assert_cmpint(await_keys(&r, 1), ==, 0);

	/* A key it does not take still goes to the inhibiting window. */
	gowl_compositor_inject_key(r.compositor, KEY_A, TRUE);
	gowl_compositor_inject_key(r.compositor, KEY_A, FALSE);
	g_assert_cmpint(await_keys(&r, 2), ==, 2);

	gowl_compositor_set_key_intercept(r.compositor, NULL, NULL);
	wl_list_remove(&inh.link);
	rig_down(&r);
}

/* ── a release follows its press past an input method's grab ────── */

static void
test_release_follows_press_past_grab(void)
{
	struct wlr_input_method_manager_v2 *mgr;
	struct wlr_input_method_v2 *im;
	struct wlr_input_method_keyboard_grab_v2 *grab;
	Rig r;

	if (!rig_one(&r))
		return;
	mgr = gowl_text_input_input_method_manager(r.compositor);
	g_assert_nonnull(mgr);

	/* Tab goes down with no input method: the client gets it. */
	gowl_compositor_inject_key(r.compositor, KEY_TAB, TRUE);
	g_assert_cmpint(await_keys(&r, 1), ==, 1);

	/* Focus moved into a text field; an input method came up and
	   grabbed the keyboard -- all before Tab came up. */
	im = g_new0(struct wlr_input_method_v2, 1);
	wl_signal_init(&im->events.commit);
	wl_signal_init(&im->events.new_popup_surface);
	wl_signal_init(&im->events.grab_keyboard);
	wl_signal_init(&im->events.destroy);
#if GOWL_HAVE_WLROOTS_0_20
	wl_signal_emit_mutable(&mgr->events.new_input_method, im);
#else
	wl_signal_emit_mutable(&mgr->events.input_method, im);
#endif
	grab = g_new0(struct wlr_input_method_keyboard_grab_v2, 1);
	grab->input_method = im;
	grab->keyboard = &r.compositor->wlr_kb_group->keyboard;
	im->keyboard_grab = grab;

	/* Its release goes where its press went.  It used to go to the
	   grab, leaving the client holding Tab -- repeating it. */
	gowl_compositor_inject_key(r.compositor, KEY_TAB, FALSE);
	g_assert_cmpint(await_keys(&r, 2), ==, 2);
	g_assert_cmpuint(key_at(&r, 1).key, ==, KEY_TAB);
	g_assert_cmpuint(key_at(&r, 1).state, ==,
	                 WL_KEYBOARD_KEY_STATE_RELEASED);

	im->keyboard_grab = NULL;
	wl_signal_emit_mutable(&im->events.destroy, im);
	g_free(grab);
	g_free(im);
	rig_down(&r);
}

/* ── a release the lock took leaves no record ───────────────────── */

/* Takes Tab's release and nothing else. */
static gboolean
swallow_tab_release(
	GowlCompositor *compositor,
	guint           modifiers,
	guint           keysym,
	guint           keycode,
	gboolean        pressed,
	gpointer        user_data
){
	(void)compositor; (void)modifiers; (void)keycode; (void)user_data;
	return keysym == XKB_KEY_Tab && !pressed;
}

static void
test_lock_taken_release_leaves_no_record(void)
{
	struct wlr_input_method_manager_v2 *mgr;
	struct wlr_input_method_v2 *im;
	struct wlr_input_method_keyboard_grab_v2 *grab;
	Rig r;

	if (!rig_one(&r))
		return;
	mgr = gowl_text_input_input_method_manager(r.compositor);
	g_assert_nonnull(mgr);

	/* Tab goes down with no input method: the client gets it, and the
	   press is recorded as the client's. */
	gowl_compositor_inject_key(r.compositor, KEY_TAB, TRUE);
	g_assert_cmpint(await_keys(&r, 1), ==, 1);

	/* The session locks with Tab held; it comes up under the lock,
	   which takes the release. */
	gowl_compositor_set_locked(r.compositor, TRUE);
	gowl_compositor_inject_key(r.compositor, KEY_TAB, FALSE);
	gowl_compositor_set_locked(r.compositor, FALSE);
	pump(&r, 20);
	reset_keys(&r);

	/* Later an input method grabs the keyboard. */
	im = g_new0(struct wlr_input_method_v2, 1);
	wl_signal_init(&im->events.commit);
	wl_signal_init(&im->events.new_popup_surface);
	wl_signal_init(&im->events.grab_keyboard);
	wl_signal_init(&im->events.destroy);
#if GOWL_HAVE_WLROOTS_0_20
	wl_signal_emit_mutable(&mgr->events.new_input_method, im);
#else
	wl_signal_emit_mutable(&mgr->events.input_method, im);
#endif
	grab = g_new0(struct wlr_input_method_keyboard_grab_v2, 1);
	grab->input_method = im;
	grab->keyboard = &r.compositor->wlr_kb_group->keyboard;
	im->keyboard_grab = grab;

	/* Tab again: both halves go to the grab.  The stale record sent
	   the release to the client instead, and the input method, with a
	   press and no release, held Tab. */
	grab_keys = 0;
	gowl_compositor_inject_key(r.compositor, KEY_TAB, TRUE);
	gowl_compositor_inject_key(r.compositor, KEY_TAB, FALSE);
	g_assert_cmpint(grab_keys, ==, 2);
	g_assert_cmpint(await_keys(&r, 1), ==, 0);

	/* The same with no lock: the release is swallowed on its way (as
	   a hotkey's or a release bind's is), and only the key's next
	   press can tell the record is stale. */
	im->keyboard_grab = NULL;
	gowl_compositor_inject_key(r.compositor, KEY_TAB, TRUE);
	g_assert_cmpint(await_keys(&r, 1), ==, 1);
	gowl_compositor_set_key_intercept(r.compositor, swallow_tab_release,
	                                  NULL);
	gowl_compositor_inject_key(r.compositor, KEY_TAB, FALSE);
	gowl_compositor_set_key_intercept(r.compositor, NULL, NULL);
	pump(&r, 20);
	reset_keys(&r);
	im->keyboard_grab = grab;
	grab_keys = 0;
	gowl_compositor_inject_key(r.compositor, KEY_TAB, TRUE);
	gowl_compositor_inject_key(r.compositor, KEY_TAB, FALSE);
	g_assert_cmpint(grab_keys, ==, 2);
	g_assert_cmpint(await_keys(&r, 1), ==, 0);

	im->keyboard_grab = NULL;
	wl_signal_emit_mutable(&im->events.destroy, im);
	g_free(grab);
	g_free(im);
	rig_down(&r);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/seat-injection/send-key-is-xkb",
	                test_send_key_is_xkb);
	g_test_add_func("/seat-injection/send-text-shifts-through-modifiers",
	                test_send_text_shifts_through_modifiers);
	g_test_add_func("/seat-injection/targeted-key-ignores-caps-lock",
	                test_targeted_key_ignores_caps_lock);
	g_test_add_func("/seat-injection/virtual-keyboard-own-keymap",
	                test_virtual_keyboard_own_keymap);
	g_test_add_func("/seat-injection/virtual-keyboard-modifiers",
	                test_virtual_keyboard_modifiers);
	g_test_add_func("/seat-injection/intercept-outside-inhibitor",
	                test_intercept_outside_inhibitor);
	g_test_add_func("/seat-injection/release-follows-press-past-grab",
	                test_release_follows_press_past_grab);
	g_test_add_func("/seat-injection/lock-taken-release-leaves-no-record",
	                test_lock_taken_release_leaves_no_record);

	return g_test_run();
}
