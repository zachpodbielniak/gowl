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
 * hop-inhibit.c - `run --inhibit-shortcuts': the compositor's keys go to
 * the program while one of its windows has the keyboard.
 *
 * Meant for a whole nested session (a gowl on the Wayland backend,
 * hopped as one program): Super+1 should switch the NESTED session's
 * tag, not the host's.  gowl-hop asks for that itself, with
 * keyboard-shortcuts-inhibit-v1, on every toplevel the program makes --
 * so it works whatever is nested, and it moves with the program.
 *
 * Focus is the compositor's business, not gowl-hop's: the protocol
 * grants an inhibitor only while its surface holds the keyboard (gowl:
 * gowl_shortcuts_inhibit_sync() on every focus change), so the host's
 * keys come back the moment another window is focused, and the host's
 * own escape hatches stay its own.  gowl-hop only keeps one inhibitor
 * per toplevel on whichever compositor the program is on, and counts
 * the ones the compositor says are active (hop.status).
 *
 * These are gowl-hop's own objects on the upstream connection, not the
 * program's: they are made from gowl-hop's own bind of the manager and
 * of the seat on that connection, and rebuilt by a migration after the
 * program's surfaces are.
 */

#include "hop.h"

#include <string.h>
#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"

typedef struct {
	guint32                                   magic;
	HopClient                                *client;
	HopObject                                *surface; /* wl_surface (ref) */
	struct zwp_keyboard_shortcuts_inhibitor_v1 *proxy;
	struct zwp_keyboard_shortcuts_inhibitor_v1 *next;
	gboolean                                  active;
	gboolean                                  next_active; /* said by `next' */
} HopInhibit;

static void
on_active(
	void                                       *data,
	struct zwp_keyboard_shortcuts_inhibitor_v1 *inh
){
	HopInhibit *i;

	i = (HopInhibit *)data;
	/* one being built may hear it first: it counts from the swap */
	if (inh == i->next) {
		i->next_active = TRUE;
		return;
	}
	if (inh != i->proxy)
		return;
	i->active = TRUE;
	hop_log("shortcuts inhibited for %s@%u\n", i->surface->info->name,
	        i->surface->app_id);
}

static void
on_inactive(
	void                                       *data,
	struct zwp_keyboard_shortcuts_inhibitor_v1 *inh
){
	HopInhibit *i;

	i = (HopInhibit *)data;
	if (inh == i->next) {
		i->next_active = FALSE;
		return;
	}
	if (inh != i->proxy)
		return;
	i->active = FALSE;
	hop_log("shortcuts back to the compositor\n");
}

static const struct zwp_keyboard_shortcuts_inhibitor_v1_listener listener = {
	on_active,
	on_inactive
};

/*
 * conn_manager:
 * @conn: a connection
 *
 * Binds gowl-hop's own manager and seat there, once.
 *
 * Returns: TRUE when both exist.
 */
static gboolean
conn_manager(
	HopConn *conn
){
	HopUpGlobal *m;
	HopUpGlobal *s;

	if (conn->inhibit_mgr != NULL && conn->inhibit_seat != NULL)
		return TRUE;
	m = hop_conn_find_global(conn,
		zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name);
	s = hop_conn_find_global(conn, wl_seat_interface.name);
	if (m == NULL || s == NULL) {
		hop_log("%s cannot inhibit shortcuts (no %s)\n", conn->target,
		        m == NULL ? "keyboard-shortcuts-inhibit" : "seat");
		return FALSE;
	}
	conn->inhibit_mgr = wl_registry_bind(conn->registry, m->name,
		&zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
	conn->inhibit_seat = wl_registry_bind(conn->registry, s->name,
	                                      &wl_seat_interface, 1);
	return TRUE;
}

/*
 * make_on:
 * @i: an inhibitor record
 * @conn: the connection to make it on
 * @surface: the surface's proxy there
 *
 * Returns: (transfer full) (nullable): the inhibitor.
 */
static struct zwp_keyboard_shortcuts_inhibitor_v1 *
make_on(
	HopInhibit      *i,
	HopConn         *conn,
	struct wl_proxy *surface
){
	struct zwp_keyboard_shortcuts_inhibitor_v1 *p;

	if (surface == NULL || !conn_manager(conn))
		return NULL;
	p = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
		(struct zwp_keyboard_shortcuts_inhibit_manager_v1 *)conn->inhibit_mgr,
		(struct wl_surface *)surface, (struct wl_seat *)conn->inhibit_seat);
	zwp_keyboard_shortcuts_inhibitor_v1_add_listener(p, &listener, i);
	return p;
}

/**
 * hop_inhibit_track:
 * @client: a client
 * @surface: a surface that just became a toplevel
 *
 * With --inhibit-shortcuts, asks for an inhibitor on it.
 */
