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
 * test-file-transfer.c - Handing files to the document portal.
 *
 * A sticker copied as a bare path reached every Flatpak application as
 * an empty attachment, because the path is outside the sandbox.  The
 * fix registers the file with the document portal's FileTransfer and
 * offers the key.  These tests run a private bus (GTestDBus) with a
 * fake portal on it, which records what it was asked: the options (a
 * transfer that stopped after the first paste would break the second),
 * the descriptors (they must be the files named), and which keys were
 * stopped (the oldest beyond GOWL_FILE_TRANSFER_KEEP, then all of them).
 *
 * gowl_file_transfer_start() blocks, as it does on the stickers worker
 * thread, so each call runs in a thread while this one serves the fake
 * portal.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <limits.h>
#include <string.h>
#include <unistd.h>

#include "gowl.h"

#define FAKE_NAME  "org.freedesktop.portal.Documents"
#define FAKE_PATH  "/org/freedesktop/portal/documents"
#define FAKE_IFACE "org.freedesktop.portal.FileTransfer"

static const gchar fake_xml[] =
	"<node>"
	" <interface name='" FAKE_IFACE "'>"
	"  <method name='StartTransfer'>"
	"   <arg type='a{sv}' name='options' direction='in'/>"
	"   <arg type='s' name='key' direction='out'/>"
	"  </method>"
	"  <method name='AddFiles'>"
	"   <arg type='s' name='key' direction='in'/>"
	"   <arg type='ah' name='fds' direction='in'/>"
	"   <arg type='a{sv}' name='options' direction='in'/>"
	"  </method>"
	"  <method name='StopTransfer'>"
	"   <arg type='s' name='key' direction='in'/>"
	"  </method>"
	" </interface>"
	"</node>";

/* What the fake portal was asked. */
typedef struct {
	guint      started;
	gboolean   last_writable;
	gboolean   last_autostop;
	GPtrArray *added_paths;   /* every file AddFiles received, resolved */
	GPtrArray *stopped;       /* every key StopTransfer received */
} FakePortal;

static FakePortal fake;

/*
 * fake_method:
 *
 * The three methods, recording each call.  AddFiles resolves every
 * descriptor through /proc, which is how we know the portal got the
 * file itself and not merely its name.
 */
static void
fake_method(
	GDBusConnection       *conn,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *iface,
	const gchar           *method,
	GVariant              *params,
	GDBusMethodInvocation *inv,
	gpointer               data
){
	if (g_strcmp0(method, "StartTransfer") == 0) {
		g_autoptr(GVariant) opts = NULL;
		g_autofree gchar *key = NULL;

		g_variant_get(params, "(@a{sv})", &opts);
		fake.last_writable = TRUE;
		fake.last_autostop = TRUE;
		g_variant_lookup(opts, "writable", "b", &fake.last_writable);
		g_variant_lookup(opts, "autostop", "b", &fake.last_autostop);
		fake.started++;
		key = g_strdup_printf("key-%u", fake.started);
		g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", key));
		return;
	}
	if (g_strcmp0(method, "AddFiles") == 0) {
		GDBusMessage *msg;
		GUnixFDList *list;
		g_autoptr(GVariantIter) it = NULL;
		const gchar *key;
		gint32 idx;

		msg = g_dbus_method_invocation_get_message(inv);
		list = g_dbus_message_get_unix_fd_list(msg);
		g_variant_get(params, "(&sah@a{sv})", &key, &it, NULL);
		while (g_variant_iter_next(it, "h", &idx)) {
			gint fd;
			gchar link[64];
			gchar target[PATH_MAX];
			gssize n;

			g_assert_nonnull(list);
			fd = g_unix_fd_list_get(list, idx, NULL);
			g_assert_cmpint(fd, >=, 0);
			g_snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
			n = readlink(link, target, sizeof(target) - 1);
			close(fd);
			g_assert_cmpint(n, >, 0);
			target[n] = '\0';
			g_ptr_array_add(fake.added_paths, g_strdup(target));
		}
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}
	if (g_strcmp0(method, "StopTransfer") == 0) {
		const gchar *key;

		g_variant_get(params, "(&s)", &key);
		g_ptr_array_add(fake.stopped, g_strdup(key));
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}
	g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
	                                      G_DBUS_ERROR_UNKNOWN_METHOD, "%s", method);
}

