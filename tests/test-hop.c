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
 * test-hop: gowl-hop end to end.
 *
 * Two PRIVATE headless gowls, A and B, each with its own runtime
 * directory (so neither can be confused with a live session's sockets),
 * gowl-hop in a third, and hop-test-client behind it.  Everything is a
 * separate process, as in real use; the test drives the compositors
 * over their wire protocol and gowl-hop over its CLI.
 *
 *   /hop/migrate          on A, typed into, moved to B: the same pid,
 *                         mapped on B with its colour, A empty, typing
 *                         reaches the same process, `list' shows it
 *   /hop/animated         frame callbacks keep coming after the move,
 *                         and the subsurface is rebuilt where it was;
 *                         then back to A
 *   /hop/target-dies      B killed in the middle of the rebuild: the
 *                         migration fails and the program is still on
 *                         A, still typing; a later migration works
 *   /hop/detached         A dies: the program waits, detached, and a
 *                         migration to B brings it back
 *   /hop/unreachable      a target that is not there: refused, nothing
 *                         moves
 *   /hop/dmabuf           GPU buffers (GBM, linear) on gles2 compositors:
 *                         frames keep coming, the dmabuf feedback is sent
 *                         again after the move, the picture is right
 *   /hop/syncobj          the same with explicit sync (drm-syncobj)
 *   /hop/clipboard        a program that owns the clipboard on A owns it
 *                         on B after the move (read back with wl-paste,
 *                         over data-control, on each compositor)
 *   /hop/xrgb             an XRGB8888 client with a zero padding byte
 *                         is its colour in a screenshot of a pixman
 *                         output, not a transparent hole
 *   /hop/x11              an X11 program run --x11: on A, typed into,
 *                         moved to B with its X server (the same
 *                         program and xwayland-satellite pids), its
 *                         colour on B, typing on B reaches it; the
 *                         display's socket and lock go with gowl-hop
 *   /hop/x11-on-demand    the same with the default X display, whose
 *                         server starts when the program connects
 *   /hop/x11-idle         a Wayland program: an X display is there,
 *                         no X server is started for it
 *   /hop/nested-session   a whole gowl on the Wayland backend, hopped
 *                         with --inhibit-shortcuts, an application in
 *                         it: the host's keys go to the nested session
 *                         only while its window has the focus, typing
 *                         through the host reaches the application in
 *                         it, and the whole session moves to B with the
 *                         application still running inside; then one
 *                         application hopped on its own moves out of
 *                         the nested session onto B
 *
 * Skips itself when the binaries are not built.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <json-glib/json-glib.h>
#include <cairo.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef GOWL_HOP_TEST_BIN_DIR
#define GOWL_HOP_TEST_BIN_DIR "build/release"
#endif

#define TEST_COLOR (0x3366ccu)

typedef struct {
	gchar *dir;
	GPid   pid;
} Proc;

/* ------------------------------------------------------------ helpers */

static gchar *
bin(
	const gchar *name
){
	return g_build_filename(GOWL_HOP_TEST_BIN_DIR, name, NULL);
}

static gboolean
have_binaries(void)
{
	static const gchar *const names[] = { "gowl", "gowl-hop", "hop-test-client",
	                                      NULL };
	guint i;

	for (i = 0; names[i] != NULL; i++) {
		g_autofree gchar *p = bin(names[i]);

		if (!g_file_test(p, G_FILE_TEST_IS_EXECUTABLE))
			return FALSE;
	}
	return TRUE;
}

/*
 * spawn:
 * @argv: the program
 * @env: its environment
 * @log: (nullable): where stdout and stderr go
 *
 * Returns: the pid, or 0.
 */
static GPid
spawn(
	gchar      **argv,
	gchar      **env,
	const gchar *log
){
	g_autoptr(GError) error = NULL;
	GPid pid;
	gint fd;

	fd = log != NULL ? open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)
	                 : -1;
	pid = 0;
	if (!g_spawn_async_with_fds(NULL, argv, env, G_SPAWN_DO_NOT_REAP_CHILD,
	                            NULL, NULL, &pid, -1, fd, fd, &error)) {
		g_printerr("spawn %s: %s\n", argv[0], error->message);
		pid = 0;
	}
	if (fd >= 0)
		close(fd);
	return pid;
}

/*
 * reap:
 * @pid: a child
 * @ms: how long to wait
 * @status: (out) (optional): its wait status
 *
 * Returns: TRUE when it exited in time.
 */
static gboolean
reap(
	GPid  pid,
	gint  ms,
	gint *status
){
	gint i;
	gint st;

	for (i = 0; i < ms / 20; i++) {
		pid_t r;

		r = waitpid(pid, &st, WNOHANG);
		if (r == pid) {
			if (status != NULL)
				*status = st;
			return TRUE;
		}
		g_usleep(20000);
	}
	return FALSE;
}

static void
stop(
	GPid pid
){
	if (pid <= 0)
		return;
	kill(pid, SIGTERM);
	if (!reap(pid, 3000, NULL)) {
		kill(pid, SIGKILL);
		reap(pid, 2000, NULL);
	}
}

static gchar **
base_env(
	const gchar *runtime
){
	gchar **env;

	env = g_get_environ();
	env = g_environ_setenv(env, "XDG_RUNTIME_DIR", runtime, TRUE);
	env = g_environ_unsetenv(env, "WAYLAND_DISPLAY");
	env = g_environ_unsetenv(env, "WAYLAND_SOCKET");
	env = g_environ_unsetenv(env, "DISPLAY");
	env = g_environ_unsetenv(env, "GOWL_SOCKET");
	env = g_environ_unsetenv(env, "GOWL_MCP_SOCKET");
	return env;
}

static gboolean
wait_path(
	const gchar *path,
	gint         ms
){
	gint i;

	for (i = 0; i < ms / 50; i++) {
		if (g_file_test(path, G_FILE_TEST_EXISTS))
			return TRUE;
		g_usleep(50000);
	}
	return FALSE;
}

/*
 * comp_start:
 * @c: (out caller-allocates): the compositor
 *
 * A headless gowl in a fresh runtime directory: pixman, one output,
 * a keyboard on the seat (so typing has somewhere to go), no systemd.
 */
static const gchar *comp_renderer = "pixman";

/*
 * comp_start_full:
 * @c: the compositor's record
 * @keyboard: whether its seat has a keyboard; a headless gowl with no
 *   input devices otherwise has none (an agent's desktop is like that)
 */
static gboolean
comp_start_full(
	Proc     *c,
	gboolean  keyboard
){
	g_autofree gchar *gowl = bin("gowl");
	g_autofree gchar *conf = NULL;
	g_autofree gchar *log = NULL;
	g_autofree gchar *sock = NULL;
	g_autofree gchar *way = NULL;
	g_auto(GStrv) env = NULL;
	gchar *argv[5];

	/* short: a socket path must fit in 108 bytes */
	c->dir = g_dir_make_tmp("hop-XXXXXX", NULL);
	if (c->dir == NULL)
		return FALSE;
	conf = g_build_filename(c->dir, "gowl.yaml", NULL);
	g_file_set_contents(conf, "modules: {}\n", -1, NULL);
	log = g_build_filename(c->dir, "gowl.log", NULL);
	env = base_env(c->dir);
	env = g_environ_setenv(env, "WLR_BACKENDS", "headless", TRUE);
	env = g_environ_setenv(env, "WLR_HEADLESS_OUTPUTS", "1", TRUE);
	env = g_environ_setenv(env, "WLR_RENDERER", comp_renderer, TRUE);
	if (g_strcmp0(comp_renderer, "pixman") != 0)
		env = g_environ_setenv(env, "WLR_RENDER_DRM_DEVICE",
		                       "/dev/dri/renderD128", TRUE);
	env = g_environ_setenv(env, "WLR_LIBINPUT_NO_DEVICES", "1", TRUE);
	env = g_environ_setenv(env, "GOWL_DISABLE_SYSTEMD", "1", TRUE);
	if (keyboard)
		env = g_environ_setenv(env, "GOWL_SEAT_KEYBOARD", "always", TRUE);
	else
		env = g_environ_unsetenv(env, "GOWL_SEAT_KEYBOARD");
	env = g_environ_setenv(env, "GOWL_OUTPUT_SIZE", "800x600", TRUE);
	env = g_environ_setenv(env, "LD_LIBRARY_PATH", GOWL_HOP_TEST_BIN_DIR, TRUE);
	argv[0] = gowl;
	argv[1] = (gchar *)"--no-c-config";
	argv[2] = (gchar *)"--config";
	argv[3] = conf;
	argv[4] = NULL;
	c->pid = spawn(argv, env, log);
	if (c->pid == 0)
		return FALSE;
	sock = g_build_filename(c->dir, "gowl.sock", NULL);
	way = g_build_filename(c->dir, "wayland-0", NULL);
	return wait_path(sock, 5000) && wait_path(way, 5000);
}

static gboolean
comp_start(
	Proc *c
){
	return comp_start_full(c, TRUE);
}

static gchar *
comp_display(
	Proc *c
){
	return g_build_filename(c->dir, "wayland-0", NULL);
}

static void
rm_tree(
	const gchar *dir
){
	g_autoptr(GDir) d = NULL;
	const gchar *name;

	if (dir == NULL)
		return;
	d = g_dir_open(dir, 0, NULL);
	while (d != NULL && (name = g_dir_read_name(d)) != NULL) {
		g_autofree gchar *p = g_build_filename(dir, name, NULL);

		if (g_file_test(p, G_FILE_TEST_IS_DIR)
		    && !g_file_test(p, G_FILE_TEST_IS_SYMLINK))
			rm_tree(p);
		else
			g_unlink(p);
	}
	g_rmdir(dir);
}

static void
proc_free(
	Proc *p
){
	stop(p->pid);
	p->pid = 0;
	if (g_getenv("GOWL_HOP_TEST_KEEP") == NULL)
		rm_tree(p->dir);
	else
		g_printerr("kept %s\n", p->dir);
	g_clear_pointer(&p->dir, g_free);
}

/*
 * rpc:
 * @c: a compositor
 * @method: a wire-protocol method
 * @params: (nullable): its params as JSON text
 *
 * Returns: (transfer full) (nullable): the result.
 */
static JsonNode *
rpc(
	Proc        *c,
	const gchar *method,
	const gchar *params
){
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) addr = NULL;
	g_autoptr(GSocketConnection) conn = NULL;
	g_autoptr(GDataInputStream) in = NULL;
	g_autofree gchar *path = g_build_filename(c->dir, "gowl.sock", NULL);
	g_autofree gchar *line = NULL;

	addr = g_unix_socket_address_new(path);
	g_socket_client_set_timeout(client, 5);
	conn = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr), NULL,
	                               NULL);
	if (conn == NULL)
		return NULL;
	line = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\""
	                       "%s%s}\n", method, params != NULL ? ",\"params\":" : "",
	                       params != NULL ? params : "");
	if (!g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(conn)),
	                               line, strlen(line), NULL, NULL, NULL))
		return NULL;
	in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(conn)));
	for (;;) {
		g_autofree gchar *reply = NULL;
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonObject *o;

		reply = g_data_input_stream_read_line(in, NULL, NULL, NULL);
		if (reply == NULL)
			return NULL;
		if (!json_parser_load_from_data(parser, reply, -1, NULL))
			continue;
		o = json_node_get_object(json_parser_get_root(parser));
		if (!json_object_has_member(o, "id"))
			continue;
		if (!json_object_has_member(o, "result"))
			return NULL;
		return json_node_copy(json_object_get_member(o, "result"));
	}
}

/*
 * find_window:
 * @c: a compositor
 * @app_id: an app id
 * @geom: (out caller-allocates) (optional): x, y, width, height, border
 *
 * Returns: the window id, or -1.
 */
static gint64
find_window(
	Proc        *c,
	const gchar *app_id,
	gint64      *geom
){
	g_autoptr(JsonNode) r = rpc(c, "windows.list", NULL);
	JsonArray *a;
	guint i;

	if (r == NULL || !JSON_NODE_HOLDS_ARRAY(r))
		return -1;
	a = json_node_get_array(r);
	for (i = 0; i < json_array_get_length(a); i++) {
		JsonObject *w = json_array_get_object_element(a, i);

		if (g_strcmp0(json_object_get_string_member(w, "app_id"), app_id) != 0)
			continue;
		if (geom != NULL) {
			geom[0] = json_object_get_int_member(w, "x");
			geom[1] = json_object_get_int_member(w, "y");
			geom[2] = json_object_get_int_member(w, "width");
			geom[3] = json_object_get_int_member(w, "height");
			geom[4] = json_object_get_int_member(w, "border");
		}
		return json_object_get_int_member(w, "id");
	}
	return -1;
}

static gint64
wait_window(
	Proc        *c,
	const gchar *app_id,
	gint64      *geom
){
	gint i;

	for (i = 0; i < 100; i++) {
		gint64 id = find_window(c, app_id, geom);

		if (id >= 0)
			return id;
		g_usleep(50000);
	}
	return -1;
}

static gboolean
type_into(
	Proc        *c,
	gint64       id,
	const gchar *text
){
	g_autofree gchar *esc = g_strescape(text, NULL);
	g_autofree gchar *params = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT
	                                           ",\"text\":\"%s\"}", id, esc);
	g_autoptr(JsonNode) r = rpc(c, "window.type_text", params);

	return r != NULL;
}

static gboolean
file_contains(
	const gchar *path,
	const gchar *needle,
	gint         ms
){
	gint i;

	for (i = 0; i < ms / 50; i++) {
		g_autofree gchar *text = NULL;

		if (g_file_get_contents(path, &text, NULL, NULL)
		    && strstr(text, needle) != NULL)
			return TRUE;
		g_usleep(50000);
	}
	return FALSE;
}

/*
 * pixel:
 * @c: a compositor
 * @x: output x
 * @y: output y
 *
 * Returns: the 0xRRGGBB on its output at (@x, @y), or 0xffffffff.
 */
static guint32
pixel(
	Proc *c,
	gint  x,
	gint  y
){
	g_autofree gchar *path = g_build_filename(c->dir, "shot.png", NULL);
	g_autofree gchar *params = g_strdup_printf("{\"path\":\"%s\"}", path);
	g_autoptr(JsonNode) r = rpc(c, "monitor.screenshot", params);
	cairo_surface_t *s;
	guint32 v;

	if (r == NULL)
		return 0xffffffffu;
	s = cairo_image_surface_create_from_png(path);
	if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS
	    || x >= cairo_image_surface_get_width(s)
	    || y >= cairo_image_surface_get_height(s)) {
		cairo_surface_destroy(s);
		return 0xffffffffu;
	}
	cairo_surface_flush(s);
	v = *(guint32 *)(cairo_image_surface_get_data(s)
	                 + y * cairo_image_surface_get_stride(s) + x * 4);
	cairo_surface_destroy(s);
	return v & 0xffffffu;
}

/*
 * wait_pixel:
 *
 * The first frame after a move may still be in flight.
 */
static gboolean
wait_pixel(
	Proc   *c,
	gint    x,
	gint    y,
	guint32 want
){
	gint i;

	for (i = 0; i < 40; i++) {
		if (pixel(c, x, y) == want)
			return TRUE;
		g_usleep(50000);
	}
	g_printerr("pixel (%d,%d) is %06x, wanted %06x\n", x, y, pixel(c, x, y),
	           want);
	return FALSE;
}

/*
 * hop_start:
 * @h: (out caller-allocates): gowl-hop's runtime directory and pid
 * @on: the compositor to start on
 * @client_args: (nullable): extra hop-test-client arguments
 * @extra: (nullable): extra environment, "NAME=VALUE"
 *
 * Starts `gowl-hop run -n t' with the test client writing to
 * h->dir/out.txt.
 */
static gboolean
hop_start(
	Proc               *h,
	Proc               *on,
	const gchar *const *client_args,
	const gchar        *extra
){
	g_autofree gchar *hop = bin("gowl-hop");
	g_autofree gchar *tc = bin("hop-test-client");
	g_autofree gchar *display = comp_display(on);
	g_autofree gchar *out = NULL;
	g_autofree gchar *log = NULL;
	g_autofree gchar *sock = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_auto(GStrv) env = NULL;
	guint i;

	h->dir = g_dir_make_tmp("hoph-XXXXXX", NULL);
	out = g_build_filename(h->dir, "out.txt", NULL);
	log = g_build_filename(h->dir, "hop.log", NULL);
	env = base_env(h->dir);
	if (extra != NULL) {
		g_auto(GStrv) kv = g_strsplit(extra, "=", 2);

		env = g_environ_setenv(env, kv[0], kv[1], TRUE);
	}
	g_ptr_array_add(argv, hop);
	g_ptr_array_add(argv, (gpointer)"run");
	g_ptr_array_add(argv, (gpointer)"-n");
	g_ptr_array_add(argv, (gpointer)"t");
	g_ptr_array_add(argv, (gpointer)"-d");
	g_ptr_array_add(argv, display);
	g_ptr_array_add(argv, (gpointer)"--");
	g_ptr_array_add(argv, tc);
	g_ptr_array_add(argv, (gpointer)"--out");
	g_ptr_array_add(argv, out);
	for (i = 0; client_args != NULL && client_args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)client_args[i]);
	g_ptr_array_add(argv, NULL);
	h->pid = spawn((gchar **)argv->pdata, env, log);
	sock = g_build_filename(h->dir, "gowl-hop", "t.sock", NULL);
	return h->pid != 0 && wait_path(sock, 5000);
}

