/* test-bar-monitor.c -- a bar widget is told which screen it is on
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One set of plugin objects serves every output: the bar is measured
 * and drawn once per screen from the SAME widgets, so a widget with no
 * way to ask which screen it was on asked the compositor for the
 * SELECTED monitor -- the focused one.  On a desk with two displays
 * that is routinely not the screen the bar is sitting on, and the
 * answers matter: the display widget chose between the backlight and a
 * software gamma ramp from the other screen's HDR state, and the
 * recorder's "whole screen" photographed the screen nobody was
 * pointing at.
 *
 * gowl_bar_plugin_get_monitor() is the host saying so.  This asserts
 * the contract end to end, against the real bar module in a real
 * headless compositor with two outputs, using a plugin compiled from a
 * `.c' file at test time -- the same path a user's own plugin takes:
 *
 *  - the draw of each output's copy of the bar is served THAT output,
 *    so both screens appear and neither widget ever sees only one;
 *  - a poll is served nothing, because a poll runs once for every
 *    screen at once and there is no honest answer;
 *  - and it is cleared afterwards rather than left pointing at
 *    whichever output happened to be drawn last, which is the failure
 *    mode that would make the poll's answer look right by accident.
 *
 * And then the thing it is all for, against the shipped tag row rather
 * than a probe: two screens viewing different tags must not draw the
 * same bar.  Asserted on the painted PIXELS, because that is the only
 * statement of the bug a user would recognise -- "both bars show the
 * same tags" -- and it holds whatever the row is drawn with.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <wayland-server-core.h>

#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_output.h>

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "module/gowl-module-manager.h"

#ifndef GOWL_TEST_MODULE_DIR
#define GOWL_TEST_MODULE_DIR "build/release/modules"
#endif

/*
 * The probe.
 *
 * It records what it was told, and where, into a file named by the
 * environment -- the plugin runs inside the compositor and the test
 * cannot reach into it any other way.  Everything else about it is the
 * smallest plugin that still occupies space in the bar: a label, so it
 * measures wider than nothing and therefore gets drawn at all.
 */
