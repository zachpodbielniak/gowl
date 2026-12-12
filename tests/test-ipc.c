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
 * The IPC socket, end to end: a headless compositor with its socket
 * up, and a plain socket client sending lines and reading lines.
 *
 * Before this the socket read every command and answered none -- the
 * `command-received' signal it emitted had no listener -- so every
 * command a script sent was silently dropped.  Now each line gets one
 * line back: JSON for a query, OK/ERROR otherwise, and a subscriber
 * sees the events the compositor pushes.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/resource.h>
#include <json-glib/json-glib.h>
#include "gowl.h"
#include "core/gowl-core-private.h"
#include "config/gowl-config.h"
#include "ipc/gowl-ipc.h"

typedef struct {
	gchar             *runtime;
	GowlConfig        *config;
	GowlCompositor    *compositor;
	GowlIpc           *ipc;
	GSocketConnection *conn;
	GDataInputStream  *in;
	GOutputStream     *out;
} Fixture;

static void
pump(Fixture *f, gint msec)
{
	gint64 until = g_get_monotonic_time() + (gint64)msec * 1000;

	while (g_get_monotonic_time() < until) {
		wl_display_flush_clients(f->compositor->wl_display);
		wl_event_loop_dispatch(f->compositor->event_loop, 5);
	}
}

static void
fixture_setup(Fixture *f, gconstpointer data)
{
	const gchar *parent;
	gchar *state, *sock;
	GError *error = NULL;
	GSocketClient *client;
	GSocketAddress *addr;
	(void)data;

	parent = g_getenv("XDG_RUNTIME_DIR");
	if (parent == NULL || !g_file_test(parent, G_FILE_TEST_IS_DIR))
		parent = g_get_tmp_dir();
	f->runtime = g_build_filename(parent, "gowl-ipc-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(f->runtime, 0700));
	state = g_build_filename(f->runtime, "state", NULL);
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", f->runtime, TRUE);
	g_setenv("XDG_STATE_HOME", state, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);
	g_free(state);

	f->config = gowl_config_new();
	f->compositor = gowl_compositor_new();
	gowl_compositor_set_config(f->compositor, f->config);
	if (!gowl_compositor_start(f->compositor, &error))
		g_error("could not start a headless compositor: %s",
		        error->message);

	/* The socket, under the private runtime dir, and the compositor's
	 * commands behind it. */
	sock = g_build_filename(f->runtime, "gowl.sock", NULL);
	f->ipc = gowl_ipc_new(sock);
	g_assert_true(gowl_ipc_start(f->ipc, f->compositor->event_loop, &error));
	g_assert_no_error(error);
	gowl_compositor_set_ipc(f->compositor, f->ipc);

	client = g_socket_client_new();
	addr = g_unix_socket_address_new(sock);
	f->conn = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr),
	                                  NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(f->conn);
	f->out = g_io_stream_get_output_stream(G_IO_STREAM(f->conn));
	f->in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(f->conn)));
	g_object_unref(client);
	g_object_unref(addr);
	g_free(sock);
	/* The accept happens in the compositor's loop. */
	pump(f, 50);
}

static void
fixture_teardown(Fixture *f, gconstpointer data)
{
	static const gchar *const store[] = { "state/gowl", "state" };
	gsize i;
	(void)data;

	g_object_unref(f->in);
	g_object_unref(f->conn);
	gowl_compositor_set_ipc(f->compositor, NULL);
	gowl_ipc_stop(f->ipc);
	g_object_unref(f->ipc);
	g_object_unref(f->compositor);
	g_object_unref(f->config);
	for (i = 0; i < G_N_ELEMENTS(store); i++) {
		gchar *path = g_build_filename(f->runtime, store[i], NULL);

		if (g_file_test(path, G_FILE_TEST_IS_DIR))
			g_rmdir(path);
		g_free(path);
	}
	g_rmdir(f->runtime);
	g_free(f->runtime);
}

/* Send a line; run the compositor's loop; read the reply line. */
static gchar *
ask(Fixture *f, const gchar *cmd)
{
	g_autofree gchar *line = g_strdup_printf("%s\n", cmd);
	GError *error = NULL;
	gchar *reply;

	g_assert_true(g_output_stream_write_all(f->out, line, strlen(line),
	                                        NULL, NULL, &error));
	g_assert_no_error(error);
	pump(f, 50);
	reply = g_data_input_stream_read_line_utf8(f->in, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(reply);
	return reply;
}

static JsonNode *
parse(const gchar *text)
{
	JsonParser *p = json_parser_new();
	JsonNode *root;

	g_assert_true(json_parser_load_from_data(p, text, -1, NULL));
	root = json_node_copy(json_parser_get_root(p));
	g_object_unref(p);
	return root;
}

static void
test_queries_answer_json(Fixture *f, gconstpointer data)
{
	g_autofree gchar *r = NULL;
	JsonNode *n;
	JsonObject *o;
	(void)data;

	r = ask(f, "ping");
	g_assert_cmpstr(r, ==, "pong");
	g_free(r);

	/* No windows: an empty array, still JSON. */
	r = ask(f, "clients");
	n = parse(r);
	g_assert_true(JSON_NODE_HOLDS_ARRAY(n));
	g_assert_cmpuint(json_array_get_length(json_node_get_array(n)), ==, 0);
	json_node_unref(n);
	g_free(r);

	r = ask(f, "focused");
	g_assert_cmpstr(r, ==, "null");
	g_free(r);

	/* The headless output, with its tags and layout. */
	r = ask(f, "monitors");
	n = parse(r);
	g_assert_true(JSON_NODE_HOLDS_ARRAY(n));
	g_assert_cmpuint(json_array_get_length(json_node_get_array(n)), ==, 1);
	o = json_array_get_object_element(json_node_get_array(n), 0);
	g_assert_true(json_object_get_boolean_member(o, "focused"));
	g_assert_cmpint(json_object_get_int_member(o, "tags"), ==, 1);
	g_assert_cmpint(json_object_get_int_member(o, "width"), >, 0);
	json_node_unref(n);
	g_free(r);

	/* No profiles configured: nothing active, an empty list. */
	r = ask(f, "profile");
	n = parse(r);
	o = json_node_get_object(n);
	g_assert_true(json_object_get_null_member(o, "active"));
	g_assert_cmpuint(json_array_get_length(
		json_object_get_array_member(o, "profiles")), ==, 0);
	json_node_unref(n);
	g_free(r);

	r = ask(f, "tags");
	n = parse(r);
	o = json_node_get_object(n);
	g_assert_cmpint(json_object_get_int_member(o, "active"), ==, 1);
	g_assert_cmpint(json_object_get_int_member(o, "occupied"), ==, 0);
	json_node_unref(n);
	g_free(r);

	r = ask(f, "keyboard-layout");
	n = parse(r);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(n),
	                                           "index"), ==, 0);
	json_node_unref(n);
	r = NULL;
}

static void
test_commands_answer_ok_or_error(Fixture *f, gconstpointer data)
{
	g_autofree gchar *r = NULL;
	(void)data;

	r = ask(f, "mode");
	g_assert_cmpstr(r, ==, "default");
	g_free(r);
	/* A mode exists when a keybind is in it.  One no bind declares
	 * is refused: entering it left no key bound, not even one to get
	 * back out by. */
	r = ask(f, "mode resize");
	g_assert_true(g_str_has_prefix(r, "ERROR"));
	g_assert_cmpstr(gowl_compositor_get_key_mode(f->compositor), ==,
	                "default");
	g_free(r);
	gowl_config_add_keybind_ex(f->config, 0, XKB_KEY_Escape,
	                           GOWL_ACTION_MODE, "default", NULL, "resize",
	                           0);
	r = ask(f, "mode resize");
	g_assert_cmpstr(r, ==, "resize");
	g_assert_cmpstr(gowl_compositor_get_key_mode(f->compositor), ==, "resize");
	g_free(r);
	r = ask(f, "mode default");
	g_assert_cmpstr(r, ==, "default");
	g_free(r);

	r = ask(f, "view 4");
	g_assert_cmpstr(r, ==, "OK");
	g_assert_cmpuint(f->compositor->selmon->tagset[f->compositor->selmon->seltags],
	                 ==, 4);
	g_free(r);
	r = ask(f, "view 0");
	g_assert_true(g_str_has_prefix(r, "ERROR"));
	g_free(r);

	/* An action by name, with its argument. */
	r = ask(f, "action tag-view 2");
	g_assert_cmpstr(r, ==, "OK");
	g_assert_cmpuint(f->compositor->selmon->tagset[f->compositor->selmon->seltags],
	                 ==, 2);
	g_free(r);
	r = ask(f, "action no-such-action");
	g_assert_true(g_str_has_prefix(r, "ERROR unknown action"));
	g_free(r);

	/* A key with nothing bound, then bound. */
	r = ask(f, "dispatch Super+F12");
	g_assert_true(g_str_has_prefix(r, "ERROR"));
	g_free(r);
	gowl_config_add_keybind_full(f->config, GOWL_KEY_MOD_LOGO, XKB_KEY_F12,
	                             GOWL_ACTION_TAG_VIEW, "1", NULL);
	r = ask(f, "dispatch Super+F12");
	g_assert_cmpstr(r, ==, "OK");
	g_free(r);

	r = ask(f, "focus 12345");
	g_assert_true(g_str_has_prefix(r, "ERROR no such client"));
	g_free(r);

	/* Nothing knows this one: said so, not silence. */
	r = ask(f, "frobnicate");
	g_assert_true(g_str_has_prefix(r, "ERROR unknown command"));
	r = NULL;
}

static void
test_subscriber_gets_events(Fixture *f, gconstpointer data)
{
	g_autofree gchar *r = NULL;
	gchar *ev;
	GError *error = NULL;
	(void)data;

	r = ask(f, "subscribe");
	g_assert_cmpstr(r, ==, "OK subscribed");
	g_free(r);

	/* A mode change from the compositor's side arrives as an event. */
	gowl_compositor_set_key_mode(f->compositor, "resize");
	pump(f, 50);
	ev = g_data_input_stream_read_line_utf8(f->in, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ev, ==, "EVENT mode resize");
	g_free(ev);

	/* Powering the output off is an event too. */
	gowl_compositor_set_outputs_powered(f->compositor, FALSE);
	pump(f, 50);
	ev = g_data_input_stream_read_line_utf8(f->in, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(ev, "EVENT power "));
	g_assert_true(g_str_has_suffix(ev, " off"));
	g_free(ev);
	r = NULL;
}

/*
 * While the session is locked the commands that act on the screen are
 * refused -- they focus, switch tags, press keys or run actions behind
 * the lock screen -- and `unlock' never opens it: it used to, with no
 * password, for any process that could reach the socket.  Queries
 * still answer.
 */
