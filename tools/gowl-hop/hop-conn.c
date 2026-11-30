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
 * hop-conn.c - connections to upstream compositors.
 *
 * One HopConn per application connection per compositor.  The current
 * one is watched from the GLib main loop; one being built by a
 * migration is driven synchronously with deadlines (hop_conn_wait), so
 * that nothing the application sends is processed while its objects
 * are being rebuilt -- the record cannot change under the rebuild --
 * and a compositor that stops answering costs a timeout, not a hang.
 */

#include "hop.h"

#include <wayland-client-protocol.h>
#include <wayland-server-protocol.h>
#include "linux-dmabuf-v1-client-protocol.h"
#include <errno.h>
#include <poll.h>
#include <string.h>

/*
 * HopSync:
 *
 * An application's wl_display.sync, answered when the upstream answers
 * one sent after everything the application asked before it: that is
 * what makes a round trip through gowl-hop mean what it means directly.
 */
typedef struct {
	guint32             magic;
	struct wl_resource *callback;
	struct wl_callback *proxy;
	HopConn            *conn;
} HopSync;

static void
up_global(
	void               *data,
	struct wl_registry *registry,
	uint32_t            name,
	const char         *interface,
	uint32_t            version
){
	HopConn *conn;
	HopUpGlobal *g;

	(void)registry;
	conn = (HopConn *)data;
	g = g_new0(HopUpGlobal, 1);
	g->name = name;
	g->interface = g_strdup(interface);
	g->version = version;
	g_ptr_array_add(conn->globals, g);
	if (!conn->building && conn->client->conn == conn)
		hop_conn_global_added(conn, g);
}

static void
up_global_remove(
	void               *data,
	struct wl_registry *registry,
	uint32_t            name
){
	HopConn *conn;
	guint i;

	(void)registry;
	conn = (HopConn *)data;
	for (i = 0; i < conn->globals->len; i++) {
		HopUpGlobal *g;

		g = (HopUpGlobal *)g_ptr_array_index(conn->globals, i);
		if (g->name != name || g->removed)
			continue;
		g->removed = TRUE;
		if (!conn->building && conn->client->conn == conn)
			hop_conn_global_removed(conn, g);
	}
}

static const struct wl_registry_listener up_registry_listener = {
	up_global,
	up_global_remove
};

static void
up_global_free(
	gpointer data
){
	HopUpGlobal *g;

	g = (HopUpGlobal *)data;
	g_free(g->interface);
	g_free(g);
}

/*
 * The seat a migration target offers, asked on a wl_seat of gowl-hop's
 * own before anything of the application's is made there.
 */
static void
probe_seat_capabilities(
	void           *data,
	struct wl_seat *seat,
	uint32_t        caps
){
	(void)seat;
	*(gint *)data = (gint)caps;
}

static void
probe_seat_name(
	void           *data,
	struct wl_seat *seat,
	const char     *name
){
	(void)data;
	(void)seat;
	(void)name;
}

static const struct wl_seat_listener probe_seat_listener = {
	probe_seat_capabilities,
	probe_seat_name
};

/*
 * probe_seat:
 * @conn: a connection whose registry was read
 * @deadline: monotonic time (µs) by which the answer must be in
 * @error: return location for an error
 *
 * Records the capabilities of @conn's first seat in @conn->seat_caps.
 * A seat that never had a pointer kills a connection that asks it for
 * one (wl_seat.missing_capability), so a rebuild must know before it
 * makes the application's wl_pointer, wl_keyboard and wl_touch there.
 * A compositor with no seat leaves it at -1, and nothing is skipped.
 *
 * Returns: FALSE only when the connection failed.
 */
static gboolean
probe_seat(
	HopConn *conn,
	gint64   deadline,
	GError **error
){
	HopUpGlobal *g;
	struct wl_seat *seat;
	guint32 version;
	gint caps;
	gboolean ok;

	conn->seat_caps = -1;
	g = hop_conn_find_global(conn, wl_seat_interface.name);
	if (g == NULL)
		return TRUE;
	/* release (v5) where there is one, so the probe leaves nothing */
	version = MIN(g->version, 5u);
	caps = -1;
	seat = (struct wl_seat *)wl_registry_bind(conn->registry, g->name,
	                                          &wl_seat_interface, version);
	wl_seat_add_listener(seat, &probe_seat_listener, &caps);
	ok = hop_conn_roundtrip(conn, deadline, error);
	if (version >= 5)
		wl_seat_release(seat);
	else
		wl_seat_destroy(seat);
	conn->seat_caps = caps;
	return ok;
}