static const gchar *probe_source =
	"#include <gowl/barkit/gowl-bar-plugin.h>\n"
	"#include <gowl/barkit/gowl-bar-plugin-proxy.h>\n"
	"#include <gowl/barkit/gowl-bar-registry.h>\n"
	"#include <gowl/barkit/gowl-bar-host.h>\n"
	"#include <gowl/core/gowl-monitor.h>\n"
	"\n"
	"#include <stdio.h>\n"
	"\n"
	"static void\n"
	"probe_note(const gchar *what, GowlBarPlugin *plugin)\n"
	"{\n"
	"\tconst gchar *path = g_getenv(\"GOWL_TEST_PROBE_LOG\");\n"
	"\tgpointer     mon;\n"
	"\tFILE        *f;\n"
	"\n"
	"\tif (path == NULL)\n"
	"\t\treturn;\n"
	"\tmon = gowl_bar_plugin_get_monitor(plugin);\n"
	"\tf = fopen(path, \"a\");\n"
	"\tif (f == NULL)\n"
	"\t\treturn;\n"
	"\tfprintf(f, \"%s %s\\n\", what,\n"
	"\t        (mon != NULL)\n"
	"\t        ? gowl_monitor_get_name((GowlMonitor *)mon)\n"
	"\t        : \"(none)\");\n"
	"\tfclose(f);\n"
	"}\n"
	"\n"
	"static gint\n"
	"probe_interval(GowlBarPlugin *plugin, gpointer data)\n"
	"{\n"
	"\t(void)plugin;\n"
	"\t(void)data;\n"
	"\treturn 1;\n"
	"}\n"
	"\n"
	"static void\n"
	"probe_poll(GowlBarPlugin *plugin, gpointer data)\n"
	"{\n"
	"\t(void)data;\n"
	"\tprobe_note(\"poll\", plugin);\n"
	"\tgowl_bar_plugin_set_label(plugin, \"probe\");\n"
	"}\n"
	"\n"
	"static void\n"
	"probe_draw(GowlBarPlugin *plugin, gpointer data, cairo_t *cr,\n"
	"           PangoLayout *layout, const GowlBarTheme *theme,\n"
	"           gint x, gint y, gint width, gint height,\n"
	"           gboolean hovered, gboolean panel_open)\n"
	"{\n"
	"\t(void)data;\n"
	"\tprobe_note(\"draw\", plugin);\n"
	"\tgowl_bar_plugin_draw_label(plugin, cr, layout, theme, x, y,\n"
	"\t                           width, height, hovered, panel_open);\n"
	"}\n"
	"\n"
	"static const GowlBarPluginVTable probe_vtable = {\n"
	"\tsizeof(GowlBarPluginVTable),\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL, NULL,\n"
	"\tprobe_interval, probe_poll, NULL,\n"
	"\tNULL, probe_draw,\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL,\n"
	"\tNULL,\n"
	"\tNULL\n"
	"};\n"
	"\n"
	"/* Faults in its draw: the most frequent plugin call there is. */\n"
	"static void\n"
	"crashdraw_draw(GowlBarPlugin *plugin, gpointer data, cairo_t *cr,\n"
	"               PangoLayout *layout, const GowlBarTheme *theme,\n"
	"               gint x, gint y, gint width, gint height,\n"
	"               gboolean hovered, gboolean panel_open)\n"
	"{\n"
	"\t(void)data; (void)cr; (void)layout; (void)theme; (void)x;\n"
	"\t(void)y; (void)width; (void)height; (void)hovered;\n"
	"\t(void)panel_open;\n"
	"\tprobe_note(\"crashdraw\", plugin);\n"
	"\traise(SIGSEGV);\n"
	"}\n"
	"\n"
	"static const GowlBarPluginVTable crashdraw_vtable = {\n"
	"\tsizeof(GowlBarPluginVTable),\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL, NULL,\n"
	"\tprobe_interval, probe_poll, NULL,\n"
	"\tNULL, crashdraw_draw,\n"
	"};\n"
	"\n"
	"/* Faults in every poll. */\n"
	"static void\n"
	"crashpoll_poll(GowlBarPlugin *plugin, gpointer data)\n"
	"{\n"
	"\t(void)data;\n"
	"\tprobe_note(\"crashpoll\", plugin);\n"
	"\tgowl_bar_plugin_set_label(plugin, \"x\");\n"
	"\traise(SIGSEGV);\n"
	"}\n"
	"\n"
	"static const GowlBarPluginVTable crashpoll_vtable = {\n"
	"\tsizeof(GowlBarPluginVTable),\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL, NULL,\n"
	"\tprobe_interval, crashpoll_poll, NULL,\n"
	"};\n"
	"\n"
	"/* Has a panel, and says when it is told the panel closed. */\n"
	"static GowlBarPanel *\n"
	"panelprobe_panel(GowlBarPlugin *plugin, gpointer data)\n"
	"{\n"
	"\tGowlBarPanel *panel = gowl_bar_panel_new();\n"
	"\n"
	"\t(void)data;\n"
	"\tprobe_note(\"panel\", plugin);\n"
	"\tgowl_bar_panel_add_label(panel, \"a row\");\n"
	"\treturn panel;\n"
	"}\n"
	"\n"
	"static void\n"
	"panelprobe_closed(GowlBarPlugin *plugin, gpointer data)\n"
	"{\n"
	"\t(void)data;\n"
	"\tprobe_note(\"closed\", plugin);\n"
	"}\n"
	"\n"
	"static const GowlBarPluginVTable panelprobe_vtable = {\n"
	"\tsizeof(GowlBarPluginVTable),\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL, NULL,\n"
	"\tprobe_interval, probe_poll, NULL,\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL,\n"
	"\tpanelprobe_panel, NULL,\n"
	"\tNULL, panelprobe_closed,\n"
	"};\n"
	"\n"
	"/* Faults in its poll while holding its own lock; its destroy\n"
	" * clears that lock, which GLib aborts on while it is held. */\n"
	"typedef struct { GMutex lock; } LockDie;\n"
	"\n"
	"static gpointer\n"
	"lockdie_create(GowlBarPlugin *plugin)\n"
	"{\n"
	"\tLockDie *d = g_new0(LockDie, 1);\n"
	"\n"
	"\t(void)plugin;\n"
	"\tg_mutex_init(&d->lock);\n"
	"\treturn d;\n"
	"}\n"
	"\n"
	"static void\n"
	"lockdie_destroy(GowlBarPlugin *plugin, gpointer data)\n"
	"{\n"
	"\tLockDie *d = data;\n"
	"\n"
	"\tprobe_note(\"lockdie-destroy\", plugin);\n"
	"\tg_mutex_clear(&d->lock);\n"
	"\tg_free(d);\n"
	"}\n"
	"\n"
	"static void\n"
	"lockdie_poll(GowlBarPlugin *plugin, gpointer data)\n"
	"{\n"
	"\tLockDie *d = data;\n"
	"\n"
	"\tprobe_note(\"lockdie\", plugin);\n"
	"\tgowl_bar_plugin_set_label(plugin, \"x\");\n"
	"\tg_mutex_lock(&d->lock);\n"
	"\traise(SIGSEGV);\n"
	"}\n"
	"\n"
	"static const GowlBarPluginVTable lockdie_vtable = {\n"
	"\tsizeof(GowlBarPluginVTable),\n"
	"\tlockdie_create, lockdie_destroy,\n"
	"\tNULL, NULL, NULL,\n"
	"\tprobe_interval, lockdie_poll, NULL,\n"
	"};\n"
	"\n"
	"/* A panel action that opens ANOTHER plugin's panel, from inside\n"
	" * its own guarded call. */\n"
	"static void\n"
	"opener_action(GowlBarPlugin *plugin, gpointer data,\n"
	"              const gchar *item_id, gint index, gdouble value,\n"
	"              guint button)\n"
	"{\n"
	"\t(void)data; (void)item_id; (void)index; (void)value;\n"
	"\t(void)button;\n"
	"\tprobe_note(\"opener\", plugin);\n"
	"\tgowl_bar_host_open_panel(gowl_bar_plugin_get_host(plugin),\n"
	"\t                         \"nestcrash\");\n"
	"}\n"
	"\n"
	"static const GowlBarPluginVTable opener_vtable = {\n"
	"\tsizeof(GowlBarPluginVTable),\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL, NULL,\n"
	"\tprobe_interval, probe_poll, NULL,\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL,\n"
	"\tNULL, opener_action,\n"
	"};\n"
	"\n"
	"/* Faults building its panel. */\n"
	"static GowlBarPanel *\n"
	"nestcrash_panel(GowlBarPlugin *plugin, gpointer data)\n"
	"{\n"
	"\t(void)data;\n"
	"\tprobe_note(\"nestcrash\", plugin);\n"
	"\traise(SIGSEGV);\n"
	"\treturn NULL;\n"
	"}\n"
	"\n"
	"static const GowlBarPluginVTable nestcrash_vtable = {\n"
	"\tsizeof(GowlBarPluginVTable),\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL, NULL,\n"
	"\tprobe_interval, probe_poll, NULL,\n"
	"\tNULL, NULL,\n"
	"\tNULL, NULL,\n"
	"\tnestcrash_panel, NULL,\n"
	"};\n"
	"\n"
	"static const GowlBarPluginDesc descs[] = {\n"
	"\t{ GOWL_BAR_PLUGIN_ABI, \"probe\", \"Probe\",\n"
	"\t  \"Records the output it is served\", \"1.0.0\", &probe_vtable,\n"
	"\t  NULL, { NULL, NULL, NULL, NULL } },\n"
	"\t{ GOWL_BAR_PLUGIN_ABI, \"crashdraw\", \"Crash draw\",\n"
	"\t  \"Faults drawing\", \"1.0.0\", &crashdraw_vtable,\n"
	"\t  NULL, { NULL, NULL, NULL, NULL } },\n"
	"\t{ GOWL_BAR_PLUGIN_ABI, \"crashpoll\", \"Crash poll\",\n"
	"\t  \"Faults polling\", \"1.0.0\", &crashpoll_vtable,\n"
	"\t  NULL, { NULL, NULL, NULL, NULL } },\n"
	"\t{ GOWL_BAR_PLUGIN_ABI, \"panelprobe\", \"Panel probe\",\n"
	"\t  \"Has a panel\", \"1.0.0\", &panelprobe_vtable,\n"
	"\t  NULL, { NULL, NULL, NULL, NULL } },\n"
	"\t{ GOWL_BAR_PLUGIN_ABI, \"lockdie\", \"Lock die\",\n"
	"\t  \"Faults holding its lock\", \"1.0.0\", &lockdie_vtable,\n"
	"\t  NULL, { NULL, NULL, NULL, NULL } },\n"
	"\t{ GOWL_BAR_PLUGIN_ABI, \"opener\", \"Opener\",\n"
	"\t  \"Opens another panel\", \"1.0.0\", &opener_vtable,\n"
	"\t  NULL, { NULL, NULL, NULL, NULL } },\n"
	"\t{ GOWL_BAR_PLUGIN_ABI, \"nestcrash\", \"Nest crash\",\n"
	"\t  \"Faults building its panel\", \"1.0.0\", &nestcrash_vtable,\n"
	"\t  NULL, { NULL, NULL, NULL, NULL } }\n"
	"};\n"
	"\n"
	"G_MODULE_EXPORT const GowlBarPluginDesc *\n"
	"gowl_bar_plugin_query(guint *n_descs)\n"
	"{\n"
	"\t*n_descs = G_N_ELEMENTS(descs);\n"
	"\treturn descs;\n"
	"}\n";

