/* test-key-repeat.c -- a held key repeats only its own bind, safely
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A compositor bind repeats while its key is held: the press arms a
 * timer, and the timer runs the bind again with the keysyms the press
 * resolved to.  Two ways that went wrong, both driven here through the
 * real keyboard group of a headless compositor (wlr_keyboard_notify_key,
 * so the press goes through compositor_handle_key() exactly as a
 * keyboard's would):
 *
 *   - The keysyms were a POINTER into the xkb keymap.  A bind that
 *     replaces the keymap -- reload_config does, Super+Shift+r -- freed
 *     them under the armed timer, and the first repeat read freed
 *     memory (valgrind: 7 errors per hold).  Now they are copied, and a
 *     keymap change cancels the repeat.
 *   - Whether the bind may repeat (kb_repeat_ok) was left over from the
 *     last bind that ran, not this key.  A key taken by something else
 *     -- the embedder's intercept here; the InputCapture diversion to
 *     another machine takes the same path -- armed the timer, which
 *     then ran local binds for a key that was never a local bind.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <linux/input-event-codes.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_seat.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "gowl.h"
#include "core/gowl-core-private.h"

typedef struct {
	gchar             *runtime;
	GowlConfig        *config;
	GowlModuleManager *modules;
	GowlCompositor    *compositor;
	gint               custom_calls;
	gboolean           custom_reloads_keymap;
	gint               intercepted;
} Rig;

static void
pump(Rig *r, gint ms)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

	do {
		wl_event_loop_dispatch(
			wl_display_get_event_loop(r->compositor->wl_display), 1);
		wl_display_flush_clients(r->compositor->wl_display);
	} while (g_get_monotonic_time() < deadline);
}

/* A key on the group keyboard, the way a real keyboard reports it. */
static void
key(Rig *r, guint32 code, gboolean down)
{
	struct wlr_keyboard_key_event ev;

	memset(&ev, 0, sizeof ev);
	ev.time_msec = (guint32)(g_get_monotonic_time() / 1000);
	ev.keycode = code;
	ev.update_state = true;
	ev.state = down ? WL_KEYBOARD_KEY_STATE_PRESSED
	                : WL_KEYBOARD_KEY_STATE_RELEASED;
	wlr_keyboard_notify_key(&r->compositor->wlr_kb_group->keyboard, &ev);
}

static gboolean
on_custom(GowlCompositor *comp, const gchar *arg, gpointer data)
{
	Rig *r = data;

	(void)arg;
	r->custom_calls++;
	/* What reload_config does to the keyboard: a new keymap, the old
	 * one released. */
	if (r->custom_reloads_keymap)
		gowl_compositor_apply_keymap(comp);
	return TRUE;
}

static gboolean
on_intercept(GowlCompositor *comp, guint mods, guint keysym, guint keycode,
             gboolean pressed, gpointer data)
{
	Rig *r = data;

	(void)comp;
	(void)mods;
	(void)keycode;
	if (keysym != XKB_KEY_x)
		return FALSE;
	if (pressed)
		r->intercepted++;
	return TRUE;
}

static gboolean
rig_up(Rig *r)
{
	GError *error = NULL;

	memset(r, 0, sizeof(*r));
	r->runtime = g_build_filename(g_get_tmp_dir(), "gowl-repeat-XXXXXX",
	                              NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);

	r->config = gowl_config_new();
	gowl_config_set_lock_command(r->config, "");
	gowl_config_add_keybind_ex(r->config, GOWL_KEY_MOD_LOGO, XKB_KEY_r,
	                           GOWL_ACTION_CUSTOM, "(repeat)", NULL, NULL,
	                           0);
	r->modules = gowl_module_manager_new();
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	gowl_compositor_set_module_manager(r->compositor, r->modules);
	gowl_compositor_set_custom_action_handler(r->compositor, on_custom, r);
	gowl_compositor_set_key_intercept(r->compositor, on_intercept, r);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_test_message("no compositor: %s",
		               error != NULL ? error->message : "?");
		g_clear_error(&error);
		g_clear_object(&r->compositor);
		return FALSE;
	}
	/* 100 ms before the first repeat, then 25 a second. */
	wlr_keyboard_set_repeat_info(&r->compositor->wlr_kb_group->keyboard,
	                             25, 100);
	pump(r, 30);
	return TRUE;
}

static void
rig_down(Rig *r)
{
	if (r->compositor != NULL)
		pump(r, 10);
	g_clear_object(&r->compositor);
	g_clear_object(&r->modules);
	g_clear_object(&r->config);
	g_rmdir(r->runtime);
	g_free(r->runtime);
}

#define RIG_OR_SKIP(r) \
	G_STMT_START { \
		if (!rig_up(r)) { \
			g_test_skip("no headless compositor here"); \
			rig_down(r); \
			return; \
		} \
	} G_STMT_END

/*
 * Control: an ordinary bind held down repeats.  Without this the two
 * cases below could pass by repeat simply never working.
 */
static void
test_bind_repeats(void)
{
	Rig r;

	RIG_OR_SKIP(&r);

	key(&r, KEY_LEFTMETA, TRUE);
	key(&r, KEY_R, TRUE);
	g_assert_cmpint(r.custom_calls, ==, 1);
	g_assert_cmpint(r.compositor->kb_nsyms, >, 0);
	pump(&r, 300);
	key(&r, KEY_R, FALSE);
	key(&r, KEY_LEFTMETA, FALSE);
	g_assert_cmpint(r.custom_calls, >, 1);

	rig_down(&r);
}

/*
 * The bind replaces the keymap while its own key is held.  The repeat
 * must not outlive the keymap it was armed against.
 */
static void
test_keymap_change_cancels_repeat(void)
{
	Rig r;

	RIG_OR_SKIP(&r);
	r.custom_reloads_keymap = TRUE;

	key(&r, KEY_LEFTMETA, TRUE);
	key(&r, KEY_R, TRUE);
	g_assert_cmpint(r.custom_calls, ==, 1);
	g_assert_cmpint(r.compositor->kb_nsyms, ==, 0);
	pump(&r, 300);
	g_assert_cmpint(r.custom_calls, ==, 1);
	key(&r, KEY_R, FALSE);
	key(&r, KEY_LEFTMETA, FALSE);

	rig_down(&r);
}

/*
 * A bind ran and its key came up; then a key the intercept takes is
 * held.  Nothing may repeat: that key never matched a bind.
 */
static void
test_other_key_does_not_repeat_a_bind(void)
{
	Rig r;
	gint calls;

	RIG_OR_SKIP(&r);

	key(&r, KEY_LEFTMETA, TRUE);
	key(&r, KEY_R, TRUE);
	key(&r, KEY_R, FALSE);
	key(&r, KEY_LEFTMETA, FALSE);
	g_assert_cmpint(r.custom_calls, ==, 1);
	calls = r.custom_calls;

	key(&r, KEY_X, TRUE);
	g_assert_cmpint(r.intercepted, ==, 1);
	g_assert_cmpint(r.compositor->kb_nsyms, ==, 0);
	pump(&r, 300);
	key(&r, KEY_X, FALSE);
	g_assert_cmpint(r.custom_calls, ==, calls);

	rig_down(&r);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/key-repeat/bind-repeats", test_bind_repeats);
	g_test_add_func("/key-repeat/keymap-change-cancels-repeat",
	                test_keymap_change_cancels_repeat);
	g_test_add_func("/key-repeat/other-key-does-not-repeat-a-bind",
	                test_other_key_does_not_repeat_a_bind);

	return g_test_run();
}
