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
 * hop-object.c - the generic forwarder.
 *
 * Every application object is a HopObject with a libwayland dispatcher
 * on both ends: requests arrive in hop_request_dispatch() as an
 * argument array, are recorded, and are marshalled to the upstream
 * proxy with wl_proxy_marshal_array_flags(); events arrive in
 * hop_event_dispatch() and are posted to the resource with
 * wl_resource_post_event_array().  Nothing here knows any interface:
 * what a message means comes from the generated table (destructor,
 * creates an object, setter slot) and from the hooks hop-hooks.c
 * installs.
 *
 * Three object states matter:
 *   - live:    resource and proxy on the current connection;
 *   - detached: no connection right now (the upstream died), recorded
 *              and waiting for a migration;
 *   - dead:    tied to a connection that is gone (an output of the old
 *              compositor, a data offer it made): requests to it are
 *              swallowed until the application destroys it.
 */

#include "hop.h"

#include <string.h>
#include <stdarg.h>
#include <unistd.h>

static GHashTable *iface_by_ptr;
static GHashTable *iface_by_name;

static int hop_request_dispatch (const void *impl, void *target,
                                 uint32_t opcode,
                                 const struct wl_message *msg,
                                 union wl_argument *args);
static int hop_event_dispatch   (const void *impl, void *target,
                                 uint32_t opcode,
                                 const struct wl_message *msg,
                                 union wl_argument *args);

/*
 * iface_index:
 *
 * Builds both lookup tables over the generated interface list once.
 */
static void
iface_index(void)
{
	guint i;

	if (iface_by_ptr != NULL)
		return;
	iface_by_ptr = g_hash_table_new(g_direct_hash, g_direct_equal);
	iface_by_name = g_hash_table_new(g_str_hash, g_str_equal);
	for (i = 0; i < hop_n_ifaces; i++) {
		g_hash_table_insert(iface_by_ptr, (gpointer)hop_ifaces[i].iface,
		                    &hop_ifaces[i]);
		g_hash_table_insert(iface_by_name, (gpointer)hop_ifaces[i].name,
		                    &hop_ifaces[i]);
	}
}

/**
 * hop_iface_lookup:
 * @iface: a libwayland interface description
 *
 * Returns: (transfer none) (nullable): the table entry for @iface.
 */
HopIface *
hop_iface_lookup(
	const struct wl_interface *iface
){
	HopIface *info;

	iface_index();
	info = (HopIface *)g_hash_table_lookup(iface_by_ptr, iface);
	/* a protocol linked twice has two structs with one name */
	if (info == NULL && iface != NULL)
		info = (HopIface *)g_hash_table_lookup(iface_by_name, iface->name);
	return info;
}

/**
 * hop_iface_by_name:
 * @name: an interface name
 *
 * Returns: (transfer none) (nullable): its table entry.
 */
HopIface *
hop_iface_by_name(
	const gchar *name
){
	iface_index();
	return (HopIface *)g_hash_table_lookup(iface_by_name, name);
}

/**
 * hop_object_new:
 * @client: the application connection
 * @info: the interface
 * @version: the object's version
 *
 * The new object is in @client's list, which holds its first
 * reference.  It has neither a resource nor a proxy yet.
 *
 * Returns: (transfer none): the object.
 */
HopObject *
hop_object_new(
	HopClient *client,
	HopIface  *info,
	guint32    version
){
	HopObject *obj;

	obj = g_new0(HopObject, 1);
	obj->magic = HOP_OBJECT_MAGIC;
	obj->ref = 1;
	obj->client = client;
	obj->info = info;
	obj->version = version;
	obj->seq = client->next_seq++;
	g_queue_init(&obj->log);
	g_queue_push_tail(&client->objects, obj);
	obj->in_list = TRUE;
	return obj;
}

/**
 * hop_object_ref:
 * @obj: an object
 *
 * Returns: (transfer full): @obj.
 */
HopObject *
hop_object_ref(
	HopObject *obj
){
	obj->ref++;
	return obj;
}

/**
 * hop_object_unref:
 * @obj: (transfer full): an object
 *
 * The last reference frees the record.  Its proxies are already gone:
 * an object leaves the list (and its proxies) when its resource does.
 */