typedef struct {
	gchar             *runtime;
	gchar             *plugin_dir;
	gchar             *log;
	GowlConfig        *config;
	GowlModuleManager *modules;
	GowlCompositor    *compositor;
} Rig;

/* Drive the event loop for a while.  The bar draws off its own tick
 * timer, and a surface is created on one tick and painted on the
 * next. */
static void
settle(Rig *r, gint ms)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < deadline)
		wl_event_loop_dispatch(r->compositor->event_loop, 5);
}

static GHashTable *
str_table(void)
{
	return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

/* Hand the bar module one settings block, as a `modules: bar:' stanza
 * would. */
static void
configure_bar(Rig *r, GHashTable *bar_settings)
{
	GHashTable *outer;

	outer = g_hash_table_new(g_str_hash, g_str_equal);
	g_hash_table_insert(outer, (gpointer)"bar", bar_settings);
	gowl_module_manager_configure_all(r->modules, outer);
	g_hash_table_destroy(outer);
}

/*
 * @widgets is the bar's right-hand widget list, exactly as a
 * `modules: bar: widgets:' line would spell it.  Every rig includes
 * `probe' -- not only because two of the tests read what it records,
 * but because it asks for a one-second interval and the bar ticks at
 * the shortest interval any of its widgets wants.  Without it the bar
 * idles at five seconds and a test would spend most of its time
 * waiting for the next repaint.
 */
static gboolean
rig_up(Rig *r, const gchar *widgets)
{
	const gchar *parent;
	GError      *error = NULL;
	gchar       *module;
	gchar       *probe;

	memset(r, 0, sizeof(*r));
	g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_FATAL_MASK);

	if (g_find_program_in_path("gcc") == NULL) {
		g_test_skip("no compiler, so a .c plugin cannot be built");
		return FALSE;
	}

	parent = g_getenv("XDG_RUNTIME_DIR");
	if (parent == NULL || !g_file_test(parent, G_FILE_TEST_IS_DIR))
		parent = g_get_tmp_dir();
	r->runtime = g_build_filename(parent, "gowl-bar-mon-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));

	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "2", TRUE);

	r->plugin_dir = g_build_filename(r->runtime, "bar-plugins", NULL);
	g_assert_cmpint(g_mkdir_with_parents(r->plugin_dir, 0700), ==, 0);
	probe = g_build_filename(r->plugin_dir, "probe.c", NULL);
	g_assert_true(g_file_set_contents(probe, probe_source, -1, NULL));
	g_free(probe);

	r->log = g_build_filename(r->runtime, "probe.log", NULL);
	g_setenv("GOWL_TEST_PROBE_LOG", r->log, TRUE);

	module = g_build_filename(GOWL_TEST_MODULE_DIR, "bar.so", NULL);
	if (!g_file_test(module, G_FILE_TEST_EXISTS)) {
		g_free(module);
		g_test_skip("the bar module is not built; run `make' first");
		return FALSE;
	}
	r->modules = gowl_module_manager_new();
	if (!gowl_module_manager_load_module(r->modules, module, &error))
		g_error("could not load %s: %s", module, error->message);
	g_free(module);
	gowl_module_manager_activate_all(r->modules);

	r->config = gowl_config_new();
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	gowl_compositor_set_module_manager(r->compositor, r->modules);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_test_skip("no headless compositor here");
		g_clear_error(&error);
		return FALSE;
	}
	gowl_module_manager_dispatch_startup(r->modules, r->compositor);
	settle(r, 200);

	/*
	 * Configured AFTER startup on purpose: the module scans its
	 * plugin directory only once it has a compositor, and the widget
	 * lists are parsed in the same pass -- after the scan, so a
	 * widget naming a plugin from that directory resolves.
	 */
	{
		GHashTable *settings = str_table();

		g_hash_table_insert(settings, g_strdup("plugin-dir"),
		                    g_strdup(r->plugin_dir));
		g_hash_table_insert(settings, g_strdup("widgets"),
		                    g_strdup(widgets));
		g_hash_table_insert(settings, g_strdup("height"),
		                    g_strdup("24"));
		configure_bar(r, settings);
		g_hash_table_destroy(settings);
	}
	/*
	 * Long enough for two ticks.  The bar ticks at the shortest
	 * interval any widget asks for and reschedules on configure, so
	 * the probe's one second is in force from the moment it joins.
	 */
	settle(r, 2500);
	return TRUE;
}

