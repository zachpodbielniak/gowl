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
 * window.selection, end to end, and the deferred answer it is built on.
 *
 * A headless compositor, two real toplevels whose client has a
 * text-input-v3 field that reports what it holds, and this process on
 * the socket.  The answer to window.selection waits on that client, so
 * every case here is also a case of gowl_ipc_defer(): the reply comes
 * after the method returned, under the request's own id, and only where
 * a reply can wait -- a lone socket request, not a batch, a
 * notification or an in-process call.
 *
 * Pinned: only the selected span leaves the field; a password, a PIN
 * and a hidden or sensitive field are refused before their text is
 * looked at; a window without the keyboard focus is refused rather
 * than answered "no field"; a window with no text field answers
 * "no_field" once the wait runs out.
 */

#define RIG_TEXT_INPUT

#include <glib.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <json-glib/json-glib.h>
#include <sys/socket.h>
#include <unistd.h>

#include "macro-test-client.h"
#include "ipc/gowl-ipc.h"

/* How long a reply that waits on the client is given: the client
 * thread answers in a few milliseconds, and a field that never answers
 * is reported after GOWL_TEXT_COMMIT_WAIT_MS. */
#define SELECTION_PUMP_MS (GOWL_TEXT_COMMIT_WAIT_MS * 3)

typedef struct {
	Rig                rig;
	GowlIpc           *ipc;
	gchar             *sock;
	GSocketConnection *conn;
	GDataInputStream  *in;
	GOutputStream     *out;
	gint64             next_id;
} Fx;

/* The field every case starts from: "hello brave world", nothing
 * selected, a plain field.  A case changes what it needs before
 * fx_up(): the client reads these when its field is entered. */
static void
field_reset(void)
{
	rig_text_input = TRUE;
	g_atomic_int_set(&rig_text_input_refuse, 0);
	rig_text_surrounding = "hello brave world";
	rig_text_cursor = 6;
	rig_text_anchor = 6;
	rig_text_purpose = 0;
	rig_text_hint = 0;
}

static gboolean
fx_up(Fx *f)
{
	static const gchar *const titles[] = { "alpha", "beta", NULL };
	static const gchar *const apps[] = { "org.test.alpha", "org.test.beta",
	                                     NULL };
	g_autoptr(GSocketClient) client = NULL;
	g_autoptr(GSocketAddress) addr = NULL;
	GError *error = NULL;

	memset(f, 0, sizeof *f);
	if (!rig_up(&f->rig, titles, apps, NULL))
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
	/* A reply that never came fails the test instead of hanging it */
	g_socket_set_timeout(g_socket_connection_get_socket(f->conn), 3);
	f->out = g_io_stream_get_output_stream(G_IO_STREAM(f->conn));
	f->in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(f->conn)));
	pump(&f->rig, 30);
	return TRUE;
}

