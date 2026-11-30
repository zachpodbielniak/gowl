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
 * hop-server.c - the side the application sees.
 *
 * gowl-hop is a Wayland server with its own socket.  libwayland-server
 * gives it the connections; gowl-hop serves wl_display itself (sync
 * must be answered after the UPSTREAM has processed what came before,
 * and the registry is gowl-hop's own list, not libwayland's), so each
 * client's display resource gets gowl-hop's dispatcher the moment the
 * client exists.
 *
 * The display resource keeps libwayland's private pointer to it, and
 * libwayland's destructor for it is what clears that pointer.  Since
 * the destructor is replaced, every other resource of the client is
 * destroyed in the client's destroy signal, BEFORE libwayland walks
 * the object map (display first): nothing is then left to queue a
 * delete_id through the freed display resource.
 */

#include "hop.h"

#include <wayland-server-protocol.h>
#include <wayland-client-protocol.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

/* the application's wl_display requests */
#define DISPLAY_SYNC         (0)
#define DISPLAY_GET_REGISTRY (1)
/* wl_registry */
#define REGISTRY_BIND           (0)
#define REGISTRY_EVENT_GLOBAL   (0)
#define REGISTRY_EVENT_REMOVE   (1)

typedef struct {
	GSource  source;
	HopApp  *app;
} HopFlushSource;

/**
 * hop_client_next_serial:
 * @client: a client
 *
 * Returns: a serial gowl-hop made (never 0).
 */
guint32
hop_client_next_serial(
	HopClient *client
){
	if (++client->next_serial == 0)
		client->next_serial = 1;
	return client->next_serial;
}

/**
 * hop_app_flush:
 * @app: the process
 *
 * Writes everything queued: to every upstream, then to the applications.
 */
void
hop_app_flush(
	HopApp *app
){
	GList *l;

	for (l = app->clients; l != NULL; l = l->next)
		hop_conn_flush(((HopClient *)l->data)->conn);
	wl_display_flush_clients(app->server);
}

static gboolean
flush_prepare(
	GSource *source,
	gint    *timeout
){
	hop_app_flush(((HopFlushSource *)source)->app);
	*timeout = -1;
	return FALSE;
}

static gboolean
flush_dispatch(
	GSource    *source,
	GSourceFunc cb,
	gpointer    data
){
	(void)source;
	(void)cb;
	(void)data;
	return G_SOURCE_CONTINUE;
}

static GSourceFuncs flush_funcs = {
	flush_prepare, NULL, flush_dispatch, NULL, NULL, NULL
};

/*
 * announce:
 * @client: a client
 * @g: a global
 * @registry: (nullable): one registry, or NULL for all of them
 */
static void
announce(
	HopClient          *client,
	HopGlobal          *g,
	struct wl_resource *registry
){
	GList *l;

	if (registry != NULL) {
		wl_resource_post_event(registry, REGISTRY_EVENT_GLOBAL, g->name,
		                       g->info->name, g->version);
		return;
	}
	for (l = client->registries; l != NULL; l = l->next)
		wl_resource_post_event((struct wl_resource *)l->data,
		                       REGISTRY_EVENT_GLOBAL, g->name,
		                       g->info->name, g->version);
}

/**
 * hop_client_add_global:
 * @client: a client
 * @info: the interface
 * @version: the version to advertise
 * @conn: (nullable): for a per-connection global, its connection
 * @up_name: its name there
 *
 * Returns: (transfer none): the global, announced to every registry.
 */
HopGlobal *
hop_client_add_global(
	HopClient *client,
	HopIface  *info,
	guint32    version,
	HopConn   *conn,
	guint32    up_name
){
	HopGlobal *g;

	g = g_new0(HopGlobal, 1);
	g->ref = 1;
	g->name = ++client->next_global_name;
	g->info = info;
	g->version = version;
	g->per_conn = conn != NULL;
	g->conn = conn;
	g->up_name = up_name;
	g_ptr_array_add(client->globals, g);
	announce(client, g, NULL);
	return g;
}

