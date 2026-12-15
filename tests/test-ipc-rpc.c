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
 * The wire protocol, end to end: a headless compositor with two real
 * xdg toplevels mapped by a client thread, its socket up, and this
 * process talking JSON-RPC to it the way any program would.
 *
 * What is pinned here is what a program relies on: errors are typed and
 * say why, parameters are checked by name and type, batches answer in
 * order and leave notifications out, "mine" really is the caller's
 * windows, the geometry arithmetic lands windows where the request
 * said, layout.apply is all or nothing, cmacs-embedded windows are
 * refused rather than silently moved, and the structured events arrive
 * -- including the ones the text dialect never had.
 */

#include <glib.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <json-glib/json-glib.h>
#include <sys/socket.h>
#include <unistd.h>

#include "macro-test-client.h"
#include "ipc/gowl-ipc.h"

typedef struct {
	Rig                rig;
	GowlIpc           *ipc;
	gchar             *sock;
	GSocketConnection *conn;
	GDataInputStream  *in;
	GOutputStream     *out;
	gint64             next_id;
	/* Event lines read while looking for something else.  A request's
	 * own events arrive BEFORE its reply -- they are pushed while it
	 * runs -- so a reader waiting for a reply sees them first. */
	GQueue             early;
} Fx;

static gboolean
fx_up_with(Fx *f, const gchar * const *modules)
{
	static const gchar *const titles[] = { "alpha", "beta", NULL };
	static const gchar *const apps[] = { "org.test.alpha", "org.test.beta",
	                                     NULL };
	g_autoptr(GSocketClient) client = NULL;
	g_autoptr(GSocketAddress) addr = NULL;
	GError *error = NULL;

	memset(f, 0, sizeof *f);
	if (!rig_up(&f->rig, titles, apps, modules))
		return FALSE;

	f->sock = g_build_filename(f->rig.runtime, "gowl.sock", NULL);
	f->ipc = gowl_ipc_new(f->sock);
	g_assert_true(gowl_ipc_start(f->ipc, f->rig.compositor->event_loop,
	                             &error));
	g_assert_no_error(error);
	gowl_compositor_set_ipc(f->rig.compositor, f->ipc);

	client = g_socket_client_new();
	addr = g_unix_socket_address_new(f->sock);
	f->conn = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr),
	                                  NULL, &error);
	g_assert_no_error(error);
	/* A read that would block means a reply that never came: fail the
	 * test, do not hang it. */
	g_socket_set_timeout(g_socket_connection_get_socket(f->conn), 3);
	f->out = g_io_stream_get_output_stream(G_IO_STREAM(f->conn));
	f->in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(f->conn)));
	pump(&f->rig, 30);
	return TRUE;
}

static gboolean
fx_up(Fx *f)
{
	return fx_up_with(f, NULL);
}

static void
fx_down(Fx *f)
{
	g_queue_clear_full(&f->early, (GDestroyNotify)json_node_unref);
	g_clear_object(&f->in);
	g_clear_object(&f->conn);
	if (f->rig.compositor != NULL && f->ipc != NULL)
		gowl_compositor_set_ipc(f->rig.compositor, NULL);
	if (f->ipc != NULL)
		gowl_ipc_stop(f->ipc);
	g_clear_object(&f->ipc);
	if (f->sock != NULL)
		g_unlink(f->sock);
	g_free(f->sock);
	rig_down(&f->rig);
}

static void
send_raw(Fx *f, const gchar *line)
{
	g_autofree gchar *l = g_strdup_printf("%s\n", line);
	GError *error = NULL;

	g_assert_true(g_output_stream_write_all(f->out, l, strlen(l), NULL,
	                                        NULL, &error));
	g_assert_no_error(error);
	pump(&f->rig, 30);
}

static JsonNode *
read_json(Fx *f)
{
	GError *error = NULL;
	g_autofree gchar *line = g_data_input_stream_read_line_utf8(
		f->in, NULL, NULL, &error);
	g_autoptr(JsonParser) parser = json_parser_new();

	g_assert_no_error(error);
	g_assert_nonnull(line);
	g_assert_true(json_parser_load_from_data(parser, line, -1, NULL));
	return json_node_copy(json_parser_get_root(parser));
}

/* Reads lines until the response (an object with an id). */
static JsonObject *
read_response(Fx *f)
{
	for (;;) {
		JsonNode *n = read_json(f);
		JsonObject *o;

		if (JSON_NODE_HOLDS_OBJECT(n)
		    && json_object_has_member(json_node_get_object(n), "id")) {
			o = json_object_ref(json_node_get_object(n));
			json_node_unref(n);
			return o;
		}
		g_queue_push_tail(&f->early, n);
	}
}

/* One call; @params is JSON text or NULL.  Returns the response. */
static JsonObject *
call(Fx *f, const gchar *method, const gchar *params)
{
	g_autofree gchar *req = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":%" G_GINT64_FORMAT
		",\"method\":\"%s\"%s%s}", ++f->next_id, method,
		params != NULL ? ",\"params\":" : "",
		params != NULL ? params : "");
	JsonObject *resp;

	send_raw(f, req);
	resp = read_response(f);
	g_assert_cmpint(json_object_get_int_member(resp, "id"), ==, f->next_id);
	return resp;
}

static JsonNode *
result_of(JsonObject *resp)
{
	if (json_object_has_member(resp, "error"))
		g_error("unexpected error: %s",
		        json_object_get_string_member(
		            json_object_get_object_member(resp, "error"),
		            "message"));
	return json_object_get_member(resp, "result");
}

static gint64
error_code(JsonObject *resp)
{
	g_assert_true(json_object_has_member(resp, "error"));
	return json_object_get_int_member(
		json_object_get_object_member(resp, "error"), "code");
}

/* ── Framing and errors ─────────────────────────────────────────── */