void
hop_object_unref(
	HopObject *obj
){
	if (obj == NULL || --obj->ref > 0)
		return;
	if (obj->info->hooks != NULL && obj->info->hooks->free_data != NULL)
		obj->info->hooks->free_data(obj);
	g_free(obj->hook_data);
	hop_args_free(obj->create_args);
	g_queue_clear_full(&obj->log, hop_call_free);
	if (obj->parent != NULL)
		hop_object_unref(obj->parent);
	if (obj->global != NULL)
		obj->global->ref--;
	obj->magic = 0;
	g_free(obj);
}

/**
 * hop_object_hook_data:
 * @obj: an object
 * @size: the size of the hook's struct
 *
 * Returns: (transfer none): @obj's hook data, zero-allocated on first use.
 */
gpointer
hop_object_hook_data(
	HopObject *obj,
	gsize      size
){
	if (obj->hook_data == NULL)
		obj->hook_data = g_malloc0(size);
	return obj->hook_data;
}

/**
 * hop_object_unlist:
 * @obj: an object
 *
 * Drops it from its client's list, and the list's reference.
 */
void
hop_object_unlist(
	HopObject *obj
){
	if (!obj->in_list)
		return;
	obj->in_list = FALSE;
	g_queue_remove(&obj->client->objects, obj);
	hop_object_unref(obj);
}

/**
 * hop_object_from_resource:
 * @res: (nullable): an application resource
 *
 * Returns: (transfer none) (nullable): its object, or NULL for a
 *   resource gowl-hop serves itself (the registry, a sync callback).
 */
HopObject *
hop_object_from_resource(
	struct wl_resource *res
){
	HopObject *obj;

	if (res == NULL)
		return NULL;
	obj = (HopObject *)wl_resource_get_user_data(res);
	if (obj == NULL || obj->magic != HOP_OBJECT_MAGIC)
		return NULL;
	return obj;
}

/**
 * hop_object_from_proxy:
 * @proxy: (nullable): an upstream proxy
 *
 * Returns: (transfer none) (nullable): its object.
 */
HopObject *
hop_object_from_proxy(
	struct wl_proxy *proxy
){
	HopObject *obj;

	if (proxy == NULL)
		return NULL;
	obj = (HopObject *)wl_proxy_get_user_data(proxy);
	if (obj == NULL || obj->magic != HOP_OBJECT_MAGIC)
		return NULL;
	return obj;
}

/*
 * destructor_opcode:
 * @info: an interface
 *
 * Returns: the opcode of its argument-less destructor request, or -1.
 */
static gint
destructor_opcode(
	HopIface *info
){
	guint i;

	for (i = 0; i < info->n_requests; i++) {
		gchar type[HOP_MAX_ARGS];
		guint8 nullable[HOP_MAX_ARGS];

		if (!(info->requests[i].flags & HOP_MSG_DESTRUCTOR))
			continue;
		if (hop_sig_parse(info->iface->methods[i].signature, type,
		                  nullable) == 0)
			return (gint)i;
	}
	return -1;
}

/**
 * hop_object_discard_proxy:
 * @obj: an object
 * @next: the proxy on the connection being built, not the current one
 *
 * Sends the interface's destructor if it has one (so the upstream
 * forgets the object too), and destroys the proxy either way.
 */
void
hop_object_discard_proxy(
	HopObject *obj,
	gboolean   next
){
	struct wl_proxy **slot;
	gint op;

	slot = next ? &obj->next_proxy : &obj->proxy;
	if (*slot == NULL)
		return;
	op = destructor_opcode(obj->info);
	if (op >= 0 && (guint)wl_proxy_get_version(*slot)
	               >= obj->info->requests[op].since) {
		union wl_argument none[1];

		memset(none, 0, sizeof(none));
		wl_proxy_marshal_array_flags(*slot, (uint32_t)op, NULL,
		                             wl_proxy_get_version(*slot),
		                             WL_MARSHAL_FLAG_DESTROY, none);
	} else {
		wl_proxy_destroy(*slot);
	}
	*slot = NULL;
}

/*
 * on_resource_destroy:
 * @res: the resource going away
 *
 * The application destroyed the object, or disconnected.  Its upstream
 * proxy goes with it (a destructor request already destroyed it; this
 * covers the rest), and the object leaves the list: what remains is
 * the record, alive only while another record refers to it.
 */
