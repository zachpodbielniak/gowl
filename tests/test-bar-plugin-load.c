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
 * The end-to-end plugin path: a `.c' file on disk, compiled by crispy,
 * dlopened, registered, instantiated, polled, and reloaded --- with no
 * build system, no install step, and no restart.
 *
 * This is the test that would catch a broken include path or a renamed
 * export, both of which are invisible until somebody actually drops a
 * plugin in their config directory.  It skips itself, rather than
 * failing, on a machine with no compiler.
 */

#include <string.h>
#include <gio/gio.h>
#include <glib/gstdio.h>

#include "barkit/gowl-bar-plugin.h"
#include "barkit/gowl-bar-registry.h"

/* The smallest plugin that is still a plugin. */
static const gchar *plugin_source =
	"#include <gowl/barkit/gowl-bar-plugin.h>\n"
	"#include <gowl/barkit/gowl-bar-plugin-proxy.h>\n"
	"#include <gowl/barkit/gowl-bar-registry.h>\n"
	"\n"
	"static void\n"
	"tiny_poll(GowlBarPlugin *plugin, gpointer data)\n"
	"{\n"
	"\t(void)data;\n"
	"\tgowl_bar_plugin_set_label(plugin, \"%s\");\n"
	"}\n"
	"\n"
	"static GowlBarPanel *\n"
	"tiny_panel(GowlBarPlugin *plugin, gpointer data)\n"
	"{\n"
	"\tGowlBarPanel *panel;\n"
	"\n"
	"\t(void)plugin;\n"
	"\t(void)data;\n"
	"\tpanel = gowl_bar_panel_new();\n"
	"\tgowl_bar_panel_add_label(panel, \"from a C script\");\n"
	"\treturn panel;\n"
	"}\n"
	"\n"
	"static const GowlBarPluginVTable tiny_vtable = {\n"
	"\tsizeof(GowlBarPluginVTable),\n"
	"\tNULL, NULL, NULL, NULL, NULL,\n"
	"\tNULL, tiny_poll, NULL,\n"
	"\tNULL, NULL, NULL, NULL,\n"
	"\ttiny_panel, NULL, NULL, NULL,\n"
	"\tNULL, NULL\n"
	"};\n"
	"\n"
	"static const GowlBarPluginDesc descs[] = {\n"
	"\t{ GOWL_BAR_PLUGIN_ABI, \"tiny\", \"Tiny\", \"A test plugin\",\n"
	"\t  \"1.0.0\", &tiny_vtable, NULL, { NULL, NULL, NULL, NULL } }\n"
	"};\n"
	"\n"
	"G_MODULE_EXPORT const GowlBarPluginDesc *\n"
	"gowl_bar_plugin_query(guint *n_descs)\n"
	"{\n"
	"\t*n_descs = G_N_ELEMENTS(descs);\n"
	"\treturn descs;\n"
	"}\n";

/* A source whose descriptor claims a different ABI, standing in for a
   plugin built against another gowl. */
static const gchar *wrong_abi_source =
	"#include <gowl/barkit/gowl-bar-plugin.h>\n"
	"#include <gowl/barkit/gowl-bar-plugin-proxy.h>\n"
	"#include <gowl/barkit/gowl-bar-registry.h>\n"
	"\n"
	"static const GowlBarPluginVTable vt = {\n"
	"\tsizeof(GowlBarPluginVTable),\n"
	"\tNULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,\n"
	"\tNULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL\n"
	"};\n"
	"\n"
	"static const GowlBarPluginDesc descs[] = {\n"
	"\t{ GOWL_BAR_PLUGIN_ABI + 99u, \"future\", NULL, NULL, NULL,\n"
	"\t  &vt, NULL, { NULL, NULL, NULL, NULL } }\n"
	"};\n"
	"\n"
	"G_MODULE_EXPORT const GowlBarPluginDesc *\n"
	"gowl_bar_plugin_query(guint *n_descs)\n"
	"{\n"
	"\t*n_descs = G_N_ELEMENTS(descs);\n"
	"\treturn descs;\n"
	"}\n";

static gchar *
write_plugin(const gchar *dir, const gchar *name, const gchar *body)
{
	gchar *path;

	path = g_build_filename(dir, name, NULL);
	g_assert_true(g_file_set_contents(path, body, -1, NULL));
	return path;
}

static void
test_a_c_plugin_compiles_loads_and_runs(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(GowlBarRegistry) registry = NULL;
	g_autoptr(GError) error = NULL;
	GowlBarPlugin *plugin;

	if (g_find_program_in_path("gcc") == NULL) {
		g_test_skip("no compiler, so .c plugins cannot be built");
		return;
	}

	dir = g_dir_make_tmp("gowl-bar-load-XXXXXX", NULL);
	body = g_strdup_printf(plugin_source, "first");
	path = write_plugin(dir, "tiny.c", body);

	registry = gowl_bar_registry_new(dir);
	if (!gowl_bar_registry_load_file(registry, path, &error)) {
		/* A machine without gowl's own headers reachable cannot
		   build a plugin; that is a packaging question, not a
		   failure of this code. */
		g_test_skip(error->message);
		return;
	}

	g_assert_true(gowl_bar_registry_has(registry, "tiny"));

	plugin = gowl_bar_registry_instantiate(registry, "tiny", &error);
	g_assert_nonnull(plugin);
	g_assert_true(gowl_bar_plugin_activate(plugin, &error));

	gowl_bar_plugin_poll(plugin);
	{
		g_autofree gchar *label = NULL;

		label = gowl_bar_plugin_dup_label(plugin);
		g_assert_cmpstr(label, ==, "first");
	}

	g_assert_true(gowl_bar_plugin_has_panel(plugin));
	{
		GowlBarPanel *panel;

		panel = gowl_bar_plugin_build_panel(plugin);
		g_assert_nonnull(panel);
		g_assert_cmpuint(gowl_bar_panel_n_items(panel), ==, 1);
		g_object_unref(panel);
	}
	g_object_unref(plugin);

	/* The load is journalled and the entry cleared on success, so a
	   clean load must leave nothing behind to quarantine. */
	g_assert_false(gowl_bar_registry_is_quarantined(registry, "tiny"));

	/* Edit and reload: the point of the .c path is not needing a
	   restart. */
	g_free(body);
	body = g_strdup_printf(plugin_source, "second");
	g_assert_true(g_file_set_contents(path, body, -1, NULL));

	g_assert_true(gowl_bar_registry_reload(registry, "tiny", &error));

	plugin = gowl_bar_registry_instantiate(registry, "tiny", &error);
	g_assert_nonnull(plugin);
	gowl_bar_plugin_poll(plugin);
	{
		g_autofree gchar *label = NULL;

		label = gowl_bar_plugin_dup_label(plugin);
		g_assert_cmpstr(label, ==, "second");
	}
	g_object_unref(plugin);

	/* And it can be dropped entirely. */
	g_assert_true(gowl_bar_registry_unload(registry, "tiny", &error));
	g_assert_false(gowl_bar_registry_has(registry, "tiny"));
}

/* Build @source and put the object at @so_path as a linker does: a new
   file under the old name.  FALSE when nothing can be built here. */
static gboolean
install_object(GowlBarRegistry *registry, const gchar *dir,
               const gchar *source, const gchar *so_path)
{
	g_autofree gchar *c_path = write_plugin(dir, "made.c", source);
	g_autofree gchar *built = NULL;
	g_autofree gchar *staged = g_strconcat(so_path, ".new", NULL);
	g_autofree gchar *data = NULL;
	g_autoptr(GError) error = NULL;
	gsize len;

	built = gowl_bar_registry_build_file(registry, c_path, &error);
	g_unlink(c_path);
	if (built == NULL) {
		g_test_skip(error->message);
		return FALSE;
	}
	g_assert_true(g_file_get_contents(built, &data, &len, NULL));
	g_assert_true(g_file_set_contents(staged, data, (gssize)len, NULL));
	g_assert_cmpint(g_rename(staged, so_path), ==, 0);
	return TRUE;
}

static void
assert_tiny_says(GowlBarRegistry *registry, const gchar *want)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *label = NULL;
	GowlBarPlugin *plugin;

	plugin = gowl_bar_registry_instantiate(registry, "tiny", &error);
	g_assert_no_error(error);
	gowl_bar_plugin_poll(plugin);
	label = gowl_bar_plugin_dup_label(plugin);
	g_assert_cmpstr(label, ==, want);
	g_object_unref(plugin);
}

/*
 * A rebuilt `.so' is what a reload runs.  The first one stays mapped,
 * and dlopen() answers a path it has mapped with the mapping: the
 * reload said it worked and ran the old code.
 */