/*
 * hop_cli:
 * @h: the gowl-hop instance
 * @out: (out) (optional): its stdout
 * @...: arguments, NULL-terminated
 *
 * Returns: the CLI's exit status.
 */
static gint
hop_cli(
	Proc   *h,
	gchar **out,
	...
){
	g_autofree gchar *hop = bin("gowl-hop");
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_auto(GStrv) env = base_env(h->dir);
	g_autofree gchar *err = NULL;
	const gchar *a;
	va_list ap;
	gint status;

	g_ptr_array_add(argv, hop);
	va_start(ap, out);
	while ((a = va_arg(ap, const gchar *)) != NULL)
		g_ptr_array_add(argv, (gpointer)a);
	va_end(ap);
	g_ptr_array_add(argv, NULL);
	if (!g_spawn_sync(NULL, (gchar **)argv->pdata, env, G_SPAWN_DEFAULT, NULL,
	                  NULL, out, &err, &status, NULL))
		return -1;
	if (err != NULL && err[0] != '\0')
		g_test_message("gowl-hop: %s", err);
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/*
 * client_pid:
 * @h: the gowl-hop instance
 *
 * Returns: the test client's pid, from the first line of its output.
 */
static gint
client_pid(
	Proc *h
){
	g_autofree gchar *out = g_build_filename(h->dir, "out.txt", NULL);
	g_autofree gchar *text = NULL;

	if (!wait_path(out, 3000) || !g_file_get_contents(out, &text, NULL, NULL))
		return -1;
	if (!g_str_has_prefix(text, "pid "))
		return -1;
	return (gint)g_ascii_strtoll(text + 4, NULL, 10);
}

/* -------------------------------------------------------------- tests */

static void
test_migrate(void)
{
	Proc a = { NULL, 0 }, b = { NULL, 0 }, h = { NULL, 0 };
	g_autofree gchar *bdisp = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *list = NULL;
	gint64 geom[5];
	gint64 id;
	gint pid;

	if (!have_binaries()) {
		g_test_skip("gowl, gowl-hop or hop-test-client not built");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(comp_start(&b));
	g_assert_true(hop_start(&h, &a, NULL, NULL));
	out = g_build_filename(h.dir, "out.txt", NULL);

	/* on A, and typing reaches it */
	id = wait_window(&a, "hop-test", NULL);
	g_assert_cmpint(id, >=, 0);
	pid = client_pid(&h);
	g_assert_cmpint(pid, >, 0);
	g_assert_true(type_into(&a, id, "one\n"));
	g_assert_true(file_contains(out, "one\n", 3000));

	/* list sees it */
	g_assert_cmpint(hop_cli(&h, &list, "list", NULL), ==, 0);
	g_assert_nonnull(strstr(list, "attached"));

	/* moved */
	bdisp = comp_display(&b);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "t", "--to", bdisp, NULL), ==, 0);

	/* the same process, on B, with its picture, and A has nothing */
	id = wait_window(&b, "hop-test", geom);
	g_assert_cmpint(id, >=, 0);
	g_assert_cmpint(find_window(&a, "hop-test", NULL), ==, -1);
	g_assert_cmpint(kill(pid, 0), ==, 0);
	g_assert_cmpint(client_pid(&h), ==, pid);
	g_assert_true(wait_pixel(&b, (gint)(geom[0] + geom[2] / 2),
	                         (gint)(geom[1] + geom[3] / 2), TEST_COLOR));

	/* typing on B reaches the same process */
	g_assert_true(type_into(&b, id, "two\n"));
	g_assert_true(file_contains(out, "one\ntwo\n", 3000));

	proc_free(&h);
	proc_free(&b);
	proc_free(&a);
}