static void
test_locked_refuses_and_cannot_unlock(Fixture *f, gconstpointer data)
{
	static const gchar *const refused[] = {
		"view 2", "focus 1", "action tag-view 2", "dispatch Super+F12",
		"tray activate x", NULL
	};
	gchar *r;
	guint i;
	(void)data;

	gowl_config_add_keybind_full(f->config, GOWL_KEY_MOD_LOGO, XKB_KEY_F12,
	                             GOWL_ACTION_TAG_VIEW, "2", NULL);
	gowl_compositor_set_locked(f->compositor, TRUE);
	for (i = 0; refused[i] != NULL; i++) {
		r = ask(f, refused[i]);
		g_assert_cmpstr(r, ==, "ERROR the session is locked");
		g_free(r);
	}
	g_assert_cmpuint(
		f->compositor->selmon->tagset[f->compositor->selmon->seltags],
		==, 1);

	r = ask(f, "unlock");
	g_assert_true(g_str_has_prefix(r, "ERROR"));
	g_free(r);
	g_assert_true(gowl_compositor_is_locked(f->compositor));
	r = ask(f, "locked");
	g_assert_cmpstr(r, ==, "locked");
	g_free(r);
	r = ask(f, "tags");
	g_assert_cmpuint(r[0], ==, '{');
	g_free(r);

	/* And the same commands work again once it is open. */
	gowl_compositor_set_locked(f->compositor, FALSE);
	r = ask(f, "view 2");
	g_assert_cmpstr(r, ==, "OK");
	g_free(r);
}