/**
 * hop_conn_new:
 * @client: the application connection it serves
 * @target: a Wayland display (socket name or absolute path)
 * @building: a migration target: its events are held, not delivered
 * @deadline: monotonic time (µs) by which the registry must be read
 * @error: return location for an error
 *
 * Connects and reads the compositor's globals.
 *
 * Returns: (transfer full) (nullable): the connection.
 */
HopConn *
hop_conn_new(
	HopClient   *client,
	const gchar *target,
	gboolean     building,
	gint64       deadline,
	GError     **error
){
	HopConn *conn;

	conn = g_new0(HopConn, 1);
	conn->magic = HOP_OTHER_MAGIC;
	conn->client = client;
	conn->target = g_strdup(target);
	conn->building = building;
	conn->globals = g_ptr_array_new_with_free_func(up_global_free);
	conn->seat_caps = -1;
	g_queue_init(&conn->held);

	conn->display = wl_display_connect(target);
	if (conn->display == NULL) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_CONNECT,
		            "cannot connect to %s: %s", target, g_strerror(errno));
		hop_conn_free(conn);
		return NULL;
	}
	conn->registry = wl_display_get_registry(conn->display);
	wl_registry_add_listener(conn->registry, &up_registry_listener, conn);
	if (!hop_conn_roundtrip(conn, deadline, error)) {
		hop_conn_free(conn);
		return NULL;
	}
	/* a migration target: what its seat can do, before the rebuild */
	if (building && !probe_seat(conn, deadline, error)) {
		hop_conn_free(conn);
		return NULL;
	}
	return conn;
}

/*
 * held_free:
 * @data: (transfer full): a HopHeld
 *
 * An event held for a swap that will not happen: objects it made
 * upstream are dropped with it.
 */
static void
held_free(
	gpointer data
){
	HopHeld *h;
	guint i;

	h = (HopHeld *)data;
	for (i = 0; i < h->args->n; i++) {
		HopObject *c;

		if (h->args->type[i] != 'n' || h->args->obj[i] == NULL)
			continue;
		c = h->args->obj[i];
		h->args->obj[i] = NULL;
		if (c->next_proxy != NULL) {
			wl_proxy_destroy(c->next_proxy);
			c->next_proxy = NULL;
		}
		c->dead = TRUE;
		hop_object_unlist(c);
	}
	hop_args_free(h->args);
	hop_object_unref(h->obj);
	g_free(h);
}

/**
 * hop_conn_free:
 * @conn: (transfer full) (nullable): a connection
 *
 * Disconnects.  Every proxy on it must already be destroyed: the
 * objects' proxies by the caller, the syncs here.
 */
void
hop_conn_free(
	HopConn *conn
){
	if (conn == NULL)
		return;
	if (conn->watch_id != 0)
		g_source_remove(conn->watch_id);
	hop_conn_finish_syncs(conn);
	g_queue_clear_full(&conn->held, held_free);
	hop_conn_drop_inhibit(conn);
	if (conn->registry != NULL)
		wl_registry_destroy(conn->registry);
	if (conn->display != NULL)
		wl_display_disconnect(conn->display);
	g_ptr_array_unref(conn->globals);
	g_free(conn->target);
	conn->magic = 0;
	g_free(conn);
}

/**
 * hop_conn_find_global:
 * @conn: a connection
 * @iface: an interface name
 *
 * Returns: (transfer none) (nullable): the first live global of @iface.
 */
HopUpGlobal *
hop_conn_find_global(
	HopConn     *conn,
	const gchar *iface
){
	guint i;

	for (i = 0; i < conn->globals->len; i++) {
		HopUpGlobal *g;

		g = (HopUpGlobal *)g_ptr_array_index(conn->globals, i);
		if (!g->removed && strcmp(g->interface, iface) == 0)
			return g;
	}
	return NULL;
}

/**
 * hop_conn_flush:
 * @conn: (nullable): a connection
 */
void
hop_conn_flush(
	HopConn *conn
){
	if (conn != NULL && conn->display != NULL && !conn->lost)
		wl_display_flush(conn->display);
}