/*
 * A move to a seat that never had a keyboard: asking it for one is
 * wl_seat.missing_capability, which kills the connection.  The rebuild
 * leaves the keyboard out, the program lets it go, and it has one
 * again -- typing reaches it -- when it moves back.
 */
static void
test_seat_capabilities(void)
{
	Proc a = { NULL, 0 }, b = { NULL, 0 }, h = { NULL, 0 };
	g_autofree gchar *adisp = NULL;
	g_autofree gchar *bdisp = NULL;
	g_autofree gchar *out = NULL;
	gint64 geom[5];
	gint64 id;
	gint pid;

	if (!have_binaries()) {
		g_test_skip("gowl, gowl-hop or hop-test-client not built");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(comp_start_full(&b, FALSE));
	g_assert_true(hop_start(&h, &a, NULL, NULL));
	out = g_build_filename(h.dir, "out.txt", NULL);

	id = wait_window(&a, "hop-test", NULL);
	g_assert_cmpint(id, >=, 0);
	pid = client_pid(&h);
	g_assert_true(type_into(&a, id, "one\n"));
	g_assert_true(file_contains(out, "one\n", 3000));

	/* to the seat with no keyboard: it moves, and draws there */
	bdisp = comp_display(&b);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "t", "--to", bdisp, NULL), ==, 0);
	id = wait_window(&b, "hop-test", geom);
	g_assert_cmpint(id, >=, 0);
	g_assert_cmpint(client_pid(&h), ==, pid);
	g_assert_true(wait_pixel(&b, (gint)(geom[0] + geom[2] / 2),
	                         (gint)(geom[1] + geom[3] / 2), TEST_COLOR));

	/* and back, where it has a keyboard again */
	adisp = comp_display(&a);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "t", "--to", adisp, NULL), ==, 0);
	id = wait_window(&a, "hop-test", NULL);
	g_assert_cmpint(id, >=, 0);
	g_assert_cmpint(kill(pid, 0), ==, 0);
	/* The program asks for its keyboard again only once it hears A's
	 * capabilities, so a key sent the moment the window maps can reach
	 * nobody: type until it arrives. */
	{
		gboolean got = FALSE;
		gint tries;

		for (tries = 0; tries < 10 && !got; tries++) {
			g_assert_true(type_into(&a, id, "two\n"));
			got = file_contains(out, "one\ntwo\n", 1000);
		}
		g_assert_true(got);
	}

	proc_free(&h);
	proc_free(&b);
	proc_free(&a);
}