/*
 * An event is ONE line.  A window title is the client's own choice, and
 * a gowl.command line can hold anything; either with a newline in it
 * went out intact, and every text subscriber read the rest as an event
 * of its own -- "EVENT lock unlocked", forged by any window.
 */
static void
test_event_stays_one_line(Fixture *f, gconstpointer data)
{
	static const gchar req[] =
		"{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"gowl.command\","
		"\"params\":{\"line\":\"nosuch\\nEVENT lock unlocked\"}}";
	g_autofree gchar *r = NULL;
	GError *error = NULL;
	gchar *ev;
	gint lines;
	(void)data;

	r = ask(f, "subscribe");
	g_assert_cmpstr(r, ==, "OK subscribed");

	/* What a title change pushes, with a title holding CR and LF. */
	gowl_ipc_push_event(f->ipc, "EVENT title %s",
	                    "x\nEVENT lock unlocked\r");
	gowl_ipc_push_event(f->ipc, "EVENT marker");
	pump(f, 50);
	ev = g_data_input_stream_read_line_utf8(f->in, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ev, ==, "EVENT title x EVENT lock unlocked ");
	g_free(ev);
	ev = g_data_input_stream_read_line_utf8(f->in, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ev, ==, "EVENT marker");
	g_free(ev);

	/* The same through gowl.command, whose line becomes `EVENT
	 * command ...': read up to its JSON reply, and no line on the
	 * way is the forged one. */
	{
		g_autofree gchar *line = g_strdup_printf("%s\n", req);

		g_assert_true(g_output_stream_write_all(f->out, line,
		                                        strlen(line), NULL,
		                                        NULL, &error));
		g_assert_no_error(error);
	}
	pump(f, 50);
	for (lines = 0; lines < 8; lines++) {
		ev = g_data_input_stream_read_line_utf8(f->in, NULL, NULL,
		                                        &error);
		g_assert_no_error(error);
		g_assert_nonnull(ev);
		g_assert_cmpstr(ev, !=, "EVENT lock unlocked");
		if (ev[0] == '{') {
			g_free(ev);
			break;
		}
		g_free(ev);
	}
	g_assert_cmpint(lines, <, 8);
}