/**
 * hop_client_remove_global:
 * @client: a client
 * @g: one of its globals
 *
 * Announces the removal.  Objects bound to it stay until the
 * application destroys them.
 */
void
hop_client_remove_global(
	HopClient *client,
	HopGlobal *g
){
	GList *l;

	if (g->removed)
		return;
	g->removed = TRUE;
	for (l = client->registries; l != NULL; l = l->next)
		wl_resource_post_event((struct wl_resource *)l->data,
		                       REGISTRY_EVENT_REMOVE, g->name);
}

/*
 * stable_global:
 * @client: a client
 * @info: an interface
 *
 * Returns: (transfer none) (nullable): the live stable global of @info.
 */
static HopGlobal *
stable_global(
	HopClient *client,
	HopIface  *info
){
	guint i;

	for (i = 0; i < client->globals->len; i++) {
		HopGlobal *g;

		g = (HopGlobal *)g_ptr_array_index(client->globals, i);
		if (!g->removed && !g->per_conn && g->info == info)
			return g;
	}
	return NULL;
}

/*
 * offer_version:
 * @app: the process
 * @info: an interface
 * @up_version: what the upstream offers
 *
 * Returns: the version to advertise, or 0 not to offer it: not on
 *   the allow list, or missing from a --compat compositor.
 */
static guint32
offer_version(
	HopApp   *app,
	HopIface *info,
	guint32   up_version
){
	guint32 v;
	guint i;

	v = hop_policy_offer_version(info, up_version);
	if (v == 0 || app->compat == NULL)
		return v;
	for (i = 0; i < app->compat->len; i++) {
		GHashTable *h;
		guint32 cv;

		h = (GHashTable *)g_ptr_array_index(app->compat, i);
		cv = GPOINTER_TO_UINT(g_hash_table_lookup(h, info->name));
		v = MIN(v, cv);
	}
	return v;
}

/**
 * hop_client_offer_globals:
 * @client: a client with a current connection
 *
 * Builds the global list from the connection: allowed interfaces at
 * the lower of the two versions.  Stable globals already offered are
 * kept (the client may have bound them).
 */
void
hop_client_offer_globals(
	HopClient *client
){
	HopConn *conn;
	guint i;

	conn = client->conn;
	if (conn == NULL)
		return;
	for (i = 0; i < conn->globals->len; i++) {
		HopUpGlobal *ug;
		HopIface *info;
		guint32 v;

		ug = (HopUpGlobal *)g_ptr_array_index(conn->globals, i);
		if (ug->removed)
			continue;
		info = hop_iface_by_name(ug->interface);
		if (info == NULL)
			continue;
		v = offer_version(client->app, info, ug->version);
		if (v == 0)
			continue;
		if (hop_policy_per_conn(info)) {
			hop_client_add_global(client, info, v, conn, ug->name);
		} else if (stable_global(client, info) == NULL) {
			hop_client_add_global(client, info, v, NULL, 0);
			g_hash_table_insert(client->app->stable, (gpointer)info->name,
			                    GUINT_TO_POINTER(v));
		}
	}
}

/**
 * hop_conn_global_added:
 * @conn: a client's current connection
 * @ug: a global it just announced
 *
 * A hotplugged output becomes a global of the client's; other late
 * globals are not offered (the set is fixed when the client connects).
 */
void
hop_conn_global_added(
	HopConn     *conn,
	HopUpGlobal *ug
){
	HopIface *info;
	guint32 v;

	info = hop_iface_by_name(ug->interface);
	if (info == NULL || !hop_policy_per_conn(info))
		return;
	v = offer_version(conn->client->app, info, ug->version);
	if (v > 0)
		hop_client_add_global(conn->client, info, v, conn, ug->name);
}

/**
 * hop_conn_global_removed:
 * @conn: a client's current connection
 * @ug: a global it just removed
 */
void
hop_conn_global_removed(
	HopConn     *conn,
	HopUpGlobal *ug
){
	HopClient *client;
	guint i;

	client = conn->client;
	for (i = 0; i < client->globals->len; i++) {
		HopGlobal *g;

		g = (HopGlobal *)g_ptr_array_index(client->globals, i);
		if (g->per_conn && g->conn == conn && g->up_name == ug->name)
			hop_client_remove_global(client, g);
	}
}

