/* test-monitor-unplug.c -- a monitor kept past its unplug reads nothing
 * freed
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * `monitor-removed' is emitted from the wlr_output's destroy listener,
 * and wlroots frees the output as soon as that listener returns.  A
 * handler that keeps a reference on the GowlMonitor -- under cmacs EVERY
 * Lisp handler does, since it is copied off the dispatch thread and run
 * later on Emacs's -- used to hold a monitor whose `wlr_output' still
 * pointed at the freed output, and `gowl-monitor-info' walked its modes
 * list: a session crash on every unplug.
 *
 * A real headless compositor with two outputs.  One is destroyed while
 * a handler holds a reference to its monitor; afterwards:
 *
 *  - the monitor's wlr_output is NULL;
 *  - gowl_monitor_get_name() still answers the name the output had;
 *  - every other accessor answers "nothing" -- quietly: CRITICALs are
 *    fatal in this test, so a g_return_val_if_fail() on the way would
 *    fail it.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "module/gowl-module-manager.h"

typedef struct {
	gchar             *runtime;
	gchar             *parent;
	GowlConfig        *config;
	GowlModuleManager *modules;
	GowlCompositor    *compositor;
} Rig;

/* Drive the compositor's event loop for @ms milliseconds. */
static void
settle(Rig *r, gint ms)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < deadline)
		wl_event_loop_dispatch(r->compositor->event_loop, 5);
}

/* A private headless compositor with @n_outputs outputs, in a runtime
 * directory of its own so nothing reaches a live session. */
static gboolean
rig_up(Rig *r, gint n_outputs)
{
	const gchar *parent;
	GError      *error = NULL;
	gchar       *count;

	memset(r, 0, sizeof(*r));
	g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_FATAL_MASK);

	r->parent = g_strdup(g_getenv("XDG_RUNTIME_DIR"));
	parent = r->parent;
	if (parent == NULL || !g_file_test(parent, G_FILE_TEST_IS_DIR))
		parent = g_get_tmp_dir();
	r->runtime = g_build_filename(parent, "gowl-mon-unplug-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);
	count = g_strdup_printf("%d", n_outputs);
	g_setenv("WLR_HEADLESS_OUTPUTS", count, TRUE);
	g_free(count);

	r->modules = gowl_module_manager_new();
	r->config = gowl_config_new();
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	gowl_compositor_set_module_manager(r->compositor, r->modules);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_test_skip("no headless compositor here");
		g_clear_error(&error);
		return FALSE;
	}
	settle(r, 200);
	return TRUE;
}

static void
rig_down(Rig *r)
{
	if (r->compositor != NULL)
		g_object_unref(r->compositor);
	g_clear_object(&r->modules);
	g_clear_object(&r->config);
	if (r->runtime != NULL)
		g_rmdir(r->runtime);
	g_free(r->runtime);
	if (r->parent != NULL)
		g_setenv("XDG_RUNTIME_DIR", r->parent, TRUE);
	g_free(r->parent);
	memset(r, 0, sizeof(*r));
}

/* The handler: what cmacs's deferred closure does -- keep a ref. */
static void
on_monitor_removed(GowlCompositor *compositor, GowlMonitor *m,
                   gpointer data)
{
	GowlMonitor **kept = (GowlMonitor **)data;

	(void)compositor;
	/* During the emission the output is still there. */
	g_assert_nonnull(m->wlr_output);
	*kept = g_object_ref(m);
}

static void
kept_monitor_reads_nothing_freed(void)
{
	Rig r;
	GowlMonitor *going;
	GowlMonitor *kept = NULL;
	gchar *name;
	GowlOutputMode *cur;
	gulong id;

	if (!rig_up(&r, 2))
		return;
	g_assert_cmpuint(g_list_length(r.compositor->monitors), ==, 2);

	going = (GowlMonitor *)r.compositor->monitors->data;
	name = g_strdup(gowl_monitor_get_name(going));
	g_assert_nonnull(name);

	id = g_signal_connect(r.compositor, "monitor-removed",
	                      G_CALLBACK(on_monitor_removed), &kept);
	wlr_output_destroy(going->wlr_output);
	settle(&r, 100);
	g_signal_handler_disconnect(r.compositor, id);

	g_assert_nonnull(kept);
	g_assert_cmpuint(g_list_length(r.compositor->monitors), ==, 1);

	/* The output is gone, and the monitor says so. */
	g_assert_null(kept->wlr_output);
	g_assert_null(gowl_monitor_get_wlr_output(kept));

	/* Which output it was is still known. */
	g_assert_cmpstr(gowl_monitor_get_name(kept), ==, name);

	/* Every other accessor: nothing, and no CRITICAL on the way. */
	g_assert_null(gowl_monitor_get_modes(kept));
	cur = gowl_monitor_get_current_mode(kept);
	g_assert_null(cur);
	g_assert_false(gowl_monitor_get_enabled(kept));
	g_assert_cmpfloat(gowl_monitor_get_scale(kept), ==, 1.0);
	g_assert_cmpint(gowl_monitor_get_transform(kept), ==, 0);
	g_assert_false(gowl_monitor_hdr_display_capable(kept));
	g_assert_false(gowl_monitor_set_enabled(kept, TRUE));
	g_assert_false(gowl_monitor_set_scale(kept, 2.0));
	g_assert_false(gowl_monitor_set_mode(kept, 1920, 1080, 0));
	g_assert_false(gowl_monitor_set_position(kept, 0, 0));

	g_object_unref(kept);
	g_free(name);
	rig_down(&r);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/monitor-unplug/kept-monitor-reads-nothing-freed",
	                kept_monitor_reads_nothing_freed);

	return g_test_run();
}