/*
 * conn_error:
 * @conn: a connection that failed
 * @error: return location for an error
 *
 * Names what went wrong: a protocol error (which object, which code)
 * or a lost connection.
 */
static void
conn_error(
	HopConn *conn,
	GError **error
){
	const struct wl_interface *iface;
	guint32 id;
	gint err;

	conn->lost = TRUE;
	err = wl_display_get_error(conn->display);
	if (err == EPROTO) {
		guint32 code;

		iface = NULL;
		id = 0;
		code = wl_display_get_protocol_error(conn->display, &iface, &id);
		g_set_error(error, HOP_ERROR, HOP_ERROR_FAILED,
		            "%s: protocol error %u on %s@%u", conn->target, code,
		            iface != NULL ? iface->name : "?", id);
	} else {
		g_set_error(error, HOP_ERROR, HOP_ERROR_CONNECT,
		            "%s: connection lost (%s)", conn->target,
		            g_strerror(err != 0 ? err : EPIPE));
	}
}

/**
 * hop_conn_wait:
 * @conn: a connection
 * @done: (scope call): stops the wait when it returns TRUE
 * @data: for @done
 * @deadline: monotonic time (µs) to give up at
 * @error: return location for an error
 *
 * Reads and dispatches @conn's events until @done says so.  Only @conn
 * is read: the application and the other connections wait.
 *
 * Returns: TRUE when @done returned TRUE in time.
 */
gboolean
hop_conn_wait(
	HopConn  *conn,
	gboolean (*done)(gpointer),
	gpointer  data,
	gint64    deadline,
	GError  **error
){
	struct wl_display *d;

	d = conn->display;
	while (!done(data)) {
		struct pollfd pfd;
		gint64 left;
		gint ret;

		/* drain what is queued before reading more */
		while (wl_display_prepare_read(d) != 0) {
			if (wl_display_dispatch_pending(d) < 0) {
				conn_error(conn, error);
				return FALSE;
			}
			if (done(data))
				return TRUE;
		}
		if (wl_display_flush(d) < 0 && errno != EAGAIN) {
			wl_display_cancel_read(d);
			conn_error(conn, error);
			return FALSE;
		}

		left = (deadline - g_get_monotonic_time()) / 1000;
		if (left <= 0) {
			wl_display_cancel_read(d);
			g_set_error(error, HOP_ERROR, HOP_ERROR_TIMEOUT,
			            "%s did not answer in time", conn->target);
			return FALSE;
		}
		pfd.fd = wl_display_get_fd(d);
		pfd.events = POLLIN;
		pfd.revents = 0;
		ret = poll(&pfd, 1, (gint)MIN(left, (gint64)G_MAXINT));
		if (ret < 0 && errno == EINTR) {
			wl_display_cancel_read(d);
			continue;
		}
		if (ret <= 0) {
			wl_display_cancel_read(d);
			if (ret == 0)
				continue;
			conn_error(conn, error);
			return FALSE;
		}
		if (wl_display_read_events(d) < 0
		    || wl_display_dispatch_pending(d) < 0) {
			conn_error(conn, error);
			return FALSE;
		}
	}
	return TRUE;
}

static void
roundtrip_done(
	void               *data,
	struct wl_callback *cb,
	uint32_t            serial
){
	(void)serial;
	*(gboolean *)data = TRUE;
	wl_callback_destroy(cb);
}

static const struct wl_callback_listener roundtrip_listener = {
	roundtrip_done
};

static gboolean
flag_set(
	gpointer data
){
	return *(gboolean *)data;
}

/**
 * hop_conn_roundtrip:
 * @conn: a connection
 * @deadline: monotonic time (µs)
 * @error: return location for an error
 *
 * Returns: TRUE when everything sent so far was processed in time.
 */
gboolean
hop_conn_roundtrip(
	HopConn *conn,
	gint64   deadline,
	GError **error
){
	struct wl_callback *cb;
	gboolean *flag;
	gboolean ok;

	flag = g_new0(gboolean, 1);
	cb = wl_display_sync(conn->display);
	wl_callback_add_listener(cb, &roundtrip_listener, flag);
	ok = hop_conn_wait(conn, flag_set, flag, deadline, error);
	/* on success the listener destroyed it */
	if (!ok)
		wl_callback_destroy(cb);
	g_free(flag);
	return ok;
}