static void
test_discover_and_errors(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	JsonObject *res;
	JsonArray *methods;
	guint i;
	gboolean saw_apply = FALSE;

	if (!fx_up(&f))
		return;

	r = call(&f, "rpc.discover", NULL);
	res = json_node_get_object(result_of(r));
	g_assert_cmpstr(json_object_get_string_member(res, "protocol"), ==,
	                GOWL_IPC_PROTOCOL_NAME);
	g_assert_cmpint(json_object_get_int_member(res, "version"), ==,
	                GOWL_IPC_PROTOCOL_VERSION);
	/* The caller is this process: SO_PEERCRED works. */
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(res, "caller"), "pid"), ==, getpid());
	methods = json_object_get_array_member(res, "methods");
	for (i = 0; i < json_array_get_length(methods); i++)
		if (g_strcmp0(json_object_get_string_member(
		        json_array_get_object_element(methods, i), "name"),
		        "layout.apply") == 0)
			saw_apply = TRUE;
	g_assert_true(saw_apply);
	g_clear_pointer(&r, json_object_unref);

	/* Unknown method, unknown parameter, wrong type. */
	r = call(&f, "window.frobnicate", NULL);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_METHOD_NOT_FOUND);
	g_clear_pointer(&r, json_object_unref);
	r = call(&f, "window.set_geometry", "{\"widht\":10}");
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_INVALID_PARAMS);
	g_assert_nonnull(strstr(json_object_get_string_member(
		json_object_get_object_member(r, "error"), "message"), "widht"));
	g_clear_pointer(&r, json_object_unref);
	r = call(&f, "window.set_geometry", "{\"x\":\"left\"}");
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_INVALID_PARAMS);
	g_clear_pointer(&r, json_object_unref);
	r = call(&f, "window.get", "{\"id\":999999}");
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_NOT_FOUND);
	g_clear_pointer(&r, json_object_unref);
	/* Params must be named. */
	r = call(&f, "window.get", "[1]");
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_INVALID_PARAMS);
	g_clear_pointer(&r, json_object_unref);

	/* Not JSON at all: a parse error with a null id. */
	{
		JsonNode *n;

		send_raw(&f, "{not json");
		n = read_json(&f);
		g_assert_cmpint(json_object_get_int_member(
			json_object_get_object_member(json_node_get_object(n),
			                              "error"), "code"), ==,
			GOWL_IPC_ERROR_PARSE);
		g_assert_true(json_object_get_null_member(json_node_get_object(n),
		                                          "id"));
		json_node_unref(n);
	}

	/* The text dialect on the same connection still works. */
	{
		GError *error = NULL;
		g_autofree gchar *line = NULL;

		send_raw(&f, "ping");
		line = g_data_input_stream_read_line_utf8(f.in, NULL, NULL, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(line, ==, "pong");
	}

	/* gowl.command: a text command from JSON, a query's reply parsed. */
	r = call(&f, "gowl.command", "{\"line\":\"tags\"}");
	res = json_node_get_object(result_of(r));
	g_assert_true(json_object_get_boolean_member(res, "ok"));
	g_assert_true(json_object_has_member(res, "json"));
	fx_down(&f);
}

static void
test_batch_and_notifications(void)
{
	Fx f;
	JsonNode *n;
	JsonArray *a;
	g_autoptr(JsonObject) r = NULL;

	if (!fx_up(&f))
		return;

	/* A notification is answered with nothing: the next line read is
	 * the response to the request after it. */
	send_raw(&f, "{\"jsonrpc\":\"2.0\",\"method\":\"rpc.ping\"}");
	r = call(&f, "rpc.ping", NULL);
	g_assert_cmpstr(json_node_get_string(result_of(r)), ==, "pong");

	/* A batch: responses in order, the notification left out, an error
	 * in the middle does not stop the rest. */
	send_raw(&f, "[{\"id\":\"a\",\"method\":\"rpc.ping\"},"
	              "{\"method\":\"rpc.ping\"},"
	              "{\"id\":\"b\",\"method\":\"nope\"},"
	              "{\"id\":\"c\",\"method\":\"tags.get\"}]");
	n = read_json(&f);
	g_assert_true(JSON_NODE_HOLDS_ARRAY(n));
	a = json_node_get_array(n);
	g_assert_cmpuint(json_array_get_length(a), ==, 3);
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(a, 0), "id"), ==, "a");
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(a, 1), "id"), ==, "b");
	g_assert_true(json_object_has_member(
		json_array_get_object_element(a, 1), "error"));
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(a, 2), "id"), ==, "c");
	json_node_unref(n);

	send_raw(&f, "[]");
	n = read_json(&f);
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(json_node_get_object(n), "error"),
		"code"), ==, GOWL_IPC_ERROR_INVALID_REQUEST);
	json_node_unref(n);
	fx_down(&f);
}

/* A client that sends and half-closes still gets every reply. */
static void
test_half_close_gets_replies(void)
{
	Fx f;
	GError *error = NULL;
	gchar *line;
	gint n = 0;

	if (!fx_up(&f))
		return;
	send_raw(&f, "{\"id\":1,\"method\":\"rpc.ping\"}\n"
	             "{\"id\":2,\"method\":\"gowl.version\"}\nping");
	g_socket_shutdown(g_socket_connection_get_socket(f.conn), FALSE, TRUE,
	                  &error);
	g_assert_no_error(error);
	pump(&f.rig, 60);
	while ((line = g_data_input_stream_read_line_utf8(f.in, NULL, NULL,
	                                                  &error)) != NULL) {
		n++;
		g_free(line);
	}
	g_assert_no_error(error);
	g_assert_cmpint(n, ==, 3);
	fx_down(&f);
}

/* ── Windows ────────────────────────────────────────────────────── */

static gint64
window_id(Fx *f, gint i)
{
	return gowl_client_get_id(f->rig.win[i]);
}

