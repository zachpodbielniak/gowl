/*
 * gowl-hop - live-migrating Wayland proxy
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
 * gowl-hop run [--display A] [--name ID] -- CMD [ARGS...]
 * gowl-hop list [--json]
 * gowl-hop status ID
 * gowl-hop migrate ID --to B [--timeout MS]
 *
 * `run' starts CMD behind a proxy of its own: CMD's windows are on A,
 * and `migrate' moves them -- the same process, its state intact -- to
 * B.  See docs/hop.org.
 */

#include "hop.h"

#include <glib-unix.h>
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


gboolean hop_debug = FALSE;

static const gchar *license_text =
	"gowl-hop - live-migrating Wayland proxy\n"
	"Copyright (C) 2026  Zach Podbielniak\n"
	"\n"
	"This program is free software: you can redistribute it and/or modify\n"
	"it under the terms of the GNU Affero General Public License as published by\n"
	"the Free Software Foundation, either version 3 of the License, or\n"
	"(at your option) any later version.\n"
	"\n"
	"This program is distributed in the hope that it will be useful,\n"
	"but WITHOUT ANY WARRANTY; without even the implied warranty of\n"
	"MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the\n"
	"GNU Affero General Public License for more details.\n"
	"\n"
	"You should have received a copy of the GNU Affero General Public License\n"
	"along with this program.  If not, see <https://www.gnu.org/licenses/>.\n";

static const gchar *usage_text =
	"Usage:\n"
	"  gowl-hop run [--display A] [--name ID] [--compat B]... -- CMD [ARGS...]\n"
	"  gowl-hop list [--json]\n"
	"  gowl-hop status ID\n"
	"  gowl-hop migrate ID --to B [--timeout MS]\n"
	"  gowl-hop --help | --license | --version\n"
	"\n"
	"Runs a Wayland program behind a proxy that can move its windows, live,\n"
	"to another compositor: the same process, its state intact.\n"
	"\n"
	"X11 programs get an X display of their own (xwayland-satellite, run\n"
	"behind the proxy, so it moves too).  Its server starts when the first\n"
	"X client connects; a program that never uses X costs nothing.\n"
	"Without xwayland-satellite there is no DISPLAY.\n"
	"\n"
	"Displays are socket names (relative to $XDG_RUNTIME_DIR) or absolute\n"
	"paths.  `migrate' resolves a relative B against the caller's\n"
	"$XDG_RUNTIME_DIR before sending it.\n"
	"\n"
	"run options:\n"
	"  -d, --display A         the compositor to start on ($WAYLAND_DISPLAY)\n"
	"  -n, --name ID           the instance name (default: gowl-hop's pid)\n"
	"  -c, --compat B          offer only globals B has too (repeatable)\n"
	"  -o, --orphan-timeout S  seconds to wait for a migration after the\n"
	"                          compositor went away (30; -1 for ever)\n"
	"  -i, --inhibit-shortcuts while one of the program's windows has the\n"
	"                          keyboard, the compositor's own keys (Super+...)\n"
	"                          go to the program: for a whole nested session\n"
	"  -x, --x11               CMD is an X11 program: its X server starts now\n"
	"                          and CMD is pointed at X rather than Wayland\n"
	"  -X, --no-x11            give CMD no X display at all\n"
	"  -D, --debug             log what gowl-hop does to stderr\n"
	"\n"
	"migrate options:\n"
	"  -t, --to B              the compositor to move to\n"
	"  -T, --timeout MS        give up after MS milliseconds (5000)\n"
	"\n"
	"Examples:\n"
	"  gowl-hop run --name term -- foot\n"
	"  gowl-hop run -n agent -i -- env WLR_BACKENDS=wayland gowl\n"
	"  gowl-hop run -d wayland-1 -n agent-editor -- gnome-text-editor\n"
	"  gowl-hop run --x11 -n calc -- xcalc\n"
	"  gowl-hop list\n"
	"  gowl-hop migrate term --to wayland-0\n"
	"  gowl-hop migrate agent-editor --to /run/user/1000/wayland-0 -T 10000\n"
	"  printf '%s\\n' '{\"id\":1,\"method\":\"hop.status\"}' \\\n"
	"    | socat - UNIX-CONNECT:$XDG_RUNTIME_DIR/gowl-hop/term.sock\n";