/*
 * on_conn_io:
 *
 * The current connection has something to read (or hung up).
 */
static gboolean
on_conn_io(
	gint         fd,
	GIOCondition cond,
	gpointer     data
){
	HopConn *conn;
	struct wl_display *d;
	HopApp *app;

	(void)fd;
	conn = (HopConn *)data;
	d = conn->display;
	app = conn->client->app;

	if (cond & G_IO_IN) {
		if (wl_display_prepare_read(d) == 0) {
			if (wl_display_read_events(d) < 0)
				goto lost;
		}
		if (wl_display_dispatch_pending(d) < 0)
			goto lost;
		hop_app_flush(app);
		return G_SOURCE_CONTINUE;
	}
	if (!(cond & (G_IO_HUP | G_IO_ERR)))
		return G_SOURCE_CONTINUE;
	/* a hang-up with nothing left to read */
	if (wl_display_dispatch_pending(d) >= 0)
		errno = EPIPE;

lost:
	conn->watch_id = 0;
	conn->lost = TRUE;
	hop_client_conn_lost(conn->client, conn);
	hop_app_flush(app);
	return G_SOURCE_REMOVE;
}

/**
 * hop_conn_watch:
 * @conn: the client's current connection
 *
 * From now on its events are read from the main loop.
 */
void
hop_conn_watch(
	HopConn *conn
){
	if (conn->watch_id != 0)
		return;
	conn->watch_id = g_unix_fd_add(wl_display_get_fd(conn->display),
	                               G_IO_IN | G_IO_HUP | G_IO_ERR,
	                               on_conn_io, conn);
}

/*
 * sync_finish:
 * @s: a pending sync
 * @serial: the serial for the application's done
 */
static void
sync_finish(
	HopSync *s,
	guint32  serial
){
	struct wl_resource *res;

	if (s->proxy != NULL) {
		wl_callback_destroy(s->proxy);
		s->proxy = NULL;
	}
	if (s->conn != NULL) {
		s->conn->syncs = g_list_remove(s->conn->syncs, s);
		s->conn = NULL;
	}
	res = s->callback;
	if (res != NULL) {
		wl_callback_send_done(res, serial);
		wl_resource_destroy(res);  /* frees s */
	}
}

static void
sync_done(
	void               *data,
	struct wl_callback *cb,
	uint32_t            serial
){
	(void)cb;
	sync_finish((HopSync *)data, serial);
}

static const struct wl_callback_listener sync_listener = {
	sync_done
};

static void
sync_resource_destroy(
	struct wl_resource *res
){
	HopSync *s;

	s = (HopSync *)wl_resource_get_user_data(res);
	s->callback = NULL;
	if (s->proxy != NULL)
		wl_callback_destroy(s->proxy);
	if (s->conn != NULL)
		s->conn->syncs = g_list_remove(s->conn->syncs, s);
	s->magic = 0;
	g_free(s);
}

/**
 * hop_conn_sync:
 * @conn: (nullable): the client's current connection, NULL when detached
 * @callback: the application's wl_callback for its wl_display.sync
 *
 * Answers when @conn has processed everything before it; at once when
 * there is no connection to wait for.
 */
void
hop_conn_sync(
	HopConn            *conn,
	struct wl_resource *callback
){
	HopSync *s;

	s = g_new0(HopSync, 1);
	s->magic = HOP_OTHER_MAGIC;
	s->callback = callback;
	wl_resource_set_implementation(callback, NULL, s, sync_resource_destroy);
	if (conn == NULL || conn->lost) {
		sync_finish(s, 0);
		return;
	}
	s->conn = conn;
	s->proxy = wl_display_sync(conn->display);
	wl_callback_add_listener(s->proxy, &sync_listener, s);
	conn->syncs = g_list_append(conn->syncs, s);
}

/**
 * hop_conn_finish_syncs:
 * @conn: a connection about to go
 *
 * Answers every sync still waiting on it.  At a swap everything the
 * application sent before is on the new compositor already, so the
 * answer is true.
 */
void
hop_conn_finish_syncs(
	HopConn *conn
){
	while (conn->syncs != NULL)
		sync_finish((HopSync *)conn->syncs->data, 0);
}

/* ------------------------------------------------------- GPU probe */