/*
 * find_global:
 * @client: a client
 * @name: the name the application used
 *
 * Returns: (transfer none) (nullable): the global.
 */
static HopGlobal *
find_global(
	HopClient *client,
	guint32    name
){
	guint i;

	for (i = 0; i < client->globals->len; i++) {
		HopGlobal *g;

		g = (HopGlobal *)g_ptr_array_index(client->globals, i);
		if (g->name == name)
			return g;
	}
	return NULL;
}

/*
 * bind_global:
 * @client: a client
 * @registry: the registry resource it bound through
 * @name: the global's name
 * @iface: the interface the application named
 * @version: the version it asked for
 * @id: its id for the new object
 *
 * wl_registry.bind.  A bind to a global removed in the meantime makes
 * an object that is dead from the start: legal, and the application
 * will release it when it reads the removal.
 */
static void
bind_global(
	HopClient          *client,
	struct wl_resource *registry,
	guint32             name,
	const gchar        *iface,
	guint32             version,
	guint32             id
){
	HopGlobal *g;
	HopIface *info;
	HopObject *obj;

	g = find_global(client, name);
	info = g != NULL ? g->info : hop_iface_by_name(iface);
	if (info == NULL || strcmp(info->name, iface) != 0) {
		wl_resource_post_error(registry, WL_DISPLAY_ERROR_INVALID_OBJECT,
		                       "invalid global %s (%u)", iface, name);
		return;
	}
	if (g != NULL && (version == 0 || version > g->version)) {
		wl_resource_post_error(registry, WL_DISPLAY_ERROR_INVALID_OBJECT,
		                       "invalid version for global %s (%u): "
		                       "have %u, wanted %u", iface, name,
		                       g->version, version);
		return;
	}

	obj = hop_object_new(client, info, version);
	if (hop_object_attach_resource(obj, id) == NULL)
		return;
	if (g == NULL || g->removed) {
		obj->dead = TRUE;
		return;
	}
	obj->global = g;
	g->ref++;
	g->bound_max = MAX(g->bound_max, version);

	if (g->per_conn && g->conn != client->conn) {
		obj->dead = TRUE;
		return;
	}
	if (client->conn != NULL) {
		guint32 up_name;
		struct wl_proxy *p;

		up_name = g->up_name;
		if (!g->per_conn) {
			HopUpGlobal *ug;

			ug = hop_conn_find_global(client->conn, info->name);
			if (ug == NULL) {
				obj->dead = TRUE;
				return;
			}
			up_name = ug->name;
		}
		p = (struct wl_proxy *)wl_registry_bind(client->conn->registry,
		                                        up_name, info->iface,
		                                        version);
		hop_object_attach_proxy(obj, p, FALSE);
	}
}

static void
registry_resource_destroy(
	struct wl_resource *res
){
	HopClient *client;

	client = (HopClient *)wl_resource_get_user_data(res);
	client->registries = g_list_remove(client->registries, res);
}

static int
registry_dispatch(
	const void              *impl,
	void                    *target,
	uint32_t                 opcode,
	const struct wl_message *msg,
	union wl_argument       *args
){
	struct wl_resource *res;

	(void)impl;
	(void)msg;
	res = (struct wl_resource *)target;
	if (opcode == REGISTRY_BIND)
		bind_global((HopClient *)wl_resource_get_user_data(res), res,
		            args[0].u, args[1].s, args[2].u, args[3].n);
	return 0;
}

