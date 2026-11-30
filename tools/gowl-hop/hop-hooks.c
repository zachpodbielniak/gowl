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
 * hop-hooks.c - the interfaces whose state is more than their setters.
 *
 * The generic record (creation + last setter calls) rebuilds most
 * objects.  What it cannot rebuild, and what this file keeps:
 *
 *   wl_surface   the COMMITTED buffer (attach is pending state, applied
 *                at commit), the frame callbacks waiting for done, the
 *                outputs it is on, its role, the stacking of its
 *                subsurfaces (place_above/below name siblings, so their
 *                order across subsurfaces matters)
 *   wl_buffer    whether the APPLICATION thinks it is busy: a release is
 *                forwarded only for a buffer the application handed
 *                over and has not had back, so the release the new
 *                compositor sends for a buffer the rebuild attached is
 *                not a second one
 *   xdg_surface  configure serials: the application sees gowl-hop's own
 *                serials, each mapped to (connection, upstream serial),
 *                so an ack of an old compositor's configure is dropped
 *                rather than sent to the new one as a protocol error
 *   input        keyboard/pointer/touch focus, so the old compositor's
 *                focus can be left before the new one enters
 *   popups       dismissed at a migration (popup_done): a grab cannot
 *                move, and a menu reopening on its own would be stranger
 *   one-shots    presentation feedback (discarded), activation tokens
 *                (answered), oneshot pointer constraints that ended
 *
 * And the order a rebuild must follow, which no generic pass knows:
 * an xdg surface's first commit has no buffer; the buffer may only
 * follow the compositor's first configure, acked; subsurfaces commit
 * before their parents so that synchronized state is applied.
 */

#include "hop.h"

#include <wayland-client-protocol.h>

#include <string.h>

/* resolved by name at install time, so no header supplies a number */
typedef struct {
	gint surface_attach;
	gint surface_frame;
	gint surface_commit;
	gint surface_damage;
	gint surface_damage_buffer;
	gint surface_enter;
	gint surface_leave;
	gint buffer_release;
	gint callback_done;
	gint wm_base_get_xdg_surface;
	gint xdg_surface_get_toplevel;
	gint xdg_surface_get_popup;
	gint xdg_surface_ack_configure;
	gint xdg_surface_configure;
	gint popup_done;
	gint subcompositor_get_subsurface;
	gint subsurface_place_above;
	gint subsurface_place_below;
	gint pointer_enter;
	gint pointer_leave;
	gint pointer_frame;
	gint keyboard_enter;
	gint keyboard_leave;
	gint touch_down;
	gint touch_up;
	gint touch_cancel;
	gint feedback_discarded;
	gint token_commit;
	gint token_done;
	gint locked_unlocked;
	gint confined_unconfined;
	gint toplevel_set_title;
	gint toplevel_set_app_id;
	gint params_create;
	gint params_create_immed;
	gint params_created;
	gint syncobj_get_surface;
	gint syncobj_set_acquire;
	gint syncobj_set_release;
	gint feedback_main_device;
	gint keyboard_key;
	gint pointer_button;
	gint dd_start_drag;
	gint dd_set_selection;
	gint dd_enter;
	gint dd_leave;
	gint dd_drop;
	gint dd_selection;
	gint ds_cancelled;
	gint ds_dnd_finished;
	gint ps_set_selection;
	gint ps_selection;
	gint pss_cancelled;
	gint ti_enter;
	gint ti_leave;
} HopOps;

static HopOps ops;

static HopIface *if_surface;
static HopIface *if_buffer;
static HopIface *if_callback;
static HopIface *if_xdg_surface;
static HopIface *if_xdg_toplevel;
static HopIface *if_xdg_popup;
static HopIface *if_subsurface;
static HopIface *if_pointer;
static HopIface *if_keyboard;
static HopIface *if_touch;
static HopIface *if_feedback;
static HopIface *if_token;
static HopIface *if_locked;
static HopIface *if_confined;
static HopIface *if_params;
static HopIface *if_syncobj_surface;
static HopIface *if_dmabuf_feedback;
static HopIface *if_data_device;
static HopIface *if_data_source;
static HopIface *if_psel_device;
static HopIface *if_psel_source;
static HopIface *if_text_input;

typedef enum {
	ROLE_NONE = 0,
	ROLE_TOPLEVEL,
	ROLE_POPUP,
	ROLE_SUBSURFACE
} HopRole;

/* one place_above/place_below, kept on the parent surface */
typedef struct {
	HopObject *sub;       /* the wl_subsurface (ref) */
	HopObject *sibling;   /* the surface named (ref) */
	guint      opcode;
} HopStackOp;

#define HOP_MAX_STACK_OPS (256)

typedef struct {
	HopObject *buffer;          /* committed (ref) */
	HopObject *pending;         /* attached, not committed (ref) */
	gboolean   pending_set;
	GList     *frames;          /* wl_callback HopObject* (ref) */
	GList     *outputs;         /* wl_output HopObject* (ref) */
	HopRole    role;
	HopObject *role_obj;        /* the xdg_surface or wl_subsurface */
	HopObject *sub_parent;      /* subsurface: the parent surface (ref) */
	GQueue     stack;           /* HopStackOp* */
	HopObject *syncobj;         /* its wp_linux_drm_syncobj_surface_v1 */
	HopObject *xdg;             /* its xdg_surface, role or not */
} HopSurface;

typedef struct {
	gboolean busy;              /* the application has not had it back */
	gboolean on_next;           /* the rebuild attached it */
} HopBuffer;

typedef struct {
	guint32 hop;
	guint32 up;
	guint   gen;
	gboolean acked;
} HopSerial;

typedef struct {
	HopObject *surface;         /* the wl_surface (ref) */
	HopRole    role;
	HopObject *role_obj;
	GQueue     serials;         /* HopSerial* */
	gboolean   next_configured;
	guint32    next_serial;
	guint32    next_acked;      /* acked by the rebuild on the new conn */
	gboolean   has_next_acked;
	guint      next_gen;        /* client->conn_gen the swap will set */
	gboolean   acked_any;       /* an ack went upstream ... */
	guint      acked_gen;       /* ... on this connection generation */
	gboolean   held_buffer;     /* a buffer committed before any configure */
} HopXdgSurface;

typedef struct {
	HopObject *focus;           /* the surface with the focus (ref) */
	guint      touches;         /* touch points down */
} HopFocus;

/* zwp_linux_buffer_params_v1: what `create' asked for */
typedef struct {
	gint32   width;
	gint32   height;
	guint32  format;
	guint32  flags;
	gboolean asked;
} HopParams;

/* wp_linux_drm_syncobj_surface_v1: the last points set */
typedef struct {
	HopObject *acquire;         /* timeline (ref) */
	guint32    acquire_hi;
	guint32    acquire_lo;
	HopObject *release;         /* timeline (ref) */
	guint32    release_hi;
	guint32    release_lo;
} HopSyncPoints;

typedef struct {
	gboolean committed;
	gboolean done;
	gboolean defunct;           /* oneshot constraint that ended */
} HopFlags;

/* ---------------------------------------------------------------- */

static HopSurface *
surface_of(
	HopObject *obj
){
	if (obj == NULL || obj->info != if_surface)
		return NULL;
	return (HopSurface *)hop_object_hook_data(obj, sizeof(HopSurface));
}

/* for an object known to be a wl_surface: never NULL */
static HopSurface *
surface_data(
	HopObject *obj
){
	return (HopSurface *)hop_object_hook_data(obj, sizeof(HopSurface));
}

/* for an object known to be an xdg_surface: never NULL */
static HopXdgSurface *
xdg_data(
	HopObject *obj
){
	return (HopXdgSurface *)hop_object_hook_data(obj, sizeof(HopXdgSurface));
}

static void
set_ref(
	HopObject **slot,
	HopObject  *obj
){
	g_return_if_fail(slot != NULL);
	if (*slot == obj)
		return;
	if (obj != NULL)
		hop_object_ref(obj);
	if (*slot != NULL)
		hop_object_unref(*slot);
	*slot = obj;
}