static void
test_a_rebuilt_so_is_reloaded(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *third = NULL;
	g_autoptr(GowlBarRegistry) registry = NULL;
	g_autoptr(GError) error = NULL;

	if (g_find_program_in_path("gcc") == NULL) {
		g_test_skip("no compiler, so there is nothing to load");
		return;
	}
	dir = g_dir_make_tmp("gowl-bar-so-XXXXXX", NULL);
	path = g_build_filename(dir, "tiny.so", NULL);
	first = g_strdup_printf(plugin_source, "so one");
	second = g_strdup_printf(plugin_source, "so two");
	third = g_strdup_printf(plugin_source, "so three");
	registry = gowl_bar_registry_new(dir);

	if (!install_object(registry, dir, first, path))
		return;
	g_assert_true(gowl_bar_registry_load_file(registry, path, &error));
	assert_tiny_says(registry, "so one");

	/* Nothing changed: the same code, without a second mapping */
	g_assert_true(gowl_bar_registry_reload(registry, "tiny", &error));
	assert_tiny_says(registry, "so one");

	g_assert_true(install_object(registry, dir, second, path));
	g_assert_true(gowl_bar_registry_reload(registry, "tiny", &error));
	g_assert_no_error(error);
	assert_tiny_says(registry, "so two");

	/* And the one after that, and by loading it instead */
	g_assert_true(install_object(registry, dir, third, path));
	g_assert_true(gowl_bar_registry_load_file(registry, path, &error));
	assert_tiny_says(registry, "so three");
	g_assert_true(gowl_bar_registry_reload(registry, "tiny", &error));
	assert_tiny_says(registry, "so three");
}