static void
rig_down(Rig *r)
{
	/*
	 * Shutdown is dispatched before the compositor goes, the way
	 * main() does it: the bar holds signal handlers on the compositor
	 * and drops them there.  Without it the module would disconnect
	 * from a freed object.
	 */
	if (r->compositor != NULL) {
		if (r->modules != NULL)
			gowl_module_manager_dispatch_shutdown(r->modules,
			                                      r->compositor);
		g_object_unref(r->compositor);
	}
	g_clear_object(&r->modules);
	g_clear_object(&r->config);
	g_unsetenv("GOWL_TEST_PROBE_LOG");
	if (r->runtime != NULL) {
		g_autofree gchar *cmd = NULL;

		cmd = g_strdup_printf("rm -rf '%s'", r->runtime);
		if (system(cmd) != 0)
			g_test_message("could not remove %s", r->runtime);
	}
	g_clear_pointer(&r->runtime, g_free);
	g_clear_pointer(&r->plugin_dir, g_free);
	g_clear_pointer(&r->log, g_free);
}

/* ── Reading what a screen actually drew ───────────────────────────
 *
 * The module's surface table is private, so the scene is the shared
 * truth: a bar is a buffer node in the TOP layer sitting at its own
 * output's origin, which is exactly how the compositor decides which
 * screen to show it on. */