static void
test_windows_and_geometry(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	g_autofree gchar *p = NULL;
	JsonArray *a;
	JsonObject *w;
	GowlMonitor *m;
	GowlClient *c;

	if (!fx_up(&f))
		return;
	m = f.rig.compositor->selmon;

	/* Both windows; both "mine", since the client thread is in this
	 * process. */
	r = call(&f, "windows.list", "{\"mine\":true}");
	a = json_node_get_array(result_of(r));
	g_assert_cmpuint(json_array_get_length(a), ==, 2);
	g_assert_true(json_object_get_boolean_member(
		json_array_get_object_element(a, 0), "mine"));
	g_clear_pointer(&r, json_object_unref);

	r = call(&f, "windows.list", "{\"app_id\":\"org.test.beta\"}");
	a = json_node_get_array(result_of(r));
	g_assert_cmpuint(json_array_get_length(a), ==, 1);
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(a, 0), "title"), ==, "beta");
	g_clear_pointer(&r, json_object_unref);

	/* The right half of the window area, as fractions. */
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"x\":0.5,\"y\":0,"
	                    "\"width\":0.5,\"height\":1,\"relative_to\":\"area\","
	                    "\"units\":\"fraction\"}", window_id(&f, 0));
	r = call(&f, "window.set_geometry", p);
	w = json_node_get_object(result_of(r));
	c = f.rig.win[0];
	g_assert_true(json_object_get_boolean_member(w, "floating"));
	g_assert_cmpint(c->geom.x, ==, m->w.x + m->w.width / 2);
	g_assert_cmpint(c->geom.y, ==, m->w.y);
	g_assert_cmpint(c->geom.width, ==, m->w.width / 2);
	g_assert_cmpint(c->geom.height, ==, m->w.height);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);

	/* A nudge keeps the size and moves the corner. */
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"dx\":-10,"
	                    "\"dy\":5}", window_id(&f, 0));
	r = call(&f, "window.move_by", p);
	result_of(r);
	g_assert_cmpint(c->geom.x, ==, m->w.x + m->w.width / 2 - 10);
	g_assert_cmpint(c->geom.y, ==, m->w.y + 5);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);

	/* Tag 3 is the bitmask 4. */
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"tag\":3}",
	                    window_id(&f, 1));
	r = call(&f, "window.set_tags", p);
	result_of(r);
	g_assert_cmpuint(f.rig.win[1]->tags, ==, 4);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);

	r = call(&f, "tags.view", "{\"tag\":3}");
	g_assert_cmpint(json_object_get_int_member(
		json_node_get_object(result_of(r)), "active"), ==, 4);
	g_assert_cmpuint(m->tagset[m->seltags], ==, 4);
	g_clear_pointer(&r, json_object_unref);

	/* Opacity is range-checked. */
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"opacity\":1.5}",
	                    window_id(&f, 1));
	r = call(&f, "window.set_opacity", p);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_INVALID_PARAMS);
	fx_down(&f);
}

static void
test_layout_apply_all_or_nothing(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	g_autofree gchar *p = NULL;
	GowlMonitor *m;
	struct wlr_box before;

	if (!fx_up(&f))
		return;
	m = f.rig.compositor->selmon;

	/* Two windows, side by side, in one request. */
	p = g_strdup_printf(
		"{\"units\":\"fraction\",\"windows\":["
		"{\"id\":%" G_GINT64_FORMAT ",\"x\":0,\"y\":0,\"width\":0.5,\"height\":1},"
		"{\"id\":%" G_GINT64_FORMAT ",\"x\":0.5,\"y\":0,\"width\":0.5,\"height\":1}"
		"]}", window_id(&f, 0), window_id(&f, 1));
	r = call(&f, "layout.apply", p);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(result_of(r))),
	                 ==, 2);
	g_assert_cmpint(f.rig.win[0]->geom.x, ==, m->w.x);
	g_assert_cmpint(f.rig.win[1]->geom.x, ==, m->w.x + m->w.width / 2);
	g_assert_cmpint(f.rig.win[1]->geom.width, ==, m->w.width / 2);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);

	/* A typo in the second entry: an error, and the FIRST did not move
	 * either. */
	before = f.rig.win[0]->geom;
	p = g_strdup_printf(
		"{\"windows\":["
		"{\"id\":%" G_GINT64_FORMAT ",\"x\":7,\"y\":7,\"width\":100,\"height\":100},"
		"{\"id\":%" G_GINT64_FORMAT ",\"widht\":5}"
		"]}", window_id(&f, 0), window_id(&f, 1));
	r = call(&f, "layout.apply", p);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_INVALID_PARAMS);
	g_assert_cmpint(f.rig.win[0]->geom.x, ==, before.x);
	g_assert_cmpint(f.rig.win[0]->geom.width, ==, before.width);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);

	/* layout.order with tile: both back in the layout. */
	p = g_strdup_printf("{\"ids\":[%" G_GINT64_FORMAT ",%" G_GINT64_FORMAT
	                    "],\"tile\":true}", window_id(&f, 1), window_id(&f, 0));
	r = call(&f, "layout.order", p);
	result_of(r);
	g_assert_false(f.rig.win[0]->isfloating);
	g_assert_false(f.rig.win[1]->isfloating);
	fx_down(&f);
}

/* cmacs owns an embedded window's place; the protocol says so. */
static void
test_embedded_is_refused(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	g_autofree gchar *p = NULL;

	if (!fx_up(&f))
		return;
	f.rig.win[0]->isembedded = TRUE;
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"x\":0}",
	                    window_id(&f, 0));
	r = call(&f, "window.set_geometry", p);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_REFUSED);
	g_clear_pointer(&r, json_object_unref);
	/* Nor closed, nor made translucent: the window is part of an
	 * Emacs buffer, and both are cmacs's to do. */
	g_clear_pointer(&p, g_free);
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT "}", window_id(&f, 0));
	r = call(&f, "window.close", p);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_REFUSED);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"opacity\":0.5}",
	                    window_id(&f, 0));
	r = call(&f, "window.set_opacity", p);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_REFUSED);
	g_clear_pointer(&r, json_object_unref);
	/* Queries still see it, marked. */
	g_clear_pointer(&p, g_free);
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT "}", window_id(&f, 0));
	r = call(&f, "window.get", p);
	g_assert_true(json_object_get_boolean_member(
		json_node_get_object(result_of(r)), "embedded"));
	f.rig.win[0]->isembedded = FALSE;
	fx_down(&f);
}

/* ── Events ─────────────────────────────────────────────────────── */

/* A text command on the same connection; its one-line reply. */
static void
text_ok(Fx *f, const gchar *cmd)
{
	GError *error = NULL;
	g_autofree gchar *line = NULL;

	send_raw(f, cmd);
	for (;;) {
		g_autoptr(JsonParser) parser = json_parser_new();

		g_clear_pointer(&line, g_free);
		line = g_data_input_stream_read_line_utf8(f->in, NULL, NULL,
		                                          &error);
		g_assert_no_error(error);
		g_assert_nonnull(line);
		if (line[0] != '{'
		    || !json_parser_load_from_data(parser, line, -1, NULL))
			break;
		g_queue_push_tail(&f->early,
		                  json_node_copy(json_parser_get_root(parser)));
	}
	g_assert_cmpstr(line, ==, "OK");
}

/* Reads until an event named @name arrives; returns its params. */
static JsonObject *
await_event(Fx *f, const gchar *name)
{
	gint tries;

	for (tries = 0; tries < 50; tries++) {
		JsonNode *n;
		JsonObject *o;

		if (g_queue_is_empty(&f->early)) {
			pump(&f->rig, 20);
			n = read_json(f);
		} else {
			n = g_queue_pop_head(&f->early);
		}
		o = json_node_get_object(n);
		if (g_strcmp0(json_object_get_string_member_with_default(
		                  o, "method", ""), "event") == 0
		    && g_strcmp0(json_object_get_string_member(
		                     json_object_get_object_member(o, "params"),
		                     "event"), name) == 0) {
			JsonObject *params = json_object_ref(
				json_object_get_object_member(o, "params"));

			json_node_unref(n);
			return params;
		}
		json_node_unref(n);
	}
	g_error("no %s event arrived", name);
	return NULL;
}