/*
 * `action mode X' and action.run reached the mode action without the
 * check `mode X' and keymode.set have: a typo entered a mode no bind
 * declares, and every default-mode bind went dead with none to leave.
 */
static void
test_action_mode_is_checked(Fixture *f, gconstpointer data)
{
	gchar *r;
	(void)data;

	r = ask(f, "action mode resise");
	g_assert_true(g_str_has_prefix(r, "ERROR no keybind is in mode"));
	g_free(r);
	g_assert_cmpstr(gowl_compositor_get_key_mode(f->compositor), ==,
	                "default");

	gowl_config_add_keybind_ex(f->config, 0, XKB_KEY_Escape,
	                           GOWL_ACTION_MODE, "default", NULL, "resize",
	                           0);
	r = ask(f, "action mode resize");
	g_assert_cmpstr(r, ==, "OK");
	g_free(r);
	g_assert_cmpstr(gowl_compositor_get_key_mode(f->compositor), ==,
	                "resize");
	r = ask(f, "action mode default");
	g_assert_cmpstr(r, ==, "OK");
	g_free(r);
}

/*
 * A config replaced while in a mode the new one does not have -- the
 * reload key, `reload', gowl.reload, cmacs -- left the compositor in a
 * mode no bind declares.  It falls back to the default.
 */
static void
test_reload_leaves_a_vanished_mode(Fixture *f, gconstpointer data)
{
	GowlConfig *next;
	gchar *r;
	(void)data;

	gowl_config_add_keybind_ex(f->config, 0, XKB_KEY_Escape,
	                           GOWL_ACTION_MODE, "default", NULL, "resize",
	                           0);
	r = ask(f, "mode resize");
	g_assert_cmpstr(r, ==, "resize");
	g_free(r);

	/* A new config that still has it keeps it ... */
	next = gowl_config_new();
	gowl_config_add_keybind_ex(next, 0, XKB_KEY_Escape,
	                           GOWL_ACTION_MODE, "default", NULL, "resize",
	                           0);
	gowl_compositor_set_config(f->compositor, next);
	g_assert_cmpstr(gowl_compositor_get_key_mode(f->compositor), ==,
	                "resize");
	gowl_compositor_set_config(f->compositor, f->config);
	g_object_unref(next);

	/* ... and one that dropped it goes back to the default. */
	next = gowl_config_new();
	gowl_compositor_set_config(f->compositor, next);
	g_assert_cmpstr(gowl_compositor_get_key_mode(f->compositor), ==,
	                "default");
	gowl_compositor_set_config(f->compositor, f->config);
	g_object_unref(next);
}