static void
stack_op_free(
	gpointer data
){
	HopStackOp *op;

	op = (HopStackOp *)data;
	hop_object_unref(op->sub);
	hop_object_unref(op->sibling);
	g_free(op);
}

/*
 * surface_request:
 *
 * A buffer committed to an xdg surface before it acked any configure
 * is a protocol error the compositor kills the program for.  A program
 * that races its own first configure (gowl's nested libdecor output
 * does) gets away with it directly, because the configure is fast;
 * behind gowl-hop's extra hop it would not.  So the buffer is held
 * back -- detached upstream for this commit -- and committed when the
 * first configure arrives, which gowl-hop acks itself.
 */
static gboolean
surface_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopSurface *s;
	HopXdgSurface *x;

	(void)args;
	if ((gint)opcode != ops.surface_commit || obj->proxy == NULL)
		return TRUE;
	s = surface_data(obj);
	if (!s->pending_set || s->pending == NULL
	    || (s->role != ROLE_TOPLEVEL && s->role != ROLE_POPUP)
	    || s->role_obj == NULL || s->role_obj->info != if_xdg_surface)
		return TRUE;
	x = xdg_data(s->role_obj);
	if (x->acked_any && x->acked_gen == obj->client->conn_gen)
		return TRUE;
	hop_send(obj, NULL, (guint)ops.surface_attach, "oii", (HopObject *)NULL,
	         0, 0);
	x->held_buffer = TRUE;
	return TRUE;
}

/*
 * surface_after_request:
 *
 * attach is pending until commit; at commit the buffer becomes the
 * one shown, and busy as far as the application knows.
 */
static void
surface_after_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args,
	HopObject *child
){
	HopSurface *s;

	s = surface_data(obj);
	if ((gint)opcode == ops.surface_attach) {
		set_ref(&s->pending, args->obj[0]);
		s->pending_set = TRUE;
	} else if ((gint)opcode == ops.surface_frame && child != NULL) {
		s->frames = g_list_append(s->frames, hop_object_ref(child));
	} else if ((gint)opcode == ops.surface_commit && s->pending_set) {
		set_ref(&s->buffer, s->pending);
		set_ref(&s->pending, NULL);
		s->pending_set = FALSE;
		if (s->buffer != NULL && s->buffer->info == if_buffer) {
			HopBuffer *b;

			b = (HopBuffer *)hop_object_hook_data(s->buffer, sizeof(HopBuffer));
			b->busy = TRUE;
		}
	}
}

static gboolean
surface_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopSurface *s;
	HopObject *out;

	s = surface_data(obj);
	out = args->obj[0];
	if (out == NULL)
		return TRUE;
	if ((gint)opcode == ops.surface_enter) {
		if (g_list_find(s->outputs, out) == NULL)
			s->outputs = g_list_append(s->outputs, hop_object_ref(out));
	} else if ((gint)opcode == ops.surface_leave) {
		GList *l;

		l = g_list_find(s->outputs, out);
		if (l != NULL) {
			s->outputs = g_list_delete_link(s->outputs, l);
			hop_object_unref(out);
		}
	}
	return TRUE;
}

/*
 * surface_destroyed:
 *
 * Drops every reference the surface's state holds, so a destroyed
 * surface does not keep buffers, callbacks or siblings alive.
 */
static void
surface_destroyed(
	HopObject *obj
){
	HopSurface *s;

	hop_inhibit_forget(obj);
	s = surface_data(obj);
	set_ref(&s->buffer, NULL);
	set_ref(&s->pending, NULL);
	set_ref(&s->sub_parent, NULL);
	g_list_free_full(s->frames, (GDestroyNotify)hop_object_unref);
	s->frames = NULL;
	g_list_free_full(s->outputs, (GDestroyNotify)hop_object_unref);
	s->outputs = NULL;
	g_queue_clear_full(&s->stack, stack_op_free);
	s->role_obj = NULL;
}

static const HopHooks surface_hooks = {
	surface_request, surface_after_request, surface_event, NULL,
	surface_destroyed, NULL, FALSE, FALSE, FALSE
};

/* ---------------------------------------------------------------- */

/*
 * callback_destroyed:
 *
 * A frame callback that fired (or that the application dropped) is no
 * longer one the surface waits for.
 */
static void
callback_destroyed(
	HopObject *obj
){
	HopSurface *s;
	GList *l;

	s = surface_of(obj->parent);
	if (s == NULL)
		return;
	l = g_list_find(s->frames, obj);
	if (l != NULL) {
		s->frames = g_list_delete_link(s->frames, l);
		hop_object_unref(obj);
	}
}

static const HopHooks callback_hooks = {
	NULL, NULL, NULL, NULL, callback_destroyed, NULL, FALSE, TRUE, FALSE
};

/* ---------------------------------------------------------------- */

static gboolean
buffer_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopBuffer *b;

	(void)args;
	if ((gint)opcode != ops.buffer_release)
		return TRUE;
	b = (HopBuffer *)hop_object_hook_data(obj, sizeof(HopBuffer));
	if (!b->busy)
		return FALSE;
	b->busy = FALSE;
	return TRUE;
}

static const HopHooks buffer_hooks = {
	NULL, NULL, buffer_event, NULL, NULL, NULL, FALSE, FALSE, FALSE
};

/* pools, regions and positioners are copied into what they make */
static const HopHooks ghost_hooks = {
	NULL, NULL, NULL, NULL, NULL, NULL, TRUE, FALSE, FALSE
};

/* ---------------------------------------------------------------- */


/*
 * wm_base_after_request:
 *
 * get_xdg_surface ties an xdg_surface to its wl_surface.
 */
static void
wm_base_after_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args,
	HopObject *child
){
	HopXdgSurface *x;

	(void)obj;
	if ((gint)opcode != ops.wm_base_get_xdg_surface || child == NULL)
		return;
	x = xdg_data(child);
	set_ref(&x->surface, args->obj[1]);
	if (surface_of(args->obj[1]) != NULL)
		surface_of(args->obj[1])->xdg = child;
}

static const HopHooks wm_base_hooks = {
	NULL, wm_base_after_request, NULL, NULL, NULL, NULL, TRUE, FALSE, FALSE
};

/*
 * xdg_surface_request:
 *
 * ack_configure carries a gowl-hop serial: translated to the upstream's,
 * or dropped when it belongs to a connection that is gone or was already
 * acked by a rebuild.
 */
static gboolean
xdg_surface_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopXdgSurface *x;
	HopSerial *hit;
	GList *l;

	if ((gint)opcode != ops.xdg_surface_ack_configure)
		return TRUE;
	x = xdg_data(obj);
	hit = NULL;
	for (l = x->serials.head; l != NULL; l = l->next) {
		HopSerial *e;

		e = (HopSerial *)l->data;
		if (e->hop == args->v[0].u) {
			hit = e;
			break;
		}
	}
	if (hit == NULL) {
		hop_log("ack of unknown serial %u dropped\n", args->v[0].u);
		return FALSE;
	}
	/* everything up to the acked one is settled */
	while (x->serials.head != NULL && x->serials.head->data != hit)
		g_free(g_queue_pop_head(&x->serials));
	if (hit->gen != obj->client->conn_gen || hit->acked)
		return FALSE;
	hit->acked = TRUE;
	args->v[0].u = hit->up;
	x->acked_any = TRUE;
	x->acked_gen = obj->client->conn_gen;
	return TRUE;
}