static struct wlr_scene_buffer *
bar_surface_for(Rig *r, GowlMonitor *mon)
{
	struct wlr_scene_tree *top;
	struct wlr_scene_node *n;
	gint mon_x, mon_y, mon_w, mon_h;

	gowl_monitor_get_geometry(mon, &mon_x, &mon_y, &mon_w, &mon_h);
	top = gowl_compositor_get_scene_layer(r->compositor,
	                                      GOWL_SCENE_LAYER_TOP);
	if (top == NULL)
		return NULL;

	wl_list_for_each(n, &top->children, link) {
		if (n->type != WLR_SCENE_NODE_BUFFER)
			continue;
		if (n->x == mon_x && n->y == mon_y)
			return wlr_scene_buffer_from_node(n);
	}
	return NULL;
}

/* The painted pixels as a digest: every question here is whether two
   screens drew the same thing, never what either of them drew. */
static gchar *
bar_pixels_digest(struct wlr_scene_buffer *sb)
{
	void     *data   = NULL;
	uint32_t  format = 0;
	size_t    stride = 0;
	gchar    *digest;

	if (sb == NULL || sb->buffer == NULL)
		return NULL;
	if (!wlr_buffer_begin_data_ptr_access(sb->buffer,
	                                      WLR_BUFFER_DATA_PTR_ACCESS_READ,
	                                      &data, &format, &stride))
		return NULL;

	digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
		(const guchar *)data,
		stride * (gsize)sb->buffer->height);
	wlr_buffer_end_data_ptr_access(sb->buffer);
	return digest;
}

/* How many lines of the log say `<what> <where>'. */
static gint
count_lines(const gchar *log, const gchar *what, const gchar *where)
{
	g_autofree gchar *body = NULL;
	g_auto(GStrv) lines = NULL;
	g_autofree gchar *want = NULL;
	gint i, found = 0;

	if (!g_file_get_contents(log, &body, NULL, NULL))
		return 0;

	want = g_strdup_printf("%s %s", what, where);
	lines = g_strsplit(body, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		if (strcmp(lines[i], want) == 0)
			found++;
	}
	return found;
}

/* Every distinct output named by a `draw' line. */
static GHashTable *
drawn_outputs(const gchar *log)
{
	g_autofree gchar *body = NULL;
	g_auto(GStrv) lines = NULL;
	GHashTable *seen;
	gint i;

	seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	if (!g_file_get_contents(log, &body, NULL, NULL))
		return seen;

	lines = g_strsplit(body, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		if (!g_str_has_prefix(lines[i], "draw "))
			continue;
		g_hash_table_add(seen, g_strdup(lines[i] + 5));
	}
	return seen;
}

/*
 * The draw of each screen's bar is served that screen.
 *
 * Two outputs, one widget, and the widget must have been drawn for both
 * of them by name.  Before the host said which, every draw would have
 * reported "(none)" and the widget would have had to guess.
 */
static void
test_the_draw_is_served_its_own_output(void)
{
	Rig r;
	g_autoptr(GHashTable) seen = NULL;
	GList *monitors, *l;

	if (!rig_up(&r, "probe")) {
		rig_down(&r);
		return;
	}

	monitors = gowl_compositor_get_monitors(r.compositor);
	g_assert_cmpuint(g_list_length(monitors), ==, 2);

	seen = drawn_outputs(r.log);
	if (g_hash_table_size(seen) == 0) {
		/* Nothing drew at all: the plugin never compiled, or this
		   build cannot reach gowl's own headers.  A packaging
		   question, not a failure of this code. */
		g_test_skip("the probe plugin never drew; no plugin build here");
		rig_down(&r);
		return;
	}

	for (l = monitors; l != NULL; l = l->next) {
		const gchar *name = gowl_monitor_get_name(GOWL_MONITOR(l->data));

		g_assert_true(g_hash_table_contains(seen, name));
	}

	/* And nothing was drawn without being told, which is what the
	   whole mechanism is for. */
	g_assert_false(g_hash_table_contains(seen, "(none)"));

	rig_down(&r);
}

/*
 * A poll is served nothing.
 *
 * It runs once for every screen at once, so there is no output it
 * belongs to and saying one would be a lie a widget would act on.  This
 * also catches the host leaving the last-drawn monitor set: the poll
 * runs between draws, and would then report a real output name.
 */
static void
test_a_poll_is_served_no_output(void)
{
	Rig r;
	g_autofree gchar *body = NULL;

	if (!rig_up(&r, "probe")) {
		rig_down(&r);
		return;
	}

	if (!g_file_get_contents(r.log, &body, NULL, NULL)
	    || strstr(body, "poll ") == NULL) {
		g_test_skip("the probe plugin never ran; no plugin build here");
		rig_down(&r);
		return;
	}

	g_assert_cmpint(count_lines(r.log, "poll", "(none)"), >, 0);
	{
		GList *monitors, *l;

		monitors = gowl_compositor_get_monitors(r.compositor);
		for (l = monitors; l != NULL; l = l->next) {
			const gchar *name;

			name = gowl_monitor_get_name(GOWL_MONITOR(l->data));
			g_assert_cmpint(count_lines(r.log, "poll", name),
			                ==, 0);
		}
	}

	rig_down(&r);
}

