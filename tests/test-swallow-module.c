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
 * The swallow module, against the real .so.
 *
 * Nothing in the compositor dispatches GowlSwallowHandler yet, so the
 * module is inert by design (docs/modules.org, *GowlSwallowHandler*).
 * What is left to hold is that it is SAFE: its settings arrive as the
 * same string table every module gets -- it used to read them as a
 * string array and crashed the compositor on `swallow: {enabled: true}'
 * -- and its decision, which is real, gets the terminal list and the
 * process ancestry right.
 */

#include <gmodule.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "module/gowl-module.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-swallow-handler.h"

#ifdef GOWL_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

/* The real swallow.so, found beside this binary: `make test' builds
 * the modules first. */
static GType
swallow_type(void)
{
	static GType type = 0;
	g_autofree gchar *exe = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *so = NULL;
	GModule *module;
	gpointer symbol;

	if (type != 0)
		return type;
	exe = g_file_read_link("/proc/self/exe", NULL);
	dir = exe != NULL ? g_path_get_dirname(exe) : g_strdup("build/release");
	so = g_build_filename(dir, "modules", "swallow.so", NULL);
	module = g_module_open(so, G_MODULE_BIND_LAZY);
	if (module == NULL)
		return 0;
	g_module_make_resident(module);
	if (!g_module_symbol(module, "gowl_module_register", &symbol))
		return 0;
	type = ((GType (*)(void))symbol)();
	return type;
}

static GowlModule *
new_module(void)
{
	GType type = swallow_type();

	if (type == 0) {
		g_test_skip("swallow.so did not load");
		return NULL;
	}
	return (GowlModule *)g_object_new(type, NULL);
}

static void
configure(GowlModule *module, const gchar *key, const gchar *value)
{
	GHashTable *settings;

	settings = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(settings, g_strdup(key), g_strdup(value));
	gowl_module_configure(module, settings);
	g_hash_table_unref(settings);
}

static gchar *
terminals_of(GowlModule *module)
{
	g_auto(GStrv) t = NULL;

	g_object_get(module, "terminals", &t, NULL);
	return g_strjoinv(",", t);
}

/* What gowl_module_manager_configure_all() hands it for
 * `swallow: {enabled: true}': a table, not a string array.  This
 * crashed the compositor. */
static void
test_configure_table(void)
{
	GowlModule *module;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	module = new_module();
	if (module == NULL)
		return;
	before = terminals_of(module);
	configure(module, "enabled", "true");
	after = terminals_of(module);
	g_assert_cmpstr(before, ==, after);
	g_assert_nonnull(strstr(after, "foot"));
	gowl_module_configure(module, NULL);
	g_object_unref(module);
}

/* "terminals" as a YAML list (newline-joined, as the config hands
 * sequences over) and as a comma-separated string. */
static void
test_configure_terminals(void)
{
	GowlModule *module;
	g_autofree gchar *list = NULL;
	g_autofree gchar *csv = NULL;

	module = new_module();
	if (module == NULL)
		return;
	configure(module, "terminals", "foot\nkitty");
	list = terminals_of(module);
	g_assert_cmpstr(list, ==, "foot,kitty");
	configure(module, "terminals", " wezterm , org.wezfurlong.wezterm,,");
	csv = terminals_of(module);
	g_assert_cmpstr(csv, ==, "wezterm,org.wezfurlong.wezterm");
	g_object_unref(module);
}

#ifdef GOWL_HAVE_XWAYLAND
/* A window "owned" by @pid: the pid is read from the X11 surface when
 * there is one, which is the one field we can fake without a client. */
static GowlClient *
window_of(pid_t pid, const gchar *app_id, struct wlr_xwayland_surface *xs)
{
	GowlClient *c;

	memset(xs, 0, sizeof(*xs));
	xs->pid = pid;
	c = gowl_client_new();
	c->xwayland_surface = xs;
	gowl_client_set_app_id(c, app_id);
	return c;
}

static void
drop_window(GowlClient *c)
{
	c->xwayland_surface = NULL;
	g_object_unref(c);
}
#endif

/* The decision: a configured terminal, and a child process below it. */
static void
test_should_swallow(void)
{
	GowlModule *module;
	GowlSwallowHandler *h;
	GowlClient *bare_a, *bare_b;

	module = new_module();
	if (module == NULL)
		return;
	h = GOWL_SWALLOW_HANDLER(module);

	/* Windows with no process at all are never swallowed. */
	bare_a = gowl_client_new();
	bare_b = gowl_client_new();
	gowl_client_set_app_id(bare_a, "foot");
	g_assert_false(gowl_swallow_handler_should_swallow(h, bare_a, bare_b));
	g_assert_false(gowl_swallow_handler_should_swallow(h, bare_a, bare_a));
	g_object_unref(bare_a);
	g_object_unref(bare_b);

#ifdef GOWL_HAVE_XWAYLAND
	{
		struct wlr_xwayland_surface xs_term, xs_child, xs_other;
		GowlClient *term, *child, *other;
		gchar *argv[] = { (gchar *)"sleep", (gchar *)"30", NULL };
		GPid pid;
		gint status;

		/* This test process is the "terminal"; a child it spawns is
		 * the program started from it. */
		g_assert_true(g_spawn_async(NULL, argv, NULL,
		                            G_SPAWN_SEARCH_PATH
		                            | G_SPAWN_DO_NOT_REAP_CHILD,
		                            NULL, NULL, &pid, NULL));
		term = window_of(getpid(), "foot", &xs_term);
		child = window_of((pid_t)pid, "mpv", &xs_child);
		other = window_of(getppid(), "mpv", &xs_other);

		g_assert_true(gowl_swallow_handler_should_swallow(h, term, child));
		/* Not below the terminal: its parent. */
		g_assert_false(gowl_swallow_handler_should_swallow(h, term, other));
		/* Not a terminal. */
		g_assert_false(gowl_swallow_handler_should_swallow(h, child, term));
		configure(module, "terminals", "kitty");
		g_assert_false(gowl_swallow_handler_should_swallow(h, term, child));

		/* Swallowing itself is not wired: it keeps nothing and must
		 * not crash on windows that then go away. */
		gowl_swallow_handler_swallow(h, term, child);
		gowl_swallow_handler_unswallow(h, term);

		drop_window(term);
		drop_window(child);
		drop_window(other);
		kill(pid, SIGKILL);
		waitpid(pid, &status, 0);
		g_spawn_close_pid(pid);
	}
#endif
	g_object_unref(module);
}

/* Started on a compositor, it says once that it does nothing. */
static void
test_startup(void)
{
	GowlModule *module;
	GowlCompositor *comp;

	module = new_module();
	if (module == NULL)
		return;
	comp = gowl_compositor_new();
	g_assert_true(gowl_module_activate(module));
	gowl_startup_handler_on_startup(GOWL_STARTUP_HANDLER(module), comp);
	gowl_startup_handler_on_startup(GOWL_STARTUP_HANDLER(module), comp);
	gowl_module_deactivate(module);
	g_object_unref(module);
	g_object_unref(comp);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/swallow-module/configure/table", test_configure_table);
	g_test_add_func("/swallow-module/configure/terminals",
	                test_configure_terminals);
	g_test_add_func("/swallow-module/should-swallow", test_should_swallow);
	g_test_add_func("/swallow-module/startup", test_startup);

	return g_test_run();
}