static void
test_structured_events(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	g_autoptr(JsonObject) ev = NULL;
	g_autofree gchar *p = NULL;
	JsonObject *data;
	JsonArray *changed;
	guint i;
	gboolean geometry = FALSE;

	if (!fx_up(&f))
		return;

	r = call(&f, "events.subscribe",
	         "{\"events\":[\"tags.changed\",\"window.changed\","
	         "\"keymode.*\"]}");
	g_assert_true(json_object_get_boolean_member(
		json_node_get_object(result_of(r)), "subscribed"));
	g_clear_pointer(&r, json_object_unref);
	/* First sight of every window is recorded, not announced. */
	pump(&f.rig, 60);

	/* A tag view from the TEXT dialect: the text dialect never pushed
	 * a `tags' event for it, the structured one comes anyway. */
	text_ok(&f, "view 2");
	ev = await_event(&f, "tags.changed");
	data = json_object_get_object_member(ev, "data");
	g_assert_cmpint(json_object_get_int_member(data, "active"), ==, 2);
	g_assert_cmpint(json_object_get_int_member(data, "previous"), ==, 1);
	g_clear_pointer(&ev, json_object_unref);
	text_ok(&f, "view 1");
	ev = await_event(&f, "tags.changed");
	g_clear_pointer(&ev, json_object_unref);

	/* A geometry change is window.changed with "geometry" in it. */
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"x\":20,\"y\":30,"
	                    "\"width\":300,\"height\":200}", window_id(&f, 0));
	r = call(&f, "window.set_geometry", p);
	result_of(r);
	/* Floating window 0 re-tiles window 1, whose change may come
	 * first: wait for the one about the window that was moved. */
	/* Its floating change (from the arrange inside set_floating) can
	 * be announced before its geometry; wait for the geometry. */
	while (!geometry) {
		ev = await_event(&f, "window.changed");
		data = json_object_get_object_member(ev, "data");
		if (json_object_get_int_member(data, "id") == window_id(&f, 0)) {
			changed = json_object_get_array_member(data, "changed");
			for (i = 0; i < json_array_get_length(changed); i++)
				if (g_strcmp0(json_array_get_string_element(changed, i),
				              "geometry") == 0)
					geometry = TRUE;
		}
		if (geometry)
			g_assert_cmpint(json_object_get_int_member(
				json_object_get_object_member(data, "window"), "x"),
				==, 20);
		g_clear_pointer(&ev, json_object_unref);
	}

	/* A text event, structured, through a glob. */
	gowl_compositor_set_key_mode(f.rig.compositor, "resize");
	ev = await_event(&f, "keymode.changed");
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(ev, "data"), "mode"), ==, "resize");
	g_assert_cmpstr(json_object_get_string_member(ev, "text"), ==,
	                "EVENT mode resize");
	fx_down(&f);
}

/*
 * A subscriber that stops reading cannot stall the compositor: its
 * output queues, and past GOWL_IPC_MAX_PENDING it is dropped.  Before
 * the queue, one write spun on EAGAIN until the reader came back --
 * the whole desktop frozen behind a paused `gowl-msg -s | less'.
 */
static void
test_stalled_reader_is_dropped(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	g_autofree gchar *pad = g_strnfill(900, 'x');
	gint64 t0;
	gint i;

	if (!fx_up(&f))
		return;
	r = call(&f, "events.subscribe", NULL);
	result_of(r);
	g_assert_cmpuint(gowl_ipc_get_client_count(f.ipc), ==, 1);

	/* ~1 KiB per event, as both a text and a JSON subscriber would get
	 * it; well past the 16 MiB allowance, never read. */
	t0 = g_get_monotonic_time();
	for (i = 0; i < 40000; i++)
		gowl_ipc_push_event(f.ipc, "EVENT flood %d %s", i, pad);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 10 * G_USEC_PER_SEC);
	g_assert_cmpuint(gowl_ipc_get_client_count(f.ipc), ==, 0);
	fx_down(&f);
}

