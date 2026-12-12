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
 * gowl-msg never waits forever.
 *
 * Its text mode sent the line and read one reply with no bound.  The
 * server answers every line but a blank one and a JSON-RPC
 * notification, so `gowl-msg ""', `gowl-msg "$UNSET_VAR"' and
 * `gowl-msg '{"method":"gowl.reload"}'' blocked the calling script for
 * good -- and so did any compositor that stopped answering.  Here the
 * real binary talks to a socket that reads everything and answers
 * nothing: a blank line is a usage error that connects nowhere, a
 * notification returns once sent, and anything else gives up after
 * --timeout with "nothing answered".
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

/* A server that accepts and reads, and never writes a byte back. */
typedef struct {
	gchar          *dir;
	gchar          *sock;
	GSocketService *service;
	GMainContext   *ctx;
	GThread        *thread;
	gboolean        stop;
	GPtrArray      *held;
	guint           lines;
	GMutex          lock;
} Mute;

static void
on_read(GObject *src, GAsyncResult *res, gpointer data)
{
	Mute *m = (Mute *)data;
	GDataInputStream *in = G_DATA_INPUT_STREAM(src);
	g_autofree gchar *line = g_data_input_stream_read_line_finish_utf8(
		in, res, NULL, NULL);

	if (line == NULL)
		return;
	g_mutex_lock(&m->lock);
	m->lines++;
	g_mutex_unlock(&m->lock);
	g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL,
	                                    on_read, m);
}

static gboolean
on_incoming(GSocketService *service, GSocketConnection *conn,
            GObject *source, gpointer data)
{
	Mute *m = (Mute *)data;
	GDataInputStream *in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(conn)));

	(void)service; (void)source;
	/* Kept open: a closed connection is an answer of its own. */
	g_ptr_array_add(m->held, g_object_ref(conn));
	g_ptr_array_add(m->held, in);
	g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL,
	                                    on_read, m);
	return TRUE;
}

static gpointer
mute_thread(gpointer data)
{
	Mute *m = (Mute *)data;

	g_main_context_push_thread_default(m->ctx);
	m->service = g_socket_service_new();
	{
		g_autoptr(GSocketAddress) addr = g_unix_socket_address_new(m->sock);
		GError *error = NULL;

		g_assert_true(g_socket_listener_add_address(
			G_SOCKET_LISTENER(m->service), addr, G_SOCKET_TYPE_STREAM,
			G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL, &error));
		g_assert_no_error(error);
	}
	g_signal_connect(m->service, "incoming", G_CALLBACK(on_incoming), m);
	g_socket_service_start(m->service);
	while (!g_atomic_int_get(&m->stop))
		g_main_context_iteration(m->ctx, TRUE);
	g_socket_service_stop(m->service);
	g_ptr_array_set_size(m->held, 0);
	g_clear_object(&m->service);
	g_main_context_pop_thread_default(m->ctx);
	return NULL;
}

static void
mute_up(Mute *m)
{
	memset(m, 0, sizeof *m);
	m->dir = g_dir_make_tmp("gowl-msg-XXXXXX", NULL);
	g_assert_nonnull(m->dir);
	m->sock = g_build_filename(m->dir, "gowl.sock", NULL);
	m->ctx = g_main_context_new();
	m->held = g_ptr_array_new_with_free_func(g_object_unref);
	g_mutex_init(&m->lock);
	m->thread = g_thread_new("mute", mute_thread, m);
	while (!g_file_test(m->sock, G_FILE_TEST_EXISTS))
		g_usleep(1000);
}

static void
mute_down(Mute *m)
{
	g_atomic_int_set(&m->stop, TRUE);
	g_main_context_wakeup(m->ctx);
	g_thread_join(m->thread);
	g_main_context_unref(m->ctx);
	g_ptr_array_unref(m->held);
	g_mutex_clear(&m->lock);
	g_unlink(m->sock);
	g_rmdir(m->dir);
	g_free(m->sock);
	g_free(m->dir);
}

static guint
mute_lines(Mute *m)
{
	guint n;

	g_mutex_lock(&m->lock);
	n = m->lines;
	g_mutex_unlock(&m->lock);
	return n;
}

/* Runs gowl-msg with @args against @m; its exit status and run time.
 * A run still going after WATCHDOG_SECS is killed (by its own pid) and
 * reported as -2: a hang must fail the test, not stall the suite. */
#define WATCHDOG_SECS (15)

static gint
run_msg(Mute *m, const gchar * const *args, gdouble *secs)
{
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	GError *error = NULL;
	GPid pid = 0;
	gint status = 0;
	gint64 t0;
	guint i;

	g_ptr_array_add(argv, (gpointer)GOWL_TEST_GOWL_MSG);
	g_ptr_array_add(argv, (gpointer)"--socket");
	g_ptr_array_add(argv, m->sock);
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);
	t0 = g_get_monotonic_time();
	g_assert_true(g_spawn_async(NULL, (gchar **)argv->pdata, NULL,
	                            G_SPAWN_DO_NOT_REAP_CHILD
	                            | G_SPAWN_STDOUT_TO_DEV_NULL
	                            | G_SPAWN_STDERR_TO_DEV_NULL,
	                            NULL, NULL, &pid, &error));
	g_assert_no_error(error);
	for (;;) {
		pid_t r = waitpid(pid, &status, WNOHANG);

		if (r == pid)
			break;
		if (g_get_monotonic_time() - t0
		    > (gint64)WATCHDOG_SECS * G_USEC_PER_SEC) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			g_spawn_close_pid(pid);
			*secs = WATCHDOG_SECS;
			return -2;
		}
		g_usleep(10 * 1000);
	}
	g_spawn_close_pid(pid);
	*secs = (gdouble)(g_get_monotonic_time() - t0) / G_USEC_PER_SEC;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void
test_never_waits_forever(void)
{
	static const gchar *const blank[] = { "", NULL };
	static const gchar *const spaces[] = { "   ", NULL };
	static const gchar *const two[] = { "ping\nping", NULL };
	static const gchar *const note[] = {
		"{\"jsonrpc\":\"2.0\",\"method\":\"gowl.reload\"}", NULL };
	static const gchar *const notes[] = {
		"[{\"method\":\"rpc.ping\"},{\"method\":\"x\"}]", NULL };
	static const gchar *const ping[] = { "--timeout", "1", "ping", NULL };
	Mute m;
	gdouble secs;

	if (!g_file_test(GOWL_TEST_GOWL_MSG, G_FILE_TEST_IS_EXECUTABLE)) {
		g_test_skip("gowl-msg is not built");
		return;
	}
	mute_up(&m);

	/* Usage errors, sent nowhere.  Each is the old bug's exact
	 * shape: it waited for a reply that never comes (the watchdog
	 * turns that into -2). */
	g_assert_cmpint(run_msg(&m, blank, &secs), ==, 2);
	g_assert_cmpint(run_msg(&m, spaces, &secs), ==, 2);
	g_assert_cmpint(run_msg(&m, two, &secs), ==, 2);
	g_assert_cmpuint(mute_lines(&m), ==, 0);

	/* Notifications: sent, and nothing waited for. */
	g_assert_cmpint(run_msg(&m, note, &secs), ==, 0);
	g_assert_cmpint(run_msg(&m, notes, &secs), ==, 0);

	/* A request nobody answers: "nothing answered", after the
	 * timeout and not long after it. */
	g_assert_cmpint(run_msg(&m, ping, &secs), ==, 3);
	g_assert_cmpfloat(secs, >=, 0.9);
	g_assert_cmpfloat(secs, <, 10.0);

	mute_down(&m);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/gowl-msg/never-waits-forever",
	                test_never_waits_forever);
	return g_test_run();
}