void
hop_inhibit_track(
	HopClient *client,
	HopObject *surface
){
	HopInhibit *i;
	GList *l;

	if (!client->app->inhibit_shortcuts || surface == NULL)
		return;
	for (l = client->inhibitors; l != NULL; l = l->next) {
		if (((HopInhibit *)l->data)->surface == surface)
			return;
	}
	i = g_new0(HopInhibit, 1);
	i->magic = HOP_OTHER_MAGIC;
	i->client = client;
	i->surface = hop_object_ref(surface);
	if (client->conn != NULL)
		i->proxy = make_on(i, client->conn, surface->proxy);
	client->inhibitors = g_list_append(client->inhibitors, i);
}

static void
inhibit_free(
	HopInhibit *i
){
	if (i->proxy != NULL)
		zwp_keyboard_shortcuts_inhibitor_v1_destroy(i->proxy);
	if (i->next != NULL)
		zwp_keyboard_shortcuts_inhibitor_v1_destroy(i->next);
	hop_object_unref(i->surface);
	i->magic = 0;
	g_free(i);
}

/**
 * hop_inhibit_forget:
 * @surface: a surface the program destroyed
 *
 * Its inhibitor goes too (before the surface's own proxy does).
 */
void
hop_inhibit_forget(
	HopObject *surface
){
	HopClient *client;
	GList *l;

	client = surface->client;
	for (l = client->inhibitors; l != NULL; l = l->next) {
		HopInhibit *i;

		i = (HopInhibit *)l->data;
		if (i->surface == surface) {
			client->inhibitors = g_list_delete_link(client->inhibitors, l);
			inhibit_free(i);
			return;
		}
	}
}

/**
 * hop_inhibit_build:
 * @client: a client being migrated
 * @conn: the connection being built (its surfaces already made)
 */
void
hop_inhibit_build(
	HopClient *client,
	HopConn   *conn
){
	GList *l;

	for (l = client->inhibitors; l != NULL; l = l->next) {
		HopInhibit *i;

		i = (HopInhibit *)l->data;
		i->next = make_on(i, conn, i->surface->next_proxy);
	}
}

/**
 * hop_inhibit_swap:
 * @client: a client about to leave its connection
 * @moving: TRUE at a migration's swap, FALSE when the compositor died
 *
 * The old inhibitors go (before the old connection does); the ones
 * built on the new connection take their place.
 */
void
hop_inhibit_swap(
	HopClient *client,
	gboolean   moving
){
	GList *l;

	for (l = client->inhibitors; l != NULL; l = l->next) {
		HopInhibit *i;

		i = (HopInhibit *)l->data;
		if (i->proxy != NULL)
			zwp_keyboard_shortcuts_inhibitor_v1_destroy(i->proxy);
		i->proxy = moving ? i->next : NULL;
		i->active = moving && i->next != NULL && i->next_active;
		i->next = NULL;
		i->next_active = FALSE;
	}
}

/**
 * hop_inhibit_abort:
 * @client: a client whose migration failed
 */
void
hop_inhibit_abort(
	HopClient *client
){
	GList *l;

	for (l = client->inhibitors; l != NULL; l = l->next) {
		HopInhibit *i;

		i = (HopInhibit *)l->data;
		if (i->next != NULL)
			zwp_keyboard_shortcuts_inhibitor_v1_destroy(i->next);
		i->next = NULL;
		i->next_active = FALSE;
	}
}

/**
 * hop_inhibit_free_all:
 * @client: a client going away
 */
void
hop_inhibit_free_all(
	HopClient *client
){
	g_list_free_full(client->inhibitors, (GDestroyNotify)inhibit_free);
	client->inhibitors = NULL;
}

/**
 * hop_inhibit_count:
 * @client: a client
 * @active: (out): how many the compositor granted right now
 *
 * Returns: how many toplevels have an inhibitor.
 */
guint
hop_inhibit_count(
	HopClient *client,
	guint     *active
){
	GList *l;
	guint n;

	n = 0;
	*active = 0;
	for (l = client->inhibitors; l != NULL; l = l->next) {
		HopInhibit *i;

		i = (HopInhibit *)l->data;
		if (i->proxy != NULL)
			n++;
		if (i->proxy != NULL && i->active)
			(*active)++;
	}
	return n;
}

/**
 * hop_conn_drop_inhibit:
 * @conn: a connection about to close
 *
 * Destroys gowl-hop's own manager and seat there.
 */
void
hop_conn_drop_inhibit(
	HopConn *conn
){
	if (conn->inhibit_mgr != NULL)
		zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(
			(struct zwp_keyboard_shortcuts_inhibit_manager_v1 *)conn->inhibit_mgr);
	if (conn->inhibit_seat != NULL)
		wl_seat_destroy((struct wl_seat *)conn->inhibit_seat);
	conn->inhibit_mgr = NULL;
	conn->inhibit_seat = NULL;
}