/* In process, through the same parameter check. */
static void
test_in_process_call(void)
{
	Fx f;
	g_autoptr(JsonObject) params = json_object_new();
	g_autoptr(GError) error = NULL;
	JsonNode *n;

	if (!fx_up(&f))
		return;
	n = gowl_ipc_call(f.ipc, "layout.list", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(JSON_NODE_HOLDS_ARRAY(n));
	json_node_unref(n);

	json_object_set_int_member(params, "bogus", 1);
	n = gowl_ipc_call(f.ipc, "tags.get", params, &error);
	g_assert_null(n);
	g_assert_error(error, GOWL_IPC_ERROR, GOWL_IPC_ERROR_INVALID_PARAMS);
	fx_down(&f);
}

/* ── Keep above ─────────────────────────────────────────────────── */

/* The managed window with id @id. */
static GowlClient *
client_by_id(Fx *f, guint id)
{
	GList *l;

	for (l = f->rig.compositor->clients; l != NULL; l = l->next) {
		GowlClient *c = l->data;

		if (c->id == id)
			return c;
	}
	g_assert_not_reached();
	return NULL;
}

/* Where a scene node sits among its parent's children; the end of the
 * list is the top of the stack (test-window-below pins that). */
static gint
stack_index(struct wlr_scene_node *node)
{
	struct wlr_scene_node *n;
	gint i = 0;

	wl_list_for_each(n, &node->parent->children, link) {
		if (n == node)
			return i;
		i++;
	}
	return -1;
}

/*
 * window.set_above: "always on top" for a floating window, the state a
 * bubble like clawtilla's Point and Chat asks for so the window it
 * answers about cannot cover it.  Four things, each of which a broken
 * version gets wrong on its own: a tiled window floats rather than the
 * call doing nothing; the window leaves the floating layer for the
 * ABOVE one, which sits over FLOAT and under the top layer-shell layer
 * (so above every floating window, never above a bar or the lock);
 * focusing and raising ANOTHER floating window leaves it covered by
 * nothing; and it is exclusive with "below" and forgotten on leaving
 * floating, so a stale flag cannot lift a window later.
 */
static void
test_keep_above(void)
{
	Fx f;
	g_autoptr(JsonObject) listed = NULL;
	g_autoptr(JsonObject) resp = NULL;
	JsonArray *wins;
	JsonObject *w;
	GowlClient *a, *b;
	guint ida, idb;
	g_autofree gchar *params = NULL;
	struct wlr_scene_tree **layers;

	if (!fx_up(&f))
		return;
	layers = f.rig.compositor->layers;
	listed = call(&f, "windows.list", NULL);
	wins = json_node_get_array(result_of(listed));
	g_assert_cmpuint(json_array_get_length(wins), ==, 2);
	ida = (guint)json_object_get_int_member(
		json_array_get_object_element(wins, 0), "id");
	idb = (guint)json_object_get_int_member(
		json_array_get_object_element(wins, 1), "id");
	a = client_by_id(&f, ida);
	b = client_by_id(&f, idb);
	g_assert_false(a->isfloating);

	/* The layer order: FLOAT < ABOVE < TOP. */
	g_assert_cmpint(stack_index(&layers[GOWL_SCENE_LAYER_FLOAT]->node), <,
	                stack_index(&layers[GOWL_SCENE_LAYER_ABOVE]->node));
	g_assert_cmpint(stack_index(&layers[GOWL_SCENE_LAYER_ABOVE]->node), <,
	                stack_index(&layers[GOWL_SCENE_LAYER_TOP]->node));

	/* A tiled window floats, and is kept above. */
	params = g_strdup_printf("{\"id\":%u,\"value\":true}", ida);
	resp = call(&f, "window.set_above", params);
	w = json_node_get_object(result_of(resp));
	g_assert_true(json_object_get_boolean_member(w, "floating"));
	g_assert_true(json_object_get_boolean_member(w, "above"));
	g_assert_false(json_object_get_boolean_member(w, "below"));
	g_assert_true(a->scene->node.parent == layers[GOWL_SCENE_LAYER_ABOVE]);
	g_clear_pointer(&resp, json_object_unref);

	/* Another floating window, focused and lifted the way a click
	 * lifts it, goes to the top of FLOAT -- which is still under A. */
	g_free(params);
	params = g_strdup_printf("{\"id\":%u,\"value\":true}", idb);
	resp = call(&f, "window.set_floating", params);
	g_clear_pointer(&resp, json_object_unref);
	gowl_compositor_focus_client(f.rig.compositor, b, TRUE);
	pump(&f.rig, 30);
	g_assert_true(b->scene->node.parent == layers[GOWL_SCENE_LAYER_FLOAT]);
	g_assert_true(a->scene->node.parent == layers[GOWL_SCENE_LAYER_ABOVE]);
	g_assert_true(a->isabove);

	/* window.get says so too. */
	g_free(params);
	params = g_strdup_printf("{\"id\":%u}", ida);
	resp = call(&f, "window.get", params);
	g_assert_true(json_object_get_boolean_member(
		json_node_get_object(result_of(resp)), "above"));
	g_clear_pointer(&resp, json_object_unref);

	/* Below wins over above when asked last... */
	g_free(params);
	params = g_strdup_printf("{\"id\":%u,\"value\":true}", ida);
	resp = call(&f, "window.set_below", params);
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(result_of(resp)), "above"));
	g_assert_false(a->isabove);
	g_assert_true(a->scene->node.parent == layers[GOWL_SCENE_LAYER_TILE]);
	g_clear_pointer(&resp, json_object_unref);

	/* ...and above over below. */
	resp = call(&f, "window.set_above", params);
	g_assert_true(a->isabove);
	g_assert_false(a->isbelow);
	g_assert_true(a->scene->node.parent == layers[GOWL_SCENE_LAYER_ABOVE]);
	g_clear_pointer(&resp, json_object_unref);

	/* Leaving floating forgets it. */
	g_free(params);
	params = g_strdup_printf("{\"id\":%u,\"value\":false}", ida);
	resp = call(&f, "window.set_floating", params);
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(result_of(resp)), "above"));
	g_assert_false(a->isabove);
	g_assert_true(a->scene->node.parent == layers[GOWL_SCENE_LAYER_TILE]);
	g_clear_pointer(&resp, json_object_unref);

	/* Off is off, not a toggle. */
	params = (g_free(params), g_strdup_printf("{\"id\":%u,\"value\":false}", idb));
	resp = call(&f, "window.set_above", params);
	g_assert_false(b->isabove);
	g_assert_true(b->isfloating);
	g_clear_pointer(&resp, json_object_unref);
	fx_down(&f);
}

/* ── Bounds ─────────────────────────────────────────────────────── */

/* Asserts @c's box is one the core can do arithmetic on. */
static void
assert_sane_box(GowlClient *c)
{
	g_assert_cmpint(c->geom.width, >=, 1);
	g_assert_cmpint(c->geom.width, <=, 32767 + 2 * c->bw);
	g_assert_cmpint(c->geom.height, >=, 1);
	g_assert_cmpint(c->geom.height, <=, 32767 + 2 * c->bw);
	g_assert_cmpint(ABS(c->geom.x), <=, 4 * 32767);
	g_assert_cmpint(ABS(c->geom.y), <=, 4 * 32767);
}

/*
 * Geometry from a request is clamped before it reaches the core: sizes
 * to 1..32767, the corner to within 32767 of the outputs.  A width of
 * 2^31 - 1 overflowed in the core's position-plus-size arithmetic and
 * aborted the compositor in wlr_render_pass_add_rect() -- one line to
 * the socket took the whole desktop down.
 */
static void
test_geometry_is_clamped(void)
{
	static const gchar *const specs[] = {
		"\"x\":2147483000,\"y\":0,\"width\":2000000000,\"height\":100",
		"\"x\":0,\"y\":0,\"width\":1e300,\"height\":1e300",
		"\"x\":-2147483000,\"y\":-2147483000,\"width\":2147483647,"
		"\"height\":2147483647",
		NULL
	};
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	g_autofree gchar *p = NULL;
	GowlClient *c;
	guint i;

	if (!fx_up(&f))
		return;
	c = f.rig.win[0];
	for (i = 0; specs[i] != NULL; i++) {
		p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",%s}",
		                    window_id(&f, 0), specs[i]);
		r = call(&f, "window.set_geometry", p);
		result_of(r);
		assert_sane_box(c);
		g_clear_pointer(&r, json_object_unref);
		g_clear_pointer(&p, g_free);
		pump(&f.rig, 30);
	}

	/* Deltas summed past G_MAXINT: no wrap to a negative size. */
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"dx\":2147483647,"
	                    "\"dy\":-2147483647,\"dwidth\":2147483647,"
	                    "\"dheight\":2147483647}", window_id(&f, 0));
	r = call(&f, "window.move_by", p);
	result_of(r);
	assert_sane_box(c);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);

	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"width\":2147483647,"
	                    "\"height\":2147483647}", window_id(&f, 0));
	r = call(&f, "window.center", p);
	result_of(r);
	assert_sane_box(c);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);

	/* Too small is still an error, not a clamp. */
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"width\":0}",
	                    window_id(&f, 0));
	r = call(&f, "window.set_geometry", p);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_INVALID_PARAMS);
	g_clear_pointer(&r, json_object_unref);

	/* And frames are drawn with it where it is. */
	pump(&f.rig, 100);
	fx_down(&f);
}