/* Writes @len raw bytes, NULs and all; reads the reply line. */
static gchar *
ask_raw(Fixture *f, const gchar *bytes, gsize len)
{
	GError *error = NULL;
	gchar *reply;

	g_assert_true(g_output_stream_write_all(f->out, bytes, len, NULL, NULL,
	                                        &error));
	g_assert_no_error(error);
	pump(f, 50);
	reply = g_data_input_stream_read_line_utf8(f->in, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(reply);
	return reply;
}

/*
 * A line with a NUL byte in it is answered.  One starting with a NUL
 * was read as a blank line and answered with nothing: the caller
 * waited for a reply that never came.
 */
static void
test_nul_byte_is_answered(Fixture *f, gconstpointer data)
{
	static const gchar text_line[] = "ping\0junk\n";
	static const gchar bare_nul[] = "\0\n";
	static const gchar json_line[] = "{\"id\":1,\0\"method\":\"rpc.ping\"}\n";
	gchar *r;
	JsonNode *n;
	(void)data;

	r = ask_raw(f, text_line, sizeof text_line - 1);
	g_assert_cmpstr(r, ==, "ERROR the line contains a NUL byte");
	g_free(r);

	r = ask_raw(f, bare_nul, sizeof bare_nul - 1);
	n = parse(r);
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(json_node_get_object(n), "error"),
		"code"), ==, GOWL_IPC_ERROR_PARSE);
	json_node_unref(n);
	g_free(r);

	r = ask_raw(f, json_line, sizeof json_line - 1);
	n = parse(r);
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(json_node_get_object(n), "error"),
		"code"), ==, GOWL_IPC_ERROR_PARSE);
	json_node_unref(n);
	g_free(r);

	/* The connection is fine afterwards. */
	r = ask(f, "ping");
	g_assert_cmpstr(r, ==, "pong");
	g_free(r);
}

static GSocketConnection *
connect_to(Fixture *f)
{
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) addr = g_unix_socket_address_new(
		gowl_ipc_get_socket_path(f->ipc));
	GError *error = NULL;
	GSocketConnection *c;

	c = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr), NULL,
	                            &error);
	g_assert_no_error(error);
	return c;
}

/*
 * Past GOWL_IPC_MAX_CLIENTS connections a newcomer is told why in one
 * line and closed; the ones already open are untouched.
 */