static gboolean
frames_advance(
	const gchar *path
){
	g_autofree gchar *t1 = NULL;
	g_autofree gchar *t2 = NULL;
	gint i;

	for (i = 0; i < 40; i++) {
		g_clear_pointer(&t1, g_free);
		g_clear_pointer(&t2, g_free);
		if (g_file_get_contents(path, &t1, NULL, NULL)) {
			g_usleep(200000);
			if (g_file_get_contents(path, &t2, NULL, NULL)
			    && g_ascii_strtoull(t2, NULL, 10) > g_ascii_strtoull(t1, NULL, 10))
				return TRUE;
		} else {
			g_usleep(100000);
		}
	}
	return FALSE;
}

static void
test_animated(void)
{
	Proc a = { NULL, 0 }, b = { NULL, 0 }, h = { NULL, 0 };
	g_autofree gchar *adisp = NULL;
	g_autofree gchar *bdisp = NULL;
	g_autofree gchar *frames = NULL;
	gchar *args[5];
	gint64 geom[5];
	gint x0;
	gint y0;

	if (!have_binaries()) {
		g_test_skip("gowl, gowl-hop or hop-test-client not built");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(comp_start(&b));
	frames = g_build_filename(a.dir, "frames", NULL);
	args[0] = (gchar *)"--animate";
	args[1] = (gchar *)"--subsurface";
	args[2] = (gchar *)"--frames";
	args[3] = frames;
	args[4] = NULL;
	g_assert_true(hop_start(&h, &a, (const gchar *const *)args, NULL));
	g_assert_cmpint(wait_window(&a, "hop-test", NULL), >=, 0);
	g_assert_true(frames_advance(frames));

	bdisp = comp_display(&b);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "t", "--to", bdisp, NULL), ==, 0);
	g_assert_cmpint(wait_window(&b, "hop-test", geom), >=, 0);

	/* frame callbacks survived the move */
	g_assert_true(frames_advance(frames));

	/* the subsurface is where it was: 8,8 into the window, 32x32 green */
	x0 = (gint)(geom[0] + geom[4]);
	y0 = (gint)(geom[1] + geom[4]);
	g_assert_true(wait_pixel(&b, x0 + 8 + 16, y0 + 8 + 16, 0x00ff00u));

	/* and back */
	adisp = comp_display(&a);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "t", "--to", adisp, NULL), ==, 0);
	g_assert_cmpint(wait_window(&a, "hop-test", geom), >=, 0);
	g_assert_cmpint(find_window(&b, "hop-test", NULL), ==, -1);
	g_assert_true(frames_advance(frames));
	x0 = (gint)(geom[0] + geom[4]);
	y0 = (gint)(geom[1] + geom[4]);
	g_assert_true(wait_pixel(&a, x0 + 8 + 16, y0 + 8 + 16, 0x00ff00u));

	proc_free(&h);
	proc_free(&b);
	proc_free(&a);
}