/* ---------------------------------------------------------------- run */

static HopApp *the_app;

static void
on_child_exit(
	GPid     pid,
	gint     status,
	gpointer data
){
	HopApp *app;

	app = (HopApp *)data;
	g_spawn_close_pid(pid);
	app->child_exited = TRUE;
	app->child_status = status;
	hop_log("child %d exited\n", (gint)pid);
	/* the X server was there for the program and nothing else */
	hop_x11_stop(app);
	if (app->clients == NULL)
		g_main_loop_quit(app->loop);
}

static gboolean
on_signal(
	gpointer data
){
	HopApp *app;

	app = (HopApp *)data;
	if (app->child_pid > 0 && !app->child_exited)
		kill(app->child_pid, SIGTERM);
	hop_x11_stop(app);
	app->child_exited = TRUE;
	g_main_loop_quit(app->loop);
	return G_SOURCE_CONTINUE;
}

/*
 * read_compat:
 * @display: a compositor to intersect the offer with
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): interface name -> version.
 */
static GHashTable *
read_compat(
	const gchar *display,
	GError     **error
){
	HopClient tmp;
	HopConn *conn;
	GHashTable *h;
	guint i;

	memset(&tmp, 0, sizeof(tmp));
	conn = hop_conn_new(&tmp, display, TRUE,
	                    g_get_monotonic_time() + 5 * G_USEC_PER_SEC, error);
	if (conn == NULL)
		return NULL;
	h = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (i = 0; i < conn->globals->len; i++) {
		HopUpGlobal *g;
		guint32 old;

		g = (HopUpGlobal *)g_ptr_array_index(conn->globals, i);
		old = GPOINTER_TO_UINT(g_hash_table_lookup(h, g->interface));
		g_hash_table_insert(h, g_strdup(g->interface),
		                    GUINT_TO_POINTER(MAX(old, g->version)));
	}
	hop_conn_free(conn);
	return h;
}

/*
 * child_env:
 * @app: the process
 *
 * Returns: (transfer full): the program's environment: gowl-hop's
 *   socket as its display, gowl-hop's own X display (or none), and
 *   nothing that would let it reach a compositor directly -- the
 *   upstream's DISPLAY would put an X11 program on the compositor's own
 *   Xwayland, which cannot move.
 */
static gchar **
child_env(
	HopApp *app
){
	gchar **env;

	env = g_get_environ();
	env = g_environ_unsetenv(env, "WAYLAND_SOCKET");
	env = g_environ_setenv(env, "GOWL_HOP_ID", app->id, TRUE);
	if (app->x11_mode == HOP_X11_ALWAYS) {
		g_autofree gchar *x = g_strdup_printf(":%d", app->x11_display);

		/*
		 * An X11 program reaches only gowl-hop's own X server; no
		 * WAYLAND_DISPLAY, or a toolkit that can do both picks Wayland
		 * and the X server is there for nothing.
		 */
		env = g_environ_unsetenv(env, "WAYLAND_DISPLAY");
		env = g_environ_setenv(env, "DISPLAY", x, TRUE);
		env = g_environ_setenv(env, "GDK_BACKEND", "x11", TRUE);
		env = g_environ_setenv(env, "QT_QPA_PLATFORM", "xcb", TRUE);
		env = g_environ_setenv(env, "SDL_VIDEODRIVER", "x11", TRUE);
		return env;
	}
	env = g_environ_setenv(env, "WAYLAND_DISPLAY", app->socket_path, TRUE);
	env = g_environ_setenv(env, "GDK_BACKEND", "wayland", TRUE);
	env = g_environ_setenv(env, "QT_QPA_PLATFORM", "wayland", TRUE);
	/* on demand: X for what can only do X, behind the proxy as well */
	if (app->x11_mode == HOP_X11_DEMAND) {
		g_autofree gchar *x = g_strdup_printf(":%d", app->x11_display);

		env = g_environ_setenv(env, "DISPLAY", x, TRUE);
	} else
		env = g_environ_unsetenv(env, "DISPLAY");
	return env;
}