static void
xdg_surface_after_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args,
	HopObject *child
){
	HopXdgSurface *x;
	HopSurface *s;

	(void)args;
	x = xdg_data(obj);

	/* the program acked its first configure after its early buffer was
	 * held back: the buffer goes up now, after the ack */
	if ((gint)opcode == ops.xdg_surface_ack_configure && x->held_buffer
	    && x->acked_any && x->acked_gen == obj->client->conn_gen
	    && x->surface != NULL && x->surface->proxy != NULL) {
		s = surface_data(x->surface);
		x->held_buffer = FALSE;
		if (s->buffer != NULL && s->buffer->proxy != NULL) {
			hop_send(x->surface, NULL, (guint)ops.surface_attach, "oii",
			         s->buffer, 0, 0);
			hop_send(x->surface, NULL, (guint)ops.surface_damage_buffer,
			         "iiii", 0, 0, G_MAXINT32, G_MAXINT32);
			hop_send(x->surface, NULL, (guint)ops.surface_commit, "");
		}
		hop_log("released a buffer committed before the first ack\n");
		return;
	}
	if (child == NULL)
		return;
	if ((gint)opcode == ops.xdg_surface_get_toplevel)
		x->role = ROLE_TOPLEVEL;
	else if ((gint)opcode == ops.xdg_surface_get_popup)
		x->role = ROLE_POPUP;
	else
		return;
	x->role_obj = child;
	s = surface_of(x->surface);
	if (s != NULL) {
		s->role = x->role;
		s->role_obj = obj;
	}
	if (x->role == ROLE_TOPLEVEL)
		hop_inhibit_track(obj->client, x->surface);
}

/*
 * xdg_surface_event:
 *
 * A configure gets a serial of gowl-hop's own.  One the rebuild already
 * acked on this connection is recorded as acked, so the application's
 * ack of it goes nowhere.
 */
static gboolean
xdg_surface_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopXdgSurface *x;
	HopSerial *e;

	if ((gint)opcode != ops.xdg_surface_configure)
		return TRUE;
	x = xdg_data(obj);
	e = g_new0(HopSerial, 1);
	e->hop = hop_client_next_serial(obj->client);
	e->up = args->v[0].u;
	e->gen = obj->client->conn_gen;
	e->acked = x->has_next_acked && x->next_gen == e->gen
	           && e->up <= x->next_acked;
	g_queue_push_tail(&x->serials, e);
	/* an application that never acks must not grow this forever */
	while (x->serials.length > 64)
		g_free(g_queue_pop_head(&x->serials));
	args->v[0].u = e->hop;

	/* a buffer the program committed too early goes up now: this
	 * configure is acked here, so the program's own ack goes nowhere */
	if (x->held_buffer && !e->acked && x->surface != NULL
	    && x->surface->proxy != NULL) {
		HopSurface *s;

		s = surface_data(x->surface);
		hop_send(obj, NULL, (guint)ops.xdg_surface_ack_configure, "u", e->up);
		e->acked = TRUE;
		x->acked_any = TRUE;
		x->acked_gen = obj->client->conn_gen;
		x->held_buffer = FALSE;
		if (s->buffer != NULL && s->buffer->proxy != NULL) {
			hop_send(x->surface, NULL, (guint)ops.surface_attach, "oii",
			         s->buffer, 0, 0);
			hop_send(x->surface, NULL, (guint)ops.surface_damage_buffer,
			         "iiii", 0, 0, G_MAXINT32, G_MAXINT32);
		}
		hop_send(x->surface, NULL, (guint)ops.surface_commit, "");
		hop_log("released a buffer committed before the first configure\n");
	}
	return TRUE;
}

static void
xdg_surface_held_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopXdgSurface *x;

	if ((gint)opcode != ops.xdg_surface_configure)
		return;
	x = xdg_data(obj);
	x->next_configured = TRUE;
	x->next_serial = args->v[0].u;
}

static void
xdg_surface_destroyed(
	HopObject *obj
){
	HopXdgSurface *x;
	HopSurface *s;

	x = xdg_data(obj);
	s = surface_of(x->surface);
	if (s != NULL && s->xdg == obj)
		s->xdg = NULL;
	if (s != NULL && s->role_obj == obj) {
		s->role_obj = NULL;
		if (s->role == ROLE_POPUP)
			s->role = ROLE_NONE;
	}
	set_ref(&x->surface, NULL);
	g_queue_clear_full(&x->serials, g_free);
	x->role_obj = NULL;
}

static const HopHooks xdg_surface_hooks = {
	xdg_surface_request, xdg_surface_after_request, xdg_surface_event,
	xdg_surface_held_event, xdg_surface_destroyed, NULL, FALSE, FALSE, TRUE
};

/* ---------------------------------------------------------------- */

/*
 * role_destroyed:
 *
 * A toplevel or popup the program destroyed leaves its xdg_surface
 * without a role (the program may give it none again, or destroy it):
 * nothing may refer to the destroyed role any more, and the surface
 * must not be committed on a rebuild ("xdg_surface must have a role").
 */
static void
role_destroyed(
	HopObject *obj
){
	HopXdgSurface *x;
	HopSurface *s;

	if (obj->parent == NULL || obj->parent->info != if_xdg_surface)
		return;
	x = xdg_data(obj->parent);
	if (x->role_obj != obj)
		return;
	x->role_obj = NULL;
	x->role = ROLE_NONE;
	s = surface_of(x->surface);
	if (s != NULL && s->role_obj == obj->parent) {
		s->role = ROLE_NONE;
		s->role_obj = NULL;
	}
}

static const HopHooks toplevel_hooks = {
	NULL, NULL, NULL, NULL, role_destroyed, NULL, FALSE, FALSE, FALSE
};

/* popups are dismissed at a migration, never rebuilt */
static const HopHooks popup_hooks = {
	NULL, NULL, NULL, NULL, role_destroyed, NULL, FALSE, TRUE, FALSE
};

/* ---------------------------------------------------------------- */

/*
 * subcompositor_after_request:
 *
 * get_subsurface gives the surface its role and its parent.
 */
static void
subcompositor_after_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args,
	HopObject *child
){
	HopSurface *s;

	(void)obj;
	if ((gint)opcode != ops.subcompositor_get_subsurface || child == NULL)
		return;
	s = surface_of(args->obj[1]);
	if (s == NULL)
		return;
	s->role = ROLE_SUBSURFACE;
	s->role_obj = child;
	set_ref(&s->sub_parent, args->obj[2]);
}

static const HopHooks subcompositor_hooks = {
	NULL, subcompositor_after_request, NULL, NULL, NULL, NULL, TRUE, FALSE, FALSE
};

/*
 * subsurface_parent:
 * @sub: a wl_subsurface
 *
 * Returns: (transfer none) (nullable): the parent surface's state.
 */
static HopSurface *
subsurface_parent(
	HopObject *sub
){
	if (sub->create_args == NULL || sub->create_args->n < 3)
		return NULL;
	return surface_of(sub->create_args->obj[2]);
}

static void
subsurface_after_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args,
	HopObject *child
){
	HopSurface *p;
	HopStackOp *op;

	(void)child;
	if ((gint)opcode != ops.subsurface_place_above
	    && (gint)opcode != ops.subsurface_place_below)
		return;
	p = subsurface_parent(obj);
	if (p == NULL || args->obj[0] == NULL)
		return;
	op = g_new0(HopStackOp, 1);
	op->sub = hop_object_ref(obj);
	op->sibling = hop_object_ref(args->obj[0]);
	op->opcode = opcode;
	g_queue_push_tail(&p->stack, op);
	while (p->stack.length > HOP_MAX_STACK_OPS)
		stack_op_free(g_queue_pop_head(&p->stack));
}

/*
 * subsurface_destroyed:
 *
 * Its stacking ops leave the parent (which also breaks the reference
 * cycle parent -> op -> subsurface -> parent).
 */
static void
subsurface_destroyed(
	HopObject *obj
){
	HopSurface *p;
	HopSurface *s;
	GList *l;
	GList *next;

	p = subsurface_parent(obj);
	if (p != NULL) {
		for (l = p->stack.head; l != NULL; l = next) {
			HopStackOp *op;

			next = l->next;
			op = (HopStackOp *)l->data;
			if (op->sub == obj) {
				g_queue_delete_link(&p->stack, l);
				stack_op_free(op);
			}
		}
	}
	if (obj->create_args != NULL && obj->create_args->n >= 2) {
		s = surface_of(obj->create_args->obj[1]);
		if (s != NULL && s->role_obj == obj) {
			s->role_obj = NULL;
			set_ref(&s->sub_parent, NULL);
		}
	}
}

