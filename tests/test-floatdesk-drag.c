/*
 * gowl - GObject Wayland Compositor
 * Copyright (C) 2026  Zach Podbielniak
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * A window dragged on a floating desktop, with the real floatdesk.so
 * and a real client (tests/macro-test-client.h): let go at the left
 * edge it snaps to the left half, at the top it maximizes, in the middle
 * it stays where it was dropped.
 *
 * floatdesk decided the drop from the button release, reading the grab
 * off the compositor.  Since the compositor ends a move on the last
 * release before any module is offered it (the grab owns the pointer
 * until every button is up), the release found no grab and nothing ever
 * snapped.  The drop is now ::interactive-ended's; the modules are
 * still offered every button of the drag, and this file checks that
 * too, through ::interactive-ended firing once per grab.
 *
 * test-floatdesk-module.c drives the module without a client; a drag
 * needs one, because a move resizes the window's surface.
 */

#include <linux/input-event-codes.h>
#include <wlr/types/wlr_cursor.h>

#include "macro-test-client.h"
#include "module/gowl-module.h"
#include "module/gowl-module-manager.h"

typedef struct {
	gint     ended;
	gint     mode;
	gboolean cancelled;
} Ended;

static void
on_ended(GowlCompositor *comp, GowlClient *c, gint mode, gdouble x,
         gdouble y, gboolean cancelled, gpointer data)
{
	Ended *e = data;

	(void)comp; (void)c; (void)x; (void)y;
	e->ended++;
	e->mode = mode;
	e->cancelled = cancelled;
}

/* No dock: it would scan the developer's installed desktop entries. */
static void
no_dock(GowlModuleManager *modules)
{
	GowlModule *fd = gowl_module_manager_find_module(modules, "floatdesk");
	GHashTable *settings = g_hash_table_new(g_str_hash, g_str_equal);

	g_assert_nonnull(fd);
	g_hash_table_insert(settings, (gpointer)"dock", (gpointer)"false");
	gowl_module_configure(fd, settings);
	g_hash_table_unref(settings);
}

static gboolean
up(Rig *r)
{
	static const gchar *const titles[] = { "dragged", NULL };
	static const gchar *const modules[] = {
		GOWL_TEST_MODULE_DIR "/floatdesk.so", NULL
	};
	g_autofree gchar *reply = NULL;

	rig_before_activate = no_dock;
	if (!rig_up(r, titles, NULL, modules))
		return FALSE;
	reply = gowl_compositor_run_command(r->compositor, "floatdesk-on");
	g_assert_nonnull(reply);
	g_assert_true(g_str_has_prefix(reply, "OK"));
	pump(r, 50);
	g_assert_true(r->win[0]->isfloating);
	return TRUE;
}

/* Presses on the window, starts a move, drags to @x,@y and lets go. */
static void
drag_to(Rig *r, gdouble x, gdouble y)
{
	GowlClient *c = r->win[0];
	gdouble sx = c->geom.x + 40, sy = c->geom.y + 40;
	gint i;

	gowl_compositor_inject_pointer_warp(r->compositor, sx, sy);
	pump(r, 20);
	gowl_compositor_inject_button(r->compositor, BTN_LEFT, TRUE);
	pump(r, 20);
	g_assert_true(gowl_compositor_begin_move(r->compositor, c));
	for (i = 1; i <= 10; i++) {
		gowl_compositor_inject_pointer_warp(r->compositor,
			sx + (x - sx) * i / 10.0, sy + (y - sy) * i / 10.0);
		pump(r, 5);
	}
	gowl_compositor_inject_button(r->compositor, BTN_LEFT, FALSE);
	pump(r, 60);   /* the snap is placed from an idle */
}

static void
test_edge_snaps(void)
{
	Rig r;
	Ended e = { 0, 0, FALSE };
	struct wlr_box w, before;
	GowlClient *c;

	if (!up(&r)) {
		rig_down(&r);
		return;
	}
	c = r.win[0];
	w = r.compositor->selmon->w;
	g_signal_connect(r.compositor, "interactive-ended",
	                 G_CALLBACK(on_ended), &e);

	/* The middle: it stays where it was let go, its size its own. */
	before = c->geom;
	drag_to(&r, w.x + w.width / 2, w.y + w.height / 2);
	g_assert_cmpint(e.ended, ==, 1);
	g_assert_cmpint(e.mode, ==, GOWL_CURSOR_MODE_MOVE);
	g_assert_false(e.cancelled);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	g_assert_cmpint(c->geom.width, ==, before.width);
	g_assert_cmpint(c->geom.height, ==, before.height);

	/* The left edge: the left half. */
	drag_to(&r, w.x + 2, w.y + w.height / 2);
	g_assert_cmpint(e.ended, ==, 2);
	g_assert_cmpint(c->geom.x, ==, w.x);
	g_assert_cmpint(c->geom.width, ==, w.width / 2);
	g_assert_cmpint(c->geom.height, ==, w.height);

	/* The top: maximized. */
	drag_to(&r, w.x + w.width / 2, w.y + 2);
	g_assert_cmpint(e.ended, ==, 3);
	g_assert_true(wlr_box_equal(&c->geom, &w));

	g_signal_handlers_disconnect_by_data(r.compositor, &e);
	rig_down(&r);
}

/* A window minimized mid-drag: the grab is abandoned, said once, as
 * cancelled, and nothing snaps. */
static void
test_abandoned_drag_is_cancelled(void)
{
	Rig r;
	Ended e = { 0, 0, FALSE };
	GowlClient *c;

	if (!up(&r)) {
		rig_down(&r);
		return;
	}
	c = r.win[0];
	g_signal_connect(r.compositor, "interactive-ended",
	                 G_CALLBACK(on_ended), &e);
	gowl_compositor_inject_pointer_warp(r.compositor, c->geom.x + 40,
	                                    c->geom.y + 40);
	pump(&r, 20);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 20);
	g_assert_true(gowl_compositor_begin_move(r.compositor, c));
	g_assert_true(gowl_compositor_minimize_client(r.compositor, c));
	g_assert_cmpint(e.ended, ==, 1);
	g_assert_true(e.cancelled);
	g_assert_null(r.compositor->grabbed_client);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 30);
	g_assert_cmpint(e.ended, ==, 1);
	g_signal_handlers_disconnect_by_data(r.compositor, &e);
	rig_down(&r);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *state = NULL;
	gint status;

	g_test_init(&argc, &argv, NULL);
	/* The module's saved modes go in a scratch file, never in the
	 * developer's $XDG_STATE_HOME. */
	dir = g_dir_make_tmp("gowl-floatdesk-drag-XXXXXX", NULL);
	g_assert_nonnull(dir);
	state = g_build_filename(dir, "floatdesk.yaml", NULL);
	g_setenv("GOWL_FLOATDESK_STATE", state, TRUE);
	g_test_add_func("/floatdesk-drag/edge-snaps", test_edge_snaps);
	g_test_add_func("/floatdesk-drag/abandoned-drag-is-cancelled",
	                test_abandoned_drag_is_cancelled);
	status = g_test_run();
	g_unlink(state);
	g_rmdir(dir);
	return status;
}