static void
on_resource_destroy(
	struct wl_resource *res
){
	HopObject *obj;

	obj = (HopObject *)wl_resource_get_user_data(res);
	if (obj == NULL || obj->magic != HOP_OBJECT_MAGIC)
		return;
	obj->resource = NULL;
	if (obj->info->hooks != NULL && obj->info->hooks->destroyed != NULL)
		obj->info->hooks->destroyed(obj);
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

/**
 * hop_object_attach_resource:
 * @obj: an object
 * @id: the application's id for it, or 0 for one gowl-hop allocates
 *
 * Returns: (transfer none) (nullable): the resource.
 */
struct wl_resource *
hop_object_attach_resource(
	HopObject *obj,
	guint32    id
){
	struct wl_resource *res;

	res = wl_resource_create(obj->client->wl, obj->info->iface,
	                         (int)obj->version, id);
	if (res == NULL) {
		wl_client_post_no_memory(obj->client->wl);
		return NULL;
	}
	wl_resource_set_dispatcher(res, hop_request_dispatch, NULL, obj,
	                           on_resource_destroy);
	obj->resource = res;
	obj->app_id = wl_resource_get_id(res);
	return res;
}

/**
 * hop_object_attach_proxy:
 * @obj: an object
 * @p: (transfer full): its proxy
 * @next: the proxy belongs to the connection being built
 */
void
hop_object_attach_proxy(
	HopObject       *obj,
	struct wl_proxy *p,
	gboolean         next
){
	if (p == NULL)
		return;
	wl_proxy_add_dispatcher(p, hop_event_dispatch, NULL, obj);
	if (next)
		obj->next_proxy = p;
	else
		obj->proxy = p;
}

/**
 * hop_object_record:
 * @obj: an object
 * @opcode: a request
 * @args: (transfer full): its arguments
 *
 * Keeps a state-setting request: for a setter, replacing the previous
 * call to the same slot; for an accumulating one, appended.
 */
void
hop_object_record(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopMsgInfo *mi;
	HopCall *call;

	mi = &obj->info->requests[opcode];
	if (mi->replay == HOP_REPLAY_NONE) {
		hop_args_free(args);
		return;
	}
	if (mi->replay == HOP_REPLAY_LAST) {
		GList *l;

		for (l = obj->log.head; l != NULL; l = l->next) {
			HopCall *old;

			old = (HopCall *)l->data;
			if (old->slot == mi->slot) {
				g_queue_delete_link(&obj->log, l);
				hop_call_free(old);
				obj->log_len--;
				break;
			}
		}
	}
	if (obj->log_len >= HOP_MAX_LOG) {
		obj->overflow = TRUE;
		hop_args_free(args);
		return;
	}
	call = g_new0(HopCall, 1);
	call->opcode = opcode;
	call->slot = mi->replay == HOP_REPLAY_LAST ? mi->slot : -1;
	call->args = args;
	g_queue_push_tail(&obj->log, call);
	obj->log_len++;
}

/**
 * hop_args_to_wire:
 * @args: arguments
 * @mig: (nullable): a migration: translate to the connection it builds
 *   (rebuilding referenced objects on demand); NULL for the current one
 * @out: (out caller-allocates): libwayland's argument array
 * @dead_ref: (out) (optional): set when a non-nullable object argument
 *   refers to an object that cannot exist upstream
 *
 * Strings, arrays and fds in @out point into @args, which must
 * outlive the marshal.
 *
 * Returns: FALSE when a non-nullable object has no proxy there.
 */
gboolean
hop_args_to_wire(
	HopArgs           *args,
	HopMigration      *mig,
	union wl_argument *out,
	gboolean          *dead_ref
){
	gboolean ok;
	guint i;

	ok = TRUE;
	if (dead_ref != NULL)
		*dead_ref = FALSE;
	for (i = 0; i < args->n; i++) {
		if (args->type[i] == 'o') {
			HopObject *o;
			struct wl_proxy *p;

			o = args->obj[i];
			p = NULL;
			if (o != NULL)
				p = mig != NULL ? hop_materialize(mig, o) : o->proxy;
			out[i].o = (struct wl_object *)p;
			if (p == NULL && o != NULL && !args->nullable[i]) {
				ok = FALSE;
				if (dead_ref != NULL && (o->dead || o->event_created))
					*dead_ref = TRUE;
			}
		} else if (args->type[i] == 'n') {
			out[i].o = NULL;
		} else {
			out[i] = args->v[i];
		}
	}
	return ok;
}

/**
 * hop_marshal:
 * @obj: the object the request goes to
 * @mig: (nullable): send on the connection @mig builds, not the current one
 * @opcode: the request
 * @args: its arguments
 * @child: (nullable): the object it creates
 *
 * Returns: TRUE when the request was sent.
 */
gboolean
hop_marshal(
	HopObject    *obj,
	HopMigration *mig,
	guint         opcode,
	HopArgs      *args,
	HopObject    *child
){
	union wl_argument wire[HOP_MAX_ARGS];
	struct wl_proxy **slot;
	struct wl_proxy *p;
	guint32 flags;

	slot = mig != NULL ? &obj->next_proxy : &obj->proxy;
	if (*slot == NULL)
		return FALSE;
	if ((guint)wl_proxy_get_version(*slot) < obj->info->requests[opcode].since)
		return FALSE;
	if (!hop_args_to_wire(args, mig, wire, NULL))
		return FALSE;
	/* materializing an argument may have re-entered; look again */
	if (*slot == NULL)
		return FALSE;

	flags = (obj->info->requests[opcode].flags & HOP_MSG_DESTRUCTOR)
		? WL_MARSHAL_FLAG_DESTROY : 0;
	p = wl_proxy_marshal_array_flags(*slot, opcode,
	                                 child != NULL ? child->info->iface : NULL,
	                                 wl_proxy_get_version(*slot), flags, wire);
	if (flags & WL_MARSHAL_FLAG_DESTROY)
		*slot = NULL;
	if (child != NULL) {
		if (p == NULL)
			return FALSE;
		hop_object_attach_proxy(child, p, mig != NULL);
	}
	return TRUE;
}

/*
 * build_args:
 * @types: one character per argument ('u', 'i', 'f', 's', 'o', 'a')
 * @ap: the values; 'o' is a HopObject*
 *
 * Returns: (transfer full): HopArgs for a message gowl-hop makes itself.
 */
static HopArgs *
build_args(
	const gchar *types,
	va_list      ap
){
	HopArgs *a;
	guint i;

	a = g_new0(HopArgs, 1);
	for (i = 0; types[i] != '\0' && i < HOP_MAX_ARGS; i++) {
		a->type[i] = types[i];
		a->nullable[i] = 1;
		switch (types[i]) {
		case 'u':
			a->v[i].u = va_arg(ap, guint32);
			break;
		case 'i':
			a->v[i].i = va_arg(ap, gint32);
			break;
		case 'f':
			a->v[i].f = va_arg(ap, wl_fixed_t);
			break;
		case 's':
			a->v[i].s = g_strdup(va_arg(ap, const gchar *));
			break;
		case 'a': {
			const struct wl_array *src;
			struct wl_array *dst;

			src = va_arg(ap, const struct wl_array *);
			dst = g_new0(struct wl_array, 1);
			wl_array_init(dst);
			if (src != NULL && src->size > 0)
				memcpy(wl_array_add(dst, src->size), src->data, src->size);
			a->v[i].a = dst;
			break;
		}
		case 'o':
			a->obj[i] = va_arg(ap, HopObject *);
			if (a->obj[i] != NULL)
				hop_object_ref(a->obj[i]);
			break;
		default:
			break;
		}
	}
	a->n = i;
	return a;
}

/**
 * hop_send:
 * @obj: the object
 * @mig: (nullable): the connection being built, or NULL for the current one
 * @opcode: the request
 * @types: argument types
 * @...: argument values
 *
 * Sends a request gowl-hop makes itself (an ack, a commit, an attach
 * during a rebuild).  Not recorded.
 *
 * Returns: TRUE when it was sent.
 */
gboolean
hop_send(
	HopObject    *obj,
	HopMigration *mig,
	guint         opcode,
	const gchar  *types,
	...
){
	va_list ap;
	HopArgs *a;
	gboolean ok;

	va_start(ap, types);
	a = build_args(types, ap);
	va_end(ap);
	ok = hop_marshal(obj, mig, opcode, a, NULL);
	hop_args_free(a);
	return ok;
}

/**
 * hop_post:
 * @obj: the object
 * @opcode: the event
 * @types: argument types
 * @...: argument values
 *
 * Posts an event gowl-hop makes itself (a leave, a popup_done) to the
 * application, bypassing the hooks.
 */
void
hop_post(
	HopObject   *obj,
	guint        opcode,
	const gchar *types,
	...
){
	union wl_argument wire[HOP_MAX_ARGS];
	va_list ap;
	HopArgs *a;
	guint i;

	if (obj->resource == NULL)
		return;
	if ((guint)obj->version < obj->info->events[opcode].since)
		return;
	va_start(ap, types);
	a = build_args(types, ap);
	va_end(ap);
	for (i = 0; i < a->n; i++) {
		if (a->type[i] == 'o') {
			if (a->obj[i] == NULL || a->obj[i]->resource == NULL) {
				hop_args_free(a);
				return;
			}
			wire[i].o = (struct wl_object *)a->obj[i]->resource;
		} else {
			wire[i] = a->v[i];
		}
	}
	wl_resource_post_event_array(obj->resource, opcode, wire);
	hop_args_free(a);
	if (obj->info->events[opcode].flags & HOP_MSG_DESTRUCTOR)
		wl_resource_destroy(obj->resource);
}

/*
 * make_children:
 * @obj: the object a request went to
 * @msg: its message
 * @args: the request's arguments, as recorded
 *
 * Creates the application-side object for each new_id.
 *
 * Returns: (transfer none) (nullable): the object made, or NULL.
 */
static HopObject *
make_children(
	HopObject               *obj,
	const struct wl_message *msg,
	HopArgs                 *args
){
	HopObject *child;
	guint i;

	child = NULL;
	for (i = 0; i < args->n; i++) {
		HopIface *info;

		if (args->type[i] != 'n')
			continue;
		info = hop_iface_lookup(msg->types[i]);
		if (info == NULL) {
			wl_client_post_implementation_error(obj->client->wl,
				"gowl-hop: no table entry for %s",
				msg->types[i] != NULL ? msg->types[i]->name : "?");
			return NULL;
		}
		child = hop_object_new(obj->client, info, obj->version);
		child->parent = hop_object_ref(obj);
		args->obj[i] = child;
		if (hop_object_attach_resource(child, args->v[i].n) == NULL)
			return NULL;
	}
	return child;
}

/*
 * hop_request_dispatch:
 *
 * One request from the application: record it, let the interface's
 * hook look at it, forward it to the current upstream, and destroy the
 * resource if it was a destructor.
 */
static int
hop_request_dispatch(
	const void              *impl,
	void                    *target,
	uint32_t                 opcode,
	const struct wl_message *msg,
	union wl_argument       *args
){
	struct wl_resource *res;
	const HopHooks *hooks;
	HopObject *obj;
	HopObject *child;
	HopMsgInfo *mi;
	HopArgs *hargs;
	gboolean forward;
	gboolean destructor;

	(void)impl;
	res = (struct wl_resource *)target;
	obj = hop_object_from_resource(res);
	if (obj == NULL || opcode >= obj->info->n_requests)
		return 0;
	hop_object_ref(obj);
	hooks = obj->info->hooks;
	mi = &obj->info->requests[opcode];
	destructor = (mi->flags & HOP_MSG_DESTRUCTOR) != 0;

	hargs = hop_args_from_request(msg, args);
	child = make_children(obj, msg, hargs);

	/* the hook may rewrite the arguments or keep it from the upstream */
	forward = TRUE;
	if (hooks != NULL && hooks->request != NULL)
		forward = hooks->request(obj, opcode, hargs);

	/* to the upstream; a dead object (or a dead argument) goes nowhere */
	if (!obj->dead && obj->proxy != NULL && forward) {
		if (!hop_marshal(obj, NULL, opcode, hargs, child) && child != NULL) {
			gboolean dead_ref;
			union wl_argument wire[HOP_MAX_ARGS];

			hop_args_to_wire(hargs, NULL, wire, &dead_ref);
			if (dead_ref)
				child->dead = TRUE;
		}
	} else if (child != NULL && obj->dead) {
		child->dead = TRUE;
	}
	if (destructor && obj->proxy != NULL && !forward)
		hop_object_discard_proxy(obj, FALSE);

	if (hooks != NULL && hooks->after_request != NULL)
		hooks->after_request(obj, opcode, hargs, child);

	/* the record: a creation belongs to the child, a setter to the log */
	if (child != NULL) {
		child->create_opcode = opcode;
		child->create_args = hargs;
	} else if (!destructor && mi->replay != HOP_REPLAY_NONE) {
		hop_object_record(obj, opcode, hargs);
	} else {
		hop_args_free(hargs);
	}

	if (destructor && obj->resource != NULL)
		wl_resource_destroy(obj->resource);
	hop_object_unref(obj);
	return 0;
}

/*
 * discard_children:
 * @args: an event's arguments that will not be delivered
 *
 * Objects an undelivered event created upstream are destroyed there.
 */
static void
discard_children(
	HopArgs *args
){
	guint i;

	for (i = 0; i < args->n; i++) {
		HopObject *c;

		if (args->type[i] != 'n' || args->obj[i] == NULL)
			continue;
		c = args->obj[i];
		args->obj[i] = NULL;
		hop_object_discard_proxy(c, FALSE);
		hop_object_discard_proxy(c, TRUE);
		c->dead = TRUE;
		hop_object_unlist(c);
	}
}

/**
 * hop_deliver_event:
 * @obj: the object the event is for
 * @opcode: the event
 * @args: its arguments (new objects already made, without resources)
 *
 * Posts an upstream event to the application: hook first, then
 * objects translated to the application's resources.  An event naming
 * an object the application does not have is dropped when the
 * argument cannot be null.
 */
void
hop_deliver_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	union wl_argument wire[HOP_MAX_ARGS];
	const HopHooks *hooks;
	guint i;

	hooks = obj->info->hooks;
	if (hooks != NULL && hooks->event != NULL
	    && !hooks->event(obj, opcode, args)) {
		discard_children(args);
		return;
	}
	if (obj->resource == NULL) {
		discard_children(args);
		return;
	}

	for (i = 0; i < args->n; i++) {
		switch (args->type[i]) {
		case 'o': {
			HopObject *o;

			o = args->obj[i];
			wire[i].o = (o != NULL && o->resource != NULL)
				? (struct wl_object *)o->resource : NULL;
			if (wire[i].o == NULL && !args->nullable[i]) {
				discard_children(args);
				return;
			}
			break;
		}
		case 'n': {
			HopObject *c;

			c = args->obj[i];
			if (c == NULL || hop_object_attach_resource(c, 0) == NULL) {
				discard_children(args);
				return;
			}
			wire[i].o = (struct wl_object *)c->resource;
			break;
		}
		default:
			wire[i] = args->v[i];
			break;
		}
	}
	wl_resource_post_event_array(obj->resource, opcode, wire);

	if (obj->info->events[opcode].flags & HOP_MSG_DESTRUCTOR)
		wl_resource_destroy(obj->resource);
}