/*
 * A batch is bounded twice: by its length, refused whole before any of
 * it runs, and by its reply, stopped where it passes the output cap.
 * A 198 KB line of `rpc.discover's used to grow the compositor by
 * 1.8 GB before it was dropped.
 */
static void
test_batch_is_bounded(void)
{
	Fx f;
	GString *req;
	JsonNode *n;
	JsonObject *err;
	g_autoptr(JsonObject) r = NULL;
	g_autofree gchar *desc = g_strnfill(4000, 'd');
	GowlMonitor *m;
	guint i;

	if (!fx_up(&f))
		return;
	m = f.rig.compositor->selmon;

	/* One too many: an error, and not one of them ran. */
	req = g_string_new("[");
	for (i = 0; i <= GOWL_IPC_MAX_BATCH; i++)
		g_string_append_printf(req, "%s{\"id\":%u,\"method\":"
		                       "\"tags.view\",\"params\":{\"tag\":2}}",
		                       i > 0 ? "," : "", i);
	g_string_append_c(req, ']');
	send_raw(&f, req->str);
	g_string_free(req, TRUE);
	n = read_json(&f);
	err = json_object_get_object_member(json_node_get_object(n), "error");
	g_assert_cmpint(json_object_get_int_member(err, "code"), ==,
	                GOWL_IPC_ERROR_INVALID_REQUEST);
	json_node_unref(n);
	g_assert_cmpuint(m->tagset[m->seltags], ==, 1);

	/* A reply that would pass GOWL_IPC_MAX_PENDING: ~400 KB a
	 * keybinds.list, 45 of them.  One error instead, and the
	 * connection is still there. */
	for (i = 0; i < 100; i++)
		gowl_config_add_keybind_full(f.rig.config, GOWL_KEY_MOD_LOGO,
		                             XKB_KEY_F1 + i % 12,
		                             GOWL_ACTION_TAG_VIEW, "1", desc);
	req = g_string_new("[");
	for (i = 0; i < 45; i++)
		g_string_append_printf(req, "%s{\"id\":%u,\"method\":"
		                       "\"keybinds.list\"}", i > 0 ? "," : "", i);
	g_string_append_c(req, ']');
	send_raw(&f, req->str);
	g_string_free(req, TRUE);
	n = read_json(&f);
	g_assert_true(JSON_NODE_HOLDS_OBJECT(n));
	err = json_object_get_object_member(json_node_get_object(n), "error");
	g_assert_nonnull(err);
	g_assert_nonnull(strstr(json_object_get_string_member(err, "message"),
	                        "passed"));
	json_node_unref(n);
	r = call(&f, "rpc.ping", NULL);
	g_assert_cmpstr(json_node_get_string(result_of(r)), ==, "pong");
	fx_down(&f);
}

/*
 * layout.order takes at most as many ids as there are windows, and a
 * repeat counts once.  60 000 copies of one id froze the compositor
 * for 25 s in a g_list_append() loop.
 */
static void
test_layout_order_is_bounded(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	g_autofree gchar *p = NULL;
	GString *ids;
	gint64 t0;
	guint i;

	if (!fx_up(&f))
		return;

	ids = g_string_new("{\"ids\":[");
	for (i = 0; i < 60000; i++)
		g_string_append_printf(ids, "%s%" G_GINT64_FORMAT, i > 0 ? "," : "",
		                       window_id(&f, 0));
	g_string_append(ids, "]}");
	t0 = g_get_monotonic_time();
	r = call(&f, "layout.order", ids->str);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_INVALID_PARAMS);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 2 * G_USEC_PER_SEC);
	g_string_free(ids, TRUE);
	g_clear_pointer(&r, json_object_unref);

	/* A repeat within the window count is one entry. */
	p = g_strdup_printf("{\"ids\":[%" G_GINT64_FORMAT ",%" G_GINT64_FORMAT
	                    "]}", window_id(&f, 1), window_id(&f, 1));
	r = call(&f, "layout.order", p);
	result_of(r);
	fx_down(&f);
}

/* At most GOWL_IPC_MAX_FILTERS patterns per connection. */
static void
test_filters_are_bounded(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	GString *pats;
	guint i;

	if (!fx_up(&f))
		return;
	pats = g_string_new("{\"events\":[");
	for (i = 0; i < GOWL_IPC_MAX_FILTERS; i++)
		g_string_append_printf(pats, "%s\"zz%u\"", i > 0 ? "," : "", i);
	g_string_append(pats, "]}");
	r = call(&f, "events.subscribe", pats->str);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
		json_node_get_object(result_of(r)), "events")), ==,
		GOWL_IPC_MAX_FILTERS);
	g_clear_pointer(&r, json_object_unref);
	g_string_free(pats, TRUE);

	/* One more, added: refused, and the list is as it was. */
	r = call(&f, "events.subscribe", "{\"add\":true,\"events\":[\"x\"]}");
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_INVALID_PARAMS);
	g_clear_pointer(&r, json_object_unref);
	/* "*" always fits: it replaces the list with none. */
	r = call(&f, "events.subscribe", "{\"add\":true,\"events\":[\"*\"]}");
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
		json_node_get_object(result_of(r)), "events")), ==, 0);
	fx_down(&f);
}

/*
 * Every line out is valid UTF-8.  A window title is whatever bytes the
 * client sent -- an X11 one is often Latin-1 -- and json-glib copies
 * them into the output verbatim: one such title made windows.list
 * unparseable and broke every JSON subscriber's event stream.
 */