static const HopHooks subsurface_hooks = {
	NULL, subsurface_after_request, NULL, NULL, subsurface_destroyed, NULL,
	FALSE, FALSE, FALSE
};

/* ---------------------------------------------------------------- */

static HopFocus *
focus_of(
	HopObject *obj
){
	return (HopFocus *)hop_object_hook_data(obj, sizeof(HopFocus));
}

static gboolean
pointer_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	if ((gint)opcode == ops.pointer_button)
		obj->client->last_input_serial = args->v[0].u;
	if ((gint)opcode == ops.pointer_enter)
		set_ref(&focus_of(obj)->focus, args->obj[1]);
	else if ((gint)opcode == ops.pointer_leave)
		set_ref(&focus_of(obj)->focus, NULL);
	return TRUE;
}

static gboolean
keyboard_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	if ((gint)opcode == ops.keyboard_enter || (gint)opcode == ops.keyboard_key)
		obj->client->last_input_serial = args->v[0].u;
	if ((gint)opcode == ops.keyboard_enter
	    && obj->client->selection_pending) {
		set_ref(&focus_of(obj)->focus, args->obj[1]);
		hop_hooks_after_held(obj->client);
		return TRUE;
	}
	if ((gint)opcode == ops.keyboard_enter)
		set_ref(&focus_of(obj)->focus, args->obj[1]);
	else if ((gint)opcode == ops.keyboard_leave)
		set_ref(&focus_of(obj)->focus, NULL);
	return TRUE;
}

static gboolean
touch_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopFocus *f;

	f = focus_of(obj);
	if ((gint)opcode == ops.touch_down) {
		f->touches++;
		set_ref(&f->focus, args->obj[2]);
	} else if ((gint)opcode == ops.touch_up && f->touches > 0) {
		f->touches--;
	} else if ((gint)opcode == ops.touch_cancel) {
		f->touches = 0;
	}
	return TRUE;
}

static void
focus_destroyed(
	HopObject *obj
){
	set_ref(&focus_of(obj)->focus, NULL);
}

static const HopHooks pointer_hooks = {
	NULL, NULL, pointer_event, NULL, focus_destroyed, NULL, FALSE, FALSE, FALSE
};
static const HopHooks keyboard_hooks = {
	NULL, NULL, keyboard_event, NULL, focus_destroyed, NULL, FALSE, FALSE, FALSE
};
static const HopHooks touch_hooks = {
	NULL, NULL, touch_event, NULL, focus_destroyed, NULL, FALSE, FALSE, FALSE
};

/* ---------------------------------------------------------------- */

static HopFlags *
flags_of(
	HopObject *obj
){
	return (HopFlags *)hop_object_hook_data(obj, sizeof(HopFlags));
}

/* presentation feedback belongs to one compositor's frames */
static const HopHooks feedback_hooks = {
	NULL, NULL, NULL, NULL, NULL, NULL, FALSE, TRUE, FALSE
};

static void
token_after_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args,
	HopObject *child
){
	(void)args;
	(void)child;
	if ((gint)opcode == ops.token_commit)
		flags_of(obj)->committed = TRUE;
}

static gboolean
token_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	(void)args;
	if ((gint)opcode == ops.token_done)
		flags_of(obj)->done = TRUE;
	return TRUE;
}

static const HopHooks token_hooks = {
	NULL, token_after_request, token_event, NULL, NULL, NULL, FALSE, FALSE, FALSE
};

/*
 * constraint_event:
 *
 * A oneshot lock or confinement that ended is defunct for good: built
 * again on another compositor it would take the pointer again.
 */
static gboolean
constraint_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	gboolean ended;

	(void)args;
	ended = (obj->info == if_locked && (gint)opcode == ops.locked_unlocked)
	        || (obj->info == if_confined
	            && (gint)opcode == ops.confined_unconfined);
	/* lock_pointer/confine_pointer: (id, surface, pointer, region, lifetime) */
	if (ended && obj->create_args != NULL && obj->create_args->n >= 5
	    && obj->create_args->v[4].u == 1)
		flags_of(obj)->defunct = TRUE;
	return TRUE;
}

static const HopHooks constraint_hooks = {
	NULL, NULL, constraint_event, NULL, NULL, NULL, FALSE, FALSE, FALSE
};

/* ------------------------------------------------------- GPU buffers */

/*
 * params_request:
 *
 * `create' (the asynchronous form) is remembered: the buffer arrives
 * later as an event, and its record is written then.
 */
static gboolean
params_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopParams *p;

	if ((gint)opcode != ops.params_create)
		return TRUE;
	p = (HopParams *)hop_object_hook_data(obj, sizeof(HopParams));
	p->width = args->v[0].i;
	p->height = args->v[1].i;
	p->format = args->v[2].u;
	p->flags = args->v[3].u;
	p->asked = TRUE;
	return TRUE;
}

/*
 * params_event:
 *
 * `created' hands the program a buffer the compositor made.  An object
 * an event made is normally never rebuilt -- but this one is exactly
 * what `create_immed' on the same params makes, so it gets that record
 * and moves like any other buffer.
 */
static gboolean
params_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopParams *p;
	HopObject *buf;
	HopArgs *rec;

	if ((gint)opcode != ops.params_created)
		return TRUE;
	buf = args->obj[0];
	p = (HopParams *)hop_object_hook_data(obj, sizeof(HopParams));
	if (buf == NULL || !p->asked || buf->create_args != NULL)
		return TRUE;
	rec = g_new0(HopArgs, 1);
	rec->n = 5;
	memcpy(rec->type, "niiuu", 5);
	rec->obj[0] = buf;
	rec->v[1].i = p->width;
	rec->v[2].i = p->height;
	rec->v[3].u = p->format;
	rec->v[4].u = p->flags;
	buf->create_args = rec;
	buf->create_opcode = (guint)ops.params_create_immed;
	buf->event_created = FALSE;
	return TRUE;
}

static const HopHooks params_hooks = {
	params_request, NULL, params_event, NULL, NULL, NULL, TRUE, FALSE, FALSE
};

/* timelines are imported from an fd the record keeps */
static const HopHooks timeline_hooks = {
	NULL, NULL, NULL, NULL, NULL, NULL, TRUE, FALSE, FALSE
};

static void
syncobj_manager_after_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args,
	HopObject *child
){
	HopSurface *s;

	(void)obj;
	if ((gint)opcode != ops.syncobj_get_surface || child == NULL)
		return;
	s = surface_of(args->obj[1]);
	if (s != NULL)
		s->syncobj = child;
}

static const HopHooks syncobj_manager_hooks = {
	NULL, syncobj_manager_after_request, NULL, NULL, NULL, NULL, TRUE, FALSE, FALSE
};

static HopSyncPoints *
points_of(
	HopObject *obj
){
	return (HopSyncPoints *)hop_object_hook_data(obj, sizeof(HopSyncPoints));
}

/*
 * syncobj_after_request:
 *
 * The points are per commit, so they are not replayed with the other
 * state: the rebuild sets the last ones together with the buffer they
 * belong to.  Signalling a release point the old compositor already
 * signalled is harmless (a waiter is satisfied by any fence at or past
 * its point); one it had not is exactly what the program waits for.
 */
static void
syncobj_after_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args,
	HopObject *child
){
	HopSyncPoints *pt;

	(void)child;
	pt = points_of(obj);
	if ((gint)opcode == ops.syncobj_set_acquire) {
		set_ref(&pt->acquire, args->obj[0]);
		pt->acquire_hi = args->v[1].u;
		pt->acquire_lo = args->v[2].u;
	} else if ((gint)opcode == ops.syncobj_set_release) {
		set_ref(&pt->release, args->obj[0]);
		pt->release_hi = args->v[1].u;
		pt->release_lo = args->v[2].u;
	}
}

