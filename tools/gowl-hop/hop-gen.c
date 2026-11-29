/*
 * hop-gen - generate gowl-hop's forwarding tables from protocol XML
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
 * hop-gen OUT.c PROTOCOL.xml...
 *
 * gowl-hop forwards every request and event through libwayland's
 * generic dispatchers, so it needs no per-message C function.  What it
 * does need, and what `struct wl_interface' does not carry, is what
 * each message MEANS for a proxy that must be able to rebuild the
 * object on another compositor:
 *
 *   - which requests and events are destructors (type="destructor"),
 *     because a destructor request must destroy the server resource
 *     and a destructor event must destroy both ends;
 *   - which requests create an object (a typed new_id argument), so
 *     the creation can be recorded and replayed;
 *   - which requests are setters whose LAST value is the object's
 *     state (set_title, set_size, ...), and which of them share one
 *     state slot (set_maximized and unset_maximized are one bit);
 *   - which carry file descriptors or object references.
 *
 * This program reads the protocol XML with GMarkupParser and writes
 * those facts as a table (`hop_ifaces[]') next to a reference to the
 * scanner-generated `struct wl_interface' of each interface.  The
 * defaults it derives from names are only defaults: hop-policy.c
 * corrects the ones a name gets wrong (set_minimized is an action,
 * wl_region.add accumulates) by name, at startup.
 */

#include <glib.h>
#include <stdio.h>
#include <string.h>

/* message flags; must match hop-proto.h */
#define GEN_MSG_DESTRUCTOR (1u << 0)
#define GEN_MSG_NEW_ID     (1u << 1)
#define GEN_MSG_FD         (1u << 2)
#define GEN_MSG_OBJECT     (1u << 3)
#define GEN_MSG_UNTYPED_ID (1u << 4)

/* one request or event as read from the XML */
typedef struct {
	gchar *name;
	guint  flags;
	guint  since;
	gint   slot;          /* setter slot, -1 when not a setter */
} GenMsg;

/* one interface as read from the XML */
typedef struct {
	gchar     *name;
	guint      version;
	GPtrArray *requests;  /* GenMsg* */
	GPtrArray *events;    /* GenMsg* */
	GPtrArray *slot_keys; /* gchar*: setter state keys, index = slot */
} GenIface;

/* parser state for one file */
typedef struct {
	GPtrArray *ifaces;    /* GenIface*, all files */
	GenIface  *cur;
	GenMsg    *msg;
	gboolean   msg_is_request;
} GenState;

static void
gen_msg_free(
	gpointer data
){
	GenMsg *m;

	m = (GenMsg *)data;
	g_free(m->name);
	g_free(m);
}

static void
gen_iface_free(
	gpointer data
){
	GenIface *i;

	i = (GenIface *)data;
	g_free(i->name);
	g_ptr_array_unref(i->requests);
	g_ptr_array_unref(i->events);
	g_ptr_array_unref(i->slot_keys);
	g_free(i);
}

/*
 * attr:
 * @names: attribute names
 * @values: attribute values
 * @key: the attribute wanted
 *
 * Returns: (transfer none) (nullable): the value of @key, or NULL.
 */
static const gchar *
attr(
	const gchar **names,
	const gchar **values,
	const gchar  *key
){
	guint i;

	for (i = 0; names[i] != NULL; i++) {
		if (strcmp(names[i], key) == 0)
			return values[i];
	}
	return NULL;
}

/*
 * setter_slot:
 * @iface: the interface the request belongs to
 * @name: the request's name
 *
 * A request named set_X or unset_X sets state X: replaying the last
 * one called rebuilds that state.  set_X and unset_X share the slot,
 * so whichever came last wins.
 *
 * Returns: the slot index, or -1 when @name is not a setter.
 */
static gint
setter_slot(
	GenIface    *iface,
	const gchar *name
){
	const gchar *key;
	guint i;

	if (g_str_has_prefix(name, "set_"))
		key = name + 4;
	else if (g_str_has_prefix(name, "unset_"))
		key = name + 6;
	else
		return -1;

	for (i = 0; i < iface->slot_keys->len; i++) {
		if (strcmp((const gchar *)g_ptr_array_index(iface->slot_keys, i),
		           key) == 0)
			return (gint)i;
	}
	g_ptr_array_add(iface->slot_keys, g_strdup(key));
	return (gint)(iface->slot_keys->len - 1);
}