static void
test_output_is_valid_utf8(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	g_autoptr(JsonObject) ev = NULL;
	JsonArray *a;
	JsonObject *res;
	GowlClient *c;
	guint i;
	gboolean seen = FALSE;

	if (!fx_up(&f))
		return;
	c = f.rig.win[0];
	g_free(c->title);
	c->title = g_strdup("caf\xe9 \xff\xfe");

	r = call(&f, "events.subscribe", "{\"events\":[\"window.title\"]}");
	result_of(r);
	g_clear_pointer(&r, json_object_unref);

	/* read_json() reads lines as UTF-8 and fails on anything else. */
	r = call(&f, "windows.list", NULL);
	a = json_node_get_array(result_of(r));
	for (i = 0; i < json_array_get_length(a); i++) {
		JsonObject *w = json_array_get_object_element(a, i);

		if (json_object_get_int_member(w, "id") == window_id(&f, 0)) {
			g_assert_true(g_str_has_prefix(
				json_object_get_string_member(w, "title"), "caf"));
			seen = TRUE;
		}
	}
	g_assert_true(seen);
	g_clear_pointer(&r, json_object_unref);

	/* The text dialect's JSON, carried inside gowl.command. */
	r = call(&f, "gowl.command", "{\"line\":\"clients\"}");
	res = json_node_get_object(result_of(r));
	g_assert_true(json_object_has_member(res, "json"));
	g_clear_pointer(&r, json_object_unref);

	/* And an event carrying it. */
	gowl_ipc_push_event(f.ipc, "EVENT title %s", c->title);
	ev = await_event(&f, "window.title");
	g_assert_true(g_utf8_validate(json_object_get_string_member(ev, "text"),
	                              -1, NULL));
	fx_down(&f);
}

/* gowl.command's reply text for @line. */
static gchar *
command_reply(Fx *f, const gchar *line, gboolean *ok)
{
	g_autoptr(JsonObject) params = json_object_new();
	g_autofree gchar *text = NULL;
	g_autoptr(JsonGenerator) gen = json_generator_new();
	g_autoptr(JsonNode) root = json_node_new(JSON_NODE_OBJECT);
	g_autoptr(JsonObject) r = NULL;
	JsonObject *res;

	json_object_set_string_member(params, "line", line);
	json_node_set_object(root, params);
	json_generator_set_root(gen, root);
	text = json_generator_to_data(gen, NULL);
	r = call(f, "gowl.command", text);
	res = json_node_get_object(result_of(r));
	*ok = json_object_get_boolean_member(res, "ok");
	return g_strdup(json_object_get_string_member(res, "reply"));
}

/*
 * Module commands through the socket while locked: refused unless they
 * only answer a question.  None of the modules asks whether the session
 * is locked, so `macro-run' replayed input into the windows behind the
 * lock screen, the screenshot commands captured what it hides and
 * `expo' drew the desktop over it.  The real macro module stands in
 * for all of them; its status is a query and still answers.
 */
static void
test_module_commands_while_locked(void)
{
	static const gchar *const modules[] = {
		GOWL_TEST_MODULE_DIR "/macro.so", NULL
	};
	Fx f;
	g_autofree gchar *reply = NULL;
	gboolean ok;

	if (!fx_up_with(&f, modules))
		return;

	/* Unlocked, the module answers for itself. */
	reply = command_reply(&f, "macro-run no-such-macro", &ok);
	g_assert_null(strstr(reply, "locked"));
	g_clear_pointer(&reply, g_free);

	gowl_compositor_set_locked(f.rig.compositor, TRUE);
	reply = command_reply(&f, "macro-run no-such-macro", &ok);
	g_assert_false(ok);
	g_assert_nonnull(strstr(reply, "the session is locked"));
	g_clear_pointer(&reply, g_free);
	reply = command_reply(&f, "screenshot-area", &ok);
	g_assert_false(ok);
	g_assert_nonnull(strstr(reply, "the session is locked"));
	g_clear_pointer(&reply, g_free);

	/* A query still answers, from the module. */
	reply = command_reply(&f, "macro-status", &ok);
	g_assert_true(ok);
	g_assert_null(strstr(reply, "locked"));
	g_clear_pointer(&reply, g_free);

	/* In process, the same command is the module's to answer: a
	 * hotkey's ipc action and the menu's rows call this way, for the
	 * person at the keyboard, and the refusal used to catch them. */
	reply = gowl_compositor_ipc_command(f.rig.compositor,
	                                    "macro-run no-such-macro");
	g_assert_nonnull(reply);
	g_assert_null(strstr(reply, "locked"));
	g_clear_pointer(&reply, g_free);
	gowl_compositor_set_locked(f.rig.compositor, FALSE);

	fx_down(&f);
}

/*
 * While locked, nothing that acts reaches the screen -- key.dispatch and
 * action.run included, which run what a keybind runs (spawn among it) --
 * and nothing unlocks: gowl.command's `unlock' is refused like the text
 * command.  A mode no bind declares is refused too.
 */
static void
test_locked_and_modes(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	JsonObject *res;

	if (!fx_up(&f))
		return;
	gowl_compositor_set_locked(f.rig.compositor, TRUE);

	r = call(&f, "key.dispatch", "{\"key\":\"Super+Return\"}");
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_REFUSED);
	g_clear_pointer(&r, json_object_unref);
	r = call(&f, "action.run", "{\"name\":\"spawn\",\"arg\":\"true\"}");
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_REFUSED);
	g_clear_pointer(&r, json_object_unref);
	r = call(&f, "gowl.command", "{\"line\":\"view 2\"}");
	res = json_node_get_object(result_of(r));
	g_assert_false(json_object_get_boolean_member(res, "ok"));
	g_clear_pointer(&r, json_object_unref);
	r = call(&f, "gowl.command", "{\"line\":\"unlock\"}");
	res = json_node_get_object(result_of(r));
	g_assert_false(json_object_get_boolean_member(res, "ok"));
	g_clear_pointer(&r, json_object_unref);
	g_assert_true(gowl_compositor_is_locked(f.rig.compositor));
	r = call(&f, "session.locked", NULL);
	g_assert_true(json_node_get_boolean(result_of(r)));
	g_clear_pointer(&r, json_object_unref);
	gowl_compositor_set_locked(f.rig.compositor, FALSE);

	r = call(&f, "keymode.set", "{\"mode\":\"resise\"}");
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_NOT_FOUND);
	g_assert_cmpstr(gowl_compositor_get_key_mode(f.rig.compositor), ==,
	                "default");
	g_clear_pointer(&r, json_object_unref);
	r = call(&f, "keymode.set", "{\"mode\":\"default\"}");
	g_assert_cmpstr(json_node_get_string(result_of(r)), ==, "default");
	fx_down(&f);
}