static gint
cmd_run(
	gint    argc,
	gchar **argv
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *display = NULL;
	g_autofree gchar *name = NULL;
	g_auto(GStrv) compat = NULL;
	g_auto(GStrv) env = NULL;
	gint orphan = 30;
	gboolean inhibit = FALSE;
	gboolean x11 = FALSE;
	gboolean no_x11 = FALSE;
	gint status;
	gint i;
	HopApp *app;
	GOptionEntry entries[] = {
		{ "display", 'd', 0, G_OPTION_ARG_STRING, &display,
		  "Compositor to start on", "A" },
		{ "name", 'n', 0, G_OPTION_ARG_STRING, &name,
		  "Instance name", "ID" },
		{ "compat", 'c', 0, G_OPTION_ARG_STRING_ARRAY, &compat,
		  "Offer only globals this compositor has too", "B" },
		{ "orphan-timeout", 'o', 0, G_OPTION_ARG_INT, &orphan,
		  "Seconds to wait for a migration once the compositor is gone", "S" },
		{ "inhibit-shortcuts", 'i', 0, G_OPTION_ARG_NONE, &inhibit,
		  "Program gets the compositor's keys while focused", NULL },
		{ "x11", 'x', 0, G_OPTION_ARG_NONE, &x11,
		  "Program is X11: its X server starts now and it is pointed at X",
		  NULL },
		{ "no-x11", 'X', 0, G_OPTION_ARG_NONE, &no_x11,
		  "No X display for the program", NULL },
		{ "debug", 'D', 0, G_OPTION_ARG_NONE, &hop_debug,
		  "Log to stderr", NULL },
		{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
	};

	ctx = g_option_context_new("-- CMD [ARGS...]");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_help_enabled(ctx, TRUE);
	if (!g_option_context_parse(ctx, &argc, &argv, &error)) {
		g_printerr("gowl-hop run: %s\n", error->message);
		return 2;
	}
	/* GOption leaves "--" in place; what follows is the program */
	for (i = 1; i < argc && strcmp(argv[i], "--") != 0; i++)
		;
	if (i < argc)
		i++;
	else
		i = 1;
	if (i >= argc) {
		g_printerr("gowl-hop run: no program given\n%s", usage_text);
		return 2;
	}
	if (display == NULL)
		display = g_strdup(g_getenv("WAYLAND_DISPLAY"));
	if (display == NULL || display[0] == '\0') {
		g_printerr("gowl-hop run: no --display and no $WAYLAND_DISPLAY\n");
		return 2;
	}
	if (name == NULL)
		name = g_strdup_printf("%d", (gint)getpid());
	if (strchr(name, '/') != NULL || name[0] == '.') {
		g_printerr("gowl-hop run: bad instance name %s\n", name);
		return 2;
	}

	app = hop_app_new(name, display, &error);
	if (app == NULL) {
		g_printerr("gowl-hop: %s\n", error->message);
		return 1;
	}
	the_app = app;
	app->orphan_timeout = orphan;
	app->inhibit_shortcuts = inhibit;
	app->loop = g_main_loop_new(NULL, FALSE);
	if (compat != NULL) {
		app->compat = g_ptr_array_new_with_free_func(
			(GDestroyNotify)g_hash_table_unref);
		for (i = 0; compat[i] != NULL; i++) {
			GHashTable *h;

			h = read_compat(compat[i], &error);
			if (h == NULL) {
				g_printerr("gowl-hop: --compat %s: %s\n", compat[i],
				           error->message);
				hop_app_free(app);
				return 1;
			}
			g_ptr_array_add(app->compat, h);
		}
	}
	if (!hop_control_start(app, &error)) {
		g_printerr("gowl-hop: %s\n", error->message);
		hop_app_free(app);
		return 1;
	}

	/*
	 * X11, from a server of its own that is itself behind the proxy:
	 * started at once for --x11, else when an X client first connects.
	 * Without xwayland-satellite there is no X (as before it existed),
	 * unless --x11 asked for it, which is then an error.
	 */
	if (x11 && no_x11) {
		g_printerr("gowl-hop run: --x11 and --no-x11 together\n");
		hop_control_stop(app);
		hop_app_free(app);
		return 2;
	}
	if (x11 || (!no_x11 && hop_x11_satellite_program() != NULL)) {
		if (!hop_x11_open(app, x11 ? HOP_X11_ALWAYS : HOP_X11_DEMAND,
		                  &error)) {
			if (x11) {
				g_printerr("gowl-hop: --x11: %s\n", error->message);
				hop_control_stop(app);
				hop_app_free(app);
				return 1;
			}
			g_printerr("gowl-hop: no X display: %s\n", error->message);
			g_clear_error(&error);
		}
	}

	/* the program, pointed at gowl-hop's socket (or its X display) */
	for (i = 1; i < argc && strcmp(argv[i], "--") != 0; i++)
		;
	i = i < argc ? i + 1 : 1;
	app->child_argv = g_strdupv(argv + i);
	env = child_env(app);
	if (!g_spawn_async(NULL, app->child_argv, env,
	                   G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD,
	                   NULL, NULL, &app->child_pid, &error)) {
		g_printerr("gowl-hop: cannot run %s: %s\n", app->child_argv[0],
		           error->message);
		hop_x11_stop(app);
		hop_x11_close(app);
		hop_control_stop(app);
		hop_app_free(app);
		return 127;
	}
	g_child_watch_add(app->child_pid, on_child_exit, app);
	g_unix_signal_add(SIGINT, on_signal, app);
	g_unix_signal_add(SIGTERM, on_signal, app);
	hop_log("%s: %s on %s, control %s\n", app->id, app->child_argv[0],
	        display, app->control_path);

	g_main_loop_run(app->loop);

	status = app->child_status;
	hop_x11_stop(app);
	hop_x11_close(app);
	hop_control_stop(app);
	g_main_loop_unref(app->loop);
	app->loop = NULL;
	hop_app_free(app);
	the_app = NULL;
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	if (WIFSIGNALED(status))
		return 128 + WTERMSIG(status);
	return 0;
}

/* ------------------------------------------------------- the clients */

/*
 * instance_socket:
 * @id: an instance name, or a path to a control socket
 *
 * Returns: (transfer full): its control socket.
 */
static gchar *
instance_socket(
	const gchar *id
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *name = NULL;

	if (strchr(id, '/') != NULL)
		return g_strdup(id);
	dir = hop_control_dir();
	name = g_strdup_printf("%s.sock", id);
	return g_build_filename(dir, name, NULL);
}

static gchar *
node_text(
	JsonNode *node,
	gboolean  pretty
){
	g_autoptr(JsonGenerator) gen = NULL;

	gen = json_generator_new();
	json_generator_set_pretty(gen, pretty);
	json_generator_set_root(gen, node);
	return json_generator_to_data(gen, NULL);
}

static gint
cmd_list(
	gint    argc,
	gchar **argv
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GDir) dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(JsonBuilder) b = NULL;
	gboolean json = FALSE;
	const gchar *entry;
	GOptionEntry entries[] = {
		{ "json", 'j', 0, G_OPTION_ARG_NONE, &json, "Print JSON", NULL },
		{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
	};

	ctx = g_option_context_new("");
	g_option_context_add_main_entries(ctx, entries, NULL);
	if (!g_option_context_parse(ctx, &argc, &argv, &error)) {
		g_printerr("gowl-hop list: %s\n", error->message);
		return 2;
	}

	b = json_builder_new();
	json_builder_begin_array(b);
	path = hop_control_dir();
	dir = g_dir_open(path, 0, NULL);
	if (!json)
		g_print("%-16s %-8s %-10s %-9s %s\n", "ID", "PID", "STATE", "WINDOWS",
		        "DISPLAY / COMMAND");
	while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *sock = NULL;
		g_autoptr(GError) err = NULL;
		JsonNode *st;
		JsonObject *o;

		if (!g_str_has_suffix(entry, ".sock"))
			continue;
		sock = g_build_filename(path, entry, NULL);
		st = hop_control_call(sock, "hop.status", NULL, 1000, &err);
		if (st == NULL)
			continue;
		o = json_node_get_object(st);
		if (json) {
			json_builder_add_value(b, st);
			continue;
		}
		g_print("%-16s %-8" G_GINT64_FORMAT " %-10s %-9u %s  %s\n",
		        json_object_get_string_member(o, "id"),
		        json_object_get_int_member(o, "child_pid"),
		        json_object_get_string_member(o, "state"),
		        json_array_get_length(json_object_get_array_member(o, "windows")),
		        json_object_get_null_member(o, "display") ? "-"
		        : json_object_get_string_member(o, "display"),
		        json_object_get_string_member(o, "command"));
		json_node_unref(st);
	}
	json_builder_end_array(b);
	if (json) {
		g_autofree gchar *text = NULL;
		JsonNode *root;

		root = json_builder_get_root(b);
		text = node_text(root, TRUE);
		json_node_unref(root);
		g_print("%s\n", text);
	}
	return 0;
}