static int
display_dispatch(
	const void              *impl,
	void                    *target,
	uint32_t                 opcode,
	const struct wl_message *msg,
	union wl_argument       *args
){
	struct wl_resource *display;
	struct wl_resource *res;
	HopClient *client;
	guint i;

	(void)impl;
	(void)msg;
	display = (struct wl_resource *)target;
	client = (HopClient *)wl_resource_get_user_data(display);

	switch (opcode) {
	case DISPLAY_SYNC:
		res = wl_resource_create(client->wl, &wl_callback_interface, 1,
		                         args[0].n);
		if (res == NULL) {
			wl_client_post_no_memory(client->wl);
			break;
		}
		hop_conn_sync(client->conn, res);
		break;
	case DISPLAY_GET_REGISTRY:
		res = wl_resource_create(client->wl, &wl_registry_interface, 1,
		                         args[0].n);
		if (res == NULL) {
			wl_client_post_no_memory(client->wl);
			break;
		}
		wl_resource_set_dispatcher(res, registry_dispatch, NULL, client,
		                           registry_resource_destroy);
		client->registries = g_list_prepend(client->registries, res);
		for (i = 0; i < client->globals->len; i++) {
			HopGlobal *g;

			g = (HopGlobal *)g_ptr_array_index(client->globals, i);
			if (!g->removed)
				announce(client, g, res);
		}
		break;
	default:
		break;
	}
	return 0;
}

static gboolean orphan_expired (gpointer data);

/*
 * HopCreatedListener:
 *
 * A listener that knows its HopApp (client_created reads it back).
 */
typedef struct {
	struct wl_listener  listener;
	HopApp             *app;
} HopCreatedListener;


/*
 * maybe_quit:
 * @app: the process
 *
 * gowl-hop lives as long as its program: until the program exited and
 * no application connection is left (a program may fork the process
 * that actually draws, and exit).
 */
static void
maybe_quit(
	HopApp *app
){
	if (app->child_exited && app->clients == NULL && app->loop != NULL)
		g_main_loop_quit(app->loop);
}

static void
global_unref(
	gpointer data
){
	g_free(data);
}

/*
 * client_destroyed:
 *
 * The application disconnected (or gowl-hop is shutting down).  Every
 * resource is destroyed here, before libwayland's own walk: see the
 * comment at the top of the file.
 */
static void
client_destroyed(
	struct wl_listener *listener,
	void               *data
){
	HopClient *client;
	HopApp *app;
	GList *objs;
	GList *l;

	(void)data;
	client = wl_container_of(listener, client, destroy_listener);
	app = client->app;
	client->destroying = TRUE;
	wl_list_remove(&client->destroy_listener.link);

	hop_inhibit_free_all(client);

	/* every object's resource; each destroy drops it from the list */
	objs = NULL;
	for (l = client->objects.head; l != NULL; l = l->next)
		objs = g_list_prepend(objs, hop_object_ref((HopObject *)l->data));
	for (l = objs; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->resource != NULL)
			wl_resource_destroy(obj->resource);
		if (obj->proxy != NULL) {
			wl_proxy_destroy(obj->proxy);
			obj->proxy = NULL;
		}
		if (obj->next_proxy != NULL) {
			wl_proxy_destroy(obj->next_proxy);
			obj->next_proxy = NULL;
		}
		hop_object_unlist(obj);
	}
	g_list_free_full(objs, (GDestroyNotify)hop_object_unref);

	/* the registries and the pending syncs */
	while (client->registries != NULL)
		wl_resource_destroy((struct wl_resource *)client->registries->data);
	if (client->conn != NULL)
		hop_conn_finish_syncs(client->conn);
	if (client->next_conn != NULL)
		hop_conn_finish_syncs(client->next_conn);

	hop_conn_free(client->next_conn);
	hop_conn_free(client->conn);
	g_ptr_array_unref(client->globals);
	app->clients = g_list_remove(app->clients, client);
	client->magic = 0;
	g_free(client);
	maybe_quit(app);
}

/*
 * client_created:
 *
 * A new application connection: take over its display resource and
 * open its own upstream connection.
 */