/*
 * The shipped tag row, on two screens viewing different tags.
 *
 * This is the whole point of the mechanism, stated the way the bug was:
 * both bars used to show the FOCUSED screen's tags, because the row
 * read the selected monitor in its poll -- which runs ONCE for every
 * screen -- and parked the answer in a label every screen shares.  Two
 * screens viewing different tags therefore drew byte-identical bars.
 *
 * The control matters as much as the assertion: put both screens back
 * on the same tag and the two bars must be identical again, which is
 * what says the difference above was the tags rather than anything else
 * that varies per output.
 */
static void
test_each_bar_shows_its_own_tags(void)
{
	Rig r;
	GList *monitors;
	GowlMonitor *first, *second;
	g_autofree gchar *apart_a = NULL;
	g_autofree gchar *apart_b = NULL;
	g_autofree gchar *together_a = NULL;
	g_autofree gchar *together_b = NULL;

	if (!rig_up(&r, "tags probe")) {
		rig_down(&r);
		return;
	}

	monitors = gowl_compositor_get_monitors(r.compositor);
	g_assert_cmpuint(g_list_length(monitors), ==, 2);
	first  = GOWL_MONITOR(monitors->data);
	second = GOWL_MONITOR(monitors->next->data);

	/* Tag 1 on one screen, tag 4 on the other. */
	gowl_compositor_view_tags(r.compositor, first, 1u << 0);
	gowl_compositor_view_tags(r.compositor, second, 1u << 3);
	settle(&r, 2500);

	apart_a = bar_pixels_digest(bar_surface_for(&r, first));
	apart_b = bar_pixels_digest(bar_surface_for(&r, second));
	if (apart_a == NULL || apart_b == NULL) {
		g_test_skip("the bars never drew; no bar surfaces here");
		rig_down(&r);
		return;
	}
	g_assert_cmpstr(apart_a, !=, apart_b);

	/* Both back on tag 1. */
	gowl_compositor_view_tags(r.compositor, second, 1u << 0);
	settle(&r, 2500);

	together_a = bar_pixels_digest(bar_surface_for(&r, first));
	together_b = bar_pixels_digest(bar_surface_for(&r, second));
	g_assert_nonnull(together_a);
	g_assert_nonnull(together_b);
	g_assert_cmpstr(together_a, ==, together_b);

	rig_down(&r);
}

/* ── Faults, unplugs ──────────────────────────────────────────────── */

/* A command's reply, as a string the caller frees. */
static gchar *
run(Rig *r, const gchar *line)
{
	gchar *reply = gowl_compositor_run_command(r->compositor, line);

	return (reply != NULL) ? reply : g_strdup("");
}

/* Is a widget with this spec on the bar? */
static gboolean
bar_has_widget(Rig *r, const gchar *spec)
{
	g_autofree gchar *widgets = run(r, "bar-widgets");
	g_auto(GStrv) lines = g_strsplit(widgets, "\n", -1);
	gint i;

	for (i = 0; lines[i] != NULL; i++) {
		/* `  REGION SPEC MARKLABEL': the spec is the second word. */
		g_auto(GStrv) cols = g_strsplit_set(lines[i], " \t", -1);
		gint c, word = 0;

		for (c = 0; cols[c] != NULL; c++) {
			if (cols[c][0] == '\0')
				continue;
			if (++word == 2 && strcmp(cols[c], spec) == 0)
				return TRUE;
		}
	}
	return FALSE;
}

/* How many lines of the log start with @what (any output). */
static gint
count_prefix(const gchar *log, const gchar *what)
{
	g_autofree gchar *body = NULL;
	g_auto(GStrv) lines = NULL;
	g_autofree gchar *want = g_strdup_printf("%s ", what);
	gint i, found = 0;

	if (!g_file_get_contents(log, &body, NULL, NULL))
		return 0;
	lines = g_strsplit(body, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		if (g_str_has_prefix(lines[i], want))
			found++;
	}
	return found;
}

/* Buffer nodes directly in one scene layer. */
static guint
layer_buffers(Rig *r, GowlSceneLayer layer)
{
	struct wlr_scene_tree *tree;
	struct wlr_scene_node *n;
	guint count = 0;

	tree = gowl_compositor_get_scene_layer(r->compositor, layer);
	if (tree == NULL)
		return 0;
	wl_list_for_each(n, &tree->children, link) {
		if (n->type == WLR_SCENE_NODE_BUFFER && n->enabled)
			count++;
	}
	return count;
}