static void
test_target_dies(void)
{
	Proc a = { NULL, 0 }, b = { NULL, 0 }, c = { NULL, 0 }, h = { NULL, 0 };
	g_autofree gchar *hop = bin("gowl-hop");
	g_autofree gchar *bdisp = NULL;
	g_autofree gchar *cdisp = NULL;
	g_autofree gchar *out = NULL;
	g_auto(GStrv) env = NULL;
	gchar *argv[6];
	GPid mig;
	gint status;
	gint64 id;
	gint pid;

	if (!have_binaries()) {
		g_test_skip("gowl, gowl-hop or hop-test-client not built");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(comp_start(&b));
	/* the rebuild pauses 1.5 s after making the objects on B */
	g_assert_true(hop_start(&h, &a, NULL, "GOWL_HOP_TEST_STALL_MS=1500"));
	out = g_build_filename(h.dir, "out.txt", NULL);
	g_assert_cmpint(wait_window(&a, "hop-test", NULL), >=, 0);
	pid = client_pid(&h);

	/* start the move, then kill B under it */
	bdisp = comp_display(&b);
	env = base_env(h.dir);
	argv[0] = hop;
	argv[1] = (gchar *)"migrate";
	argv[2] = (gchar *)"t";
	argv[3] = (gchar *)"--to";
	argv[4] = bdisp;
	argv[5] = NULL;
	mig = spawn(argv, env, NULL);
	g_assert_cmpint(mig, >, 0);
	g_usleep(500000);
	stop(b.pid);
	b.pid = 0;
	g_assert_true(reap(mig, 10000, &status));
	g_assert_true(WIFEXITED(status));
	g_assert_cmpint(WEXITSTATUS(status), !=, 0);

	/* still on A, still the same process, still typing */
	id = find_window(&a, "hop-test", NULL);
	g_assert_cmpint(id, >=, 0);
	g_assert_cmpint(kill(pid, 0), ==, 0);
	g_assert_true(type_into(&a, id, "after\n"));
	g_assert_true(file_contains(out, "after\n", 3000));

	/* and a migration that can succeed, does */
	g_assert_true(comp_start(&c));
	cdisp = comp_display(&c);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "t", "--to", cdisp, NULL), ==, 0);
	id = wait_window(&c, "hop-test", NULL);
	g_assert_cmpint(id, >=, 0);
	g_assert_true(type_into(&c, id, "moved\n"));
	g_assert_true(file_contains(out, "after\nmoved\n", 3000));

	proc_free(&h);
	proc_free(&c);
	proc_free(&b);
	proc_free(&a);
}

static void
test_detached(void)
{
	Proc a = { NULL, 0 }, b = { NULL, 0 }, h = { NULL, 0 };
	g_autofree gchar *bdisp = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *status = NULL;
	gint64 id;
	gint pid;
	gint i;

	if (!have_binaries()) {
		g_test_skip("gowl, gowl-hop or hop-test-client not built");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(comp_start(&b));
	g_assert_true(hop_start(&h, &a, NULL, NULL));
	out = g_build_filename(h.dir, "out.txt", NULL);
	g_assert_cmpint(wait_window(&a, "hop-test", NULL), >=, 0);
	pid = client_pid(&h);

	/* A goes away under the program */
	stop(a.pid);
	a.pid = 0;
	for (i = 0; i < 60; i++) {
		g_clear_pointer(&status, g_free);
		if (hop_cli(&h, &status, "status", "t", NULL) == 0
		    && strstr(status, "\"detached\"") != NULL)
			break;
		g_usleep(50000);
	}
	g_assert_nonnull(strstr(status, "\"detached\""));
	g_assert_cmpint(kill(pid, 0), ==, 0);

	/* and comes back on B */
	bdisp = comp_display(&b);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "t", "--to", bdisp, NULL), ==, 0);
	id = wait_window(&b, "hop-test", NULL);
	g_assert_cmpint(id, >=, 0);
	g_assert_true(type_into(&b, id, "back\n"));
	g_assert_true(file_contains(out, "back\n", 3000));

	proc_free(&h);
	proc_free(&b);
	proc_free(&a);
}

static void
test_unreachable(void)
{
	Proc a = { NULL, 0 }, h = { NULL, 0 };
	g_autofree gchar *nowhere = NULL;
	g_autofree gchar *out = NULL;
	gint64 id;

	if (!have_binaries()) {
		g_test_skip("gowl, gowl-hop or hop-test-client not built");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(hop_start(&h, &a, NULL, NULL));
	out = g_build_filename(h.dir, "out.txt", NULL);
	id = wait_window(&a, "hop-test", NULL);
	g_assert_cmpint(id, >=, 0);
	nowhere = g_build_filename(h.dir, "no-such-display", NULL);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "t", "--to", nowhere, NULL), ==, 1);
	g_assert_cmpint(find_window(&a, "hop-test", NULL), ==, id);
	g_assert_true(type_into(&a, id, "here\n"));
	g_assert_true(file_contains(out, "here\n", 3000));
	proc_free(&h);
	proc_free(&a);
}

/*
 * gpu_available:
 *
 * A render node, and a test client built with GBM.
 */
static gboolean
gpu_available(void)
{
	g_autofree gchar *tc = bin("hop-test-client");
	gchar *argv[3];
	gint status;

	if (!have_binaries() || access("/dev/dri/renderD128", R_OK | W_OK) != 0)
		return FALSE;
	argv[0] = tc;
	argv[1] = (gchar *)"--has-gpu";
	argv[2] = NULL;
	if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL,
	                  &status, NULL))
		return FALSE;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static gulong
read_count(
	const gchar *path
){
	g_autofree gchar *t = NULL;

	if (!g_file_get_contents(path, &t, NULL, NULL))
		return 0;
	return (gulong)g_ascii_strtoull(t, NULL, 10);
}

static void
gpu_case(
	gboolean syncobj
){
	Proc a = { NULL, 0 }, b = { NULL, 0 }, h = { NULL, 0 };
	g_autofree gchar *bdisp = NULL;
	g_autofree gchar *frames = NULL;
	g_autofree gchar *fb = NULL;
	gchar *args[8];
	gint64 geom[5];
	gulong fb_before;
	guint n;
	gint i;

	if (!gpu_available()) {
		g_test_skip("no render node, or hop-test-client built without GBM");
		return;
	}
	comp_renderer = "gles2";
	g_assert_true(comp_start(&a));
	g_assert_true(comp_start(&b));
	comp_renderer = "pixman";
	frames = g_build_filename(a.dir, "frames", NULL);
	fb = g_build_filename(a.dir, "feedback", NULL);
	n = 0;
	args[n++] = (gchar *)"--dmabuf";
	args[n++] = (gchar *)"--animate";
	args[n++] = (gchar *)"--frames";
	args[n++] = frames;
	args[n++] = (gchar *)"--feedback";
	args[n++] = fb;
	if (syncobj)
		args[n++] = (gchar *)"--syncobj";
	args[n] = NULL;
	g_assert_true(hop_start(&h, &a, (const gchar *const *)args, NULL));
	g_assert_cmpint(wait_window(&a, "hop-test", NULL), >=, 0);
	g_assert_true(frames_advance(frames));
	for (i = 0; i < 40 && read_count(fb) == 0; i++)
		g_usleep(50000);
	fb_before = read_count(fb);
	g_assert_cmpuint(fb_before, >=, 1);

	bdisp = comp_display(&b);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "t", "--to", bdisp, NULL), ==, 0);
	g_assert_cmpint(wait_window(&b, "hop-test", geom), >=, 0);
	g_assert_cmpint(find_window(&a, "hop-test", NULL), ==, -1);

	/* still drawing, told about B's formats, and visible */
	g_assert_true(frames_advance(frames));
	for (i = 0; i < 40 && read_count(fb) <= fb_before; i++)
		g_usleep(50000);
	g_assert_cmpuint(read_count(fb), >, fb_before);
	g_assert_cmpuint(pixel(&b, (gint)(geom[0] + geom[2] / 2),
	                       (gint)(geom[1] + geom[3] / 2)) & 0xffff00u,
	                 ==, TEST_COLOR & 0xffff00u);

	proc_free(&h);
	proc_free(&b);
	proc_free(&a);
}