typedef struct {
	guint64  dev;
	gboolean have_dev;
	gboolean done;
	struct zwp_linux_dmabuf_v1 *dmabuf;
} HopProbe;

static void
probe_global(
	void               *data,
	struct wl_registry *registry,
	uint32_t            name,
	const char         *interface,
	uint32_t            version
){
	HopProbe *p;

	p = (HopProbe *)data;
	if (strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0
	    && version >= 4 && p->dmabuf == NULL)
		p->dmabuf = wl_registry_bind(registry, name,
		                             &zwp_linux_dmabuf_v1_interface, 4);
}

static void
probe_global_remove(
	void               *data,
	struct wl_registry *registry,
	uint32_t            name
){
	(void)data;
	(void)registry;
	(void)name;
}

static const struct wl_registry_listener probe_registry_listener = {
	probe_global, probe_global_remove
};

static void
fb_done(
	void                                 *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb
){
	(void)fb;
	((HopProbe *)data)->done = TRUE;
}

static void
fb_format_table(
	void                                 *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb,
	int32_t                               fd,
	uint32_t                              size
){
	(void)data;
	(void)fb;
	(void)size;
	close(fd);
}

static void
fb_main_device(
	void                                 *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb,
	struct wl_array                      *device
){
	HopProbe *p;
	dev_t dev;

	(void)fb;
	p = (HopProbe *)data;
	if (device->size != sizeof(dev_t))
		return;
	memcpy(&dev, device->data, sizeof(dev_t));
	p->dev = (guint64)dev;
	p->have_dev = TRUE;
}

static void
fb_tranche_done(
	void                                 *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb
){
	(void)data;
	(void)fb;
}

static void
fb_tranche_target_device(
	void                                 *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb,
	struct wl_array                      *device
){
	(void)data;
	(void)fb;
	(void)device;
}

static void
fb_tranche_formats(
	void                                 *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb,
	struct wl_array                      *indices
){
	(void)data;
	(void)fb;
	(void)indices;
}

static void
fb_tranche_flags(
	void                                 *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb,
	uint32_t                              flags
){
	(void)data;
	(void)fb;
	(void)flags;
}

static const struct zwp_linux_dmabuf_feedback_v1_listener probe_fb_listener = {
	fb_done, fb_format_table, fb_main_device, fb_tranche_done,
	fb_tranche_target_device, fb_tranche_formats, fb_tranche_flags
};

static gboolean
probe_finished(
	gpointer data
){
	return ((HopProbe *)data)->done;
}

/**
 * hop_conn_probe_gpu:
 * @target: a display
 * @deadline: monotonic time (µs)
 * @dev: (out): its main device (a dev_t)
 * @error: return location for an error
 *
 * Asks @target, on a connection of its own, which device it renders
 * on (its default dmabuf feedback).
 *
 * Returns: TRUE when @dev was set; FALSE with no @error when @target
 *   does not say (no linux-dmabuf v4).
 */
gboolean
hop_conn_probe_gpu(
	const gchar *target,
	gint64       deadline,
	guint64     *dev,
	GError     **error
){
	struct zwp_linux_dmabuf_feedback_v1 *fb;
	HopClient tmp;
	HopProbe p;
	HopConn *conn;
	gboolean ok;

	memset(&tmp, 0, sizeof(tmp));
	memset(&p, 0, sizeof(p));
	conn = hop_conn_new(&tmp, target, TRUE, deadline, error);
	if (conn == NULL)
		return FALSE;
	wl_registry_destroy(conn->registry);
	conn->registry = wl_display_get_registry(conn->display);
	wl_registry_add_listener(conn->registry, &probe_registry_listener, &p);
	ok = hop_conn_roundtrip(conn, deadline, error);
	if (ok && p.dmabuf != NULL) {
		fb = zwp_linux_dmabuf_v1_get_default_feedback(p.dmabuf);
		zwp_linux_dmabuf_feedback_v1_add_listener(fb, &probe_fb_listener, &p);
		ok = hop_conn_wait(conn, probe_finished, &p, deadline, error);
		zwp_linux_dmabuf_feedback_v1_destroy(fb);
	}
	if (p.dmabuf != NULL)
		zwp_linux_dmabuf_v1_destroy(p.dmabuf);
	hop_conn_free(conn);
	if (!ok || !p.have_dev)
		return FALSE;
	*dev = p.dev;
	return TRUE;
}