static void
syncobj_destroyed(
	HopObject *obj
){
	HopSyncPoints *pt;
	HopSurface *s;

	pt = points_of(obj);
	set_ref(&pt->acquire, NULL);
	set_ref(&pt->release, NULL);
	if (obj->create_args != NULL && obj->create_args->n >= 2) {
		s = surface_of(obj->create_args->obj[1]);
		if (s != NULL && s->syncobj == obj)
			s->syncobj = NULL;
	}
}

static const HopHooks syncobj_surface_hooks = {
	NULL, syncobj_after_request, NULL, NULL, syncobj_destroyed, NULL,
	FALSE, FALSE, FALSE
};

/*
 * feedback_event:
 *
 * The compositor's main device, as dmabuf feedback reports it: the GPU
 * the program's buffers live on.  A migration compares it with the
 * target's.
 */
static gboolean
feedback_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopApp *app;
	dev_t dev;

	if ((gint)opcode != ops.feedback_main_device || args->v[0].a == NULL
	    || args->v[0].a->size != sizeof(dev_t))
		return TRUE;
	memcpy(&dev, args->v[0].a->data, sizeof(dev_t));
	app = obj->client->app;
	app->gpu_dev = (guint64)dev;
	app->gpu_known = TRUE;
	return TRUE;
}

static const HopHooks dmabuf_feedback_hooks = {
	NULL, NULL, feedback_event, NULL, NULL, NULL, FALSE, FALSE, FALSE
};

/**
 * hop_hooks_uses_gpu:
 * @client: a client
 *
 * Returns: TRUE when it has GPU buffers, or the means to make them.
 */
gboolean
hop_hooks_uses_gpu(
	HopClient *client
){
	GList *l;

	for (l = client->objects.head; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->dead || obj->resource == NULL)
			continue;
		if (obj->info == if_params || obj->info == if_syncobj_surface
		    || g_strcmp0(obj->info->name, "zwp_linux_dmabuf_v1") == 0
		    || (obj->info == if_buffer && obj->parent != NULL
		        && obj->parent->info == if_params))
			return TRUE;
	}
	return FALSE;
}

/* ------------------------------------- clipboard, drag and drop, IME */

/* a selection device (wl_data_device or primary selection) */
typedef struct {
	HopObject *owned;           /* the program's source as selection (ref) */
	HopObject *drag;            /* the source of a drag in progress (ref) */
	gboolean   drag_entered;
} HopDevice;

/* a data source (either kind) */
typedef struct {
	gboolean cancelled;         /* replaced as selection, or the drag ended */
	gboolean finished;
} HopSource;

static HopDevice *
device_of(
	HopObject *obj
){
	return (HopDevice *)hop_object_hook_data(obj, sizeof(HopDevice));
}

static HopSource *
source_of(
	HopObject *obj
){
	return (HopSource *)hop_object_hook_data(obj, sizeof(HopSource));
}

/*
 * device_after_request:
 *
 * Which source the program made the selection (it moves with it), and
 * which one it is dragging (a drag does not move: it is cancelled).
 */
static void
device_after_request(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args,
	HopObject *child
){
	HopDevice *d;

	(void)child;
	d = device_of(obj);
	if ((obj->info == if_data_device && (gint)opcode == ops.dd_set_selection)
	    || (obj->info == if_psel_device && (gint)opcode == ops.ps_set_selection)) {
		set_ref(&d->owned, args->obj[0]);
		if (args->obj[0] != NULL)
			source_of(args->obj[0])->cancelled = FALSE;
	} else if (obj->info == if_data_device
	           && (gint)opcode == ops.dd_start_drag) {
		set_ref(&d->drag, args->obj[0]);
		d->drag_entered = FALSE;
	}
}

static gboolean
device_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopDevice *d;

	(void)args;
	if (obj->info != if_data_device)
		return TRUE;
	d = device_of(obj);
	if ((gint)opcode == ops.dd_enter)
		d->drag_entered = TRUE;
	else if ((gint)opcode == ops.dd_leave || (gint)opcode == ops.dd_drop)
		d->drag_entered = FALSE;
	return TRUE;
}

static void
device_destroyed(
	HopObject *obj
){
	HopDevice *d;

	d = device_of(obj);
	set_ref(&d->owned, NULL);
	set_ref(&d->drag, NULL);
}

static const HopHooks device_hooks = {
	NULL, device_after_request, device_event, NULL, device_destroyed, NULL,
	FALSE, FALSE, FALSE
};

static gboolean
source_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	HopSource *src;

	(void)args;
	src = source_of(obj);
	if ((obj->info == if_data_source && (gint)opcode == ops.ds_cancelled)
	    || (obj->info == if_psel_source && (gint)opcode == ops.pss_cancelled))
		src->cancelled = TRUE;
	else if (obj->info == if_data_source && (gint)opcode == ops.ds_dnd_finished)
		src->finished = TRUE;
	return TRUE;
}

static const HopHooks source_hooks = {
	NULL, NULL, source_event, NULL, NULL, NULL, FALSE, FALSE, FALSE
};

static gboolean
text_input_event(
	HopObject *obj,
	guint      opcode,
	HopArgs   *args
){
	if ((gint)opcode == ops.ti_enter)
		set_ref(&focus_of(obj)->focus, args->obj[0]);
	else if ((gint)opcode == ops.ti_leave)
		set_ref(&focus_of(obj)->focus, NULL);
	return TRUE;
}

static const HopHooks text_input_hooks = {
	NULL, NULL, text_input_event, NULL, focus_destroyed, NULL,
	FALSE, FALSE, FALSE
};

/*
 * leave_selection:
 * @obj: a live object of the client leaving its compositor
 *
 * The old compositor's offers and drag go: the selection is emptied
 * (the new compositor offers its own on the next focus), a drag in
 * progress is cancelled (it cannot move: its grab is the old
 * compositor's), and text input leaves.
 */
static void
leave_selection(
	HopObject *obj
){
	if (obj->info == if_data_device || obj->info == if_psel_device) {
		HopDevice *d;

		d = device_of(obj);
		if (d->drag != NULL) {
			HopSource *src;

			src = source_of(d->drag);
			if (d->drag_entered)
				hop_post(obj, (guint)ops.dd_leave, "");
			if (!src->cancelled && !src->finished)
				hop_post(d->drag, (guint)ops.ds_cancelled, "");
			src->cancelled = TRUE;
			set_ref(&d->drag, NULL);
			d->drag_entered = FALSE;
		}
		hop_post(obj, (guint)(obj->info == if_data_device
		                      ? ops.dd_selection : ops.ps_selection),
		         "o", (HopObject *)NULL);
	} else if (obj->info == if_text_input) {
		HopFocus *f;

		f = focus_of(obj);
		if (f->focus != NULL && f->focus->resource != NULL)
			hop_post(obj, (guint)ops.ti_leave, "o", f->focus);
		set_ref(&f->focus, NULL);
	}
}

/**
 * hop_hooks_after_held:
 * @client: a client whose held events were just delivered (or that
 *   just got the keyboard)
 *
 * A program that owned the clipboard owns it on the new compositor
 * too: its source (rebuilt, offering the same types) is made the
 * selection again with a serial of the new compositor's.  With no
 * input serial from it yet, that waits for the first keyboard enter.
 */
void
hop_hooks_after_held(
	HopClient *client
){
	gboolean want;
	GList *l;

	want = FALSE;
	for (l = client->objects.head; l != NULL; l = l->next) {
		HopObject *obj;
		HopDevice *d;

		obj = (HopObject *)l->data;
		if ((obj->info != if_data_device && obj->info != if_psel_device)
		    || obj->resource == NULL || obj->proxy == NULL
		    || obj->hook_data == NULL)
			continue;
		d = device_of(obj);
		if (d->owned == NULL || d->owned->resource == NULL
		    || d->owned->proxy == NULL || source_of(d->owned)->cancelled)
			continue;
		want = TRUE;
		if (client->last_input_serial == 0)
			continue;
		hop_send(obj, NULL, (guint)(obj->info == if_data_device
		                            ? ops.dd_set_selection : ops.ps_set_selection),
		         "ou", d->owned, client->last_input_serial);
		want = FALSE;
		hop_log("selection re-asserted on the new compositor\n");
	}
	client->selection_pending = want;
}

