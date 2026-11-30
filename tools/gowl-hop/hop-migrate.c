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
 * hop-migrate.c - moving every application connection to another
 * compositor.
 *
 * All or nothing, in two halves:
 *
 *   build   for each client, a new connection; a check that it offers
 *           every global the application uses; every live object made
 *           again from its record (hop_materialize, dependencies first,
 *           objects the application destroyed but whose products
 *           remain -- a pool, a positioner -- made as temporary
 *           "ghosts"); then the hooks' ordered part (first commit,
 *           configure, ack, buffers).  Events the new compositor sends
 *           meanwhile are held.  The application is not read: its
 *           record cannot change under the rebuild.
 *
 *   swap    only when every client built: the old compositor's focus
 *           and outputs leave, proxies are exchanged, the held events
 *           are delivered, the old connection is closed.
 *
 * Any failure in the build -- the new compositor dies, errors, or does
 * not answer by the deadline -- throws the new connections away and
 * leaves the application exactly where it was.
 */

#include "hop.h"

#include <wayland-client-protocol.h>
#include <string.h>
#include <sys/sysmacros.h>

struct _HopMigration {
	HopClient *client;
	HopConn   *conn;
	GList     *visited;   /* HopObject* (ref): flags to reset */
	GList     *ghosts;    /* HopObject* (ref): made without a resource */
};

/*
 * replay_log:
 * @mig: the migration
 * @obj: an object made on the connection @mig builds
 *
 * Sends its recorded state there, once.
 */
static void
replay_log(
	HopMigration *mig,
	HopObject    *obj
){
	GList *l;

	if (obj->log_replayed)
		return;
	obj->log_replayed = TRUE;
	for (l = obj->log.head; l != NULL; l = l->next) {
		HopCall *c;

		c = (HopCall *)l->data;
		hop_marshal(obj, mig, c->opcode, c->args, NULL);
	}
}

/**
 * hop_materialize:
 * @mig: the migration
 * @obj: an object of @mig's client
 *
 * Makes @obj on the connection @mig builds, if it can exist there:
 * first its parent and every object its creation names, then its
 * creation, then its recorded state.  Objects that cannot exist there
 * (an output of the old compositor, an object an event made, one the
 * application destroyed that nothing needs) yield NULL and become dead
 * at the swap.
 *
 * Returns: (transfer none) (nullable): its proxy there.
 */
struct wl_proxy *
hop_materialize(
	HopMigration *mig,
	HopObject    *obj
){
	const HopHooks *hooks;

	if (obj == NULL || obj->client != mig->client)
		return NULL;
	if (obj->next_proxy != NULL)
		return obj->next_proxy;
	if (obj->materialized)
		return NULL;
	obj->materialized = TRUE;
	mig->visited = g_list_prepend(mig->visited, hop_object_ref(obj));

	hooks = obj->info->hooks;
	if (obj->dead || obj->event_created || obj->overflow)
		return NULL;
	if (obj->resource == NULL && obj->global == NULL
	    && (hooks == NULL || !hooks->ghostable))
		return NULL;
	if (hop_hooks_skip_rebuild(obj))
		return NULL;
	if (hop_hooks_lacks_capability(obj, mig->conn))
		return NULL;

	if (obj->global != NULL) {
		HopUpGlobal *ug;
		struct wl_proxy *p;

		if (obj->global->per_conn)
			return NULL;
		ug = hop_conn_find_global(mig->conn, obj->info->name);
		if (ug == NULL || ug->version < obj->version)
			return NULL;
		p = (struct wl_proxy *)wl_registry_bind(mig->conn->registry, ug->name,
		                                        obj->info->iface,
		                                        obj->version);
		hop_object_attach_proxy(obj, p, TRUE);
	} else if (obj->parent != NULL && obj->create_args != NULL) {
		if (hop_materialize(mig, obj->parent) == NULL)
			return NULL;
		if (!hop_marshal(obj->parent, mig, obj->create_opcode,
		                 obj->create_args, obj))
			return NULL;
	} else {
		return NULL;
	}
	if (obj->next_proxy == NULL)
		return NULL;
	if (obj->resource == NULL)
		mig->ghosts = g_list_prepend(mig->ghosts, hop_object_ref(obj));

	/* its state, in the order it was set -- or, for an object whose
	 * state needs what it created (an xdg_surface needs its role),
	 * once that exists: replayed below by the child */
	if (hooks == NULL || !hooks->log_after_child)
		replay_log(mig, obj);
	if (obj->parent != NULL && obj->parent->info->hooks != NULL
	    && obj->parent->info->hooks->log_after_child
	    && obj->parent->next_proxy != NULL)
		replay_log(mig, obj->parent);
	return obj->next_proxy;
}