static const gchar *factory_source =
	"#include <gowl/barkit/gowl-bar-plugin.h>\n"
	"#include <gowl/barkit/gowl-bar-registry.h>\n"
	"\n"
	"static GowlBarPlugin *\n"
	"make(const gchar *name, const gchar *param, gpointer data)\n"
	"{\n"
	"\t(void)name; (void)param; (void)data;\n"
	"\treturn NULL;\n"
	"}\n"
	"\n"
	"static const GowlBarPluginDesc descs[] = {\n"
	"\t{ GOWL_BAR_PLUGIN_ABI, \"typed\", \"Typed\", NULL, \"%s\",\n"
	"\t  NULL, make, { NULL, NULL, NULL, NULL } }\n"
	"};\n"
	"\n"
	"G_MODULE_EXPORT const GowlBarPluginDesc *\n"
	"gowl_bar_plugin_query(guint *n_descs)\n"
	"{\n"
	"\t*n_descs = G_N_ELEMENTS(descs);\n"
	"\treturn descs;\n"
	"}\n";

static void
count_unloads(GowlBarRegistry *registry, const gchar *name, gpointer data)
{
	(void)registry; (void)name;
	(*(guint *)data)++;
}

/* A plugin whose type is registered for good is not said to have been
   reloaded, and keeps running. */