static void
fx_down(Fx *f)
{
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

/* Sends one line and runs the compositor long enough for a deferred
 * answer to be written: the client thread has to see the field
 * entered, enable it and commit, and gowl has to read that commit. */
static void
send_line(Fx *f, const gchar *line)
{
	g_autofree gchar *l = g_strdup_printf("%s\n", line);
	GError *error = NULL;

	g_assert_true(g_output_stream_write_all(f->out, l, strlen(l), NULL,
	                                        NULL, &error));
	g_assert_no_error(error);
	pump(&f->rig, SELECTION_PUMP_MS);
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

/* One request; @params is JSON text or NULL.  Returns its response,
 * checked to carry the request's id. */
static JsonObject *
call(Fx *f, const gchar *method, const gchar *params)
{
	g_autofree gchar *req = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":%" G_GINT64_FORMAT
		",\"method\":\"%s\"%s%s}", ++f->next_id, method,
		params != NULL ? ",\"params\":" : "",
		params != NULL ? params : "");
	JsonNode *n;
	JsonObject *resp;

	send_line(f, req);
	n = read_json(f);
	g_assert_true(JSON_NODE_HOLDS_OBJECT(n));
	resp = json_object_ref(json_node_get_object(n));
	json_node_unref(n);
	g_assert_cmpint(json_object_get_int_member(resp, "id"), ==, f->next_id);
	return resp;
}

static JsonObject *
result_of(JsonObject *resp)
{
	JsonNode *r;

	if (json_object_has_member(resp, "error"))
		g_error("unexpected error: %s",
		        json_object_get_string_member(
		            json_object_get_object_member(resp, "error"),
		            "message"));
	r = json_object_get_member(resp, "result");
	g_assert_true(JSON_NODE_HOLDS_OBJECT(r));
	return json_node_get_object(r);
}

static gint64
error_code(JsonObject *resp)
{
	g_assert_true(json_object_has_member(resp, "error"));
	return json_object_get_int_member(
		json_object_get_object_member(resp, "error"), "code");
}

/* Whether the response anywhere carries @needle: what a refusal must
 * never contain is the field's text. */
static gboolean
response_mentions(JsonObject *resp, const gchar *needle)
{
	g_autoptr(JsonNode) n = json_node_new(JSON_NODE_OBJECT);
	g_autofree gchar *text = NULL;

	json_node_set_object(n, resp);
	text = json_to_string(n, FALSE);
	return strstr(text, needle) != NULL;
}

/* ── The answer ─────────────────────────────────────────────────── */

/* A selection is sent, and nothing of the field outside it. */
static void
test_selection(void)
{
	Fx f;
	g_autoptr(JsonObject) resp = NULL;
	JsonObject *r;
	GowlClient *focused;

	field_reset();
	rig_text_cursor = 11;   /* backwards: cursor after the anchor */
	rig_text_anchor = 6;
	if (!fx_up(&f))
		return;
	focused = gowl_compositor_get_focused_client(f.rig.compositor);
	g_assert_nonnull(focused);

	resp = call(&f, "window.selection", NULL);
	r = result_of(resp);
	g_assert_cmpstr(json_object_get_string_member(r, "status"), ==,
	                "selection");
	g_assert_cmpstr(json_object_get_string_member(r, "text"), ==, "brave");
	g_assert_cmpint(json_object_get_int_member(r, "window"), ==,
	                focused->id);
	g_assert_true(json_object_get_boolean_member(r, "complete"));
	g_assert_false(response_mentions(resp, "hello"));
	g_assert_false(response_mentions(resp, "world"));
	fx_down(&f);
}

/* A caret and no selection: a field, but nothing to send. */
static void
test_no_selection(void)
{
	Fx f;
	g_autoptr(JsonObject) resp = NULL;
	JsonObject *r;

	field_reset();
	if (!fx_up(&f))
		return;
	resp = call(&f, "window.selection", "{\"id\":\"focused\"}");
	r = result_of(resp);
	g_assert_cmpstr(json_object_get_string_member(r, "status"), ==,
	                "no_selection");
	g_assert_true(json_object_get_null_member(r, "text"));
	g_assert_false(response_mentions(resp, "brave"));
	fx_down(&f);
}

/* A field that says nothing about its text, and a window with no
 * field at all. */
static void
test_no_text_and_no_field(void)
{
	Fx f;
	g_autoptr(JsonObject) a = NULL;
	g_autoptr(JsonObject) b = NULL;

	field_reset();
	rig_text_surrounding = NULL;
	if (!fx_up(&f))
		return;
	a = call(&f, "window.selection", NULL);
	g_assert_cmpstr(json_object_get_string_member(result_of(a), "status"),
	                ==, "no_text");
	fx_down(&f);

	field_reset();
	g_atomic_int_set(&rig_text_input_refuse, 1);
	if (!fx_up(&f))
		return;
	b = call(&f, "window.selection", NULL);
	g_assert_cmpstr(json_object_get_string_member(result_of(b), "status"),
	                ==, "no_field");
	fx_down(&f);
	field_reset();
}

/* ── Refusals ───────────────────────────────────────────────────── */

/* Password, PIN, hidden and sensitive fields: refused, and the
 * selected text is nowhere in the answer. */
static void
test_protected_fields_are_refused(void)
{
	static const struct { guint purpose; guint hint; } cases[] = {
		{ 8, 0 },       /* password */
		{ 9, 0 },       /* PIN */
		{ 0, 0x40 },    /* hidden text */
		{ 0, 0x80 },    /* sensitive data */
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		Fx f;
		g_autoptr(JsonObject) resp = NULL;

		field_reset();
		rig_text_cursor = 11;
		rig_text_anchor = 6;
		rig_text_purpose = cases[i].purpose;
		rig_text_hint = cases[i].hint;
		if (!fx_up(&f))
			return;
		resp = call(&f, "window.selection", NULL);
		g_assert_cmpint(error_code(resp), ==, GOWL_IPC_ERROR_REFUSED);
		g_assert_false(response_mentions(resp, "brave"));
		fx_down(&f);
	}
	field_reset();
}

/* Text input reaches the focused window only: asking about another is
 * refused, not answered "no field" as if it had been looked at. */
static void
test_unfocused_window_is_refused(void)
{
	Fx f;
	g_autoptr(JsonObject) resp = NULL;
	g_autofree gchar *params = NULL;
	GowlClient *focused;
	GowlClient *other = NULL;
	gint i;

	field_reset();
	if (!fx_up(&f))
		return;
	focused = gowl_compositor_get_focused_client(f.rig.compositor);
	for (i = 0; i < f.rig.n; i++)
		if (f.rig.win[i] != NULL && f.rig.win[i] != focused)
			other = f.rig.win[i];
	g_assert_nonnull(other);

	params = g_strdup_printf("{\"id\":%u}", other->id);
	resp = call(&f, "window.selection", params);
	g_assert_cmpint(error_code(resp), ==, GOWL_IPC_ERROR_REFUSED);
	fx_down(&f);
}

/* ── Where an answer can wait ───────────────────────────────────── */

/* A batch is answered as one array now, so a deferring method inside
 * it is refused in its slot, and the rest of the batch still runs. */
static void
test_batch_cannot_wait(void)
{
	Fx f;
	JsonNode *n;
	JsonArray *arr;
	JsonObject *first;
	JsonObject *second;

	field_reset();
	if (!fx_up(&f))
		return;
	send_line(&f, "[{\"jsonrpc\":\"2.0\",\"id\":1,"
	              "\"method\":\"window.selection\"},"
	              "{\"jsonrpc\":\"2.0\",\"id\":2,"
	              "\"method\":\"gowl.version\"}]");
	n = read_json(&f);
	g_assert_true(JSON_NODE_HOLDS_ARRAY(n));
	arr = json_node_get_array(n);
	g_assert_cmpuint(json_array_get_length(arr), ==, 2);
	first = json_array_get_object_element(arr, 0);
	second = json_array_get_object_element(arr, 1);
	g_assert_cmpint(json_object_get_int_member(first, "id"), ==, 1);
	g_assert_cmpint(error_code(first), ==, GOWL_IPC_ERROR_UNSUPPORTED);
	g_assert_cmpint(json_object_get_int_member(second, "id"), ==, 2);
	g_assert_true(json_object_has_member(second, "result"));
	json_node_unref(n);
	fx_down(&f);
}

/* gowl_ipc_call() returns its result to its caller, so it cannot be
 * given one later either. */
static void
test_in_process_cannot_wait(void)
{
	Fx f;
	g_autoptr(GError) error = NULL;
	JsonNode *n;

	field_reset();
	if (!fx_up(&f))
		return;
	n = gowl_ipc_call(f.ipc, "window.selection", NULL, &error);
	g_assert_null(n);
	g_assert_error(error, GOWL_IPC_ERROR, GOWL_IPC_ERROR_UNSUPPORTED);
	fx_down(&f);
}

/* Two requests on one connection while the first waits: each answer
 * carries its own id, and the connection is not stuck behind the
 * first.  JSON-RPC matches by id, so the order is not asserted. */
static void
test_answers_carry_their_ids(void)
{
	Fx f;
	JsonNode *a;
	JsonNode *b;
	gint64 ida;
	gint64 idb;

	field_reset();
	rig_text_cursor = 0;
	rig_text_anchor = 5;
	if (!fx_up(&f))
		return;
	send_line(&f, "{\"jsonrpc\":\"2.0\",\"id\":\"sel\","
	              "\"method\":\"window.selection\"}\n"
	              "{\"jsonrpc\":\"2.0\",\"id\":7,"
	              "\"method\":\"gowl.version\"}");
	a = read_json(&f);
	b = read_json(&f);
	ida = JSON_NODE_HOLDS_VALUE(json_object_get_member(
		json_node_get_object(a), "id"))
		&& json_node_get_value_type(json_object_get_member(
			json_node_get_object(a), "id")) == G_TYPE_STRING ? -1 : 7;
	idb = ida == -1 ? 7 : -1;
	{
		JsonObject *sel = json_node_get_object(ida == -1 ? a : b);
		JsonObject *ver = json_node_get_object(idb == 7 ? b : a);

		g_assert_cmpstr(json_object_get_string_member(sel, "id"), ==,
		                "sel");
		g_assert_cmpstr(json_object_get_string_member(
		                    result_of(sel), "text"), ==, "hello");
		g_assert_cmpint(json_object_get_int_member(ver, "id"), ==, 7);
	}
	json_node_unref(a);
	json_node_unref(b);
	fx_down(&f);
}

/* A connection that leaves before its answer: the answer is dropped,
 * and the server and the next connection carry on. */
static void
test_answer_for_a_closed_connection(void)
{
	Fx f;
	g_autoptr(GSocketClient) client = NULL;
	g_autoptr(GSocketAddress) addr = NULL;
	g_autoptr(JsonObject) resp = NULL;
	GError *error = NULL;
	const gchar *req = "{\"jsonrpc\":\"2.0\",\"id\":1,"
	                   "\"method\":\"window.selection\"}\n";

	field_reset();
	if (!fx_up(&f))
		return;
	/* Write and close at once, before gowl has read the field */
	g_assert_true(g_output_stream_write_all(f.out, req, strlen(req), NULL,
	                                        NULL, &error));
	g_assert_no_error(error);
	g_clear_object(&f.in);
	g_clear_object(&f.conn);
	pump(&f.rig, SELECTION_PUMP_MS);

	client = g_socket_client_new();
	addr = g_unix_socket_address_new(f.sock);
	f.conn = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr),
	                                 NULL, &error);
	g_assert_no_error(error);
	g_socket_set_timeout(g_socket_connection_get_socket(f.conn), 3);
	f.out = g_io_stream_get_output_stream(G_IO_STREAM(f.conn));
	f.in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(f.conn)));
	resp = call(&f, "window.selection", NULL);
	g_assert_cmpstr(json_object_get_string_member(result_of(resp),
	                                              "status"),
	                ==, "no_selection");
	fx_down(&f);
}