static void
test_dmabuf(void)
{
	gpu_case(FALSE);
}

static void
test_syncobj(void)
{
	gpu_case(TRUE);
}

/*
 * hop_start_program:
 * @h: (out caller-allocates): gowl-hop's runtime directory and pid
 * @on: the compositor to start on
 * @id: the instance name
 * @opts: (nullable): extra `run' options
 * @program: the program and its arguments
 *
 * Returns: TRUE once the instance's control socket exists.
 */
static gboolean
hop_start_program(
	Proc               *h,
	Proc               *on,
	const gchar        *id,
	const gchar *const *opts,
	const gchar *const *program
){
	g_autofree gchar *hop = bin("gowl-hop");
	g_autofree gchar *display = comp_display(on);
	g_autofree gchar *log = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *sock = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_auto(GStrv) env = NULL;
	guint i;

	h->dir = g_dir_make_tmp("hoph-XXXXXX", NULL);
	log = g_build_filename(h->dir, "hop.log", NULL);
	env = base_env(h->dir);
	g_ptr_array_add(argv, hop);
	g_ptr_array_add(argv, (gpointer)"run");
	g_ptr_array_add(argv, (gpointer)"-n");
	g_ptr_array_add(argv, (gpointer)id);
	g_ptr_array_add(argv, (gpointer)"-d");
	g_ptr_array_add(argv, display);
	for (i = 0; opts != NULL && opts[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)opts[i]);
	g_ptr_array_add(argv, (gpointer)"--");
	for (i = 0; program[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)program[i]);
	g_ptr_array_add(argv, NULL);
	h->pid = spawn((gchar **)argv->pdata, env, log);
	name = g_strdup_printf("%s.sock", id);
	sock = g_build_filename(h->dir, "gowl-hop", name, NULL);
	return h->pid != 0 && wait_path(sock, 5000);
}

/*
 * inhibited:
 * @h: a gowl-hop instance
 * @id: its name
 *
 * Returns: whether its compositor currently gives it the shortcuts.
 */
static gboolean
inhibited(
	Proc        *h,
	const gchar *id
){
	g_autofree gchar *out = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonArray *clients;
	guint i;

	if (hop_cli(h, &out, "status", id, NULL) != 0
	    || !json_parser_load_from_data(parser, out, -1, NULL))
		return FALSE;
	clients = json_object_get_array_member(
		json_node_get_object(json_parser_get_root(parser)), "clients");
	for (i = 0; i < json_array_get_length(clients); i++) {
		JsonObject *c = json_array_get_object_element(clients, i);

		if (json_object_get_boolean_member(c, "shortcuts_inhibited"))
			return TRUE;
	}
	return FALSE;
}

static gboolean
wait_inhibited(
	Proc        *h,
	const gchar *id,
	gboolean     want
){
	gint i;

	for (i = 0; i < 60; i++) {
		if (inhibited(h, id) == want)
			return TRUE;
		g_usleep(50000);
	}
	return FALSE;
}

static void
test_nested_session(void)
{
	Proc a = { NULL, 0 }, b = { NULL, 0 }, h = { NULL, 0 }, h2 = { NULL, 0 };
	Proc n = { NULL, 0 };
	g_autofree gchar *gowl = bin("gowl");
	g_autofree gchar *tc = bin("hop-test-client");
	g_autofree gchar *conf = NULL;
	g_autofree gchar *xdg = NULL;
	g_autofree gchar *ld = NULL;
	g_autofree gchar *ndisp = NULL;
	g_autofree gchar *bdisp = NULL;
	g_autofree gchar *inner_out = NULL;
	g_autofree gchar *inside_out = NULL;
	g_autofree gchar *wl = NULL;
	g_autofree gchar *adisp = NULL;
	g_auto(GStrv) env = NULL;
	const gchar *opts[2];
	const gchar *nested[11];
	const gchar *inside[6];
	gchar *argv[6];
	GPid inner;
	GPid other;
	gint64 id;
	gint pid;

	if (!have_binaries()) {
		g_test_skip("gowl, gowl-hop or hop-test-client not built");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(comp_start(&b));

	/* the nested session: a gowl on the Wayland backend, hopped whole */
	n.dir = g_dir_make_tmp("hopn-XXXXXX", NULL);
	conf = g_build_filename(n.dir, "gowl.yaml", NULL);
	g_file_set_contents(conf, "modules: {}\n", -1, NULL);
	xdg = g_strdup_printf("XDG_RUNTIME_DIR=%s", n.dir);
	ld = g_strdup_printf("LD_LIBRARY_PATH=%s", GOWL_HOP_TEST_BIN_DIR);
	nested[0] = "env";
	nested[1] = xdg;
	nested[2] = "WLR_BACKENDS=wayland";
	nested[3] = "WLR_RENDERER=pixman";
	nested[4] = "GOWL_DISABLE_SYSTEMD=1";
	nested[5] = ld;
	nested[6] = gowl;
	nested[7] = "--no-c-config";
	nested[8] = "--config";
	nested[9] = conf;
	nested[10] = NULL;
	opts[0] = "--inhibit-shortcuts";
	opts[1] = NULL;
	g_assert_true(hop_start_program(&h, &a, "nest", opts, nested));
	wl = g_build_filename(n.dir, "wayland-0", NULL);
	g_assert_true(wait_path(wl, 5000));
	g_assert_cmpint(wait_window(&a, "cmacs", NULL), >=, 0);

	/* an application inside it */
	ndisp = comp_display(&n);
	inner_out = g_build_filename(n.dir, "inner.out", NULL);
	env = base_env(n.dir);
	env = g_environ_setenv(env, "WAYLAND_DISPLAY", ndisp, TRUE);
	argv[0] = tc;
	argv[1] = (gchar *)"--out";
	argv[2] = inner_out;
	argv[3] = (gchar *)"--app-id";
	argv[4] = (gchar *)"inner";
	argv[5] = NULL;
	inner = spawn(argv, env, NULL);
	g_assert_cmpint(inner, >, 0);
	g_assert_cmpint(wait_window(&n, "inner", NULL), >=, 0);

	/* focused on A: A's keys belong to the nested session */
	id = wait_window(&a, "cmacs", NULL);
	g_assert_true(wait_inhibited(&h, "nest", TRUE));
	g_assert_true(type_into(&a, id, "ab"));
	g_assert_true(file_contains(inner_out, "ab", 3000));

	/* another window takes the focus: the keys go back to A */
	g_clear_pointer(&env, g_strfreev);
	env = base_env(a.dir);
	adisp = comp_display(&a);
	env = g_environ_setenv(env, "WAYLAND_DISPLAY", adisp, TRUE);
	argv[2] = g_build_filename(a.dir, "other.out", NULL);
	argv[4] = (gchar *)"other";
	other = spawn(argv, env, NULL);
	g_free(argv[2]);
	g_assert_cmpint(wait_window(&a, "other", NULL), >=, 0);
	g_assert_true(wait_inhibited(&h, "nest", FALSE));
	{
		g_autofree gchar *p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT "}", id);
		g_autoptr(JsonNode) r = rpc(&a, "window.focus", p);

		g_assert_nonnull(r);
	}
	g_assert_true(wait_inhibited(&h, "nest", TRUE));

	/* the whole session moves to B, the application still inside */
	pid = (gint)inner;
	bdisp = comp_display(&b);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "nest", "--to", bdisp, NULL), ==, 0);
	id = wait_window(&b, "cmacs", NULL);
	g_assert_cmpint(id, >=, 0);
	g_assert_cmpint(find_window(&a, "cmacs", NULL), ==, -1);
	g_assert_cmpint(kill(pid, 0), ==, 0);
	g_assert_cmpint(find_window(&n, "inner", NULL), >=, 0);
	g_assert_true(wait_inhibited(&h, "nest", TRUE));
	g_assert_true(type_into(&b, id, "cd"));
	g_assert_true(file_contains(inner_out, "abcd", 3000));

	/* one application, hopped on its own, out of the nested session */
	inside_out = g_build_filename(n.dir, "inside.out", NULL);
	inside[0] = tc;
	inside[1] = "--out";
	inside[2] = inside_out;
	inside[3] = "--app-id";
	inside[4] = "inside";
	inside[5] = NULL;
	g_assert_true(hop_start_program(&h2, &n, "inside", NULL, inside));
	g_assert_cmpint(wait_window(&n, "inside", NULL), >=, 0);
	g_assert_cmpint(hop_cli(&h2, NULL, "migrate", "inside", "--to", bdisp,
	                        NULL), ==, 0);
	id = wait_window(&b, "inside", NULL);
	g_assert_cmpint(id, >=, 0);
	g_assert_cmpint(find_window(&n, "inside", NULL), ==, -1);
	g_assert_true(type_into(&b, id, "out\n"));
	g_assert_true(file_contains(inside_out, "out\n", 3000));

	proc_free(&h2);
	stop(inner);
	stop(other);
	proc_free(&h);
	n.pid = 0;
	proc_free(&n);
	proc_free(&b);
	proc_free(&a);
}