static void
client_created(
	struct wl_listener *listener,
	void               *data
){
	g_autoptr(GError) error = NULL;
	struct wl_client *wl;
	struct wl_resource *display;
	HopCreatedListener *cl;
	HopClient *client;
	HopApp *app;
	uid_t uid;
	gid_t gid;

	cl = wl_container_of(listener, cl, listener);
	app = cl->app;
	wl = (struct wl_client *)data;

	client = g_new0(HopClient, 1);
	client->magic = HOP_OTHER_MAGIC;
	client->app = app;
	client->wl = wl;
	client->globals = g_ptr_array_new_with_free_func(global_unref);
	g_queue_init(&client->objects);
	wl_client_get_credentials(wl, &client->pid, &uid, &gid);
	client->destroy_listener.notify = client_destroyed;
	wl_client_add_destroy_listener(wl, &client->destroy_listener);
	app->clients = g_list_append(app->clients, client);

	display = wl_client_get_object(wl, 1);
	wl_resource_set_dispatcher(display, display_dispatch, NULL, client, NULL);

	/* detached: the globals the last compositor had, built on arrival */
	if (app->detached) {
		GHashTableIter it;
		gpointer k;
		gpointer v;

		g_hash_table_iter_init(&it, app->stable);
		while (g_hash_table_iter_next(&it, &k, &v))
			hop_client_add_global(client, hop_iface_by_name((const gchar *)k),
			                      GPOINTER_TO_UINT(v), NULL, 0);
		hop_log("client %d connected while detached\n", (gint)client->pid);
		return;
	}
	client->conn = hop_conn_new(client, app->target, FALSE,
	                            g_get_monotonic_time() + 5 * G_USEC_PER_SEC,
	                            &error);
	if (client->conn == NULL) {
		g_printerr("gowl-hop: %s\n", error->message);
		wl_client_post_implementation_error(wl, "gowl-hop: %s",
		                                    error->message);
		return;
	}
	hop_conn_watch(client->conn);
	hop_client_offer_globals(client);
	hop_log("client %d connected to %s\n", (gint)client->pid, app->target);
}

/**
 * hop_client_conn_lost:
 * @client: a client
 * @conn: its current connection, which failed
 *
 * A protocol error is the application's: it is passed on to the object
 * the upstream named, which disconnects the application as the upstream
 * would have.  A lost connection (the compositor went away) detaches the
 * client: its records stay, waiting for a migration.
 */
void
hop_client_conn_lost(
	HopClient *client,
	HopConn   *conn
){
	HopApp *app;
	GList *l;
	gint err;
	guint i;

	if (client->conn != conn)
		return;
	app = client->app;
	err = wl_display_get_error(conn->display);
	if (err == EPROTO) {
		const struct wl_interface *iface;
		guint32 id;
		guint32 code;

		iface = NULL;
		id = 0;
		code = wl_display_get_protocol_error(conn->display, &iface, &id);
		for (l = client->objects.head; l != NULL; l = l->next) {
			HopObject *obj;

			obj = (HopObject *)l->data;
			if (obj->proxy != NULL && wl_proxy_get_id(obj->proxy) == id
			    && obj->resource != NULL) {
				g_printerr("gowl-hop: upstream protocol error %u on "
				           "%s@%u\n", code,
				           iface != NULL ? iface->name : "?", id);
				wl_resource_post_error(obj->resource, code,
				                       "upstream protocol error on %s",
				                       obj->info->name);
				return;
			}
		}
		wl_client_post_implementation_error(client->wl,
			"gowl-hop: upstream protocol error %u", code);
		return;
	}

	/* the compositor is gone: keep the records, drop the proxies */
	g_printerr("gowl-hop: %s went away; detached\n", conn->target);
	hop_hooks_before_swap(client);
	for (l = client->objects.head; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->proxy != NULL) {
			wl_proxy_destroy(obj->proxy);
			obj->proxy = NULL;
		}
		if (obj->global != NULL && obj->global->per_conn)
			obj->dead = TRUE;
		if (obj->event_created)
			obj->dead = TRUE;
	}
	for (i = 0; i < client->globals->len; i++) {
		HopGlobal *g;

		g = (HopGlobal *)g_ptr_array_index(client->globals, i);
		if (g->per_conn && g->conn == conn) {
			hop_client_remove_global(client, g);
			g->conn = NULL;
		}
	}
	hop_hooks_after_swap(client);
	hop_inhibit_swap(client, FALSE);
	client->conn = NULL;
	client->conn_gen++;
	hop_conn_free(conn);

	if (!app->detached) {
		app->detached = TRUE;
		if (app->orphan_timeout == 0)
			orphan_expired(app);
		else if (app->orphan_timeout > 0 && app->orphan_timer == 0)
			app->orphan_timer = g_timeout_add_seconds(
				(guint)app->orphan_timeout, orphan_expired, app);
	}
}