/*
 * preflight:
 * @client: a client
 * @conn: the connection to move it to
 * @error: return location for an error
 *
 * The new compositor must offer every global the application bound,
 * at least at the version it bound.
 *
 * Returns: TRUE when it does.
 */
static gboolean
preflight(
	HopClient *client,
	HopConn   *conn,
	GError   **error
){
	GList *l;
	guint i;

	for (i = 0; i < client->globals->len; i++) {
		HopGlobal *g;
		HopUpGlobal *ug;

		g = (HopGlobal *)g_ptr_array_index(client->globals, i);
		if (g->per_conn || g->bound_max == 0)
			continue;
		ug = hop_conn_find_global(conn, g->info->name);
		if (ug == NULL) {
			g_set_error(error, HOP_ERROR, HOP_ERROR_REFUSED,
			            "%s has no %s, which the application uses",
			            conn->target, g->info->name);
			return FALSE;
		}
		if (ug->version < g->bound_max) {
			g_set_error(error, HOP_ERROR, HOP_ERROR_REFUSED,
			            "%s has %s version %u; the application uses %u",
			            conn->target, g->info->name, ug->version,
			            g->bound_max);
			return FALSE;
		}
	}
	for (l = client->objects.head; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->overflow && !obj->dead) {
			g_set_error(error, HOP_ERROR, HOP_ERROR_REFUSED,
			            "%s@%u has too much state to move",
			            obj->info->name, obj->app_id);
			return FALSE;
		}
	}
	return TRUE;
}

/*
 * mig_reset:
 * @mig: (transfer full): a finished migration
 *
 * Clears the rebuild's marks.  Ghost proxies are already gone.
 */
static void
mig_free(
	HopMigration *mig
){
	GList *l;

	for (l = mig->visited; l != NULL; l = l->next) {
		((HopObject *)l->data)->materialized = FALSE;
		((HopObject *)l->data)->log_replayed = FALSE;
	}
	g_list_free_full(mig->visited, (GDestroyNotify)hop_object_unref);
	g_list_free_full(mig->ghosts, (GDestroyNotify)hop_object_unref);
	g_free(mig);
}

/*
 * mig_abort:
 * @mig: (transfer full): a migration that will not complete
 *
 * Every proxy it made goes; the client stays on its connection.
 */
static void
mig_abort(
	HopMigration *mig
){
	HopClient *client;
	GList *l;

	client = mig->client;
	for (l = client->objects.head; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->next_proxy != NULL) {
			wl_proxy_destroy(obj->next_proxy);
			obj->next_proxy = NULL;
		}
	}
	for (l = mig->ghosts; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->next_proxy != NULL) {
			wl_proxy_destroy(obj->next_proxy);
			obj->next_proxy = NULL;
		}
	}
	hop_hooks_abort(client);
	hop_inhibit_abort(client);
	if (client->next_conn == mig->conn)
		client->next_conn = NULL;
	hop_conn_free(mig->conn);
	mig_free(mig);
}

/*
 * build:
 * @mig: a migration whose connection is open
 * @deadline: monotonic time (µs)
 * @error: return location for an error
 *
 * Returns: TRUE when the client is ready to swap.
 */