static const GDBusInterfaceVTable fake_vtable = { fake_method, NULL, NULL, { 0 } };

/* A call to gowl_file_transfer_start(), run on a thread. */
typedef struct {
	const gchar * const *paths;
	gchar               *key;
	GError              *error;
	gboolean             done;
} StartCall;

static gpointer
start_thread(gpointer data)
{
	StartCall *c = data;

	c->key = gowl_file_transfer_start(c->paths, &c->error);
	g_atomic_int_set(&c->done, TRUE);
	g_main_context_wakeup(NULL);
	return NULL;
}

/*
 * start:
 *
 * Calls gowl_file_transfer_start() on a thread while this thread serves
 * the fake portal, the way the stickers worker calls it.
 */
static gchar *
start(
	const gchar * const  *paths,
	GError              **error
){
	StartCall c;
	GThread *t;

	memset(&c, 0, sizeof(c));
	c.paths = paths;
	t = g_thread_new("ft-start", start_thread, &c);
	while (!g_atomic_int_get(&c.done))
		g_main_context_iteration(NULL, TRUE);
	g_thread_join(t);
	if (c.error != NULL)
		g_propagate_error(error, c.error);
	return c.key;
}

/* Serves the bus until @n keys were stopped (they need no reply). */
static void
wait_stopped(guint n)
{
	gint64 end;

	end = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
	while (fake.stopped->len < n && g_get_monotonic_time() < end)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpuint(fake.stopped->len, ==, n);
}

static gchar *
make_file(const gchar *name)
{
	gchar *dir;
	gchar *path;

	dir = g_dir_make_tmp("gowl-ft-XXXXXX", NULL);
	g_assert_nonnull(dir);
	path = g_build_filename(dir, name, NULL);
	g_assert_true(g_file_set_contents(path, "RIFF....WEBP", -1, NULL));
	g_free(dir);
	return path;
}

/*
 * test_no_bus:
 *
 * No session bus to reach: an error, quickly, and never an autolaunched
 * one.  The caller then offers the path as before.
 */
static void
test_no_bus(void)
{
	g_autofree gchar *saved_addr = g_strdup(g_getenv("DBUS_SESSION_BUS_ADDRESS"));
	g_autofree gchar *saved_rt = g_strdup(g_getenv("XDG_RUNTIME_DIR"));
	g_autofree gchar *empty = g_dir_make_tmp("gowl-ft-rt-XXXXXX", NULL);
	g_autofree gchar *file = make_file("a.webp");
	g_autoptr(GError) err = NULL;
	gchar *key;
	const gchar *paths[2];

	paths[0] = file;
	paths[1] = NULL;
	/* Empty, not unset: unsetenv() is not thread-safe. */
	g_setenv("DBUS_SESSION_BUS_ADDRESS", "", TRUE);
	g_setenv("XDG_RUNTIME_DIR", empty, TRUE);
	key = start(paths, &err);
	g_assert_null(key);
	g_assert_error(err, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_setenv("DBUS_SESSION_BUS_ADDRESS", saved_addr, TRUE);
	if (saved_rt != NULL)
		g_setenv("XDG_RUNTIME_DIR", saved_rt, TRUE);
	g_assert_cmpuint(fake.started, ==, 0);
}

/* gowl_file_transfer_stop_all(), on a thread, so a hang shows. */
static gpointer
stop_all_thread(gpointer data)
{
	gowl_file_transfer_stop_all();
	g_atomic_int_set((gint *)data, TRUE);
	return NULL;
}

/*
 * test_stalled_bus:
 *
 * A bus that accepts the connection and never answers it (a stalled
 * dbus-broker): the connect gives up after its deadline, and
 * gowl_file_transfer_stop_all() -- called on the compositor thread when
 * the stickers module stops -- does not wait on it meanwhile.  The
 * connect used to run with no deadline while holding the lock
 * stop_all() takes, which froze the session behind a wedged bus.
 */
static void
test_stalled_bus(void)
{
	g_autofree gchar *saved_addr = g_strdup(g_getenv("DBUS_SESSION_BUS_ADDRESS"));
	g_autofree gchar *dir = g_dir_make_tmp("gowl-ft-stall-XXXXXX", NULL);
	g_autofree gchar *sock_path = g_build_filename(dir, "bus", NULL);
	g_autofree gchar *addr = g_strdup_printf("unix:path=%s", sock_path);
	g_autofree gchar *file = make_file("c.webp");
	g_autoptr(GSocketAddress) sa = NULL;
	g_autoptr(GSocket) listener = NULL;
	g_autoptr(GError) err = NULL;
	StartCall c;
	GThread *t;
	GThread *stopper;
	gint stopped = FALSE;
	gint64 t0;
	gint64 end;
	const gchar *paths[2];

	/* Listening, never accepting: connect() succeeds on the backlog
	   and the authentication waits for an answer that never comes */
	listener = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
	                        G_SOCKET_PROTOCOL_DEFAULT, &err);
	g_assert_no_error(err);
	sa = g_unix_socket_address_new(sock_path);
	g_assert_true(g_socket_bind(listener, sa, TRUE, &err));
	g_assert_true(g_socket_listen(listener, &err));

	paths[0] = file;
	paths[1] = NULL;
	g_setenv("DBUS_SESSION_BUS_ADDRESS", addr, TRUE);
	memset(&c, 0, sizeof(c));
	c.paths = paths;
	t0 = g_get_monotonic_time();
	t = g_thread_new("ft-stall", start_thread, &c);
	g_usleep(300 * 1000);      /* well into the connect */

	stopper = g_thread_new("ft-stop", stop_all_thread, &stopped);
	end = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
	while (!g_atomic_int_get(&stopped) && g_get_monotonic_time() < end)
		g_usleep(10 * 1000);
	g_assert_true(g_atomic_int_get(&stopped));
	g_thread_join(stopper);

	/* The connect itself gives up, with an error, not never */
	end = t0 + 10 * G_TIME_SPAN_SECOND;
	while (!g_atomic_int_get(&c.done) && g_get_monotonic_time() < end)
		g_usleep(10 * 1000);
	g_assert_true(g_atomic_int_get(&c.done));
	g_thread_join(t);
	g_assert_null(c.key);
	g_assert_nonnull(c.error);
	g_clear_error(&c.error);

	g_setenv("DBUS_SESSION_BUS_ADDRESS", saved_addr, TRUE);
	g_socket_close(listener, NULL);
	g_unlink(sock_path);
	g_rmdir(dir);
	g_assert_cmpuint(fake.started, ==, 0);
}

