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
 * test-selection-cleared.c -- a selection whose owner goes away is
 * announced as a change.
 *
 * wlroots drops the seat's selection when its source is destroyed (the
 * client that copied exited), through the seat's set_selection event and
 * no request.  The compositor announced only requests, so
 * clipboard-changed / primary-selection-changed never fired for it and
 * every listener -- the clipboard history, the bar, cmacs's kill-ring
 * sync -- went on describing a clipboard that no longer existed.
 *
 * A headless compositor; the sources are written here, set the way
 * on_request_set_sel() sets a client's, then destroyed.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_seat.h>

#include "gowl.h"
#include "core/gowl-core-private.h"

typedef struct {
	gchar             *runtime;
	GowlConfig        *config;
	GowlModuleManager *modules;
	GowlCompositor    *compositor;
	gint               clipboard;
	gint               primary;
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

static gboolean
rig_up(Rig *r)
{
	GError *error = NULL;

	memset(r, 0, sizeof(*r));
	r->runtime = g_build_filename(g_get_tmp_dir(), "gowl-selclear-XXXXXX",
	                              NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);

	r->config = gowl_config_new();
	gowl_config_set_lock_command(r->config, "");
	r->modules = gowl_module_manager_new();
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	gowl_compositor_set_module_manager(r->compositor, r->modules);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_test_message("no compositor: %s",
		               error != NULL ? error->message : "?");
		g_clear_error(&error);
		g_clear_object(&r->compositor);
		return FALSE;
	}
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

/* A client's source, as far as the seat can tell: it offers text and
   answers nothing. */
static void
src_send(struct wlr_data_source *source, const char *mime, int fd)
{
	(void)source;
	(void)mime;
	close(fd);
}

static void
src_destroy(struct wlr_data_source *source)
{
	g_free(source);
}

static const struct wlr_data_source_impl src_impl = {
	.send = src_send,
	.destroy = src_destroy,
};

static void
psrc_send(struct wlr_primary_selection_source *source, const char *mime,
          int fd)
{
	(void)source;
	(void)mime;
	close(fd);
}

static void
psrc_destroy(struct wlr_primary_selection_source *source)
{
	g_free(source);
}

static const struct wlr_primary_selection_source_impl psrc_impl = {
	.send = psrc_send,
	.destroy = psrc_destroy,
};

static void
count(GowlSeat *seat, gpointer data)
{
	(void)seat;
	(*(gint *)data)++;
}

static void
test_owner_gone_is_announced(void)
{
	Rig r;
	struct wlr_seat *seat;
	struct wlr_data_source *src;
	struct wlr_primary_selection_source *psrc;
	char **slot;

	RIG_OR_SKIP(&r);
	seat = r.compositor->wlr_seat;
	g_signal_connect(r.compositor->seat, "clipboard-changed",
	                 G_CALLBACK(count), &r.clipboard);
	g_signal_connect(r.compositor->seat, "primary-selection-changed",
	                 G_CALLBACK(count), &r.primary);

	src = g_new0(struct wlr_data_source, 1);
	wlr_data_source_init(src, &src_impl);
	slot = wl_array_add(&src->mime_types, sizeof(char *));
	*slot = g_strdup("text/plain");
	wlr_seat_set_selection(seat, src, wl_display_next_serial(seat->display));
	/* A set made this way is announced by whoever made it, not here */
	g_assert_cmpint(r.clipboard, ==, 0);

	/* The owner goes: the selection is gone, and that is said */
	wlr_data_source_destroy(src);
	g_assert_null(seat->selection_source);
	g_assert_cmpint(r.clipboard, ==, 1);
	g_assert_cmpint(r.primary, ==, 0);

	psrc = g_new0(struct wlr_primary_selection_source, 1);
	wlr_primary_selection_source_init(psrc, &psrc_impl);
	slot = wl_array_add(&psrc->mime_types, sizeof(char *));
	*slot = g_strdup("text/plain");
	wlr_seat_set_primary_selection(seat, psrc,
	                               wl_display_next_serial(seat->display));
	wlr_primary_selection_source_destroy(psrc);
	g_assert_null(seat->primary_selection_source);
	g_assert_cmpint(r.primary, ==, 1);
	g_assert_cmpint(r.clipboard, ==, 1);

	/* gowl's own set is announced once, not twice */
	gowl_seat_set_clipboard(r.compositor->seat, "copied");
	g_assert_cmpint(r.clipboard, ==, 2);

	rig_down(&r);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/selection/owner-gone-is-announced",
	                test_owner_gone_is_announced);
	return g_test_run();
}