/*
 * window.focus does what docs/ipc.org promises -- switches to the
 * window's tag, restores it if minimized, focuses it -- where it used
 * to go through focus-on-activate (`smart': a window on another tag was
 * only marked urgent) and answer success either way; and refuses a
 * window it cannot focus (embedded, staged) instead of answering
 * success having done nothing.
 */
static void
test_window_focus_goes_there(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	g_autofree gchar *p = NULL;
	GowlMonitor *m;

	if (!fx_up(&f))
		return;
	m = f.rig.compositor->selmon;

	/* Window 1 onto tag 2, the view on tag 1. */
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"tag\":2}",
	                    window_id(&f, 1));
	r = call(&f, "window.set_tags", p);
	result_of(r);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);
	r = call(&f, "tags.view", "{\"tag\":1}");
	result_of(r);
	g_clear_pointer(&r, json_object_unref);
	g_assert_cmpuint(m->tagset[m->seltags], ==, 1);

	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT "}", window_id(&f, 1));
	r = call(&f, "window.focus", p);
	result_of(r);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);
	g_assert_cmpuint(m->tagset[m->seltags] & 2, ==, 2);
	g_assert_true(gowl_compositor_get_focused_client(f.rig.compositor)
	              == f.rig.win[1]);

	/* A minimized window comes back. */
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"value\":true}",
	                    window_id(&f, 0));
	r = call(&f, "window.set_minimized", p);
	result_of(r);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);
	g_assert_true(f.rig.win[0]->isminimized);
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT "}", window_id(&f, 0));
	r = call(&f, "window.focus", p);
	result_of(r);
	g_clear_pointer(&r, json_object_unref);
	g_assert_false(f.rig.win[0]->isminimized);
	g_assert_true(gowl_compositor_get_focused_client(f.rig.compositor)
	              == f.rig.win[0]);

	/* Embedded and staged windows are refused, not "focused". */
	f.rig.win[1]->isembedded = TRUE;
	g_clear_pointer(&p, g_free);
	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT "}", window_id(&f, 1));
	r = call(&f, "window.focus", p);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_REFUSED);
	g_clear_pointer(&r, json_object_unref);
	f.rig.win[1]->isstaged = TRUE;
	r = call(&f, "window.focus", p);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_REFUSED);
	g_clear_pointer(&r, json_object_unref);
	f.rig.win[1]->isstaged = FALSE;
	f.rig.win[1]->isembedded = FALSE;
	fx_down(&f);
}

/*
 * Numbers and names a request carries are checked before they are
 * used: an id or pid past 32 bits was truncated by a cast (window
 * 2^32+1 was window 1), a spawn env name holding '=' made GLib return
 * NULL and drop the whole environment, and the `mode' action entered
 * any mode from action.run.
 */
static void
test_params_are_range_checked(void)
{
	Fx f;
	g_autoptr(JsonObject) r = NULL;
	g_autofree gchar *p = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *line = NULL;
	gboolean ok = TRUE;
	const gint64 wrap = G_GINT64_CONSTANT(4294967296);

	if (!fx_up(&f))
		return;

	p = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT "}",
	                    window_id(&f, 0) + wrap);
	r = call(&f, "window.close", p);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_NOT_FOUND);
	g_clear_pointer(&r, json_object_unref);
	g_clear_pointer(&p, g_free);

	/* The text dialect's `close ID' had the same cast. */
	line = g_strdup_printf("close %" G_GINT64_FORMAT,
	                       window_id(&f, 0) + wrap);
	reply = command_reply(&f, line, &ok);
	g_assert_false(ok);

	p = g_strdup_printf("{\"pid\":%" G_GINT64_FORMAT "}",
	                    (gint64)getpid() + wrap);
	r = call(&f, "windows.list", p);
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_INVALID_PARAMS);
	g_clear_pointer(&r, json_object_unref);

	r = call(&f, "spawn",
	         "{\"argv\":[\"true\"],\"env\":{\"WAYLAND_DISPLAY\":null,"
	         "\"A=B\":\"x\"}}");
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_INVALID_PARAMS);
	g_clear_pointer(&r, json_object_unref);

	r = call(&f, "action.run", "{\"name\":\"mode\",\"arg\":\"zzz\"}");
	g_assert_cmpint(error_code(r), ==, GOWL_IPC_ERROR_NOT_FOUND);
	g_assert_cmpstr(gowl_compositor_get_key_mode(f.rig.compositor), ==,
	                "default");
	fx_down(&f);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ipc-rpc/discover-and-errors", test_discover_and_errors);
	g_test_add_func("/ipc-rpc/batch-and-notifications",
	                test_batch_and_notifications);
	g_test_add_func("/ipc-rpc/half-close-gets-replies",
	                test_half_close_gets_replies);
	g_test_add_func("/ipc-rpc/windows-and-geometry",
	                test_windows_and_geometry);
	g_test_add_func("/ipc-rpc/keep-above", test_keep_above);
	g_test_add_func("/ipc-rpc/layout-apply-all-or-nothing",
	                test_layout_apply_all_or_nothing);
	g_test_add_func("/ipc-rpc/embedded-is-refused", test_embedded_is_refused);
	g_test_add_func("/ipc-rpc/structured-events", test_structured_events);
	g_test_add_func("/ipc-rpc/stalled-reader-is-dropped",
	                test_stalled_reader_is_dropped);
	g_test_add_func("/ipc-rpc/in-process-call", test_in_process_call);
	g_test_add_func("/ipc-rpc/geometry-is-clamped",
	                test_geometry_is_clamped);
	g_test_add_func("/ipc-rpc/batch-is-bounded", test_batch_is_bounded);
	g_test_add_func("/ipc-rpc/layout-order-is-bounded",
	                test_layout_order_is_bounded);
	g_test_add_func("/ipc-rpc/filters-are-bounded",
	                test_filters_are_bounded);
	g_test_add_func("/ipc-rpc/output-is-valid-utf8",
	                test_output_is_valid_utf8);
	g_test_add_func("/ipc-rpc/locked-and-modes", test_locked_and_modes);
	g_test_add_func("/ipc-rpc/window-focus-goes-there",
	                test_window_focus_goes_there);
	g_test_add_func("/ipc-rpc/params-are-range-checked",
	                test_params_are_range_checked);
	g_test_add_func("/ipc-rpc/module-commands-while-locked",
	                test_module_commands_while_locked);

	return g_test_run();
}