/* ---------------------------------------------------------------- */

/*
 * op_of:
 * @info: (nullable): an interface
 * @name: a message
 * @request: a request (TRUE) or an event
 *
 * Returns: the opcode; aborts when the table lacks it, which means
 *   gowl-hop was built against protocol XML it does not understand.
 */
static gint
op_of(
	HopIface    *info,
	const gchar *name,
	gboolean     request
){
	HopMsgInfo *msgs;
	guint n;
	guint i;

	if (info == NULL)
		g_error("gowl-hop: protocol table lacks the interface for %s", name);
	msgs = request ? info->requests : info->events;
	n = request ? info->n_requests : info->n_events;
	for (i = 0; i < n; i++) {
		if (strcmp(msgs[i].name, name) == 0)
			return (gint)i;
	}
	g_error("gowl-hop: %s has no %s %s", info->name,
	        request ? "request" : "event", name);
	return -1;
}

static HopIface *
must(
	const gchar *name
){
	HopIface *info;

	info = hop_iface_by_name(name);
	if (info == NULL)
		g_error("gowl-hop: protocol table lacks %s", name);
	return info;
}

static void
set_hooks(
	const gchar    *name,
	const HopHooks *hooks
){
	HopIface *info;

	info = hop_iface_by_name(name);
	if (info != NULL)
		info->hooks = hooks;
}

/**
 * hop_hooks_install:
 *
 * Resolves the opcodes this file uses and installs the hooks.
 */
void
hop_hooks_install(void)
{
	static gboolean done = FALSE;
	HopIface *wm_base;
	HopIface *subcomp;

	if (done)
		return;
	done = TRUE;

	if_surface = must("wl_surface");
	if_buffer = must("wl_buffer");
	if_callback = must("wl_callback");
	if_xdg_surface = must("xdg_surface");
	if_xdg_toplevel = must("xdg_toplevel");
	if_xdg_popup = must("xdg_popup");
	if_subsurface = must("wl_subsurface");
	if_pointer = must("wl_pointer");
	if_keyboard = must("wl_keyboard");
	if_touch = must("wl_touch");
	if_feedback = must("wp_presentation_feedback");
	if_token = must("xdg_activation_token_v1");
	if_locked = must("zwp_locked_pointer_v1");
	if_confined = must("zwp_confined_pointer_v1");
	wm_base = must("xdg_wm_base");
	subcomp = must("wl_subcompositor");
	if_params = must("zwp_linux_buffer_params_v1");
	if_syncobj_surface = must("wp_linux_drm_syncobj_surface_v1");
	if_dmabuf_feedback = must("zwp_linux_dmabuf_feedback_v1");
	if_data_device = must("wl_data_device");
	if_data_source = must("wl_data_source");
	if_psel_device = must("zwp_primary_selection_device_v1");
	if_psel_source = must("zwp_primary_selection_source_v1");
	if_text_input = must("zwp_text_input_v3");

	ops.surface_attach = op_of(if_surface, "attach", TRUE);
	ops.surface_frame = op_of(if_surface, "frame", TRUE);
	ops.surface_commit = op_of(if_surface, "commit", TRUE);
	ops.surface_damage = op_of(if_surface, "damage", TRUE);
	ops.surface_damage_buffer = op_of(if_surface, "damage_buffer", TRUE);
	ops.surface_enter = op_of(if_surface, "enter", FALSE);
	ops.surface_leave = op_of(if_surface, "leave", FALSE);
	ops.buffer_release = op_of(if_buffer, "release", FALSE);
	ops.callback_done = op_of(if_callback, "done", FALSE);
	ops.wm_base_get_xdg_surface = op_of(wm_base, "get_xdg_surface", TRUE);
	ops.xdg_surface_get_toplevel = op_of(if_xdg_surface, "get_toplevel", TRUE);
	ops.xdg_surface_get_popup = op_of(if_xdg_surface, "get_popup", TRUE);
	ops.xdg_surface_ack_configure = op_of(if_xdg_surface, "ack_configure", TRUE);
	ops.xdg_surface_configure = op_of(if_xdg_surface, "configure", FALSE);
	ops.popup_done = op_of(if_xdg_popup, "popup_done", FALSE);
	ops.subcompositor_get_subsurface = op_of(subcomp, "get_subsurface", TRUE);
	ops.subsurface_place_above = op_of(if_subsurface, "place_above", TRUE);
	ops.subsurface_place_below = op_of(if_subsurface, "place_below", TRUE);
	ops.pointer_enter = op_of(if_pointer, "enter", FALSE);
	ops.pointer_leave = op_of(if_pointer, "leave", FALSE);
	ops.pointer_frame = op_of(if_pointer, "frame", FALSE);
	ops.keyboard_enter = op_of(if_keyboard, "enter", FALSE);
	ops.keyboard_leave = op_of(if_keyboard, "leave", FALSE);
	ops.touch_down = op_of(if_touch, "down", FALSE);
	ops.touch_up = op_of(if_touch, "up", FALSE);
	ops.touch_cancel = op_of(if_touch, "cancel", FALSE);
	ops.feedback_discarded = op_of(if_feedback, "discarded", FALSE);
	ops.token_commit = op_of(if_token, "commit", TRUE);
	ops.token_done = op_of(if_token, "done", FALSE);
	ops.locked_unlocked = op_of(if_locked, "unlocked", FALSE);
	ops.confined_unconfined = op_of(if_confined, "unconfined", FALSE);
	ops.toplevel_set_title = op_of(if_xdg_toplevel, "set_title", TRUE);
	ops.toplevel_set_app_id = op_of(if_xdg_toplevel, "set_app_id", TRUE);
	ops.params_create = op_of(if_params, "create", TRUE);
	ops.params_create_immed = op_of(if_params, "create_immed", TRUE);
	ops.params_created = op_of(if_params, "created", FALSE);
	ops.syncobj_get_surface = op_of(must("wp_linux_drm_syncobj_manager_v1"),
	                                "get_surface", TRUE);
	ops.syncobj_set_acquire = op_of(if_syncobj_surface, "set_acquire_point",
	                                TRUE);
	ops.syncobj_set_release = op_of(if_syncobj_surface, "set_release_point",
	                                TRUE);
	ops.feedback_main_device = op_of(if_dmabuf_feedback, "main_device", FALSE);
	ops.keyboard_key = op_of(if_keyboard, "key", FALSE);
	ops.pointer_button = op_of(if_pointer, "button", FALSE);
	ops.dd_start_drag = op_of(if_data_device, "start_drag", TRUE);
	ops.dd_set_selection = op_of(if_data_device, "set_selection", TRUE);
	ops.dd_enter = op_of(if_data_device, "enter", FALSE);
	ops.dd_leave = op_of(if_data_device, "leave", FALSE);
	ops.dd_drop = op_of(if_data_device, "drop", FALSE);
	ops.dd_selection = op_of(if_data_device, "selection", FALSE);
	ops.ds_cancelled = op_of(if_data_source, "cancelled", FALSE);
	ops.ds_dnd_finished = op_of(if_data_source, "dnd_finished", FALSE);
	ops.ps_set_selection = op_of(if_psel_device, "set_selection", TRUE);
	ops.ps_selection = op_of(if_psel_device, "selection", FALSE);
	ops.pss_cancelled = op_of(if_psel_source, "cancelled", FALSE);
	ops.ti_enter = op_of(if_text_input, "enter", FALSE);
	ops.ti_leave = op_of(if_text_input, "leave", FALSE);

	set_hooks("wl_surface", &surface_hooks);
	set_hooks("wl_callback", &callback_hooks);
	set_hooks("wl_buffer", &buffer_hooks);
	set_hooks("wl_shm_pool", &ghost_hooks);
	set_hooks("wl_region", &ghost_hooks);
	set_hooks("xdg_positioner", &ghost_hooks);
	set_hooks("xdg_wm_base", &wm_base_hooks);
	set_hooks("xdg_surface", &xdg_surface_hooks);
	set_hooks("xdg_popup", &popup_hooks);
	set_hooks("xdg_toplevel", &toplevel_hooks);
	set_hooks("wl_subcompositor", &subcompositor_hooks);
	set_hooks("wl_subsurface", &subsurface_hooks);
	set_hooks("wl_pointer", &pointer_hooks);
	set_hooks("wl_keyboard", &keyboard_hooks);
	set_hooks("wl_touch", &touch_hooks);
	set_hooks("wp_presentation_feedback", &feedback_hooks);
	set_hooks("xdg_activation_token_v1", &token_hooks);
	set_hooks("zwp_locked_pointer_v1", &constraint_hooks);
	set_hooks("zwp_confined_pointer_v1", &constraint_hooks);
	set_hooks("zwp_linux_buffer_params_v1", &params_hooks);
	set_hooks("wp_linux_drm_syncobj_timeline_v1", &timeline_hooks);
	set_hooks("wp_linux_drm_syncobj_manager_v1", &syncobj_manager_hooks);
	set_hooks("wp_linux_drm_syncobj_surface_v1", &syncobj_surface_hooks);
	set_hooks("zwp_linux_dmabuf_feedback_v1", &dmabuf_feedback_hooks);
	set_hooks("wl_data_device", &device_hooks);
	set_hooks("zwp_primary_selection_device_v1", &device_hooks);
	set_hooks("wl_data_source", &source_hooks);
	set_hooks("zwp_primary_selection_source_v1", &source_hooks);
	set_hooks("zwp_text_input_v3", &text_input_hooks);
}

