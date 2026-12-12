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
 *
 * Minimum-viable server implementation of `ext_workspace_v1`.
 *
 * Scope:
 *   - Single implicit workspace group per compositor (no per-output
 *     groups).
 *   - Workspaces advertised with: id, name, state (active or idle),
 *     capabilities (activate only).
 *   - Client requests honoured: commit (batching), stop, activate.
 *     deactivate/remove/assign are accepted but no-op — we don't
 *     expose those capabilities.
 *   - No coordinates advertised; bars that don't use them (waybar's
 *     default) work unchanged.
 *
 * The implementation tracks bound clients so workspace events reach
 * every taskbar without per-call enumeration, and connects the
 * three compositor workspace signals so events broadcast
 * automatically.
 *
 * Lifetimes.  A client may destroy any of its objects at any time, and
 * the compositor may go first, so nothing here keeps a pointer it
 * cannot tell is dead:
 *   - a workspace handle's user data is a GowlExtHandle (its client
 *     and workspace id); its destroy callback takes it out of the
 *     client's table, so a broadcast never reaches a freed resource;
 *   - the group's destroy callback clears GowlExtClient.group_resource;
 *   - when the manager resource goes (the client disconnected, or
 *     `stop' was answered with `finished', which destroys it), every
 *     handle and the group are detached from the GowlExtClient, which
 *     is then freed, and their later requests are ignored;
 *   - when the manager itself goes (compositor dispose), every bound
 *     GowlExtClient forgets it, because the clients' resources are only
 *     destroyed later, by wl_display_destroy_clients() in finalize.
 */

#include "gowl-ext-workspace.h"
#include "../core/gowl-compositor.h"
#include "../core/gowl-workspace.h"
#include "../interfaces/gowl-workspace-provider.h"
#include "ext-workspace-v1-protocol.h"

#include <wayland-server-core.h>

#include <stdio.h>
#include <string.h>

/* ---------------------------------------------------------------
 * Internal state.  The manager owns the wl_global + signal bridges
 * and a list of live client resources (one per bound manager).
 * --------------------------------------------------------------- */

typedef struct {
	/* NULL once the manager has been unregistered (compositor
	 * dispose); the client's resources outlive it until finalize. */
	GowlExtWorkspaceManager *manager;
	struct wl_resource      *manager_resource;
	/* NULL once the client destroyed the group handle. */
	struct wl_resource      *group_resource;
	/* workspace id -> GowlExtHandle* of a handle still alive and not
	 * yet removed.  Not owned: each resource owns its handle. */
	GHashTable              *workspace_resources;
	gboolean                 stopped;
} GowlExtClient;

/* The user data of one ext_workspace_handle_v1 resource, owned by it
 * and freed in its destroy callback. */
typedef struct {
	GowlExtClient      *ext_client; /* NULL once the manager resource is gone,
	                                 * or the workspace removed */
	struct wl_resource *resource;
	guint64             ws_id;
	gboolean            removed;    /* `removed' was sent: the workspace is gone */
} GowlExtHandle;

struct GowlExtWorkspaceManager {
	gpointer                  compositor;         /* GowlCompositor *    */
	struct wl_global         *global;
	GList                    *clients;            /* GowlExtClient* list */

	/* Signal handler ids so we can disconnect cleanly. */
	gulong                    sig_created;
	gulong                    sig_switched;
	gulong                    sig_destroyed;
};

/* ---------------------------------------------------------------
 * Workspace handle resource
 * --------------------------------------------------------------- */

static void
workspace_handle_destroy(struct wl_client   *client,
                          struct wl_resource *resource)
{
	(void)client;
	wl_resource_destroy(resource);
}

static void
workspace_handle_activate(struct wl_client   *client,
                           struct wl_resource *resource)
{
	GowlExtHandle                *handle;
	GowlExtWorkspaceManager      *mgr;
	GowlWorkspaceProvider        *provider;
	GowlWorkspace                *from;
	GowlWorkspace                *target;

	(void)client;

	/* The handle's user data is its GowlExtHandle.  This once read
	 * the workspace id (1, 2, ...) as a wl_resource pointer and
	 * dereferenced it: one `activate' from any bar was a SIGSEGV in
	 * the compositor, which under cmacs --gowl is the whole session. */
	handle = wl_resource_get_user_data(resource);
	if (handle == NULL || handle->removed || handle->ext_client == NULL)
		return;
	mgr = handle->ext_client->manager;
	if (mgr == NULL)
		return;

	provider = gowl_compositor_get_workspace_provider(
		(GowlCompositor *)mgr->compositor);
	if (provider == NULL)
		return;

	target = gowl_workspace_provider_lookup(provider, handle->ws_id);
	if (target == NULL)
		return;

	/* Batched: real switch happens in commit().  For simplicity
	 * in this minimum-viable impl we switch immediately; bars
	 * expect the switch to take effect promptly anyway.  The workspace
	 * being left is named in the signal, or no bar is ever told it
	 * stopped being active and two workspaces show as current. */
	from = gowl_workspace_provider_get_current(provider);
	if (gowl_workspace_provider_switch_to(provider, target))
		gowl_compositor_emit_workspace_switched(
			(GowlCompositor *)mgr->compositor,
			from, target);
}

static void
workspace_handle_noop_request(struct wl_client   *client,
                               struct wl_resource *resource)
{
	(void)client;
	(void)resource;
	/* deactivate / remove fall here — no capabilities advertised
	 * so most bars never call these.  If one does, we ignore the
	 * request; spec allows a compositor to reject operations it
	 * didn't advertise capabilities for. */
}

static void
workspace_handle_assign(struct wl_client   *client,
                         struct wl_resource *resource,
                         struct wl_resource *group)
{
	(void)client;
	(void)resource;
	(void)group;
	/* We only have one implicit group; assign is a no-op. */
}

static const struct ext_workspace_handle_v1_interface
workspace_handle_impl = {
	.destroy     = workspace_handle_destroy,
	.activate    = workspace_handle_activate,
	.deactivate  = workspace_handle_noop_request,
	.assign      = workspace_handle_assign,
	.remove      = workspace_handle_noop_request,
};

static void
workspace_handle_resource_destroy(struct wl_resource *resource)
{
	GowlExtHandle *handle = wl_resource_get_user_data(resource);
	GowlExtClient *ext_client;

	if (handle == NULL)
		return;

	/* Out of the client's table, so no later broadcast (a switch, a
	 * removal) posts an event on this freed resource.  Only if the
	 * table still names THIS handle: a removed workspace's entry is
	 * already gone. */
	ext_client = handle->ext_client;
	if (ext_client != NULL && ext_client->workspace_resources != NULL
	    && g_hash_table_lookup(ext_client->workspace_resources,
	                           &handle->ws_id) == handle)
		g_hash_table_remove(ext_client->workspace_resources,
		                    &handle->ws_id);
	g_free(handle);
}

/* Allocate a workspace_handle_v1 resource and emit its initial
 * events (id + name + state + capabilities). */
static struct wl_resource *
send_workspace_handle(GowlExtClient *ext_client,
                       GowlWorkspace *ws,
                       guint32        workspace_version)
{
	struct wl_resource *handle;
	GowlExtHandle      *data;
	const gchar        *name;
	guint64             ws_id;
	gchar               id_buf[32];

	ws_id = gowl_workspace_get_id(ws);
	handle = wl_resource_create(
		wl_resource_get_client(ext_client->manager_resource),
		&ext_workspace_handle_v1_interface,
		workspace_version,
		0);
	if (handle == NULL)
		return NULL;
	data = g_new0(GowlExtHandle, 1);
	data->ext_client = ext_client;
	data->resource   = handle;
	data->ws_id      = ws_id;
	wl_resource_set_implementation(handle,
	                                &workspace_handle_impl,
	                                data,
	                                workspace_handle_resource_destroy);

	ext_workspace_manager_v1_send_workspace(
		ext_client->manager_resource, handle);

	/* Group membership: send workspace_enter on the group. */
	if (ext_client->group_resource != NULL)
		ext_workspace_group_handle_v1_send_workspace_enter(
			ext_client->group_resource, handle);

	/* id: human-readable string form of the numeric workspace id. */
	snprintf(id_buf, sizeof(id_buf), "%" G_GUINT64_FORMAT, ws_id);
	ext_workspace_handle_v1_send_id(handle, id_buf);

	/* name (defaults to the id if the workspace has none). */
	name = gowl_workspace_get_name(ws);
	ext_workspace_handle_v1_send_name(handle,
	                                   name != NULL ? name : id_buf);

	/* capabilities: activate only. */
	ext_workspace_handle_v1_send_capabilities(
		handle,
		EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE);

	g_hash_table_insert(ext_client->workspace_resources,
	                    g_memdup2(&ws_id, sizeof(ws_id)),
	                    data);
	return handle;
}

static void
send_workspace_state(struct wl_resource *handle, gboolean active)
{
	ext_workspace_handle_v1_send_state(
		handle,
		active
		? EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE
		: 0);
}

/* ---------------------------------------------------------------
 * Group handle resource
 * --------------------------------------------------------------- */

static void
group_handle_create_workspace(struct wl_client   *client,
                               struct wl_resource *resource,
                               const char         *workspace_name)
{
	(void)client;
	(void)resource;
	(void)workspace_name;
	/* We don't advertise create_workspace capability; no-op. */
}

static void
group_handle_destroy(struct wl_client   *client,
                      struct wl_resource *resource)
{
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_workspace_group_handle_v1_interface
group_handle_impl = {
	.create_workspace = group_handle_create_workspace,
	.destroy          = group_handle_destroy,
};

static void
group_handle_resource_destroy(struct wl_resource *resource)
{
	GowlExtClient *ext_client = wl_resource_get_user_data(resource);

	/* The client let go of the group: no more workspace_enter or
	 * workspace_leave on it.  NULL user data means the manager
	 * resource went first and has already forgotten the group. */
	if (ext_client != NULL)
		ext_client->group_resource = NULL;
}

/* ---------------------------------------------------------------
 * Manager resource
 * --------------------------------------------------------------- */

static void
manager_commit(struct wl_client   *client,
                struct wl_resource *resource)
{
	(void)client;
	(void)resource;
	/* Batched requests already took effect inline; commit is a
	 * no-op in the simplified implementation.  The spec allows
	 * this — commit simply signals "I'm done queuing." */
}

static void
manager_stop(struct wl_client   *client,
              struct wl_resource *resource)
{
	GowlExtClient *ext_client;

	(void)client;

	ext_client = wl_resource_get_user_data(resource);
	if (ext_client == NULL || ext_client->stopped)
		return;
	ext_client->stopped = TRUE;

	/* `finished' is a destructor event: the spec has the server
	 * destroy the object right after sending it, which is also what
	 * gives the client its id back (delete_id).  The destroy callback
	 * frees the GowlExtClient and detaches its handles and group. */
	ext_workspace_manager_v1_send_finished(resource);
	wl_resource_destroy(resource);
}

static const struct ext_workspace_manager_v1_interface manager_impl = {
	.commit = manager_commit,
	.stop   = manager_stop,
};

static void
manager_resource_destroy(struct wl_resource *resource)
{
	GowlExtClient *ext_client = wl_resource_get_user_data(resource);
	GHashTableIter iter;
	gpointer       value;

	if (ext_client == NULL)
		return;

	/* The manager may already be gone (unregistered at dispose, while
	 * the clients' resources are only destroyed in finalize). */
	if (ext_client->manager != NULL)
		ext_client->manager->clients = g_list_remove(
			ext_client->manager->clients, ext_client);

	/* The client's workspace handles and group can outlive this
	 * resource (a client destroys them in any order, and on
	 * disconnect libwayland does too).  Detach them so their destroy
	 * callbacks and requests do not reach the GowlExtClient freed
	 * below. */
	if (ext_client->workspace_resources != NULL) {
		g_hash_table_iter_init(&iter, ext_client->workspace_resources);
		while (g_hash_table_iter_next(&iter, NULL, &value))
			((GowlExtHandle *)value)->ext_client = NULL;
	}
	if (ext_client->group_resource != NULL)
		wl_resource_set_user_data(ext_client->group_resource, NULL);

	g_clear_pointer(&ext_client->workspace_resources,
	                 g_hash_table_unref);
	g_free(ext_client);
}

/* Broadcast the entire current workspace set to a newly-bound
 * client, then fire `done`. */
static void
broadcast_initial(GowlExtClient *ext_client, guint32 version)
{
	GowlWorkspaceProvider *provider;
	GowlWorkspace         *current;
	GList                 *all, *it;

	provider = gowl_compositor_get_workspace_provider(
		(GowlCompositor *)ext_client->manager->compositor);

	/* Group: one implicit "all outputs" group. */
	ext_client->group_resource = wl_resource_create(
		wl_resource_get_client(ext_client->manager_resource),
		&ext_workspace_group_handle_v1_interface,
		version,
		0);
	if (ext_client->group_resource != NULL) {
		wl_resource_set_implementation(
			ext_client->group_resource,
			&group_handle_impl,
			ext_client,
			group_handle_resource_destroy);
		ext_workspace_manager_v1_send_workspace_group(
			ext_client->manager_resource,
			ext_client->group_resource);
		ext_workspace_group_handle_v1_send_capabilities(
			ext_client->group_resource, 0);
	}

	if (provider == NULL) {
		ext_workspace_manager_v1_send_done(
			ext_client->manager_resource);
		return;
	}

	current = gowl_workspace_provider_get_current(provider);
	all = gowl_workspace_provider_list(provider);
	for (it = all; it != NULL; it = it->next) {
		GowlWorkspace      *ws = GOWL_WORKSPACE(it->data);
		struct wl_resource *handle;

		handle = send_workspace_handle(ext_client, ws, version);
		if (handle != NULL)
			send_workspace_state(handle, ws == current);
	}
	g_list_free(all);

	ext_workspace_manager_v1_send_done(ext_client->manager_resource);
}

static void
manager_bind(struct wl_client *client, void *data,
              guint32 version, guint32 id)
{
	GowlExtWorkspaceManager *mgr = data;
	GowlExtClient           *ext_client;
	struct wl_resource      *resource;

	resource = wl_resource_create(client,
	                              &ext_workspace_manager_v1_interface,
	                              (gint)version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	ext_client = g_new0(GowlExtClient, 1);
	ext_client->manager             = mgr;
	ext_client->manager_resource    = resource;
	ext_client->group_resource      = NULL;
	ext_client->workspace_resources = g_hash_table_new_full(
		g_int64_hash, g_int64_equal, g_free, NULL);
	ext_client->stopped             = FALSE;

	wl_resource_set_implementation(resource, &manager_impl,
	                                ext_client,
	                                manager_resource_destroy);

	mgr->clients = g_list_prepend(mgr->clients, ext_client);

	broadcast_initial(ext_client, (guint32)version);
}

/* ---------------------------------------------------------------
 * Signal bridges from GowlCompositor → protocol broadcasts
 * --------------------------------------------------------------- */

static void
on_workspace_created(GowlCompositor *compositor,
                      GowlWorkspace  *ws,
                      gpointer        user_data)
{
	GowlExtWorkspaceManager *mgr = user_data;
	GowlWorkspaceProvider   *provider;
	gboolean                 active;
	GList                   *it;

	(void)compositor;

	/* A new workspace can be the active one -- the provider makes the
	 * first workspace current as it creates it -- and a bar must hear
	 * that, or it shows no workspace active until the next switch. */
	provider = gowl_compositor_get_workspace_provider(
		(GowlCompositor *)mgr->compositor);
	active = provider != NULL
	         && gowl_workspace_provider_get_current(provider) == ws;

	for (it = mgr->clients; it != NULL; it = it->next) {
		GowlExtClient      *ext_client = it->data;
		guint32             version;
		struct wl_resource *handle;

		if (ext_client->stopped)
			continue;
		version = wl_resource_get_version(
			ext_client->manager_resource);
		handle = send_workspace_handle(ext_client, ws, version);
		if (handle != NULL)
			send_workspace_state(handle, active);
		ext_workspace_manager_v1_send_done(
			ext_client->manager_resource);
	}
}

static void
on_workspace_switched(GowlCompositor *compositor,
                       GowlWorkspace  *from,
                       GowlWorkspace  *to,
                       gpointer        user_data)
{
	GowlExtWorkspaceManager *mgr = user_data;
	GList                   *it;

	(void)compositor;

	for (it = mgr->clients; it != NULL; it = it->next) {
		GowlExtClient      *ext_client = it->data;
		GowlExtHandle      *handle;

		if (ext_client->stopped)
			continue;

		if (from != NULL) {
			guint64 id = gowl_workspace_get_id(from);
			handle = g_hash_table_lookup(
				ext_client->workspace_resources, &id);
			if (handle != NULL)
				send_workspace_state(handle->resource, FALSE);
		}
		if (to != NULL) {
			guint64 id = gowl_workspace_get_id(to);
			handle = g_hash_table_lookup(
				ext_client->workspace_resources, &id);
			if (handle != NULL)
				send_workspace_state(handle->resource, TRUE);
		}
		ext_workspace_manager_v1_send_done(
			ext_client->manager_resource);
	}
}

static void
on_workspace_destroyed(GowlCompositor *compositor,
                        GowlWorkspace  *ws,
                        gpointer        user_data)
{
	GowlExtWorkspaceManager *mgr = user_data;
	GList                   *it;
	guint64                  id  = gowl_workspace_get_id(ws);

	(void)compositor;

	for (it = mgr->clients; it != NULL; it = it->next) {
		GowlExtClient      *ext_client = it->data;
		GowlExtHandle      *handle;

		if (ext_client->stopped)
			continue;

		handle = g_hash_table_lookup(
			ext_client->workspace_resources, &id);
		if (handle == NULL)
			continue;

		/* The spec only allows removing a workspace that belongs to
		 * no group, so it leaves the group first.  The handle itself
		 * lives on until the client destroys it; from here its
		 * requests are ignored and nothing more is sent on it. */
		if (ext_client->group_resource != NULL)
			ext_workspace_group_handle_v1_send_workspace_leave(
				ext_client->group_resource, handle->resource);
		ext_workspace_handle_v1_send_removed(handle->resource);
		/* Out of the table, so the client forgets it too: the
		 * manager resource's destroy detaches only the handles in
		 * the table, and this one's destroy callback may run after
		 * the GowlExtClient is freed. */
		handle->removed = TRUE;
		handle->ext_client = NULL;
		g_hash_table_remove(ext_client->workspace_resources, &id);
		ext_workspace_manager_v1_send_done(
			ext_client->manager_resource);
	}
}

/* ---------------------------------------------------------------
 * Public API
 * --------------------------------------------------------------- */

GowlExtWorkspaceManager *
gowl_ext_workspace_manager_register(gpointer            compositor,
                                     struct wl_display *display)
{
	GowlExtWorkspaceManager *mgr;

	g_return_val_if_fail(compositor != NULL, NULL);
	g_return_val_if_fail(display    != NULL, NULL);

	mgr = g_new0(GowlExtWorkspaceManager, 1);
	mgr->compositor = compositor;
	mgr->clients    = NULL;

	mgr->global = wl_global_create(
		display,
		&ext_workspace_manager_v1_interface,
		1,
		mgr,
		manager_bind);
	if (mgr->global == NULL) {
		g_free(mgr);
		return NULL;
	}

	mgr->sig_created = g_signal_connect(
		compositor, "workspace-created",
		G_CALLBACK(on_workspace_created), mgr);
	mgr->sig_switched = g_signal_connect(
		compositor, "workspace-switched",
		G_CALLBACK(on_workspace_switched), mgr);
	mgr->sig_destroyed = g_signal_connect(
		compositor, "workspace-destroyed",
		G_CALLBACK(on_workspace_destroyed), mgr);

	return mgr;
}

void
gowl_ext_workspace_manager_unregister(GowlExtWorkspaceManager *self)
{
	GList *it;

	if (self == NULL)
		return;

	if (self->sig_created != 0)
		g_signal_handler_disconnect(self->compositor,
		                             self->sig_created);
	if (self->sig_switched != 0)
		g_signal_handler_disconnect(self->compositor,
		                             self->sig_switched);
	if (self->sig_destroyed != 0)
		g_signal_handler_disconnect(self->compositor,
		                             self->sig_destroyed);

	if (self->global != NULL)
		wl_global_destroy(self->global);

	/* Bound clients still hold manager resources whose GowlExtClient
	 * points here, and they are destroyed only later (the compositor
	 * unregisters this at dispose; wl_display_destroy_clients() runs in
	 * finalize).  Their destroy callback used to unlink themselves
	 * from this freed struct.  Make each forget the manager instead;
	 * the callback checks, and requests on them become no-ops. */
	for (it = self->clients; it != NULL; it = it->next)
		((GowlExtClient *)it->data)->manager = NULL;
	g_list_free(self->clients);
	self->clients = NULL;
	g_free(self);
}
