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
 * hop-args.c - message arguments in gowl-hop's own terms.
 *
 * A HopArgs is a deep copy of one message's arguments where every
 * object is a HopObject: neither the application's resource nor an
 * upstream proxy, so a record made from a request can later be sent to
 * a different compositor.  Strings and arrays are copied, file
 * descriptors are owned (libwayland hands a dispatcher the fd it
 * received, and marshalling dups whatever it sends).
 */

#include "hop.h"

#include <string.h>
#include <unistd.h>
#include <fcntl.h>

G_DEFINE_QUARK(gowl-hop-error-quark, hop_error)

/*
 * hop_sig_parse:
 * @signature: a wl_message signature ("2?ou", ...)
 * @type: (out caller-allocates) (array fixed-size=20): wire types
 * @nullable: (out caller-allocates) (array fixed-size=20): null flags
 *
 * Splits a signature into one type character per argument; the
 * leading since-version digits are skipped and '?' marks the next
 * argument nullable.
 *
 * Returns: the number of arguments.
 */
guint
hop_sig_parse(
	const gchar *signature,
	gchar       *type,
	guint8      *nullable
){
	const gchar *p;
	guint n;
	gboolean next_null;

	n = 0;
	next_null = FALSE;
	for (p = signature; *p != '\0' && n < HOP_MAX_ARGS; p++) {
		if (*p >= '0' && *p <= '9')
			continue;
		if (*p == '?') {
			next_null = TRUE;
			continue;
		}
		type[n] = *p;
		nullable[n] = next_null ? 1 : 0;
		next_null = FALSE;
		n++;
	}
	return n;
}

/*
 * copy_array:
 * @src: (nullable): an array argument
 *
 * Returns: (transfer full) (nullable): a copy of @src.
 */
static struct wl_array *
copy_array(
	const struct wl_array *src
){
	struct wl_array *dst;
	void *data;

	if (src == NULL)
		return NULL;
	dst = g_new0(struct wl_array, 1);
	wl_array_init(dst);
	if (src->size > 0) {
		data = wl_array_add(dst, src->size);
		if (data != NULL)
			memcpy(data, src->data, src->size);
	}
	return dst;
}

static void
free_array(
	struct wl_array *a
){
	if (a == NULL)
		return;
	wl_array_release(a);
	g_free(a);
}

/*
 * args_from_wire:
 * @msg: the message
 * @args: what libwayland dispatched
 * @from_proxy: TRUE when objects in @args are proxies (an event),
 *   FALSE when they are resources (a request)
 *
 * The common half of hop_args_from_request() and hop_args_from_event():
 * scalars copied, strings and arrays duplicated, fds taken (the caller
 * no longer closes them), objects resolved to the HopObject behind
 * them.  New ids are left for the caller: what a new object is depends
 * on the direction.
 *
 * Returns: (transfer full): the arguments.
 */
static HopArgs *
args_from_wire(
	const struct wl_message *msg,
	union wl_argument       *args,
	gboolean                 from_proxy
){
	HopArgs *a;
	guint i;

	a = g_new0(HopArgs, 1);
	a->n = hop_sig_parse(msg->signature, a->type, a->nullable);

	for (i = 0; i < a->n; i++) {
		switch (a->type[i]) {
		case 's':
			a->v[i].s = g_strdup(args[i].s);
			break;
		case 'a':
			a->v[i].a = copy_array(args[i].a);
			break;
		case 'h':
			a->v[i].h = args[i].h;
			break;
		case 'o':
			if (args[i].o == NULL) {
				a->obj[i] = NULL;
			} else if (from_proxy) {
				a->obj[i] = hop_object_from_proxy(
					(struct wl_proxy *)args[i].o);
			} else {
				a->obj[i] = hop_object_from_resource(
					(struct wl_resource *)args[i].o);
			}
			if (a->obj[i] != NULL)
				hop_object_ref(a->obj[i]);
			break;
		case 'n':
			/* the caller fills obj[i]; keep the raw id for a request */
			a->v[i] = args[i];
			break;
		default:
			a->v[i] = args[i];
			break;
		}
	}
	return a;
}

/**
 * hop_args_from_request:
 * @msg: the request's message
 * @args: the arguments the application sent
 *
 * Returns: (transfer full): the request's arguments; a new_id's
 *   `v[i].n' still holds the application's id.
 */
HopArgs *
hop_args_from_request(
	const struct wl_message *msg,
	union wl_argument       *args
){
	return args_from_wire(msg, args, FALSE);
}

/**
 * hop_args_from_event:
 * @msg: the event's message
 * @args: the arguments the upstream sent
 *
 * Returns: (transfer full): the event's arguments; a new_id's
 *   `v[i].o' still holds the proxy libwayland made for it.
 */
HopArgs *
hop_args_from_event(
	const struct wl_message *msg,
	union wl_argument       *args
){
	return args_from_wire(msg, args, TRUE);
}

/**
 * hop_args_copy:
 * @src: arguments
 *
 * Returns: (transfer full): a deep copy; fds are duplicated.
 */
HopArgs *
hop_args_copy(
	const HopArgs *src
){
	HopArgs *a;
	guint i;

	a = g_new0(HopArgs, 1);
	*a = *src;
	for (i = 0; i < a->n; i++) {
		switch (a->type[i]) {
		case 's':
			a->v[i].s = g_strdup(src->v[i].s);
			break;
		case 'a':
			a->v[i].a = copy_array(src->v[i].a);
			break;
		case 'h':
			a->v[i].h = src->v[i].h >= 0
				? fcntl(src->v[i].h, F_DUPFD_CLOEXEC, 0) : -1;
			break;
		case 'o':
			if (a->obj[i] != NULL)
				hop_object_ref(a->obj[i]);
			break;
		default:
			break;
		}
	}
	return a;
}

/**
 * hop_args_free:
 * @args: (transfer full) (nullable): arguments
 *
 * Frees copies, closes owned fds and drops object references.
 */
void
hop_args_free(
	HopArgs *args
){
	guint i;

	if (args == NULL)
		return;
	for (i = 0; i < args->n; i++) {
		switch (args->type[i]) {
		case 's':
			g_free((gchar *)args->v[i].s);
			break;
		case 'a':
			free_array(args->v[i].a);
			break;
		case 'h':
			if (args->v[i].h >= 0)
				close(args->v[i].h);
			break;
		case 'o':
			if (args->obj[i] != NULL)
				hop_object_unref(args->obj[i]);
			break;
		default:
			break;
		}
	}
	g_free(args);
}

/**
 * hop_call_free:
 * @data: (transfer full): a HopCall
 */
void
hop_call_free(
	gpointer data
){
	HopCall *c;

	c = (HopCall *)data;
	if (c == NULL)
		return;
	hop_args_free(c->args);
	g_free(c);
}