/*
 * test_start:
 *
 * A key comes back; the transfer is read-only and outlives its first
 * reader (a clipboard is pasted again); the portal got the file itself.
 */
static void
test_start(void)
{
	g_autofree gchar *file = make_file("sticker 14.webp");
	g_autoptr(GError) err = NULL;
	g_autofree gchar *key = NULL;
	const gchar *paths[2];

	paths[0] = file;
	paths[1] = NULL;
	key = start(paths, &err);
	g_assert_no_error(err);
	g_assert_cmpstr(key, ==, "key-1");
	g_assert_false(fake.last_writable);
	g_assert_false(fake.last_autostop);
	g_assert_cmpuint(fake.added_paths->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(fake.added_paths, 0), ==, file);
}

/*
 * test_missing_file:
 *
 * A file that is not there is our error, before the portal is asked
 * anything -- no half-made transfer left behind.
 */
static void
test_missing_file(void)
{
	g_autoptr(GError) err = NULL;
	gchar *key;
	guint before;
	const gchar *paths[2];

	paths[0] = "/nonexistent/gowl/sticker.webp";
	paths[1] = NULL;
	before = fake.started;
	key = start(paths, &err);
	g_assert_null(key);
	g_assert_error(err, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_assert_cmpuint(fake.started, ==, before);
}

/*
 * test_keep_and_stop_all:
 *
 * The last GOWL_FILE_TRANSFER_KEEP transfers stay live: one more stops
 * the oldest, and gowl_file_transfer_stop_all() stops the rest.
 */
static void
test_keep_and_stop_all(void)
{
	g_autofree gchar *file = make_file("b.png");
	const gchar *paths[2];
	guint i;

	paths[0] = file;
	paths[1] = NULL;
	/* key-1 is live from test_start; reach KEEP, then one past it. */
	for (i = 1; i <= GOWL_FILE_TRANSFER_KEEP; i++) {
		g_autoptr(GError) err = NULL;
		g_autofree gchar *key = start(paths, &err);

		g_assert_no_error(err);
		g_assert_nonnull(key);
	}
	wait_stopped(1);
	g_assert_cmpstr(g_ptr_array_index(fake.stopped, 0), ==, "key-1");

	gowl_file_transfer_stop_all();
	wait_stopped(1 + GOWL_FILE_TRANSFER_KEEP);
	g_assert_cmpstr(g_ptr_array_index(fake.stopped, 1), ==, "key-2");
}

/*
 * test_reconnect_frees_the_dead_connection:
 *
 * The bus connection drops; the next transfer makes a new one, and the
 * old one is let go.  GDBus queued its "closed" emission, holding a
 * reference, on the private context it was built under -- a context
 * nothing turned again -- so every dropped connection stayed alive.
 */
static void
test_reconnect_frees_the_dead_connection(void)
{
	g_autofree gchar *file = make_file("d.webp");
	g_autoptr(GError) err = NULL;
	g_autofree gchar *key1 = NULL;
	g_autofree gchar *key2 = NULL;
	GDBusConnection *old;
	gpointer weak = NULL;
	const gchar *paths[2];

	paths[0] = file;
	paths[1] = NULL;
	key1 = start(paths, &err);
	g_assert_no_error(err);
	old = gowl_file_transfer_peek_connection();
	g_assert_nonnull(old);
	weak = old;
	g_object_add_weak_pointer(G_OBJECT(old), &weak);

	g_assert_true(g_dbus_connection_close_sync(old, NULL, &err));
	g_assert_no_error(err);
	g_assert_true(g_dbus_connection_is_closed(old));

	key2 = start(paths, &err);
	g_assert_no_error(err);
	g_assert_nonnull(key2);
	/* Freed -- which is also why its address may come back as the new
	 * connection's, so that is not compared. */
	g_assert_null(weak);
	g_assert_nonnull(gowl_file_transfer_peek_connection());
	g_assert_false(g_dbus_connection_is_closed(
		gowl_file_transfer_peek_connection()));
}

gint
main(
	gint   argc,
	gchar *argv[]
){
	g_autoptr(GTestDBus) bus = NULL;
	g_autoptr(GDBusConnection) conn = NULL;
	g_autoptr(GDBusNodeInfo) node = NULL;
	GError *err = NULL;
	gint rc;

	g_test_init(&argc, &argv, NULL);
	fake.added_paths = g_ptr_array_new_with_free_func(g_free);
	fake.stopped = g_ptr_array_new_with_free_func(g_free);

	/* The private bus, and the fake portal on it under the real name. */
	bus = g_test_dbus_new(G_TEST_DBUS_NONE);
	g_test_dbus_up(bus);
	conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
	g_assert_no_error(err);
	node = g_dbus_node_info_new_for_xml(fake_xml, &err);
	g_assert_no_error(err);
	g_dbus_connection_register_object(conn, FAKE_PATH, node->interfaces[0],
	                                  &fake_vtable, NULL, NULL, &err);
	g_assert_no_error(err);
	g_bus_own_name_on_connection(conn, FAKE_NAME, G_BUS_NAME_OWNER_FLAGS_NONE,
	                             NULL, NULL, NULL, NULL);
	/* Owned once the bus has answered: serve it until then. */
	{
		gint64 end = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
		g_autoptr(GVariant) owner = NULL;

		while (owner == NULL && g_get_monotonic_time() < end) {
			g_main_context_iteration(NULL, FALSE);
			owner = g_dbus_connection_call_sync(conn, "org.freedesktop.DBus",
				"/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner",
				g_variant_new("(s)", FAKE_NAME), G_VARIANT_TYPE("(s)"),
				G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
		}
		g_assert_nonnull(owner);
	}

	g_test_add_func("/file-transfer/no-bus", test_no_bus);
	g_test_add_func("/file-transfer/stalled-bus", test_stalled_bus);
	g_test_add_func("/file-transfer/start", test_start);
	g_test_add_func("/file-transfer/missing-file", test_missing_file);
	g_test_add_func("/file-transfer/keep-and-stop-all", test_keep_and_stop_all);
	g_test_add_func("/file-transfer/reconnect-frees-the-dead-connection",
	                test_reconnect_frees_the_dead_connection);
	rc = g_test_run();

	gowl_file_transfer_stop_all();
	g_clear_object(&conn);
	g_test_dbus_down(bus);
	g_ptr_array_unref(fake.added_paths);
	g_ptr_array_unref(fake.stopped);
	return rc;
}