/**
 * hop_hooks_skip_rebuild:
 * @obj: an object
 *
 * Returns: TRUE when the generic rebuild must leave @obj alone: the
 *   hooks rebuild it (frame callbacks), or it must not come back
 *   (popups, presentation feedback, a committed activation token, a
 *   oneshot constraint that ended).
 */
gboolean
hop_hooks_skip_rebuild(
	HopObject *obj
){
	const HopHooks *h;

	h = obj->info->hooks;
	if (h != NULL && h->custom_rebuild)
		return TRUE;
	if (obj->info == if_token && flags_of(obj)->committed)
		return TRUE;
	if ((obj->info == if_locked || obj->info == if_confined)
	    && flags_of(obj)->defunct)
		return TRUE;
	return FALSE;
}

/**
 * hop_hooks_lacks_capability:
 * @obj: an object being rebuilt
 * @conn: the connection it is being rebuilt on
 *
 * A wl_pointer, wl_keyboard or wl_touch whose capability @conn's seat
 * does not have: asking for it would be wl_seat.missing_capability,
 * and the target would kill the connection.  Such an object is left
 * out of the rebuild and is dead after the swap -- its requests go
 * nowhere -- and the application, told the target's capabilities by
 * the seat's own event, releases it as it would on any hotplug.
 * Objects made from it (a relative pointer, a constraint, a cursor
 * shape device) cannot be made either, and go with it.
 *
 * Returns: TRUE when @obj must not be made on @conn.
 */
gboolean
hop_hooks_lacks_capability(
	HopObject *obj,
	HopConn   *conn
){
	guint32 need;

	if (conn == NULL || conn->seat_caps < 0)
		return FALSE;
	if (obj->info == if_pointer)
		need = WL_SEAT_CAPABILITY_POINTER;
	else if (obj->info == if_keyboard)
		need = WL_SEAT_CAPABILITY_KEYBOARD;
	else if (obj->info == if_touch)
		need = WL_SEAT_CAPABILITY_TOUCH;
	else
		return FALSE;
	return ((guint32)conn->seat_caps & need) == 0;
}

/* ---------------------------------------------------------------- */

static gint
surface_depth(
	HopObject *obj
){
	HopSurface *s;
	gint depth;

	depth = 0;
	s = surface_of(obj);
	while (s != NULL && s->role == ROLE_SUBSURFACE && s->sub_parent != NULL
	       && depth < 64) {
		depth++;
		s = surface_of(s->sub_parent);
	}
	return depth;
}

static gint
deeper_first(
	gconstpointer a,
	gconstpointer b
){
	return surface_depth((HopObject *)b) - surface_depth((HopObject *)a);
}

static gboolean
all_configured(
	gpointer data
){
	GList *l;

	for (l = (GList *)data; l != NULL; l = l->next) {
		if (!xdg_data((HopObject *)l->data)->next_configured)
			return FALSE;
	}
	return TRUE;
}

/**
 * hop_hooks_rebuild:
 * @client: a client
 * @conn: the connection being built
 * @mig: the migration
 * @deadline: monotonic time (µs)
 * @error: return location for an error
 *
 * After the generic pass made every object on @conn: the first commit
 * of each toplevel (no buffer), the wait for its first configure, the
 * ack, the stacking of subsurfaces, and then each surface's committed
 * buffer and frame callbacks, children before parents.
 *
 * Returns: TRUE when every toplevel was configured in time.
 */
gboolean
hop_hooks_rebuild(
	HopClient    *client,
	HopConn      *conn,
	HopMigration *mig,
	gint64        deadline,
	GError      **error
){
	GList *toplevels;
	GList *surfaces;
	GList *l;
	gboolean ok;

	/* 1. every toplevel's initial commit, then its first configure */
	toplevels = NULL;
	surfaces = NULL;
	for (l = client->objects.head; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->info == if_xdg_surface && obj->next_proxy != NULL) {
			HopXdgSurface *x;

			x = xdg_data(obj);
			x->next_configured = FALSE;
			x->has_next_acked = FALSE;
			if (x->role == ROLE_TOPLEVEL && x->surface != NULL
			    && x->surface->next_proxy != NULL
			    && x->role_obj != NULL && x->role_obj->next_proxy != NULL) {
				hop_send(x->surface, mig, (guint)ops.surface_commit, "");
				toplevels = g_list_prepend(toplevels, obj);
			}
		} else if (obj->info == if_surface && obj->next_proxy != NULL
		           && surface_data(obj)->role != ROLE_POPUP
		           && (surface_data(obj)->xdg == NULL
		               || xdg_data(surface_data(obj)->xdg)->role_obj != NULL)) {
			surfaces = g_list_prepend(surfaces, obj);
		}
	}
	ok = hop_conn_wait(conn, all_configured, toplevels, deadline, error);
	if (!ok) {
		g_list_free(toplevels);
		g_list_free(surfaces);
		return FALSE;
	}

	/* 2. ack each; its configures are then the rebuild's, not the app's */
	for (l = toplevels; l != NULL; l = l->next) {
		HopObject *obj;
		HopXdgSurface *x;

		obj = (HopObject *)l->data;
		x = xdg_data(obj);
		hop_send(obj, mig, (guint)ops.xdg_surface_ack_configure, "u",
		         x->next_serial);
		x->next_acked = x->next_serial;
		x->has_next_acked = TRUE;
		x->next_gen = client->conn_gen + 1;
		x->acked_any = TRUE;
		x->acked_gen = x->next_gen;
	}

	/* 3. subsurface stacking, in the order the application asked */
	for (l = surfaces; l != NULL; l = l->next) {
		HopSurface *s;
		GList *k;

		s = surface_data((HopObject *)l->data);
		for (k = s->stack.head; k != NULL; k = k->next) {
			HopStackOp *op;

			op = (HopStackOp *)k->data;
			if (op->sub->next_proxy != NULL)
				hop_send(op->sub, mig, op->opcode, "o", op->sibling);
		}
	}

	/* 4. buffers, frame callbacks and commits: children first */
	surfaces = g_list_sort(surfaces, deeper_first);
	for (l = surfaces; l != NULL; l = l->next) {
		HopObject *obj;
		HopSurface *s;
		GList *k;

		gboolean shown;

		obj = (HopObject *)l->data;
		s = surface_data(obj);
		shown = s->buffer != NULL && hop_materialize(mig, s->buffer) != NULL;

		/* explicit sync: the buffer's last points come with it, or the
		 * buffer cannot (a commit without them is a protocol error) */
		if (shown && s->syncobj != NULL && s->syncobj->next_proxy != NULL) {
			HopSyncPoints *pt;

			pt = points_of(s->syncobj);
			if (pt->acquire != NULL && pt->release != NULL
			    && hop_materialize(mig, pt->acquire) != NULL
			    && hop_materialize(mig, pt->release) != NULL) {
				hop_send(s->syncobj, mig, (guint)ops.syncobj_set_acquire,
				         "ouu", pt->acquire, pt->acquire_hi,
				         pt->acquire_lo);
				hop_send(s->syncobj, mig, (guint)ops.syncobj_set_release,
				         "ouu", pt->release, pt->release_hi,
				         pt->release_lo);
			} else {
				shown = FALSE;
			}
		}

		if (shown) {
			hop_send(obj, mig, (guint)ops.surface_attach, "oii",
			         s->buffer, 0, 0);
			if (obj->version >= 4)
				hop_send(obj, mig, (guint)ops.surface_damage_buffer, "iiii",
				         0, 0, G_MAXINT32, G_MAXINT32);
			else
				hop_send(obj, mig, (guint)ops.surface_damage, "iiii",
				         0, 0, G_MAXINT32, G_MAXINT32);
			if (s->buffer->info == if_buffer)
				((HopBuffer *)hop_object_hook_data(s->buffer,
					sizeof(HopBuffer)))->on_next = TRUE;

			/* a surface shown gets its frames; one that is not would
			 * never answer them, so the swap answers them instead */
			for (k = s->frames; k != NULL; k = k->next) {
				HopObject *cb;

				cb = (HopObject *)k->data;
				if (cb->resource != NULL && cb->create_args != NULL)
					hop_marshal(obj, mig, (guint)ops.surface_frame,
					            cb->create_args, cb);
			}
		}
		hop_send(obj, mig, (guint)ops.surface_commit, "");
	}
	g_list_free(toplevels);
	g_list_free(surfaces);
	return TRUE;
}