static void
test_connection_cap(Fixture *f, gconstpointer data)
{
	GPtrArray *conns = g_ptr_array_new_with_free_func(g_object_unref);
	GSocketConnection *extra;
	g_autoptr(GDataInputStream) in = NULL;
	g_autofree gchar *line = NULL;
	GError *error = NULL;
	gchar *r;
	guint i;
	(void)data;

	/* The fixture's own connection is one. */
	for (i = 1; i < GOWL_IPC_MAX_CLIENTS; i++) {
		g_ptr_array_add(conns, connect_to(f));
		if (i % 16 == 0)
			pump(f, 10);
	}
	pump(f, 50);
	g_assert_cmpuint(gowl_ipc_get_client_count(f->ipc), ==,
	                 GOWL_IPC_MAX_CLIENTS);

	extra = connect_to(f);
	g_socket_set_timeout(g_socket_connection_get_socket(extra), 3);
	pump(f, 50);
	in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(extra)));
	line = g_data_input_stream_read_line_utf8(in, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(line);
	g_assert_nonnull(strstr(line, "too many connections"));
	g_clear_pointer(&line, g_free);
	/* Then closed: end of stream. */
	line = g_data_input_stream_read_line_utf8(in, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_null(line);
	g_assert_cmpuint(gowl_ipc_get_client_count(f->ipc), ==,
	                 GOWL_IPC_MAX_CLIENTS);
	g_clear_object(&in);
	g_object_unref(extra);

	r = ask(f, "ping");
	g_assert_cmpstr(r, ==, "pong");
	g_free(r);

	/* One hangs up; there is room again. */
	g_ptr_array_remove_index(conns, 0);
	pump(f, 50);
	g_ptr_array_add(conns, connect_to(f));
	pump(f, 50);
	g_assert_cmpuint(gowl_ipc_get_client_count(f->ipc), ==,
	                 GOWL_IPC_MAX_CLIENTS);
	g_ptr_array_unref(conns);
	pump(f, 50);
}

/*
 * accept() failing for want of descriptors pauses the listener rather
 * than being called again at once, forever: the pending connection
 * stays in the backlog, so the listening fd stays readable, and the
 * old loop spun at 100% CPU.  Counted as event-loop turns: a loop that
 * waits makes a few dozen in 150 ms, a spinning one thousands.  Once
 * descriptors are back, the waiting connection is accepted.
 */
static void
test_accept_backs_off_without_descriptors(Fixture *f, gconstpointer data)
{
	struct rlimit old, low;
	GArray *fillers = g_array_new(FALSE, FALSE, sizeof(gint));
	GSocketConnection *waiting;
	gint64 until;
	guint turns = 0;
	guint before;
	gint fd, i;
	(void)data;

	g_assert_cmpint(getrlimit(RLIMIT_NOFILE, &old), ==, 0);
	low = old;
	low.rlim_cur = MIN(old.rlim_cur, (rlim_t)512);
	g_assert_cmpint(setrlimit(RLIMIT_NOFILE, &low), ==, 0);
	while ((fd = open("/dev/null", O_RDONLY | O_CLOEXEC)) >= 0)
		g_array_append_val(fillers, fd);
	g_assert_cmpint(errno, ==, EMFILE);
	/* One for this side of the connection; the server's accept()
	 * then has none. */
	close(g_array_index(fillers, gint, fillers->len - 1));
	g_array_set_size(fillers, fillers->len - 1);
	before = gowl_ipc_get_client_count(f->ipc);
	waiting = connect_to(f);

	/* The first turn fails the accept and pauses; then count. */
	wl_event_loop_dispatch(f->compositor->event_loop, 5);
	until = g_get_monotonic_time() + 150 * 1000;
	while (g_get_monotonic_time() < until) {
		wl_event_loop_dispatch(f->compositor->event_loop, 5);
		turns++;
	}
	g_assert_cmpuint(turns, <, 200);
	g_assert_cmpuint(gowl_ipc_get_client_count(f->ipc), ==, before);

	for (i = 0; i < (gint)fillers->len; i++)
		close(g_array_index(fillers, gint, i));
	g_array_unref(fillers);
	g_assert_cmpint(setrlimit(RLIMIT_NOFILE, &old), ==, 0);
	pump(f, GOWL_IPC_ACCEPT_BACKOFF_MS + 100);
	g_assert_cmpuint(gowl_ipc_get_client_count(f->ipc), ==, before + 1);
	g_object_unref(waiting);
	pump(f, 50);
}

/*
 * Every socket the server holds is close-on-exec.  Under cmacs --gowl
 * the server lives in Emacs's process, whose subprocesses close
 * nothing beyond the CLOEXEC set: an inherited listening socket or
 * server end kept a dropped client from ever seeing EOF.  Checked over
 * every socket in the process, which with one client accepted
 * includes the listener and that client's server end.
 */
static void
test_sockets_are_cloexec(Fixture *f, gconstpointer data)
{
	GDir *dir;
	const gchar *name;
	guint sockets = 0;
	(void)data;

	g_assert_cmpuint(gowl_ipc_get_client_count(f->ipc), ==, 1);
	dir = g_dir_open("/proc/self/fd", 0, NULL);
	if (dir == NULL) {
		g_test_skip("no /proc/self/fd here");
		return;
	}
	while ((name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *link = NULL;
		g_autofree gchar *path = NULL;
		gint fd;
		gint flags;

		fd = atoi(name);
		if (fd <= 2)
			continue;
		path = g_build_filename("/proc/self/fd", name, NULL);
		link = g_file_read_link(path, NULL);
		if (link == NULL || !g_str_has_prefix(link, "socket:"))
			continue;
		flags = fcntl(fd, F_GETFD);
		if (flags < 0)
			continue;	/* the GDir's own fd, closed meanwhile */
		if (!(flags & FD_CLOEXEC))
			g_error("socket fd %d (%s) is not close-on-exec",
			        fd, link);
		sockets++;
	}
	g_dir_close(dir);
	/* the listener, the accepted end and the test's own client */
	g_assert_cmpuint(sockets, >=, 3);
}

/*
 * A second server on the same path neither takes the socket over nor,
 * when it stops, deletes the first one's.  A nested gowl started from
 * a terminal in the session used to do both, leaving the session with
 * no gowl.sock at all.
 */
static void
test_second_server_leaves_the_socket(Fixture *f, gconstpointer data)
{
	const gchar *path;
	GowlIpc *second;
	GError *error = NULL;
	g_autofree gchar *r = NULL;
	(void)data;

	path = gowl_ipc_get_socket_path(f->ipc);
	second = gowl_ipc_new(path);
	g_assert_false(gowl_ipc_start(second, f->compositor->event_loop,
	                              &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_ADDRESS_IN_USE);
	g_clear_error(&error);
	g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
	gowl_ipc_stop(second);
	g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
	r = ask(f, "ping");
	g_assert_cmpstr(r, ==, "pong");

	/* With the path removed by hand, a second server may bind it; the
	 * first then stopping must not delete the second's socket. */
	g_assert_cmpint(g_unlink(path), ==, 0);
	g_assert_true(gowl_ipc_start(second, f->compositor->event_loop,
	                             &error));
	g_assert_no_error(error);
	gowl_compositor_set_ipc(f->compositor, NULL);
	gowl_ipc_stop(f->ipc);
	g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
	gowl_ipc_stop(second);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	g_object_unref(second);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add("/ipc/queries-answer-json", Fixture, NULL,
	           fixture_setup, test_queries_answer_json, fixture_teardown);
	g_test_add("/ipc/commands-answer-ok-or-error", Fixture, NULL,
	           fixture_setup, test_commands_answer_ok_or_error,
	           fixture_teardown);
	g_test_add("/ipc/subscriber-gets-events", Fixture, NULL,
	           fixture_setup, test_subscriber_gets_events, fixture_teardown);

	g_test_add("/ipc/event-stays-one-line", Fixture, NULL,
	           fixture_setup, test_event_stays_one_line, fixture_teardown);
	g_test_add("/ipc/action-mode-is-checked", Fixture, NULL,
	           fixture_setup, test_action_mode_is_checked,
	           fixture_teardown);
	g_test_add("/ipc/reload-leaves-a-vanished-mode", Fixture, NULL,
	           fixture_setup, test_reload_leaves_a_vanished_mode,
	           fixture_teardown);
	g_test_add("/ipc/locked-refuses-and-cannot-unlock", Fixture, NULL,
	           fixture_setup, test_locked_refuses_and_cannot_unlock,
	           fixture_teardown);
	g_test_add("/ipc/nul-byte-is-answered", Fixture, NULL,
	           fixture_setup, test_nul_byte_is_answered, fixture_teardown);
	g_test_add("/ipc/connection-cap", Fixture, NULL,
	           fixture_setup, test_connection_cap, fixture_teardown);
	g_test_add("/ipc/accept-backs-off-without-descriptors", Fixture, NULL,
	           fixture_setup, test_accept_backs_off_without_descriptors,
	           fixture_teardown);
	g_test_add("/ipc/sockets-are-cloexec", Fixture, NULL,
	           fixture_setup, test_sockets_are_cloexec, fixture_teardown);
	g_test_add("/ipc/second-server-leaves-the-socket", Fixture, NULL,
	           fixture_setup, test_second_server_leaves_the_socket,
	           fixture_teardown);

	return g_test_run();
}