static gboolean
build(
	HopMigration *mig,
	gint64        deadline,
	GError      **error
){
	const gchar *stall;
	GList *objs;
	GList *l;

	/* every live object, in creation order */
	objs = g_list_copy(mig->client->objects.head);
	for (l = objs; l != NULL; l = l->next)
		hop_materialize(mig, (HopObject *)l->data);
	g_list_free(objs);

	if (!hop_conn_roundtrip(mig->conn, deadline, error))
		return FALSE;

	/* tests stop here to kill the target in the middle of a rebuild */
	stall = g_getenv("GOWL_HOP_TEST_STALL_MS");
	if (stall != NULL)
		g_usleep((gulong)g_ascii_strtoull(stall, NULL, 10) * 1000);

	if (!hop_hooks_rebuild(mig->client, mig->conn, mig, deadline, error))
		return FALSE;
	hop_inhibit_build(mig->client, mig->conn);

	/* temporaries are not needed once what they made exists */
	for (l = mig->ghosts; l != NULL; l = l->next)
		hop_object_discard_proxy((HopObject *)l->data, TRUE);

	return hop_conn_roundtrip(mig->conn, deadline, error);
}

/*
 * swap:
 * @mig: (transfer full): a built migration
 *
 * The client moves.  Nothing here can fail.
 */
static void
swap(
	HopMigration *mig
){
	HopClient *client;
	HopConn *old;
	HopConn *conn;
	GPtrArray *stale;
	GList *l;
	guint i;

	client = mig->client;
	conn = mig->conn;
	old = client->conn;

	/* what the old compositor would have said on its way out */
	hop_hooks_before_swap(client);

	for (l = client->objects.head; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->proxy != NULL)
			wl_proxy_destroy(obj->proxy);
		obj->proxy = obj->next_proxy;
		obj->next_proxy = NULL;
		if (obj->proxy == NULL)
			obj->dead = TRUE;
	}

	/* the old outputs go; stable globals follow the new versions */
	stale = g_ptr_array_new();
	for (i = 0; i < client->globals->len; i++) {
		HopGlobal *g;
		HopUpGlobal *ug;

		g = (HopGlobal *)g_ptr_array_index(client->globals, i);
		if (g->removed)
			continue;
		if (g->per_conn) {
			hop_client_remove_global(client, g);
			g->conn = NULL;
			continue;
		}
		ug = hop_conn_find_global(conn, g->info->name);
		if (ug == NULL || ug->version < g->version)
			g_ptr_array_add(stale, g);
	}
	for (i = 0; i < stale->len; i++) {
		HopGlobal *g;
		HopUpGlobal *ug;

		g = (HopGlobal *)g_ptr_array_index(stale, i);
		ug = hop_conn_find_global(conn, g->info->name);
		hop_client_remove_global(client, g);
		if (ug != NULL)
			hop_client_add_global(client, g->info,
			                      hop_policy_offer_version(g->info, ug->version),
			                      NULL, 0);
	}
	g_ptr_array_unref(stale);

	hop_inhibit_swap(client, TRUE);
	client->conn = conn;
	client->next_conn = NULL;
	client->conn_gen++;
	conn->building = FALSE;
	if (old != NULL)
		hop_conn_free(old);
	hop_conn_watch(conn);

	/* the new outputs */
	for (i = 0; i < conn->globals->len; i++) {
		HopUpGlobal *ug;

		ug = (HopUpGlobal *)g_ptr_array_index(conn->globals, i);
		if (!ug->removed)
			hop_conn_global_added(conn, ug);
	}

	hop_hooks_after_swap(client);

	/* what the new compositor said while it was being built */
	while (conn->held.head != NULL) {
		HopHeld *h;

		h = (HopHeld *)g_queue_pop_head(&conn->held);
		hop_deliver_event(h->obj, h->opcode, h->args);
		hop_args_free(h->args);
		hop_object_unref(h->obj);
		g_free(h);
	}
	hop_hooks_after_held(client);
	mig_free(mig);
}

/*
 * gpu_check:
 * @app: the process
 * @target: where it would move
 * @deadline: monotonic time (µs)
 * @error: return location for an error
 *
 * A program with dmabufs (or the means to make them) moves only to a
 * compositor on the same render device: its buffers are memory of one
 * GPU, and its driver allocated them for that GPU.  The device in use
 * is known from the feedback the program has received, or asked of
 * the current compositor; a compositor that does not say is trusted.
 *
 * Returns: TRUE when the move may go ahead.
 */