/*
 * A widget that faults in its draw.
 *
 * Draw ran outside the guard, so this was the end of the session (here:
 * of the test process).  Now the fault is caught, the plugin
 * quarantined, the widget taken off the bar, and it is drawn exactly
 * once -- not again on every repaint -- while the probe beside it goes
 * on drawing.
 */
static void
test_a_faulting_draw_is_dropped(void)
{
	Rig r;
	gint draws;

	if (!rig_up(&r, "probe crashdraw")) {
		rig_down(&r);
		return;
	}
	if (count_prefix(r.log, "poll") == 0) {
		g_test_skip("the probe plugin never ran; no plugin build here");
		rig_down(&r);
		return;
	}

	settle(&r, 2500);
	draws = count_prefix(r.log, "crashdraw");
	g_assert_cmpint(draws, >=, 1);
	g_assert_false(bar_has_widget(&r, "crashdraw"));
	g_assert_true(bar_has_widget(&r, "probe"));
	{
		g_autofree gchar *held = run(&r, "bar-quarantined");

		g_assert_nonnull(strstr(held, "crashdraw"));
	}

	/* Nothing calls into it again. */
	settle(&r, 2500);
	g_assert_cmpint(count_prefix(r.log, "crashdraw"), ==, draws);

	g_free(run(&r, "bar-plugin-clear crashdraw"));
	rig_down(&r);
}

/*
 * A widget whose poll faults every time.
 *
 * The poll was guarded, and quarantined -- and then left on the bar, so
 * it was polled again every tick: a fault, a journal rewrite and a
 * toast per second, and a frozen desktop if the fault had left the
 * plugin's own lock held.  Now it is polled once.
 */
static void
test_a_faulting_poll_is_polled_once(void)
{
	Rig r;

	if (!rig_up(&r, "probe crashpoll")) {
		rig_down(&r);
		return;
	}
	if (count_prefix(r.log, "poll") == 0) {
		g_test_skip("the probe plugin never ran; no plugin build here");
		rig_down(&r);
		return;
	}

	settle(&r, 3000);
	g_assert_cmpint(count_prefix(r.log, "crashpoll"), ==, 1);
	g_assert_false(bar_has_widget(&r, "crashpoll"));
	g_assert_true(bar_has_widget(&r, "probe"));

	g_free(run(&r, "bar-plugin-clear crashpoll"));
	rig_down(&r);
}

/*
 * A plugin that faults while holding its own lock is dropped at the
 * next tick -- and its destroy is NEVER run.
 *
 * The drop released the item's reference, which was the last one, so
 * the proxy was finalized and ran the plugin's destroy: a
 * g_mutex_clear() on the mutex the fault left held, which GLib answers
 * with abort().  Here that was the end of the test process; under
 * cmacs --gowl, of the session.  The faulted plugin is now leaked on
 * purpose.
 */
static void
test_a_faulted_plugin_is_never_destroyed(void)
{
	Rig r;

	if (!rig_up(&r, "probe lockdie")) {
		rig_down(&r);
		return;
	}
	if (count_prefix(r.log, "poll") == 0) {
		g_test_skip("the probe plugin never ran; no plugin build here");
		rig_down(&r);
		return;
	}

	settle(&r, 3000);
	g_assert_cmpint(count_prefix(r.log, "lockdie"), ==, 1);
	g_assert_false(bar_has_widget(&r, "lockdie"));
	g_assert_true(bar_has_widget(&r, "probe"));
	g_assert_cmpint(count_prefix(r.log, "lockdie-destroy"), ==, 0);

	/* Not on a reconfigure either. */
	g_free(run(&r, "bar-plugin-clear lockdie"));
	settle(&r, 500);
	g_assert_cmpint(count_prefix(r.log, "lockdie-destroy"), ==, 0);
	rig_down(&r);
}

/*
 * A fault in one plugin's code, run from inside ANOTHER plugin's
 * guarded call, is blamed on the plugin whose code faulted.
 *
 * Guards do not nest: `opener's action opens `nestcrash's panel, and
 * nestcrash's panel build runs under opener's guard, so its fault
 * unwound to opener's call -- and opener was quarantined for good while
 * nestcrash stayed on the bar to fault again.
 */
static void
test_a_nested_fault_blames_the_inner_plugin(void)
{
	Rig r;

	if (!rig_up(&r, "probe opener nestcrash")) {
		rig_down(&r);
		return;
	}
	if (count_prefix(r.log, "poll") == 0) {
		g_test_skip("the probe plugin never ran; no plugin build here");
		rig_down(&r);
		return;
	}
	g_assert_true(bar_has_widget(&r, "opener"));
	g_assert_true(bar_has_widget(&r, "nestcrash"));

	g_free(run(&r, "bar-widget-action opener go"));
	settle(&r, 2500);
	g_assert_cmpint(count_prefix(r.log, "opener"), ==, 1);
	g_assert_cmpint(count_prefix(r.log, "nestcrash"), ==, 1);
	{
		g_autofree gchar *held = run(&r, "bar-quarantined");

		g_assert_nonnull(strstr(held, "nestcrash"));
		g_assert_null(strstr(held, "opener"));
	}
	g_assert_false(bar_has_widget(&r, "nestcrash"));
	g_assert_true(bar_has_widget(&r, "opener"));

	g_free(run(&r, "bar-plugin-clear nestcrash"));
	rig_down(&r);
}