/*
 * paste:
 * @c: a compositor
 *
 * Returns: (transfer full) (nullable): its clipboard, through wl-paste.
 */
static gchar *
paste(
	Proc *c
){
	g_autofree gchar *disp = comp_display(c);
	g_auto(GStrv) env = base_env(c->dir);
	gchar *argv[5];
	gchar *out;
	gint status;

	env = g_environ_setenv(env, "WAYLAND_DISPLAY", disp, TRUE);
	argv[0] = (gchar *)"timeout";
	argv[1] = (gchar *)"5";
	argv[2] = (gchar *)"wl-paste";
	argv[3] = (gchar *)"--no-newline";
	argv[4] = NULL;
	out = NULL;
	if (!g_spawn_sync(NULL, argv, env, G_SPAWN_SEARCH_PATH
	                  | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL,
	                  &status, NULL)
	    || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		g_free(out);
		return NULL;
	}
	return out;
}

static gboolean
wait_paste(
	Proc        *c,
	const gchar *want
){
	gint i;

	for (i = 0; i < 40; i++) {
		g_autofree gchar *got = paste(c);

		if (g_strcmp0(got, want) == 0)
			return TRUE;
		g_usleep(100000);
	}
	return FALSE;
}

static void
test_clipboard(void)
{
	Proc a = { NULL, 0 }, b = { NULL, 0 }, h = { NULL, 0 };
	g_autofree gchar *wl = g_find_program_in_path("wl-paste");
	g_autofree gchar *bdisp = NULL;
	gchar *args[3];

	if (!have_binaries() || wl == NULL) {
		g_test_skip("binaries or wl-paste missing");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(comp_start(&b));
	args[0] = (gchar *)"--copy";
	args[1] = (gchar *)"hop-clip";
	args[2] = NULL;
	g_assert_true(hop_start(&h, &a, (const gchar *const *)args, NULL));
	g_assert_cmpint(wait_window(&a, "hop-test", NULL), >=, 0);
	g_assert_true(wait_paste(&a, "hop-clip"));

	bdisp = comp_display(&b);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "t", "--to", bdisp, NULL), ==, 0);
	g_assert_cmpint(wait_window(&b, "hop-test", NULL), >=, 0);
	g_assert_true(wait_paste(&b, "hop-clip"));

	proc_free(&h);
	proc_free(&b);
	proc_free(&a);
}

/*
 * An XRGB8888 client whose padding byte is 0 (as Xwayland's are): it
 * is opaque, and the screenshot -- on a pixman output, itself XRGB --
 * must show its colour, not a transparent hole.
 */
static void
test_xrgb(void)
{
	Proc a = { NULL, 0 }, h = { NULL, 0 };
	static const gchar *const args[] = { "--xrgb", "--color", "0x003366cc",
	                                     NULL };
	gint64 geom[5];

	if (!have_binaries()) {
		g_test_skip("gowl, gowl-hop or hop-test-client not built");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(hop_start(&h, &a, args, NULL));
	g_assert_cmpint(wait_window(&a, "hop-test", geom), >=, 0);
	g_assert_true(wait_pixel(&a, (gint)(geom[0] + geom[2] / 2),
	                         (gint)(geom[1] + geom[3] / 2), TEST_COLOR));
	proc_free(&h);
	proc_free(&a);
}

/*
 * status_int:
 * @h: a gowl-hop instance
 * @id: its name
 * @member: a hop.status member
 *
 * Returns: that integer member, or -1.
 */
static gint64
status_int(
	Proc        *h,
	const gchar *id,
	const gchar *member
){
	g_autofree gchar *out = NULL;
	g_autoptr(JsonParser) p = json_parser_new();
	JsonObject *o;

	if (hop_cli(h, &out, "status", id, NULL) != 0
	    || !json_parser_load_from_data(p, out, -1, NULL)
	    || !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p)))
		return -1;
	o = json_node_get_object(json_parser_get_root(p));
	if (!json_object_has_member(o, member))
		return -1;
	return json_object_get_int_member(o, member);
}

/*
 * x11_case:
 * @always: run --x11 (the X server at once, the program pointed at X),
 *   else the default: an X display whose server starts when the
 *   program first connects
 *
 * An X11 program behind gowl-hop: its X server (xwayland-satellite and
 * the Xwayland behind it) is gowl-hop's client, so the whole X side
 * moves.  On A, typed into, moved to B: the same program pid and the
 * same X server pid, its colour on B, A empty, typing on B reaches it.
 * When gowl-hop goes, so does its display: socket file and lock.
 */