/*
 * orphan_expired:
 *
 * Detached for --orphan-timeout without a migration: give up, which
 * disconnects the applications as the compositor's exit would have.
 */
static gboolean
orphan_expired(
	gpointer data
){
	HopApp *app;

	app = (HopApp *)data;
	app->orphan_timer = 0;
	if (!app->detached)
		return G_SOURCE_REMOVE;
	g_printerr("gowl-hop: no migration; closing the application\n");
	wl_display_destroy_clients(app->server);
	app->child_exited = TRUE;
	maybe_quit(app);
	return G_SOURCE_REMOVE;
}

/*
 * on_server_io:
 *
 * Applications have requests for gowl-hop.
 */
static gboolean
on_server_io(
	gint         fd,
	GIOCondition cond,
	gpointer     data
){
	HopApp *app;

	(void)fd;
	(void)cond;
	app = (HopApp *)data;
	wl_event_loop_dispatch(wl_display_get_event_loop(app->server), 0);
	hop_app_flush(app);
	return G_SOURCE_CONTINUE;
}

static HopCreatedListener created_listener;

/**
 * hop_app_new:
 * @id: the instance's name (its sockets are named after it)
 * @target: the upstream display applications are forwarded to
 * @error: return location for an error
 *
 * Opens the applications' socket in $XDG_RUNTIME_DIR.
 *
 * Returns: (transfer full) (nullable): the process state.
 */
HopApp *
hop_app_new(
	const gchar *id,
	const gchar *target,
	GError     **error
){
	g_autofree gchar *name = NULL;
	const gchar *runtime;
	HopFlushSource *fs;
	HopApp *app;

	hop_policy_init();
	hop_hooks_install();

	runtime = g_getenv("XDG_RUNTIME_DIR");
	if (runtime == NULL || runtime[0] == '\0') {
		g_set_error(error, HOP_ERROR, HOP_ERROR_FAILED,
		            "XDG_RUNTIME_DIR is not set");
		return NULL;
	}

	app = g_new0(HopApp, 1);
	app->id = g_strdup(id);
	app->target = g_strdup(target);
	app->orphan_timeout = 30;
	app->x11_display = -1;
	app->x11_fds[0] = -1;
	app->x11_fds[1] = -1;
	app->started_us = g_get_real_time();
	app->stable = g_hash_table_new(g_str_hash, g_str_equal);
	app->server = wl_display_create();
	name = g_strdup_printf("gowl-hop-%s", id);
	if (wl_display_add_socket(app->server, name) != 0) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_FAILED,
		            "cannot open the socket %s/%s: %s", runtime, name,
		            g_strerror(errno));
		wl_display_destroy(app->server);
		g_hash_table_unref(app->stable);
		g_free(app->id);
		g_free(app->target);
		g_free(app);
		return NULL;
	}
	app->socket_path = g_build_filename(runtime, name, NULL);

	created_listener.listener.notify = client_created;
	created_listener.app = app;
	wl_display_add_client_created_listener(app->server,
	                                       &created_listener.listener);

	app->server_watch = g_unix_fd_add(
		wl_event_loop_get_fd(wl_display_get_event_loop(app->server)),
		G_IO_IN, on_server_io, app);
	fs = (HopFlushSource *)g_source_new(&flush_funcs, sizeof(HopFlushSource));
	fs->app = app;
	g_source_set_priority((GSource *)fs, G_PRIORITY_LOW);
	g_source_attach((GSource *)fs, NULL);
	app->flush_source = (GSource *)fs;
	return app;
}

/**
 * hop_app_free:
 * @app: (transfer full) (nullable): the process state
 */
