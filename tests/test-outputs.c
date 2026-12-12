/* test-outputs.c -- outputs that are off stay off, and nothing goes there
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Bug hunt 3, area outputs.  A real headless compositor with two or
 * three outputs, and the paths that used to treat an output that is off
 * (lid shut, `wlr-randr --off', `enabled: false') or blanked (DPMS) the
 * wrong way:
 *
 *  - a mode set on an output that is off switched it on, outside the
 *    layout; now the mode is kept for when it comes back;
 *  - a scale of 0, a negative one or NaN reached output->scale;
 *  - focus-monitor walked the list raw and selected a dark output;
 *  - a blanked output was "absent", so the windows and the selection
 *    of an output unplugged beside it went nowhere.
 *
 * CRITICALs are fatal: a g_return_if_fail() on the way fails the test.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <xkbcommon/xkbcommon-keysyms.h>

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
 * directory of its own so nothing reaches a live session.  F9 is bound
 * to focus-monitor +1. */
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
	r->runtime = g_build_filename(parent, "gowl-outputs-XXXXXX", NULL);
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
	gowl_config_add_keybind_full(r->config, GOWL_KEY_MOD_LOGO, XKB_KEY_F9,
	                             GOWL_ACTION_FOCUS_MONITOR, "+1",
	                             "next monitor");
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	gowl_compositor_set_module_manager(r->compositor, r->modules);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_test_skip("no headless compositor here");
		g_clear_error(&error);
		return FALSE;
	}
	settle(r, 200);
	if ((gint)g_list_length(r->compositor->monitors) != n_outputs) {
		g_test_skip("the headless backend made the wrong output count");
		return FALSE;
	}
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

static GowlMonitor *
nth_monitor(Rig *r, guint n)
{
	return (GowlMonitor *)g_list_nth_data(r->compositor->monitors, n);
}

/* A mode set on an output that is off keeps it off, and is the mode it
 * comes back in.  It used to commit enabled=TRUE with the mode: the
 * output lit up outside the layout, holding nothing. */
static void
mode_on_off_output_waits(void)
{
	Rig r;
	GowlMonitor *m;

	if (!rig_up(&r, 2))
		return;
	m = nth_monitor(&r, 1);

	g_assert_true(gowl_compositor_set_output_enabled(r.compositor, m,
	                                                 FALSE));
	g_assert_false(m->wlr_output->enabled);
	g_assert_false(m->in_layout);

	g_assert_true(gowl_monitor_set_mode(m, 800, 600, 0));
	g_assert_false(m->wlr_output->enabled);
	g_assert_false(gowl_monitor_is_usable(m));

	g_assert_true(gowl_compositor_set_output_enabled(r.compositor, m,
	                                                 TRUE));
	g_assert_true(m->wlr_output->enabled);
	g_assert_true(m->in_layout);
	g_assert_cmpint(m->wlr_output->width, ==, 800);
	g_assert_cmpint(m->wlr_output->height, ==, 600);

	/* And enabling one that is already on leaves its mode alone. */
	g_assert_true(gowl_monitor_set_mode(m, 1024, 768, 0));
	g_assert_true(gowl_compositor_set_output_enabled(r.compositor, m,
	                                                 TRUE));
	g_assert_cmpint(m->wlr_output->width, ==, 1024);
	g_assert_cmpint(m->wlr_output->height, ==, 768);

	rig_down(&r);
}

/* 0, a negative scale and NaN never reach the output. */
static void
scale_out_of_range_refused(void)
{
	Rig r;
	GowlMonitor *m;

	if (!rig_up(&r, 1))
		return;
	m = nth_monitor(&r, 0);

	g_assert_true(gowl_monitor_set_scale(m, 2.0));
	g_assert_cmpfloat(m->wlr_output->scale, ==, 2.0f);

	g_assert_false(gowl_monitor_set_scale(m, 0.0));
	g_assert_false(gowl_monitor_set_scale(m, -1.0));
	g_assert_false(gowl_monitor_set_scale(m, 1e-9));
	g_assert_false(gowl_monitor_set_scale(m, NAN));
	g_assert_false(gowl_monitor_set_scale(m, 100.0));
	g_assert_cmpfloat(m->wlr_output->scale, ==, 2.0f);

	rig_down(&r);
}

/* focus-monitor passes over an output that is switched off. */
static void
focus_monitor_skips_dark_output(void)
{
	Rig r;
	GowlMonitor *a, *b, *c;

	if (!rig_up(&r, 3))
		return;
	a = nth_monitor(&r, 0);
	b = nth_monitor(&r, 1);
	c = nth_monitor(&r, 2);

	g_assert_true(gowl_compositor_set_output_enabled(r.compositor, b,
	                                                 FALSE));
	r.compositor->selmon = a;
	g_assert_true(gowl_compositor_dispatch_keybind(r.compositor,
	                                               GOWL_KEY_MOD_LOGO,
	                                               XKB_KEY_F9));
	g_assert_true(r.compositor->selmon == c);
	g_assert_true(gowl_compositor_dispatch_keybind(r.compositor,
	                                               GOWL_KEY_MOD_LOGO,
	                                               XKB_KEY_F9));
	g_assert_true(r.compositor->selmon == a);

	rig_down(&r);
}

/* A blanked (DPMS) output takes the selection of an output unplugged
 * beside it; it used to count as absent, leaving no selection at all. */
static void
blanked_output_is_a_home(void)
{
	Rig r;
	GowlMonitor *a, *b;

	if (!rig_up(&r, 2))
		return;
	a = nth_monitor(&r, 0);
	b = nth_monitor(&r, 1);

	gowl_compositor_set_monitor_powered(r.compositor, b, FALSE);
	g_assert_true(b->powered_off);
	g_assert_true(gowl_monitor_is_usable(b));

	r.compositor->selmon = a;
	wlr_output_destroy(a->wlr_output);
	settle(&r, 50);

	g_assert_cmpuint(g_list_length(r.compositor->monitors), ==, 1);
	g_assert_true(r.compositor->selmon == b);

	rig_down(&r);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/outputs/mode-on-off-output-waits",
	                mode_on_off_output_waits);
	g_test_add_func("/outputs/scale-out-of-range-refused",
	                scale_out_of_range_refused);
	g_test_add_func("/outputs/focus-monitor-skips-dark-output",
	                focus_monitor_skips_dark_output);
	g_test_add_func("/outputs/blanked-output-is-a-home",
	                blanked_output_is_a_home);

	return g_test_run();
}