/**
 * hop_hooks_before_swap:
 * @client: a client leaving its current connection (for a new one, or
 *   because the compositor went away)
 *
 * What the application must hear from the compositor it is leaving:
 * the focus leaves, the outputs leave, popups are dismissed, frames
 * that will not be shown are discarded, buffers no one holds any more
 * are released.  With no connection being built (a detach), frame
 * callbacks and buffers wait for the next one instead.
 */
void
hop_hooks_before_swap(
	HopClient *client
){
	gboolean swapping;
	GList *objs;
	GList *l;

	swapping = client->next_conn != NULL;
	objs = NULL;
	for (l = client->objects.head; l != NULL; l = l->next)
		objs = g_list_prepend(objs, hop_object_ref((HopObject *)l->data));
	objs = g_list_reverse(objs);

	for (l = objs; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->resource == NULL)
			continue;

		if (obj->info == if_pointer || obj->info == if_keyboard) {
			HopFocus *f;

			f = focus_of(obj);
			if (f->focus != NULL && f->focus->resource != NULL) {
				hop_post(obj, (guint)(obj->info == if_pointer
				                      ? ops.pointer_leave : ops.keyboard_leave),
				         "uo", hop_client_next_serial(client), f->focus);
				if (obj->info == if_pointer)
					hop_post(obj, (guint)ops.pointer_frame, "");
			}
			set_ref(&f->focus, NULL);
		} else if (obj->info == if_touch) {
			HopFocus *f;

			f = focus_of(obj);
			if (f->touches > 0)
				hop_post(obj, (guint)ops.touch_cancel, "");
			f->touches = 0;
			set_ref(&f->focus, NULL);
		} else if (obj->info == if_surface) {
			HopSurface *s;

			s = surface_data(obj);
			while (s->outputs != NULL) {
				HopObject *out;

				out = (HopObject *)s->outputs->data;
				s->outputs = g_list_delete_link(s->outputs, s->outputs);
				hop_post(obj, (guint)ops.surface_leave, "o", out);
				hop_object_unref(out);
			}
		} else if (obj->info == if_data_device || obj->info == if_psel_device
		           || obj->info == if_text_input) {
			leave_selection(obj);
		} else if (obj->info == if_xdg_popup) {
			hop_post(obj, (guint)ops.popup_done, "");
			obj->dead = TRUE;
		} else if (obj->info == if_feedback) {
			hop_post(obj, (guint)ops.feedback_discarded, "");
		} else if (obj->info == if_token) {
			HopFlags *f;

			f = flags_of(obj);
			if (f->committed && !f->done) {
				hop_post(obj, (guint)ops.token_done, "s", "");
				f->done = TRUE;
			}
		} else if (swapping && obj->info == if_buffer) {
			HopBuffer *b;

			b = (HopBuffer *)hop_object_hook_data(obj, sizeof(HopBuffer));
			if (b->busy && !b->on_next) {
				hop_post(obj, (guint)ops.buffer_release, "");
				b->busy = FALSE;
			}
		} else if (swapping && obj->info == if_callback
		           && obj->next_proxy == NULL) {
			/* a frame on a surface that does not come along */
			hop_post(obj, (guint)ops.callback_done, "u",
			         (guint32)(g_get_monotonic_time() / 1000));
		}
	}
	g_list_free_full(objs, (GDestroyNotify)hop_object_unref);
}

/**
 * hop_hooks_after_swap:
 * @client: a client that changed connection
 *
 * Forgets what only meant something on the old connection.
 */
void
hop_hooks_after_swap(
	HopClient *client
){
	GList *l;

	for (l = client->objects.head; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->info == if_buffer && obj->hook_data != NULL)
			((HopBuffer *)obj->hook_data)->on_next = FALSE;
	}
}

/**
 * hop_hooks_abort:
 * @client: a client whose migration failed
 */
void
hop_hooks_abort(
	HopClient *client
){
	GList *l;

	for (l = client->objects.head; l != NULL; l = l->next) {
		HopObject *obj;

		obj = (HopObject *)l->data;
		if (obj->info == if_buffer && obj->hook_data != NULL)
			((HopBuffer *)obj->hook_data)->on_next = FALSE;
		if (obj->info == if_xdg_surface && obj->hook_data != NULL) {
			((HopXdgSurface *)obj->hook_data)->next_configured = FALSE;
			((HopXdgSurface *)obj->hook_data)->has_next_acked = FALSE;
		}
	}
}

/*
 * last_string:
 * @obj: an object
 * @opcode: a setter taking one string
 *
 * Returns: (transfer none) (nullable): the value it was last set to.
 */
static const gchar *
last_string(
	HopObject *obj,
	gint       opcode
){
	GList *l;

	for (l = obj->log.tail; l != NULL; l = l->prev) {
		HopCall *c;

		c = (HopCall *)l->data;
		if ((gint)c->opcode == opcode && c->args->n > 0
		    && c->args->type[0] == 's')
			return c->args->v[0].s;
	}
	return NULL;
}

/**
 * hop_hooks_describe:
 * @client: a client
 * @windows: the array to add its toplevels to
 */
void
hop_hooks_describe(
	HopClient *client,
	JsonArray *windows
){
	GList *l;

	for (l = client->objects.head; l != NULL; l = l->next) {
		HopObject *obj;
		JsonObject *o;
		const gchar *s;

		obj = (HopObject *)l->data;
		if (obj->info != if_xdg_toplevel || obj->resource == NULL)
			continue;
		o = json_object_new();
		s = last_string(obj, ops.toplevel_set_title);
		json_object_set_string_member(o, "title", s != NULL ? s : "");
		s = last_string(obj, ops.toplevel_set_app_id);
		json_object_set_string_member(o, "app_id", s != NULL ? s : "");
		json_object_set_int_member(o, "client_pid", (gint64)client->pid);
		json_array_add_object_element(windows, o);
	}
}