/* A client that sends its request and shuts its sending side -- `printf
 * ... | gowl-msg --pipe', socat -- still gets an answer that comes later.
 * With nothing queued at that moment it was taken for finished and
 * disconnected, and the answer had nowhere to go. */
static void
test_half_close_waits_for_the_answer(void)
{
	static const gchar ask[] = "{\"jsonrpc\":\"2.0\",\"id\":3,"
		"\"method\":\"window.selection\"}\n";
	Fx f;
	GError *error = NULL;
	JsonNode *n;
	g_autofree gchar *rest = NULL;

	field_reset();
	rig_text_cursor = 0;
	rig_text_anchor = 5;
	if (!fx_up(&f))
		return;
	g_assert_true(g_output_stream_write_all(f.out, ask, strlen(ask), NULL,
	                                        NULL, &error));
	g_assert_no_error(error);
	g_socket_shutdown(g_socket_connection_get_socket(f.conn), FALSE, TRUE,
	                  &error);
	g_assert_no_error(error);
	pump(&f.rig, SELECTION_PUMP_MS);
	n = read_json(&f);
	g_assert_cmpint(json_object_get_int_member(
	                    json_node_get_object(n), "id"), ==, 3);
	g_assert_cmpstr(json_object_get_string_member(
	                    result_of(json_node_get_object(n)), "text"), ==,
	                "hello");
	json_node_unref(n);

	/* Answered, and nothing else to come: now it is closed. */
	pump(&f.rig, 50);
	rest = g_data_input_stream_read_line_utf8(f.in, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_null(rest);
	fx_down(&f);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ipc-selection/selection", test_selection);
	g_test_add_func("/ipc-selection/no-selection", test_no_selection);
	g_test_add_func("/ipc-selection/no-text-and-no-field",
	                test_no_text_and_no_field);
	g_test_add_func("/ipc-selection/protected-fields-are-refused",
	                test_protected_fields_are_refused);
	g_test_add_func("/ipc-selection/unfocused-window-is-refused",
	                test_unfocused_window_is_refused);
	g_test_add_func("/ipc-selection/batch-cannot-wait",
	                test_batch_cannot_wait);
	g_test_add_func("/ipc-selection/in-process-cannot-wait",
	                test_in_process_cannot_wait);
	g_test_add_func("/ipc-selection/answers-carry-their-ids",
	                test_answers_carry_their_ids);
	g_test_add_func("/ipc-selection/half-close-waits-for-the-answer",
	                test_half_close_waits_for_the_answer);
	g_test_add_func("/ipc-selection/answer-for-a-closed-connection",
	                test_answer_for_a_closed_connection);
	return g_test_run();
}