static gint
cmd_status(
	gint    argc,
	gchar **argv
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sock = NULL;
	g_autofree gchar *text = NULL;
	JsonNode *st;

	if (argc < 2) {
		g_printerr("gowl-hop status: which instance?\n");
		return 2;
	}
	sock = instance_socket(argv[1]);
	st = hop_control_call(sock, "hop.status", NULL, 2000, &error);
	if (st == NULL) {
		g_printerr("gowl-hop status %s: %s\n", argv[1], error->message);
		return 1;
	}
	text = node_text(st, TRUE);
	json_node_unref(st);
	g_print("%s\n", text);
	return 0;
}

static gint
cmd_migrate(
	gint    argc,
	gchar **argv
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *to = NULL;
	g_autofree gchar *target = NULL;
	g_autofree gchar *sock = NULL;
	gint timeout = HOP_DEFAULT_TIMEOUT_MS;
	JsonObject *params;
	JsonNode *r;
	GOptionEntry entries[] = {
		{ "to", 't', 0, G_OPTION_ARG_STRING, &to,
		  "Compositor to move to", "B" },
		{ "timeout", 'T', 0, G_OPTION_ARG_INT, &timeout,
		  "Give up after this many milliseconds", "MS" },
		{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
	};

	ctx = g_option_context_new("ID --to B");
	g_option_context_add_main_entries(ctx, entries, NULL);
	if (!g_option_context_parse(ctx, &argc, &argv, &error)) {
		g_printerr("gowl-hop migrate: %s\n", error->message);
		return 2;
	}
	if (argc < 2 || to == NULL) {
		g_printerr("gowl-hop migrate: need ID and --to B\n");
		return 2;
	}

	/* a socket name means the caller's runtime dir, not gowl-hop's */
	if (g_path_is_absolute(to) || g_getenv("XDG_RUNTIME_DIR") == NULL)
		target = g_strdup(to);
	else
		target = g_build_filename(g_getenv("XDG_RUNTIME_DIR"), to, NULL);

	sock = instance_socket(argv[1]);
	params = json_object_new();
	json_object_set_string_member(params, "to", target);
	json_object_set_int_member(params, "timeout_ms", timeout);
	r = hop_control_call(sock, "hop.migrate", params, timeout + 5000, &error);
	json_object_unref(params);
	if (r == NULL) {
		g_printerr("gowl-hop migrate %s: %s\n", argv[1], error->message);
		return 1;
	}
	g_print("%s: moved to %s in %" G_GINT64_FORMAT " ms\n", argv[1], target,
	        json_object_get_int_member(json_node_get_object(r), "ms"));
	json_node_unref(r);
	return 0;
}

int
main(
	int    argc,
	char **argv
){
	if (argc < 2 || strcmp(argv[1], "-h") == 0
	    || strcmp(argv[1], "--help") == 0) {
		g_print("%s", usage_text);
		return argc < 2 ? 2 : 0;
	}
	if (strcmp(argv[1], "--license") == 0) {
		g_print("%s", license_text);
		return 0;
	}
	if (strcmp(argv[1], "--version") == 0) {
		g_print("gowl-hop %s\n", HOP_VERSION);
		return 0;
	}
	if (g_getenv("GOWL_HOP_DEBUG") != NULL)
		hop_debug = TRUE;
	/* a dead control connection must not kill a migration */
	signal(SIGPIPE, SIG_IGN);

	if (strcmp(argv[1], "run") == 0)
		return cmd_run(argc - 1, argv + 1);
	if (strcmp(argv[1], "list") == 0)
		return cmd_list(argc - 1, argv + 1);
	if (strcmp(argv[1], "status") == 0)
		return cmd_status(argc - 1, argv + 1);
	if (strcmp(argv[1], "migrate") == 0)
		return cmd_migrate(argc - 1, argv + 1);
	g_printerr("gowl-hop: unknown command %s\n%s", argv[1], usage_text);
	return 2;
}
