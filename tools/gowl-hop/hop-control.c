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
 * hop-control.c - the control socket, in gowl's wire dialect.
 *
 * JSON-RPC 2.0, one value per line, on $XDG_RUNTIME_DIR/gowl-hop/ID.sock
 * (the directory is 0700: whoever can reach the socket can move the
 * application's windows).  The same conventions as gowl's own socket
 * (docs/ipc.org): "jsonrpc" may be left out, a request without "id"
 * is a notification, params are named, errors carry gowl's codes.
 *
 *   rpc.discover   the methods
 *   rpc.ping       "pong"
 *   hop.status     id, pids, display, state, clients, windows
 *   hop.migrate    {to, timeout_ms?}: move every connection to `to'
 *
 * A migration runs inside the request: its response is the outcome.
 */

#include "hop.h"

#include <gio/gunixsocketaddress.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RPC_PARSE_ERROR      (-32700)
#define RPC_INVALID_REQUEST  (-32600)
#define RPC_METHOD_NOT_FOUND (-32601)
#define RPC_INVALID_PARAMS   (-32602)
#define RPC_FAILED           (-32000)
#define RPC_REFUSED          (-32002)

#define RPC_MAX_LINE (1024 * 1024)

typedef struct {
	HopApp            *app;
	GSocketConnection *conn;
	GDataInputStream  *in;
	GOutputStream     *out;
} HopCtl;

/**
 * hop_control_dir:
 *
 * Returns: (transfer full): the directory holding every instance's socket.
 */
gchar *
hop_control_dir(void)
{
	const gchar *runtime;

	runtime = g_getenv("XDG_RUNTIME_DIR");
	if (runtime == NULL || runtime[0] == '\0')
		runtime = g_get_tmp_dir();
	return g_build_filename(runtime, "gowl-hop", NULL);
}

static JsonNode *
make_error(
	JsonNode    *id,
	gint         code,
	const gchar *method,
	const gchar *message
){
	g_autoptr(JsonBuilder) b = NULL;

	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "jsonrpc");
	json_builder_add_string_value(b, "2.0");
	json_builder_set_member_name(b, "id");
	json_builder_add_value(b, id != NULL ? json_node_copy(id)
	                                     : json_node_new(JSON_NODE_NULL));
	json_builder_set_member_name(b, "error");
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "code");
	json_builder_add_int_value(b, code);
	json_builder_set_member_name(b, "message");
	json_builder_add_string_value(b, message);
	if (method != NULL) {
		json_builder_set_member_name(b, "data");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "method");
		json_builder_add_string_value(b, method);
		json_builder_end_object(b);
	}
	json_builder_end_object(b);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

static JsonNode *
make_result(
	JsonNode *id,
	JsonNode *result
){
	g_autoptr(JsonBuilder) b = NULL;

	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "jsonrpc");
	json_builder_add_string_value(b, "2.0");
	json_builder_set_member_name(b, "id");
	json_builder_add_value(b, json_node_copy(id));
	json_builder_set_member_name(b, "result");
	json_builder_add_value(b, result);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

static JsonNode *
discover(void)
{
	g_autoptr(JsonBuilder) b = NULL;

	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "protocol");
	json_builder_add_string_value(b, "gowl-hop");
	json_builder_set_member_name(b, "version");
	json_builder_add_int_value(b, 1);
	json_builder_set_member_name(b, "server");
	json_builder_add_string_value(b, HOP_VERSION);
	json_builder_set_member_name(b, "methods");
	json_builder_begin_array(b);
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, "rpc.discover");
	json_builder_end_object(b);
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, "rpc.ping");
	json_builder_end_object(b);
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, "hop.status");
	json_builder_set_member_name(b, "result");
	json_builder_add_string_value(b, "{id, pid, child_pid, command, socket, "
	                              "display, state, migrations, last_error, "
	                              "clients[], windows[]}");
	json_builder_end_object(b);
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, "hop.migrate");
	json_builder_set_member_name(b, "params");
	json_builder_add_string_value(b, "to (string, a Wayland display), "
	                              "timeout_ms? (int)");
	json_builder_set_member_name(b, "result");
	json_builder_add_string_value(b, "{from, to, ms}");
	json_builder_end_object(b);
	json_builder_end_array(b);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/*
 * handle:
 * @app: the process
 * @req: one request
 *
 * Returns: (transfer full) (nullable): the response, NULL for a notification.
 */
static JsonNode *
handle(
	HopApp   *app,
	JsonNode *req
){
	JsonObject *o;
	JsonObject *params;
	JsonNode *id;
	const gchar *method;
	JsonNode *reply;

	if (!JSON_NODE_HOLDS_OBJECT(req))
		return make_error(NULL, RPC_INVALID_REQUEST, NULL, "not an object");
	o = json_node_get_object(req);
	id = json_object_get_member(o, "id");
	if (!json_object_has_member(o, "method")
	    || json_node_get_value_type(json_object_get_member(o, "method"))
	       != G_TYPE_STRING)
		return make_error(id, RPC_INVALID_REQUEST, NULL, "no method");
	method = json_object_get_string_member(o, "method");
	params = NULL;
	if (json_object_has_member(o, "params")) {
		JsonNode *p;

		p = json_object_get_member(o, "params");
		if (JSON_NODE_HOLDS_OBJECT(p))
			params = json_node_get_object(p);
		else if (!JSON_NODE_HOLDS_NULL(p))
			return make_error(id, RPC_INVALID_PARAMS, method,
			                  "params must be an object");
	}

	reply = NULL;
	if (strcmp(method, "rpc.ping") == 0) {
		JsonNode *n;

		n = json_node_new(JSON_NODE_VALUE);
		json_node_set_string(n, "pong");
		reply = make_result(id, n);
	} else if (strcmp(method, "rpc.discover") == 0) {
		reply = make_result(id, discover());
	} else if (strcmp(method, "hop.status") == 0) {
		reply = make_result(id, hop_app_status(app));
	} else if (strcmp(method, "hop.migrate") == 0) {
		g_autoptr(GError) error = NULL;
		g_autofree gchar *from = NULL;
		const gchar *to;
		gint timeout;
		gint64 t0;

		to = params != NULL && json_object_has_member(params, "to")
		     ? json_object_get_string_member(params, "to") : NULL;
		if (to == NULL || to[0] == '\0')
			return make_error(id, RPC_INVALID_PARAMS, method,
			                  "missing parameter: to (string)");
		timeout = params != NULL && json_object_has_member(params, "timeout_ms")
		          ? (gint)json_object_get_int_member(params, "timeout_ms") : 0;
		from = app->detached ? NULL : g_strdup(app->target);
		t0 = g_get_monotonic_time();
		if (!hop_app_migrate(app, to, timeout, &error)) {
			reply = make_error(id, error->code == HOP_ERROR_REFUSED
			                   ? RPC_REFUSED : RPC_FAILED, method,
			                   error->message);
		} else {
			JsonObject *r;
			JsonNode *n;

			r = json_object_new();
			if (from != NULL)
				json_object_set_string_member(r, "from", from);
			else
				json_object_set_null_member(r, "from");
			json_object_set_string_member(r, "to", to);
			json_object_set_int_member(r, "ms",
			                           (g_get_monotonic_time() - t0) / 1000);
			n = json_node_new(JSON_NODE_OBJECT);
			json_node_take_object(n, r);
			reply = make_result(id, n);
		}
	} else {
		reply = make_error(id, RPC_METHOD_NOT_FOUND, method,
		                   "method not found");
	}

	/* a notification is answered with nothing, not even an error */
	if (id == NULL) {
		json_node_unref(reply);
		return NULL;
	}
	return reply;
}

static void ctl_read_next (HopCtl *ctl);

static void
ctl_free(
	HopCtl *ctl
){
	g_io_stream_close(G_IO_STREAM(ctl->conn), NULL, NULL);
	g_object_unref(ctl->in);
	g_object_unref(ctl->conn);
	g_free(ctl);
}

static void
ctl_write(
	HopCtl   *ctl,
	JsonNode *reply
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *line = NULL;

	text = json_to_string(reply, FALSE);
	line = g_strconcat(text, "\n", NULL);
	g_output_stream_write_all(ctl->out, line, strlen(line), NULL, NULL, NULL);
}

static void
on_line(
	GObject      *source,
	GAsyncResult *res,
	gpointer      data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(JsonParser) parser = NULL;
	HopCtl *ctl;
	gsize len;
	JsonNode *reply;

	ctl = (HopCtl *)data;
	line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source),
	                                            res, &len, &error);
	if (line == NULL) {
		ctl_free(ctl);
		return;
	}
	if (len > 0 && line[len - 1] == '\r')
		line[--len] = '\0';
	if (len == 0) {
		ctl_read_next(ctl);
		return;
	}
	if (len > RPC_MAX_LINE) {
		reply = make_error(NULL, RPC_INVALID_REQUEST, NULL, "line too long");
		ctl_write(ctl, reply);
		json_node_unref(reply);
		ctl_read_next(ctl);
		return;
	}

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, line, (gssize)len, NULL)) {
		reply = make_error(NULL, RPC_PARSE_ERROR, NULL, "parse error");
	} else {
		reply = handle(ctl->app, json_parser_get_root(parser));
	}
	if (reply != NULL) {
		ctl_write(ctl, reply);
		json_node_unref(reply);
	}
	ctl_read_next(ctl);
}

static void
ctl_read_next(
	HopCtl *ctl
){
	g_data_input_stream_read_line_async(ctl->in, G_PRIORITY_DEFAULT, NULL,
	                                    on_line, ctl);
}

static gboolean
on_incoming(
	GSocketService    *service,
	GSocketConnection *connection,
	GObject           *source,
	gpointer           data
){
	HopCtl *ctl;

	(void)service;
	(void)source;
	ctl = g_new0(HopCtl, 1);
	ctl->app = (HopApp *)data;
	ctl->conn = g_object_ref(connection);
	ctl->in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	ctl->out = g_io_stream_get_output_stream(G_IO_STREAM(connection));
	ctl_read_next(ctl);
	return TRUE;
}

/**
 * hop_control_start:
 * @app: the process
 * @error: return location for an error
 *
 * Listens on $XDG_RUNTIME_DIR/gowl-hop/ID.sock.  A socket left there by
 * an instance that died is replaced; one that answers is not.
 *
 * Returns: TRUE when listening.
 */
gboolean
hop_control_start(
	HopApp  *app,
	GError **error
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *name = NULL;
	g_autoptr(GSocketAddress) addr = NULL;

	dir = hop_control_dir();
	if (g_mkdir_with_parents(dir, 0700) != 0) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_FAILED, "cannot create %s: %s",
		            dir, g_strerror(errno));
		return FALSE;
	}
	chmod(dir, 0700);
	name = g_strdup_printf("%s.sock", app->id);
	app->control_path = g_build_filename(dir, name, NULL);

	if (g_file_test(app->control_path, G_FILE_TEST_EXISTS)) {
		g_autoptr(GError) probe = NULL;
		JsonNode *r;

		r = hop_control_call(app->control_path, "rpc.ping", NULL, 500, &probe);
		if (r != NULL) {
			json_node_unref(r);
			g_set_error(error, HOP_ERROR, HOP_ERROR_REFUSED,
			            "an instance named %s is already running", app->id);
			g_clear_pointer(&app->control_path, g_free);
			return FALSE;
		}
		unlink(app->control_path);
	}

	app->control = g_socket_service_new();
	addr = g_unix_socket_address_new(app->control_path);
	if (!g_socket_listener_add_address(G_SOCKET_LISTENER(app->control), addr,
	                                   G_SOCKET_TYPE_STREAM,
	                                   G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
	                                   error)) {
		g_clear_object(&app->control);
		return FALSE;
	}
	chmod(app->control_path, 0600);
	g_signal_connect(app->control, "incoming", G_CALLBACK(on_incoming), app);
	g_socket_service_start(app->control);
	return TRUE;
}

/**
 * hop_control_stop:
 * @app: the process
 */
void
hop_control_stop(
	HopApp *app
){
	if (app->control != NULL) {
		g_socket_service_stop(app->control);
		g_socket_listener_close(G_SOCKET_LISTENER(app->control));
		g_clear_object(&app->control);
	}
	if (app->control_path != NULL)
		unlink(app->control_path);
}

/**
 * hop_control_call:
 * @socket_path: an instance's control socket
 * @method: the method
 * @params: (nullable): its parameters
 * @timeout_ms: how long to wait for the answer
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the result, or NULL with @error
 *   set from the response's error.
 */
JsonNode *
hop_control_call(
	const gchar *socket_path,
	const gchar *method,
	JsonObject  *params,
	gint         timeout_ms,
	GError     **error
){
	g_autoptr(GSocketClient) client = NULL;
	g_autoptr(GSocketAddress) addr = NULL;
	g_autoptr(GSocketConnection) conn = NULL;
	g_autoptr(GDataInputStream) in = NULL;
	g_autoptr(JsonBuilder) b = NULL;
	g_autoptr(JsonGenerator) gen = NULL;
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *reply = NULL;
	JsonNode *root;
	JsonObject *o;
	gsize len;

	client = g_socket_client_new();
	g_socket_client_set_timeout(client, (guint)MAX(1, (timeout_ms + 999) / 1000));
	addr = g_unix_socket_address_new(socket_path);
	conn = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr), NULL,
	                               error);
	if (conn == NULL)
		return NULL;

	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "jsonrpc");
	json_builder_add_string_value(b, "2.0");
	json_builder_set_member_name(b, "id");
	json_builder_add_int_value(b, 1);
	json_builder_set_member_name(b, "method");
	json_builder_add_string_value(b, method);
	if (params != NULL) {
		JsonNode *pn;

		pn = json_node_new(JSON_NODE_OBJECT);
		json_node_set_object(pn, params);
		json_builder_set_member_name(b, "params");
		json_builder_add_value(b, pn);
	}
	json_builder_end_object(b);
	gen = json_generator_new();
	root = json_builder_get_root(b);
	json_generator_set_root(gen, root);
	json_node_unref(root);
	text = json_generator_to_data(gen, NULL);
	line = g_strconcat(text, "\n", NULL);
	if (!g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(conn)),
	                               line, strlen(line), NULL, NULL, error))
		return NULL;

	in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(conn)));
	reply = g_data_input_stream_read_line(in, &len, NULL, error);
	if (reply == NULL) {
		if (error != NULL && *error == NULL)
			g_set_error(error, HOP_ERROR, HOP_ERROR_FAILED, "no answer");
		return NULL;
	}

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, reply, (gssize)len, error))
		return NULL;
	root = json_parser_get_root(parser);
	if (!JSON_NODE_HOLDS_OBJECT(root)) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_FAILED, "bad answer");
		return NULL;
	}
	o = json_node_get_object(root);
	if (json_object_has_member(o, "error")) {
		JsonObject *e;
		gint64 code;

		e = json_object_get_object_member(o, "error");
		code = json_object_get_int_member_with_default(e, "code", RPC_FAILED);
		g_set_error(error, HOP_ERROR,
		            code == RPC_REFUSED ? HOP_ERROR_REFUSED : HOP_ERROR_FAILED,
		            "%s", json_object_get_string_member_with_default(
		                      e, "message", "failed"));
		return NULL;
	}
	if (!json_object_has_member(o, "result")) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_FAILED, "no result");
		return NULL;
	}
	return json_node_copy(json_object_get_member(o, "result"));
}