static void
x11_case(
	gboolean always
){
	Proc a = { NULL, 0 }, b = { NULL, 0 }, h = { NULL, 0 };
	g_autofree gchar *xc = bin("hop-x11-test-client");
	g_autofree gchar *sat = g_find_program_in_path("xwayland-satellite");
	g_autofree gchar *xw = g_find_program_in_path("Xwayland");
	g_autofree gchar *bdisp = NULL;
	g_autofree gchar *outdir = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *sock = NULL;
	g_autofree gchar *lock = NULL;
	const gchar *opts[2];
	const gchar *program[4];
	gint64 geom[5];
	gint64 satellite;
	gint64 display;
	gint64 id;
	gint pid;

	if (!have_binaries() || !g_file_test(xc, G_FILE_TEST_IS_EXECUTABLE)) {
		g_test_skip("gowl-hop or hop-x11-test-client not built");
		return;
	}
	if (sat == NULL || xw == NULL) {
		g_test_skip("xwayland-satellite or Xwayland not installed");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(comp_start(&b));
	outdir = g_dir_make_tmp("hopx-XXXXXX", NULL);
	out = g_build_filename(outdir, "out.txt", NULL);
	opts[0] = always ? "--x11" : NULL;
	opts[1] = NULL;
	program[0] = xc;
	program[1] = "--out";
	program[2] = out;
	program[3] = NULL;
	g_assert_true(hop_start_program(&h, &a, "x", opts, program));

	/* on A, through its own X server, and typing reaches it */
	id = wait_window(&a, "hop-x11-test", geom);
	g_assert_cmpint(id, >=, 0);
	g_assert_true(file_contains(out, "pid ", 3000));
	g_assert_true(g_file_get_contents(out, &text, NULL, NULL));
	pid = (gint)g_ascii_strtoll(text + 4, NULL, 10);
	g_assert_cmpint(pid, >, 0);
	satellite = status_int(&h, "x", "satellite_pid");
	g_assert_cmpint(satellite, >, 0);
	g_assert_true(wait_pixel(&a, (gint)(geom[0] + geom[2] / 2),
	                         (gint)(geom[1] + geom[3] / 2), TEST_COLOR));
	g_assert_true(type_into(&a, id, "one\n"));
	g_assert_true(file_contains(out, "one\n", 3000));

	/* moved: the program and its X server are the same processes */
	bdisp = comp_display(&b);
	g_assert_cmpint(hop_cli(&h, NULL, "migrate", "x", "--to", bdisp, NULL),
	                ==, 0);
	id = wait_window(&b, "hop-x11-test", geom);
	g_assert_cmpint(id, >=, 0);
	g_assert_cmpint(find_window(&a, "hop-x11-test", NULL), ==, -1);
	g_assert_cmpint(kill(pid, 0), ==, 0);
	g_assert_cmpint(status_int(&h, "x", "satellite_pid"), ==, satellite);
	g_assert_cmpint(kill((pid_t)satellite, 0), ==, 0);
	g_assert_true(wait_pixel(&b, (gint)(geom[0] + geom[2] / 2),
	                         (gint)(geom[1] + geom[3] / 2), TEST_COLOR));
	g_assert_true(type_into(&b, id, "two\n"));
	g_assert_true(file_contains(out, "one\ntwo\n", 3000));

	/* gowl-hop gone: its display is given back */
	{
		g_autofree gchar *st = NULL;
		g_autoptr(JsonParser) p = json_parser_new();
		const gchar *x;

		g_assert_cmpint(hop_cli(&h, &st, "status", "x", NULL), ==, 0);
		g_assert_true(json_parser_load_from_data(p, st, -1, NULL));
		x = json_object_get_string_member(
			json_node_get_object(json_parser_get_root(p)), "x11_display");
		g_assert_nonnull(x);
		display = g_ascii_strtoll(x + 1, NULL, 10);
	}
	sock = g_strdup_printf("/tmp/.X11-unix/X%" G_GINT64_FORMAT, display);
	lock = g_strdup_printf("/tmp/.X%" G_GINT64_FORMAT "-lock", display);
	g_assert_true(g_file_test(lock, G_FILE_TEST_EXISTS));
	proc_free(&h);
	g_assert_false(g_file_test(sock, G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(lock, G_FILE_TEST_EXISTS));
	proc_free(&b);
	proc_free(&a);
	rm_tree(outdir);
}

static void
test_x11(void)
{
	x11_case(TRUE);
}

static void
test_x11_on_demand(void)
{
	x11_case(FALSE);
}

/*
 * A Wayland program has an X display it never uses: no X server is
 * started for it, and DISPLAY is gowl-hop's, never the compositor's.
 */
static void
test_x11_idle(void)
{
	Proc a = { NULL, 0 }, h = { NULL, 0 };
	g_autofree gchar *sat = g_find_program_in_path("xwayland-satellite");
	g_autofree gchar *st = NULL;
	g_autoptr(JsonParser) p = json_parser_new();
	JsonObject *o;

	if (!have_binaries()) {
		g_test_skip("gowl, gowl-hop or hop-test-client not built");
		return;
	}
	if (sat == NULL) {
		g_test_skip("xwayland-satellite not installed");
		return;
	}
	g_assert_true(comp_start(&a));
	g_assert_true(hop_start(&h, &a, NULL, NULL));
	g_assert_cmpint(wait_window(&a, "hop-test", NULL), >=, 0);
	g_assert_cmpint(hop_cli(&h, &st, "status", "t", NULL), ==, 0);
	g_assert_true(json_parser_load_from_data(p, st, -1, NULL));
	o = json_node_get_object(json_parser_get_root(p));
	g_assert_cmpstr(json_object_get_string_member(o, "x11"), ==, "on-demand");
	g_assert_nonnull(json_object_get_string_member(o, "x11_display"));
	g_assert_cmpint(json_object_get_int_member(o, "satellite_pid"), ==, 0);
	proc_free(&h);
	proc_free(&a);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	signal(SIGPIPE, SIG_IGN);
	g_test_add_func("/hop/migrate", test_migrate);
	g_test_add_func("/hop/seat-capabilities", test_seat_capabilities);
	g_test_add_func("/hop/animated", test_animated);
	g_test_add_func("/hop/target-dies", test_target_dies);
	g_test_add_func("/hop/detached", test_detached);
	g_test_add_func("/hop/unreachable", test_unreachable);
	g_test_add_func("/hop/dmabuf", test_dmabuf);
	g_test_add_func("/hop/syncobj", test_syncobj);
	g_test_add_func("/hop/clipboard", test_clipboard);
	g_test_add_func("/hop/nested-session", test_nested_session);
	g_test_add_func("/hop/xrgb", test_xrgb);
	g_test_add_func("/hop/x11", test_x11);
	g_test_add_func("/hop/x11-on-demand", test_x11_on_demand);
	g_test_add_func("/hop/x11-idle", test_x11_idle);
	return g_test_run();
}