static void
on_start(
	GMarkupParseContext *ctx,
	const gchar         *element,
	const gchar        **names,
	const gchar        **values,
	gpointer             user_data,
	GError             **error
){
	GenState *st;
	const gchar *v;

	(void)ctx;
	st = (GenState *)user_data;

	/* an interface: start collecting its messages */
	if (strcmp(element, "interface") == 0) {
		GenIface *i;

		i = g_new0(GenIface, 1);
		i->name = g_strdup(attr(names, values, "name"));
		v = attr(names, values, "version");
		i->version = v != NULL ? (guint)g_ascii_strtoull(v, NULL, 10) : 1;
		i->requests = g_ptr_array_new_with_free_func(gen_msg_free);
		i->events = g_ptr_array_new_with_free_func(gen_msg_free);
		i->slot_keys = g_ptr_array_new_with_free_func(g_free);
		if (i->name == NULL) {
			gen_iface_free(i);
			g_set_error(error, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT,
			            "interface without a name");
			return;
		}
		g_ptr_array_add(st->ifaces, i);
		st->cur = i;
		return;
	}

	/* a request or an event: its own facts come from its attributes */
	if ((strcmp(element, "request") == 0 || strcmp(element, "event") == 0)
	    && st->cur != NULL) {
		GenMsg *m;

		m = g_new0(GenMsg, 1);
		m->name = g_strdup(attr(names, values, "name"));
		v = attr(names, values, "since");
		m->since = v != NULL ? (guint)g_ascii_strtoull(v, NULL, 10) : 1;
		v = attr(names, values, "type");
		if (v != NULL && strcmp(v, "destructor") == 0)
			m->flags |= GEN_MSG_DESTRUCTOR;
		st->msg_is_request = element[0] == 'r';
		m->slot = st->msg_is_request && !(m->flags & GEN_MSG_DESTRUCTOR)
			? setter_slot(st->cur, m->name) : -1;
		g_ptr_array_add(st->msg_is_request ? st->cur->requests
		                                   : st->cur->events, m);
		st->msg = m;
		return;
	}

	/* an argument: what kind of value it carries */
	if (strcmp(element, "arg") == 0 && st->msg != NULL) {
		v = attr(names, values, "type");
		if (v == NULL)
			return;
		if (strcmp(v, "new_id") == 0) {
			st->msg->flags |= attr(names, values, "interface") != NULL
				? GEN_MSG_NEW_ID : GEN_MSG_UNTYPED_ID;
		} else if (strcmp(v, "fd") == 0) {
			st->msg->flags |= GEN_MSG_FD;
		} else if (strcmp(v, "object") == 0) {
			st->msg->flags |= GEN_MSG_OBJECT;
		}
	}
}

static void
on_end(
	GMarkupParseContext *ctx,
	const gchar         *element,
	gpointer             user_data,
	GError             **error
){
	GenState *st;

	(void)ctx;
	(void)error;
	st = (GenState *)user_data;
	if (strcmp(element, "interface") == 0) {
		st->cur = NULL;
	} else if (strcmp(element, "request") == 0
	           || strcmp(element, "event") == 0) {
		/* a request that creates an object is a creation, not a setter */
		if (st->msg != NULL
		    && (st->msg->flags & (GEN_MSG_NEW_ID | GEN_MSG_UNTYPED_ID)))
			st->msg->slot = -1;
		st->msg = NULL;
	}
}

/*
 * emit_msgs:
 * @out: where to write
 * @iface: the interface
 * @kind: "req" or "evt"
 * @msgs: the messages
 *
 * Writes one HopMsgInfo array.
 */