static gboolean
gpu_check(
	HopApp      *app,
	const gchar *target,
	gint64       deadline,
	GError     **error
){
	g_autoptr(GError) ignored = NULL;
	gboolean uses;
	guint64 here;
	guint64 there;
	GList *l;

	uses = FALSE;
	for (l = app->clients; l != NULL && !uses; l = l->next)
		uses = hop_hooks_uses_gpu((HopClient *)l->data);
	if (!uses)
		return TRUE;

	here = app->gpu_dev;
	if (!app->gpu_known) {
		if (app->detached
		    || !hop_conn_probe_gpu(app->target, deadline, &here, &ignored))
			return TRUE;
	}
	g_clear_error(&ignored);
	if (!hop_conn_probe_gpu(target, deadline, &there, &ignored))
		return TRUE;
	if (here != there) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_REFUSED,
		            "%s renders on device %u:%u, the program's buffers are "
		            "on %u:%u: GPU buffers cannot move between GPUs", target,
		            major((dev_t)there), minor((dev_t)there),
		            major((dev_t)here), minor((dev_t)here));
		return FALSE;
	}
	return TRUE;
}

/**
 * hop_app_migrate:
 * @app: the process
 * @target: the display to move every application connection to
 * @timeout_ms: how long the whole build may take
 * @error: return location for an error
 *
 * Returns: TRUE when every connection is on @target; FALSE when none
 *   moved.
 */
gboolean
hop_app_migrate(
	HopApp      *app,
	const gchar *target,
	gint         timeout_ms,
	GError     **error
){
	GList *migs;
	GList *l;
	gint64 deadline;
	gint64 started;
	gboolean ok;

	if (app->migrating) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_REFUSED,
		            "a migration is already running");
		return FALSE;
	}
	if (!app->detached && g_strcmp0(target, app->target) == 0) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_REFUSED,
		            "already on %s", target);
		return FALSE;
	}
	if (timeout_ms <= 0)
		timeout_ms = HOP_DEFAULT_TIMEOUT_MS;
	timeout_ms = MIN(timeout_ms, HOP_MAX_TIMEOUT_MS);
	started = g_get_monotonic_time();
	deadline = started + (gint64)timeout_ms * 1000;

	/* GPU buffers live on one device: they do not move to another */
	if (!gpu_check(app, target, deadline, error))
		return FALSE;

	app->migrating = TRUE;
	hop_app_flush(app);

	/* build every client; stop at the first that cannot */
	migs = NULL;
	ok = TRUE;
	for (l = app->clients; l != NULL && ok; l = l->next) {
		HopClient *client;
		HopMigration *mig;
		HopConn *conn;

		client = (HopClient *)l->data;
		conn = hop_conn_new(client, target, TRUE, deadline, error);
		if (conn == NULL) {
			ok = FALSE;
			break;
		}
		mig = g_new0(HopMigration, 1);
		mig->client = client;
		mig->conn = conn;
		client->next_conn = conn;
		migs = g_list_append(migs, mig);
		ok = preflight(client, conn, error) && build(mig, deadline, error);
	}

	if (!ok) {
		for (l = migs; l != NULL; l = l->next)
			mig_abort((HopMigration *)l->data);
		g_list_free(migs);
		app->migrating = FALSE;
		g_free(app->last_error);
		app->last_error = g_strdup(error != NULL && *error != NULL
		                           ? (*error)->message : "failed");
		g_printerr("gowl-hop: migration to %s failed: %s\n", target,
		           app->last_error);
		hop_app_flush(app);
		return FALSE;
	}

	for (l = migs; l != NULL; l = l->next)
		swap((HopMigration *)l->data);
	g_list_free(migs);

	g_free(app->target);
	app->target = g_strdup(target);
	app->detached = FALSE;
	if (app->orphan_timer != 0) {
		g_source_remove(app->orphan_timer);
		app->orphan_timer = 0;
	}
	app->migrating = FALSE;
	app->migrations++;
	g_free(app->last_error);
	app->last_error = NULL;
	hop_app_flush(app);
	g_printerr("gowl-hop: moved to %s in %" G_GINT64_FORMAT " ms\n", target,
	           (g_get_monotonic_time() - started) / 1000);
	return TRUE;
}