void
hop_app_free(
	HopApp *app
){
	if (app == NULL)
		return;
	if (app->orphan_timer != 0)
		g_source_remove(app->orphan_timer);
	if (app->server_watch != 0)
		g_source_remove(app->server_watch);
	if (app->flush_source != NULL) {
		g_source_destroy(app->flush_source);
		g_source_unref(app->flush_source);
	}
	app->loop = NULL;
	wl_display_destroy_clients(app->server);
	wl_display_destroy(app->server);
	if (app->compat != NULL)
		g_ptr_array_unref(app->compat);
	g_hash_table_unref(app->stable);
	g_free(app->socket_path);
	g_free(app->control_path);
	g_free(app->target);
	g_free(app->id);
	g_free(app->last_error);
	g_strfreev(app->child_argv);
	g_free(app);
}

/**
 * hop_app_status:
 * @app: the process
 *
 * Returns: (transfer full): what `gowl-hop list' and hop.status show.
 */
JsonNode *
hop_app_status(
	HopApp *app
){
	g_autoptr(JsonBuilder) b = NULL;
	g_autofree gchar *cmd = NULL;
	JsonArray *windows;
	JsonNode *wn;
	GList *l;

	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "id");
	json_builder_add_string_value(b, app->id);
	json_builder_set_member_name(b, "pid");
	json_builder_add_int_value(b, (gint64)getpid());
	json_builder_set_member_name(b, "child_pid");
	json_builder_add_int_value(b, (gint64)app->child_pid);
	cmd = app->child_argv != NULL ? g_strjoinv(" ", app->child_argv)
	                              : g_strdup("");
	json_builder_set_member_name(b, "command");
	json_builder_add_string_value(b, cmd);
	json_builder_set_member_name(b, "socket");
	json_builder_add_string_value(b, app->socket_path);
	json_builder_set_member_name(b, "x11_display");
	if (app->x11_display >= 0) {
		g_autofree gchar *x = g_strdup_printf(":%d", app->x11_display);

		json_builder_add_string_value(b, x);
	} else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "x11");
	json_builder_add_string_value(b, app->x11_mode == HOP_X11_ALWAYS ? "always"
	                              : app->x11_mode == HOP_X11_DEMAND ? "on-demand"
	                              : "off");
	json_builder_set_member_name(b, "satellite_pid");
	json_builder_add_int_value(b, (gint64)app->satellite_pid);
	json_builder_set_member_name(b, "display");
	if (app->detached)
		json_builder_add_null_value(b);
	else
		json_builder_add_string_value(b, app->target);
	json_builder_set_member_name(b, "state");
	json_builder_add_string_value(b, app->migrating ? "migrating"
	                              : app->detached ? "detached" : "attached");
	json_builder_set_member_name(b, "inhibit_shortcuts");
	json_builder_add_boolean_value(b, app->inhibit_shortcuts);
	json_builder_set_member_name(b, "migrations");
	json_builder_add_int_value(b, (gint64)app->migrations);
	json_builder_set_member_name(b, "last_error");
	if (app->last_error != NULL)
		json_builder_add_string_value(b, app->last_error);
	else
		json_builder_add_null_value(b);

	json_builder_set_member_name(b, "clients");
	json_builder_begin_array(b);
	for (l = app->clients; l != NULL; l = l->next) {
		HopClient *c;

		c = (HopClient *)l->data;
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "pid");
		json_builder_add_int_value(b, (gint64)c->pid);
		json_builder_set_member_name(b, "objects");
		json_builder_add_int_value(b, (gint64)c->objects.length);
		{
			guint active;
			guint n;

			n = hop_inhibit_count(c, &active);
			json_builder_set_member_name(b, "shortcut_inhibitors");
			json_builder_add_int_value(b, (gint64)n);
			json_builder_set_member_name(b, "shortcuts_inhibited");
			json_builder_add_boolean_value(b, active > 0);
		}
		json_builder_end_object(b);
	}
	json_builder_end_array(b);

	json_builder_set_member_name(b, "windows");
	windows = json_array_new();
	for (l = app->clients; l != NULL; l = l->next)
		hop_hooks_describe((HopClient *)l->data, windows);
	wn = json_node_new(JSON_NODE_ARRAY);
	json_node_take_array(wn, windows);
	json_builder_add_value(b, wn);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}