static void
emit_msgs(
	FILE        *out,
	GenIface    *iface,
	const gchar *kind,
	GPtrArray   *msgs
){
	guint i;

	if (msgs->len == 0)
		return;
	fprintf(out, "static HopMsgInfo %s_%s[] = {\n", iface->name, kind);
	for (i = 0; i < msgs->len; i++) {
		GenMsg *m;

		m = (GenMsg *)g_ptr_array_index(msgs, i);
		fprintf(out, "\t{ \"%s\", 0x%02xu, %uu, %s, %d },\n",
		        m->name, m->flags, m->since,
		        m->slot >= 0 ? "HOP_REPLAY_LAST" : "HOP_REPLAY_NONE",
		        m->slot);
	}
	fprintf(out, "};\n\n");
}

/*
 * emit:
 * @path: the output .c file
 * @ifaces: every interface read
 * @error: return location for an error
 *
 * Returns: TRUE when the file was written.
 */
static gboolean
emit(
	const gchar *path,
	GPtrArray   *ifaces,
	GError     **error
){
	FILE *out;
	guint i;

	out = fopen(path, "w");
	if (out == NULL) {
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
		            "cannot write %s", path);
		return FALSE;
	}

	fprintf(out, "/* Generated by hop-gen from protocol XML.  Do not edit. */\n\n");
	fprintf(out, "#include \"hop-proto.h\"\n\n");

	/* the scanner's interface structs; wl_* come from libwayland */
	for (i = 0; i < ifaces->len; i++) {
		GenIface *f;

		f = (GenIface *)g_ptr_array_index(ifaces, i);
		fprintf(out, "extern const struct wl_interface %s_interface;\n", f->name);
	}
	fprintf(out, "\n");

	for (i = 0; i < ifaces->len; i++) {
		GenIface *f;

		f = (GenIface *)g_ptr_array_index(ifaces, i);
		emit_msgs(out, f, "req", f->requests);
		emit_msgs(out, f, "evt", f->events);
	}

	fprintf(out, "HopIface hop_ifaces[] = {\n");
	for (i = 0; i < ifaces->len; i++) {
		GenIface *f;

		f = (GenIface *)g_ptr_array_index(ifaces, i);
		fprintf(out, "\t{ \"%s\", &%s_interface, %uu, %uu, ",
		        f->name, f->name, f->version, f->requests->len);
		if (f->requests->len > 0)
			fprintf(out, "%s_req, ", f->name);
		else
			fprintf(out, "NULL, ");
		fprintf(out, "%uu, ", f->events->len);
		if (f->events->len > 0)
			fprintf(out, "%s_evt, ", f->name);
		else
			fprintf(out, "NULL, ");
		fprintf(out, "%u, NULL },\n", f->slot_keys->len);
	}
	fprintf(out, "};\n\nconst guint hop_n_ifaces = %u;\n", ifaces->len);

	if (fclose(out) != 0) {
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
		            "cannot finish %s", path);
		return FALSE;
	}
	return TRUE;
}

int
main(
	int    argc,
	char **argv
){
	GMarkupParser parser = { on_start, on_end, NULL, NULL, NULL };
	g_autoptr(GPtrArray) ifaces = NULL;
	g_autoptr(GError) error = NULL;
	GenState st;
	gint i;

	if (argc < 3) {
		fprintf(stderr, "usage: hop-gen OUT.c PROTOCOL.xml...\n");
		return 2;
	}

	ifaces = g_ptr_array_new_with_free_func(gen_iface_free);
	memset(&st, 0, sizeof(st));
	st.ifaces = ifaces;

	/* every file into one interface list */
	for (i = 2; i < argc; i++) {
		g_autofree gchar *text = NULL;
		gsize len;
		GMarkupParseContext *ctx;
		gboolean ok;

		if (!g_file_get_contents(argv[i], &text, &len, &error)) {
			fprintf(stderr, "hop-gen: %s\n", error->message);
			return 1;
		}
		ctx = g_markup_parse_context_new(&parser, 0, &st, NULL);
		ok = g_markup_parse_context_parse(ctx, text, (gssize)len, &error)
		     && g_markup_parse_context_end_parse(ctx, &error);
		g_markup_parse_context_free(ctx);
		if (!ok) {
			fprintf(stderr, "hop-gen: %s: %s\n", argv[i], error->message);
			return 1;
		}
	}

	if (!emit(argv[1], ifaces, &error)) {
		fprintf(stderr, "hop-gen: %s\n", error->message);
		return 1;
	}
	return 0;
}
