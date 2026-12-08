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
 * gowl-file-transfer.c - The document portal's FileTransfer, as a sender.
 *
 * org.freedesktop.portal.Documents, /org/freedesktop/portal/documents,
 * interface org.freedesktop.portal.FileTransfer:
 *
 *   StartTransfer (a{sv} options) -> s key
 *   AddFiles      (s key, ah fds, a{sv} options)
 *   StopTransfer  (s key)
 *
 * The files go over as O_PATH descriptors, so the portal sees exactly
 * the file we opened and nothing is read here.  A transfer is not
 * `autostop': a clipboard is pasted more than once.  Instead the last
 * GOWL_FILE_TRANSFER_KEEP keys stay live and the oldest is stopped when
 * another starts; the portal also drops every transfer of a sender
 * whose connection goes away.
 */

/* O_PATH */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "gowl-file-transfer.h"

#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <string.h>
#include <unistd.h>

#define FT_BUS_NAME   "org.freedesktop.portal.Documents"
#define FT_PATH       "/org/freedesktop/portal/documents"
#define FT_INTERFACE  "org.freedesktop.portal.FileTransfer"
#define FT_TIMEOUT_MS (3000)

/* The connection and the live keys, shared by every worker thread. */
static GMutex           ft_lock;
static GDBusConnection *ft_connection;
static GQueue           ft_keys = G_QUEUE_INIT;

/*
 * ft_bus_address:
 *
 * The session bus's address, or %NULL when there is none to reach.
 * Never "autolaunch:": with no session bus GDBus would start one
 * (dbus-launch, an X server lookup) from inside the compositor.
 */
static gchar *
ft_bus_address(void)
{
	const gchar *env;
	const gchar *runtime;
	g_autofree gchar *socket_path = NULL;

	env = g_getenv("DBUS_SESSION_BUS_ADDRESS");
	if (env != NULL && *env != '\0')
		return g_strdup(env);
	runtime = g_getenv("XDG_RUNTIME_DIR");
	if (runtime == NULL || *runtime == '\0')
		return NULL;
	socket_path = g_build_filename(runtime, "bus", NULL);
	if (!g_file_test(socket_path, G_FILE_TEST_EXISTS))
		return NULL;
	return g_strdup_printf("unix:path=%s", socket_path);
}

/*
 * ft_connection_get:
 *
 * A reference to our private connection, made on first use and again
 * after it closed.  Private, not g_bus_get(): the shared one exits the
 * process when the bus goes away, and the whole desktop with it.
 * Called with ft_lock held.
 */
static GDBusConnection *
ft_connection_get(GError **error)
{
	g_autofree gchar *address = NULL;
	GDBusConnection *conn;

	if (ft_connection != NULL && !g_dbus_connection_is_closed(ft_connection))
		return g_object_ref(ft_connection);
	g_clear_object(&ft_connection);
	/* The keys belonged to the old connection; the portal dropped them. */
	g_queue_clear_full(&ft_keys, g_free);

	address = ft_bus_address();
	if (address == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                    "no session bus");
		return NULL;
	}
	conn = g_dbus_connection_new_for_address_sync(address,
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
		NULL, NULL, error);
	if (conn == NULL)
		return NULL;
	g_dbus_connection_set_exit_on_close(conn, FALSE);
	ft_connection = conn;
	return g_object_ref(conn);
}

/*
 * ft_stop:
 *
 * Ask the portal to stop @key.  No reply is asked for, so nothing waits
 * and no source is attached to any main context.
 */
static void
ft_stop(
	GDBusConnection *conn,
	const gchar     *key
){
	g_dbus_connection_call(conn, FT_BUS_NAME, FT_PATH, FT_INTERFACE,
	                       "StopTransfer", g_variant_new("(s)", key),
	                       NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

/**
 * gowl_file_transfer_start:
 * @paths: (array zero-terminated=1): absolute paths of the files
 * @error: (nullable): return location for a #GError
 *
 * Registers @paths with the document portal for a transfer and returns
 * its key, to offer under %GOWL_FILE_TRANSFER_MIME (with the NUL, as
 * GTK does).  Blocks on D-Bus for up to a few seconds: call it from a
 * worker thread, never the compositor's.  Fails without a session bus
 * or a document portal; the caller then offers the paths some other
 * way.
 *
 * Returns: (transfer full) (nullable): the key, or %NULL with @error set
 */
gchar *
gowl_file_transfer_start(
	const gchar * const  *paths,
	GError              **error
){
	g_autoptr(GDBusConnection) conn = NULL;
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GVariant) added = NULL;
	g_autoptr(GUnixFDList) fds = NULL;
	GVariantBuilder options;
	GVariantBuilder handles;
	gchar *key;
	guint i;

	g_return_val_if_fail(paths != NULL && paths[0] != NULL, NULL);

	g_mutex_lock(&ft_lock);
	conn = ft_connection_get(error);
	g_mutex_unlock(&ft_lock);
	if (conn == NULL)
		return NULL;

	/* Open every file first: a missing one is our error, and the portal
	   should never see a transfer it cannot finish. */
	fds = g_unix_fd_list_new();
	g_variant_builder_init(&handles, G_VARIANT_TYPE("ah"));
	for (i = 0; paths[i] != NULL; i++) {
		gint fd;
		gint idx;

		fd = open(paths[i], O_PATH | O_CLOEXEC);
		if (fd < 0) {
			gint saved = errno;

			g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
			            "%s: %s", paths[i], g_strerror(saved));
			g_variant_builder_clear(&handles);
			return NULL;
		}
		idx = g_unix_fd_list_append(fds, fd, error);
		close(fd);
		if (idx < 0) {
			g_variant_builder_clear(&handles);
			return NULL;
		}
		g_variant_builder_add(&handles, "h", idx);
	}

	/* Read-only, and not stopped after the first reader. */
	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&options, "{sv}", "writable", g_variant_new_boolean(FALSE));
	g_variant_builder_add(&options, "{sv}", "autostop", g_variant_new_boolean(FALSE));
	reply = g_dbus_connection_call_sync(conn, FT_BUS_NAME, FT_PATH, FT_INTERFACE,
		"StartTransfer", g_variant_new("(a{sv})", &options),
		G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, FT_TIMEOUT_MS,
		NULL, error);
	if (reply == NULL) {
		g_variant_builder_clear(&handles);
		return NULL;
	}
	g_variant_get(reply, "(s)", &key);

	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	added = g_dbus_connection_call_with_unix_fd_list_sync(conn,
		FT_BUS_NAME, FT_PATH, FT_INTERFACE, "AddFiles",
		g_variant_new("(sah@a{sv})", key, &handles,
		              g_variant_builder_end(&options)),
		NULL, G_DBUS_CALL_FLAGS_NONE, FT_TIMEOUT_MS, fds, NULL, NULL, error);
	if (added == NULL) {
		ft_stop(conn, key);
		g_free(key);
		return NULL;
	}

	/* Live now: remember it, and let the oldest go. */
	g_mutex_lock(&ft_lock);
	if (conn == ft_connection) {
		g_queue_push_tail(&ft_keys, g_strdup(key));
		while (g_queue_get_length(&ft_keys) > GOWL_FILE_TRANSFER_KEEP) {
			g_autofree gchar *old = g_queue_pop_head(&ft_keys);

			ft_stop(conn, old);
		}
	}
	g_mutex_unlock(&ft_lock);
	return key;
}

/**
 * gowl_file_transfer_stop_all:
 *
 * Stops every transfer gowl_file_transfer_start() made that is still
 * live -- a module that put files on the clipboard is going away.
 * Never blocks.
 */
void
gowl_file_transfer_stop_all(void)
{
	gchar *key;

	g_mutex_lock(&ft_lock);
	while ((key = g_queue_pop_head(&ft_keys)) != NULL) {
		if (ft_connection != NULL && !g_dbus_connection_is_closed(ft_connection))
			ft_stop(ft_connection, key);
		g_free(key);
	}
	g_mutex_unlock(&ft_lock);
}