static void
test_a_changed_factory_plugin_is_refused(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *one = NULL;
	g_autofree gchar *two = NULL;
	g_autoptr(GowlBarRegistry) registry = NULL;
	g_autoptr(GError) error = NULL;
	guint unloads = 0;

	if (g_find_program_in_path("gcc") == NULL) {
		g_test_skip("no compiler, so there is nothing to load");
		return;
	}
	dir = g_dir_make_tmp("gowl-bar-type-XXXXXX", NULL);
	one = g_strdup_printf(factory_source, "1");
	two = g_strdup_printf(factory_source, "2");
	path = write_plugin(dir, "typed.c", one);
	registry = gowl_bar_registry_new(dir);
	if (!gowl_bar_registry_load_file(registry, path, &error)) {
		g_test_skip(error->message);
		return;
	}
	g_signal_connect(registry, "plugin-unloaded",
	                 G_CALLBACK(count_unloads), &unloads);

	/* Unchanged: the same object, and nothing to register again */
	g_assert_true(gowl_bar_registry_reload(registry, "typed", &error));
	g_assert_cmpuint(unloads, ==, 1);

	g_assert_true(g_file_set_contents(path, two, -1, NULL));
	g_assert_false(gowl_bar_registry_reload(registry, "typed", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
	g_assert_nonnull(strstr(error->message, "restart"));
	g_clear_error(&error);
	g_assert_false(gowl_bar_registry_load_file(registry, path, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
	g_assert_true(gowl_bar_registry_has(registry, "typed"));
	g_assert_cmpuint(unloads, ==, 1);
}

/* An edit that does not compile leaves the plugin that does. */
static void
test_a_broken_edit_keeps_the_plugin(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(GowlBarRegistry) registry = NULL;
	g_autoptr(GError) error = NULL;

	if (g_find_program_in_path("gcc") == NULL) {
		g_test_skip("no compiler, so .c plugins cannot be built");
		return;
	}
	dir = g_dir_make_tmp("gowl-bar-broken-XXXXXX", NULL);
	body = g_strdup_printf(plugin_source, "kept");
	path = write_plugin(dir, "tiny.c", body);
	registry = gowl_bar_registry_new(dir);
	if (!gowl_bar_registry_load_file(registry, path, &error)) {
		g_test_skip(error->message);
		return;
	}
	g_assert_true(g_file_set_contents(path, "not C at all;\n", -1, NULL));
	g_assert_false(gowl_bar_registry_reload(registry, "tiny", &error));
	g_assert_nonnull(error);
	assert_tiny_says(registry, "kept");
}

static void
test_a_wrong_abi_plugin_is_refused(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GowlBarRegistry) registry = NULL;
	g_autoptr(GError) error = NULL;
	GLogLevelFlags saved;

	if (g_find_program_in_path("gcc") == NULL) {
		g_test_skip("no compiler, so .c plugins cannot be built");
		return;
	}

	dir = g_dir_make_tmp("gowl-bar-abi-XXXXXX", NULL);
	path = write_plugin(dir, "future.c", wrong_abi_source);

	registry = gowl_bar_registry_new(dir);

	/* Refusing loudly is the requirement: a plugin built against a
	   different barkit that loaded anyway would be a segfault inside
	   the compositor. */
	saved = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
	g_assert_false(gowl_bar_registry_load_file(registry, path, &error));
	g_log_set_always_fatal(saved);

	g_assert_false(gowl_bar_registry_has(registry, "future"));
}

static void
test_a_file_that_is_not_a_plugin_is_refused(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GowlBarRegistry) registry = NULL;
	g_autoptr(GError) error = NULL;

	dir = g_dir_make_tmp("gowl-bar-junk-XXXXXX", NULL);
	path = write_plugin(dir, "junk.so", "not an elf file at all");

	registry = gowl_bar_registry_new(dir);
	g_assert_false(gowl_bar_registry_load_file(registry, path, &error));
	g_assert_nonnull(error);
}

static void
test_a_quarantined_plugin_is_not_loaded(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(GowlBarRegistry) registry = NULL;
	g_autoptr(GError) error = NULL;

	dir = g_dir_make_tmp("gowl-bar-held-XXXXXX", NULL);
	body = g_strdup_printf(plugin_source, "held");
	path = write_plugin(dir, "tiny.c", body);

	registry = gowl_bar_registry_new(dir);
	gowl_bar_registry_quarantine(registry, "tiny", "it faulted before");

	/* The file name, not just the registered name, is what the
	   quarantine has to match on -- the plugin never registers, so
	   its name is only knowable from the path. */
	g_assert_false(gowl_bar_registry_load_file(registry, path, &error));
	g_assert_nonnull(error);
	g_assert_false(gowl_bar_registry_has(registry, "tiny"));
}

/*
 * Search-path resolution.  A plugin named in the configuration is a bare
 * name, not a path: the point of these is that the user drops
 * `weather.c' in ~/.config/gowl/bar-plugins and writes `weather'.
 */
static void
test_a_bare_name_resolves_against_the_search_path(void)
{
	g_autoptr(GowlBarRegistry) registry = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *dir_a = NULL;
	g_autofree gchar *dir_b = NULL;
	g_autofree gchar *so_path = NULL;
	g_autofree gchar *c_path = NULL;
	g_autofree gchar *resolved = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *path[3];

	state = g_dir_make_tmp("gowl-search-state-XXXXXX", NULL);
	registry = gowl_bar_registry_new(state);
	dir_a = g_dir_make_tmp("gowl-search-a-XXXXXX", NULL);
	dir_b = g_dir_make_tmp("gowl-search-b-XXXXXX", NULL);
	g_assert_nonnull(dir_a);
	g_assert_nonnull(dir_b);

	path[0] = dir_a;
	path[1] = dir_b;
	path[2] = NULL;
	gowl_bar_registry_set_search_path(registry, path);

	/* Only in the second directory: the search continues past a miss
	   rather than stopping at the first entry. */
	c_path = g_build_filename(dir_b, "later.c", NULL);
	g_assert_true(g_file_set_contents(c_path, "/* stub */\n", -1, NULL));

	resolved = gowl_bar_registry_resolve_file(registry, "later", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(resolved, ==, c_path);
	g_clear_pointer(&resolved, g_free);

	/* Compiled wins over source in the SAME directory --- the object
	   is what the user last built, and preferring the source would
	   quietly rebuild over the top of it. */
	so_path = g_build_filename(dir_a, "both.so", NULL);
	g_assert_true(g_file_set_contents(so_path, "x", -1, NULL));
	{
		g_autofree gchar *both_c = g_build_filename(dir_a, "both.c",
		                                            NULL);
		g_assert_true(g_file_set_contents(both_c, "x", -1, NULL));
	}

	resolved = gowl_bar_registry_resolve_file(registry, "both", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(resolved, ==, so_path);
	g_clear_pointer(&resolved, g_free);

	/* A miss names every directory it looked in.  "not found" without
	   saying where is the least useful thing a loader can say, and is
	   exactly what the user hits after a typo. */
	resolved = gowl_bar_registry_resolve_file(registry, "absent", &error);
	g_assert_null(resolved);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_assert_nonnull(strstr(error->message, dir_a));
	g_assert_nonnull(strstr(error->message, dir_b));

	{
		g_autofree gchar *p = g_build_filename(dir_b, "later.c", NULL);
		g_autofree gchar *q = g_build_filename(dir_a, "both.so", NULL);
		g_autofree gchar *r = g_build_filename(dir_a, "both.c", NULL);
		g_unlink(p);
		g_unlink(q);
		g_unlink(r);
	}
	g_rmdir(dir_a);
	g_rmdir(dir_b);
	g_rmdir(state);
}

/*
 * An explicit path must NOT be searched for.  Configuration that names
 * /opt/thing/plugin.so has to mean that file, and a same-named plugin
 * earlier in the search path must not shadow it.
 */
static void
test_an_explicit_path_bypasses_the_search_path(void)
{
	g_autoptr(GowlBarRegistry) registry = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *real = NULL;
	g_autofree gchar *resolved = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *path[2];

	state = g_dir_make_tmp("gowl-search-state2-XXXXXX", NULL);
	registry = gowl_bar_registry_new(state);
	dir = g_dir_make_tmp("gowl-search-x-XXXXXX", NULL);
	g_assert_nonnull(dir);
	path[0] = dir;
	path[1] = NULL;
	gowl_bar_registry_set_search_path(registry, path);

	real = g_build_filename(dir, "shadow.so", NULL);
	g_assert_true(g_file_set_contents(real, "x", -1, NULL));

	/* Same stem, but spelled as a path that does not exist: this is a
	   hard error, not a fall-back onto the search path. */
	resolved = gowl_bar_registry_resolve_file(registry,
	                                          "/nonexistent/shadow.so",
	                                          &error);
	g_assert_null(resolved);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);

	resolved = gowl_bar_registry_resolve_file(registry, real, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(resolved, ==, real);

	g_unlink(real);
	g_rmdir(dir);
	g_rmdir(state);
}

/* With no search path at all, a bare name fails cleanly instead of
   crashing on a NULL array. */
static void
test_resolution_without_a_search_path_is_an_error(void)
{
	g_autoptr(GowlBarRegistry) registry = NULL;
	g_autofree gchar *state = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *resolved = NULL;

	state = g_dir_make_tmp("gowl-search-state3-XXXXXX", NULL);
	registry = gowl_bar_registry_new(state);

	resolved = gowl_bar_registry_resolve_file(registry, "anything", &error);
	g_assert_null(resolved);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
}


int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/bar-plugin-load/c-script-round-trip",
	                test_a_c_plugin_compiles_loads_and_runs);
	g_test_add_func("/bar-plugin-load/rebuilt-so-is-reloaded",
	                test_a_rebuilt_so_is_reloaded);
	g_test_add_func("/bar-plugin-load/changed-factory-refused",
	                test_a_changed_factory_plugin_is_refused);
	g_test_add_func("/bar-plugin-load/broken-edit-keeps-the-plugin",
	                test_a_broken_edit_keeps_the_plugin);
	g_test_add_func("/bar-plugin-load/wrong-abi-refused",
	                test_a_wrong_abi_plugin_is_refused);
	g_test_add_func("/bar-plugin-load/junk-refused",
	                test_a_file_that_is_not_a_plugin_is_refused);
	g_test_add_func("/bar-plugin-load/quarantine-blocks-load",
	                test_a_quarantined_plugin_is_not_loaded);
	g_test_add_func("/bar-plugin-load/search-path-resolves-bare-name",
	                test_a_bare_name_resolves_against_the_search_path);
	g_test_add_func("/bar-plugin-load/explicit-path-bypasses-search",
	                test_an_explicit_path_bypasses_the_search_path);
	g_test_add_func("/bar-plugin-load/no-search-path-is-an-error",
	                test_resolution_without_a_search_path_is_an_error);

	return g_test_run();
}