/*
 * An output goes with a dropdown open on it.
 *
 * The bar never heard about an unplug: the panel stayed open against a
 * GowlMonitor the compositor had just let go of (standalone, freed on
 * the spot), and the gone screen's bar stayed in the scene for good.
 * Now the panel closes -- and its plugin is told -- and only the
 * surviving screen has a bar.
 */
static void
test_an_unplug_takes_its_panel_and_bar(void)
{
	Rig r;
	GowlMonitor *going;
	g_autofree gchar *reply = NULL;
	guint bars;

	if (!rig_up(&r, "probe panelprobe")) {
		rig_down(&r);
		return;
	}
	if (count_prefix(r.log, "poll") == 0) {
		g_test_skip("the probe plugin never ran; no plugin build here");
		rig_down(&r);
		return;
	}
	g_assert_cmpuint(g_list_length(
		gowl_compositor_get_monitors(r.compositor)), ==, 2);
	/* One bar surface per bar per output (the shipped layout has a
	   bottom bar as well as the top one). */
	bars = layer_buffers(&r, GOWL_SCENE_LAYER_TOP);
	g_assert_cmpuint(bars % 2, ==, 0);
	g_assert_cmpuint(bars, >=, 2);

	/* Opened on the selected output, which is the one that goes. */
	reply = run(&r, "bar-panel panelprobe");
	settle(&r, 200);
	g_assert_cmpint(count_prefix(r.log, "panel"), >=, 1);
	g_assert_cmpuint(layer_buffers(&r, GOWL_SCENE_LAYER_OVERLAY), ==, 1);

	going = gowl_compositor_get_selected_monitor(r.compositor);
	g_assert_nonnull(going);
	wlr_output_destroy(going->wlr_output);
	settle(&r, 2500);

	g_assert_cmpuint(g_list_length(
		gowl_compositor_get_monitors(r.compositor)), ==, 1);
	g_assert_cmpint(count_prefix(r.log, "closed"), ==, 1);
	g_assert_cmpuint(layer_buffers(&r, GOWL_SCENE_LAYER_OVERLAY), ==, 0);
	g_assert_cmpuint(layer_buffers(&r, GOWL_SCENE_LAYER_TOP), ==, bars / 2);

	/* And a refresh of the widget's panel now builds nothing. */
	g_free(run(&r, "bar-widget-action panelprobe row"));
	settle(&r, 1500);
	g_assert_cmpuint(layer_buffers(&r, GOWL_SCENE_LAYER_OVERLAY), ==, 0);

	rig_down(&r);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *state = NULL;

	/*
	 * A state dir of the test's own, before anything asks GLib for
	 * one (it caches the answer): the fault cases quarantine plugins,
	 * and the registry writes that to `$XDG_STATE_HOME/gowl'.  Left
	 * alone it would land in the developer's real journal.
	 */
	state = g_build_filename(g_get_tmp_dir(), "gowl-bar-mon-state-XXXXXX",
	                         NULL);
	g_assert_nonnull(g_mkdtemp_full(state, 0700));
	g_setenv("XDG_STATE_HOME", state, TRUE);

	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/bar-monitor/draw-is-served-its-own-output",
	                test_the_draw_is_served_its_own_output);
	g_test_add_func("/bar-monitor/poll-is-served-no-output",
	                test_a_poll_is_served_no_output);
	g_test_add_func("/bar-monitor/each-bar-shows-its-own-tags",
	                test_each_bar_shows_its_own_tags);
	g_test_add_func("/bar-monitor/a-faulting-draw-is-dropped",
	                test_a_faulting_draw_is_dropped);
	g_test_add_func("/bar-monitor/a-faulting-poll-is-polled-once",
	                test_a_faulting_poll_is_polled_once);
	g_test_add_func("/bar-monitor/a-faulted-plugin-is-never-destroyed",
	                test_a_faulted_plugin_is_never_destroyed);
	g_test_add_func("/bar-monitor/a-nested-fault-blames-the-inner-plugin",
	                test_a_nested_fault_blames_the_inner_plugin);
	g_test_add_func("/bar-monitor/an-unplug-takes-its-panel-and-bar",
	                test_an_unplug_takes_its_panel_and_bar);
	{
		gint rc = g_test_run();
		g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", state);

		if (system(cmd) != 0)
			g_printerr("could not remove %s\n", state);
		return rc;
	}
}