/*
 * hop_event_dispatch:
 *
 * One event from an upstream.  From the current connection it goes to
 * the application now; from a connection being built it is held for
 * the swap (the application is still on the old compositor).
 */
static int
hop_event_dispatch(
	const void              *impl,
	void                    *target,
	uint32_t                 opcode,
	const struct wl_message *msg,
	union wl_argument       *args
){
	struct wl_proxy *p;
	HopObject *obj;
	HopArgs *hargs;
	gboolean held;
	guint i;

	(void)impl;
	p = (struct wl_proxy *)target;
	obj = hop_object_from_proxy(p);
	if (obj == NULL || opcode >= obj->info->n_events)
		return 0;
	held = (p == obj->next_proxy);
	if (!held && p != obj->proxy)
		return 0;
	hop_object_ref(obj);

	hargs = hop_args_from_event(msg, args);

	/* objects the upstream made: a record with a proxy, no resource yet */
	for (i = 0; i < hargs->n; i++) {
		HopObject *c;
		HopIface *info;
		struct wl_proxy *np;

		if (hargs->type[i] != 'n')
			continue;
		np = (struct wl_proxy *)args[i].o;
		hargs->v[i].o = NULL;
		info = hop_iface_lookup(msg->types[i]);
		if (np == NULL)
			continue;
		if (info == NULL) {
			wl_proxy_destroy(np);
			continue;
		}
		c = hop_object_new(obj->client, info,
		                   (guint32)wl_proxy_get_version(np));
		c->parent = hop_object_ref(obj);
		c->event_created = TRUE;
		hop_object_attach_proxy(c, np, held);
		hargs->obj[i] = c;
	}

	if (held) {
		const HopHooks *hooks;
		HopHeld *h;

		hooks = obj->info->hooks;
		if (hooks != NULL && hooks->held_event != NULL)
			hooks->held_event(obj, opcode, hargs);
		if (obj->client->next_conn == NULL) {
			discard_children(hargs);
			hop_args_free(hargs);
			hop_object_unref(obj);
			return 0;
		}
		h = g_new0(HopHeld, 1);
		h->obj = obj;          /* takes the reference above */
		h->opcode = opcode;
		h->args = hargs;
		g_queue_push_tail(&obj->client->next_conn->held, h);
		return 0;
	}

	hop_deliver_event(obj, opcode, hargs);
	hop_args_free(hargs);
	hop_object_unref(obj);
	return 0;
}
