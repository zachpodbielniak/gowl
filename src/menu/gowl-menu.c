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
 * The menu model.  See gowl-menu.h for what this is and is not.
 *
 * Three things live here and nothing else does:
 *
 *   THE TREE, read from YAML.  Nesting is real nesting rather than
 *   omarchy's dotted keys, because YAML already has a way to say "these
 *   belong to that" and a second one invented on top of it is a second
 *   one to keep in sync.  Routes are still dotted, because a route is a
 *   thing people type.
 *
 *   THE GUARDS, answered in this process.  A guard is a question about
 *   the machine (is nmcli installed) or about the session (what is the
 *   layout), and the session half is answered by asking the compositor
 *   the same question a script would.  That is the whole trick: the IPC
 *   surface is already a complete vocabulary for the session's state, so
 *   the menu needs no vocabulary of its own and gains every command any
 *   module adds for free.
 *
 *   THE ACTIONS, run through the keybind dispatcher.  A row IS a keybind
 *   without a key -- same action enum, same argument, same code path --
 *   so anything bindable is menu-able and the two can never drift.
 */

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-menu"

#include "menu/gowl-menu.h"

#include "core/gowl-core-private.h"
#include "core/gowl-compositor.h"
#include "core/gowl-monitor.h"
#include "core/gowl-client.h"
#include "core/gowl-layout-registry.h"
#include "config/gowl-config.h"
#include "config/gowl-keybind.h"
#include "boxed/gowl-input-remap-rule.h"
#include "module/gowl-module-manager.h"
#include "tray/gowl-tray.h"
#include "gowl-enums.h"

#include "core/gowl-seat.h"
#include "stickers/gowl-sticker.h"
#include "stickers/gowl-sticker-store.h"
#include "emoji/gowl-emoji.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <math.h>
#include <string.h>

/* yaml-glib headers -- available via -Ideps/yaml-glib/src */
#include "yaml-glib.h"

/*
 * How deep a tree may nest.
 *
 * Not an arithmetic limit: it is a guard against a `target:' that points
 * at an ancestor, which is a cycle, and against a hand-written file
 * nested past the point where the breadcrumb stops fitting.  Six levels
 * is two more than anything shipped uses.
 */
#define GOWL_MENU_MAX_DEPTH (6)

/* ────────────────────────────────────────────────────────────────────
 * Guards
 * ──────────────────────────────────────────────────────────────────── */

typedef struct {
	GowlMenuGuardKind kind;
	gchar            *key;    /* the program, path, module or query */
	gchar            *is;     /* what the answer must be, or NULL */
	gboolean          truth;  /* for GOWL_MENU_GUARD_CONST */
	gboolean          negate;
} GowlMenuGuard;

static void
guard_clear(GowlMenuGuard *g)
{
	g_clear_pointer(&g->key, g_free);
	g_clear_pointer(&g->is, g_free);
	g->kind = GOWL_MENU_GUARD_NONE;
	g->truth = FALSE;
	g->negate = FALSE;
}

/* ────────────────────────────────────────────────────────────────────
 * Entries
 * ──────────────────────────────────────────────────────────────────── */

typedef struct _GowlMenuEntry GowlMenuEntry;

struct _GowlMenuEntry {
	gchar      *id;        /* the last route segment */
	gchar      *route;     /* the whole dotted route */
	gchar      *icon;
	gchar      *label;
	gchar      *title;     /* header when open; NULL means use the label */
	gchar      *detail;    /* description: a second line, and search text */
	GStrv       aliases;

	gboolean    has_action;
	GowlAction  action;
	gchar      *arg;

	gchar      *target;    /* a link to another route */
	gchar      *provider;  /* rows produced at open time */
	gboolean    keep_open;
	/* Its provider's rows are shown only to somebody who opened it:
	   never in search, never in "recent".  The clipboard. */
	gboolean    is_private;
	/* FALSE: its provider's rows are not search results (they are a
	   filtered view of rows another entry already offers) -- unlike
	   private, still remembered and unfiltered.  `search: false'. */
	gboolean    search_rows;

	GowlMenuGuard when;
	GowlMenuGuard checked;
	GowlMenuGuard disabled;

	GPtrArray  *children;  /* GowlMenuEntry *, owned */
};

static void
entry_free(gpointer data)
{
	GowlMenuEntry *e = data;

	if (e == NULL)
		return;
	g_free(e->id);
	g_free(e->route);
	g_free(e->icon);
	g_free(e->label);
	g_free(e->title);
	g_free(e->detail);
	g_strfreev(e->aliases);
	g_free(e->arg);
	g_free(e->target);
	g_free(e->provider);
	guard_clear(&e->when);
	guard_clear(&e->checked);
	guard_clear(&e->disabled);
	g_clear_pointer(&e->children, g_ptr_array_unref);
	g_free(e);
}

static GowlMenuEntry *
entry_new(const gchar *id, const gchar *route)
{
	GowlMenuEntry *e = g_new0(GowlMenuEntry, 1);

	e->id       = g_strdup(id);
	e->route    = g_strdup(route);
	e->children = g_ptr_array_new_with_free_func(entry_free);
	e->search_rows = TRUE;
	return e;
}

/* ────────────────────────────────────────────────────────────────────
 * Rows
 * ──────────────────────────────────────────────────────────────────── */

GowlMenuRow *
gowl_menu_row_copy(const GowlMenuRow *self)
{
	GowlMenuRow *copy;

	if (self == NULL)
		return NULL;
	copy = g_new0(GowlMenuRow, 1);
	copy->route     = g_strdup(self->route);
	copy->icon      = g_strdup(self->icon);
	copy->icon_name = g_strdup(self->icon_name);
	copy->label    = g_strdup(self->label);
	copy->detail   = g_strdup(self->detail);
	copy->value    = g_strdup(self->value);
	copy->submenu  = self->submenu;
	copy->runnable = self->runnable;
	copy->checked  = self->checked;
	copy->disabled = self->disabled;
	copy->children = self->children;
	copy->sticker  = g_strdup(self->sticker);
	copy->emoji    = g_strdup(self->emoji);
	return copy;
}

void
gowl_menu_row_free(GowlMenuRow *self)
{
	if (self == NULL)
		return;
	g_free(self->route);
	g_free(self->icon);
	g_free(self->icon_name);
	g_free(self->label);
	g_free(self->detail);
	g_free(self->value);
	g_free(self->sticker);
	g_free(self->emoji);
	g_free(self);
}

G_DEFINE_BOXED_TYPE(GowlMenuRow, gowl_menu_row,
                    gowl_menu_row_copy, gowl_menu_row_free)

/*
 * A row a provider made up, before it becomes a #GowlMenuRow.
 *
 * Providers carry their own action rather than deriving one from the
 * submenu's, because the interesting providers do not agree about what
 * activating a row means: an app spawns, a window is focused, a layout
 * is set.  One field costs less than three special cases.
 */
typedef struct {
	gchar      *id;
	gchar      *icon;
	gchar      *icon_name;
	gchar      *label;
	gchar      *detail;
	gchar      *value;
	gboolean    checked;
	GowlAction  action;
	gchar      *arg;
} GowlMenuProviderRow;

static void
provider_row_free(gpointer data)
{
	GowlMenuProviderRow *r = data;

	if (r == NULL)
		return;
	g_free(r->id);
	g_free(r->icon);
	g_free(r->icon_name);
	g_free(r->label);
	g_free(r->detail);
	g_free(r->value);
	g_free(r->arg);
	g_free(r);
}

/* ────────────────────────────────────────────────────────────────────
 * The object
 * ──────────────────────────────────────────────────────────────────── */

struct _GowlMenu {
	GObject        parent_instance;

	GowlMenuEntry *root;
	GHashTable    *by_route;   /* route -> GowlMenuEntry *, unowned */
	GHashTable    *by_alias;   /* alias -> route, both owned */
	gchar         *source;
	guint          serial;

	/*
	 * Provider results worth keeping.  Only the expensive one is:
	 * enumerating desktop entries costs about 18ms every time -- GIO
	 * does not memoise it -- and search runs providers on every
	 * keystroke, on the compositor thread.  18ms a keystroke is a
	 * desktop that stutters while you type.
	 *
	 * Everything else is cheap and must be FRESH: a window list five
	 * seconds stale is a list of windows that may not be there.
	 */
	GHashTable    *provider_cache;   /* name -> CachedRows *, owned */

	/* What was chosen, how often and when: route -> UseRecord *.
	 * Loaded from disk the first time anything asks. */
	GHashTable    *history;
};

typedef struct {
	GPtrArray *rows;
	gint64     when;   /* g_get_monotonic_time() */
} CachedRows;

static void
cached_rows_free(gpointer data)
{
	CachedRows *c = data;

	if (c == NULL)
		return;
	g_clear_pointer(&c->rows, g_ptr_array_unref);
	g_free(c);
}

/*
 * How long a provider's rows may be reused, in microseconds.
 *
 * Zero for everything that describes the session as it is right now.
 * The application list is the exception: it changes when something is
 * installed, which is not something that happens between two
 * keystrokes, and re-reading every desktop entry on the machine to
 * answer one is the only part of this that is slow enough to see.
 */
static gint64
provider_ttl(const gchar *name)
{
	if (g_strcmp0(name, "apps") == 0 || g_strcmp0(name, "path") == 0)
		return 5 * G_USEC_PER_SEC;
	return 0;
}

G_DEFINE_TYPE(GowlMenu, gowl_menu, G_TYPE_OBJECT)

static void
gowl_menu_finalize(GObject *object)
{
	GowlMenu *self = GOWL_MENU(object);

	g_clear_pointer(&self->by_route, g_hash_table_unref);
	g_clear_pointer(&self->by_alias, g_hash_table_unref);
	g_clear_pointer(&self->provider_cache, g_hash_table_unref);
	g_clear_pointer(&self->history, g_hash_table_unref);
	g_clear_pointer(&self->root, entry_free);
	g_clear_pointer(&self->source, g_free);
	G_OBJECT_CLASS(gowl_menu_parent_class)->finalize(object);
}

static void
gowl_menu_class_init(GowlMenuClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = gowl_menu_finalize;
}

static void
gowl_menu_init(GowlMenu *self)
{
	self->root     = entry_new(NULL, NULL);
	self->by_route = g_hash_table_new(g_str_hash, g_str_equal);
	self->by_alias = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                       g_free, g_free);
	self->provider_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                             g_free, cached_rows_free);
}

GowlMenu *
gowl_menu_new(void)
{
	return g_object_new(GOWL_TYPE_MENU, NULL);
}

GowlMenu *
gowl_menu_get_default(void)
{
	static GowlMenu *singleton;

	if (singleton == NULL) {
		g_autoptr(GError) error = NULL;

		singleton = gowl_menu_new();
		if (!gowl_menu_load(singleton, &error)) {
			g_message("no menu definition found (%s); the menu is empty",
			          error != NULL ? error->message : "no reason given");
		}
	}
	return singleton;
}

guint
gowl_menu_get_serial(GowlMenu *self)
{
	g_return_val_if_fail(GOWL_IS_MENU(self), 0);
	return self->serial;
}

const gchar *
gowl_menu_get_source(GowlMenu *self)
{
	g_return_val_if_fail(GOWL_IS_MENU(self), NULL);
	return self->source;
}

/* ────────────────────────────────────────────────────────────────────
 * Parsing
 * ──────────────────────────────────────────────────────────────────── */

/*
 * A label turned into a route segment.
 *
 * Only used when an entry declares no `id:'.  Lower case, spaces and
 * punctuation collapsed to single dashes, because the result is
 * something people type at `gowl menu summon'.
 */
static gchar *
slugify(const gchar *text)
{
	GString *out;
	const gchar *p;
	gboolean dash = FALSE;

	if (text == NULL || *text == '\0')
		return g_strdup("item");

	out = g_string_new(NULL);
	for (p = text; *p != '\0'; p++) {
		if (g_ascii_isalnum(*p)) {
			g_string_append_c(out, g_ascii_tolower(*p));
			dash = FALSE;
		} else if (!dash && out->len > 0) {
			g_string_append_c(out, '-');
			dash = TRUE;
		}
	}
	/* A trailing dash comes from trailing punctuation and is never
	 * what anybody means by the name. */
	while (out->len > 0 && out->str[out->len - 1] == '-')
		g_string_truncate(out, out->len - 1);
	if (out->len == 0)
		g_string_assign(out, "item");
	return g_string_free(out, FALSE);
}

/* Route comparison: case-insensitive, and `_' reads as `-' so a route
 * typed either way finds the same entry. */
static gchar *
route_normalise(const gchar *route)
{
	gchar *norm;

	if (route == NULL)
		return NULL;
	norm = g_ascii_strdown(route, -1);
	g_strdelimit(norm, "_", '-');
	return norm;
}

static gboolean
scalar_is_true(const gchar *text)
{
	return text != NULL
	       && (g_ascii_strcasecmp(text, "true") == 0
	           || g_ascii_strcasecmp(text, "yes") == 0
	           || g_ascii_strcasecmp(text, "on") == 0
	           || g_strcmp0(text, "1") == 0);
}

/*
 * One guard out of one key.
 *
 * Written either as a mapping -- `when: {exists: nmcli}' -- or as a bare
 * boolean, which is how a row is switched off without deleting it.
 */
static void
parse_guard(YamlMapping *map, const gchar *key, GowlMenuGuard *out)
{
	YamlNode    *node;
	YamlMapping *guard;
	const gchar *scalar;

	if (map == NULL || !yaml_mapping_has_member(map, key))
		return;

	node = yaml_mapping_get_member(map, key);
	if (node == NULL)
		return;

	if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
		scalar = yaml_node_get_scalar(node);
		guard_clear(out);
		out->kind  = GOWL_MENU_GUARD_CONST;
		out->truth = scalar_is_true(scalar);
		return;
	}

	guard = yaml_node_get_mapping(node);
	if (guard == NULL)
		return;

	guard_clear(out);
	if (yaml_mapping_has_member(guard, "exists")) {
		out->kind = GOWL_MENU_GUARD_EXISTS;
		out->key  = g_strdup(yaml_mapping_get_string_member(guard, "exists"));
	} else if (yaml_mapping_has_member(guard, "file")) {
		out->kind = GOWL_MENU_GUARD_FILE;
		out->key  = g_strdup(yaml_mapping_get_string_member(guard, "file"));
	} else if (yaml_mapping_has_member(guard, "module")) {
		out->kind = GOWL_MENU_GUARD_MODULE;
		out->key  = g_strdup(yaml_mapping_get_string_member(guard, "module"));
	} else if (yaml_mapping_has_member(guard, "embedder")) {
		out->kind  = GOWL_MENU_GUARD_EMBEDDER;
		out->truth = yaml_mapping_get_boolean_member(guard, "embedder");
		/* `embedder: false' is the same question asked the other way
		 * round, which is how a row is shown ONLY in standalone gowl. */
		if (!out->truth)
			out->negate = !out->negate;
	} else if (yaml_mapping_has_member(guard, "ipc")) {
		out->kind = GOWL_MENU_GUARD_IPC;
		out->key  = g_strdup(yaml_mapping_get_string_member(guard, "ipc"));
	} else {
		g_warning("menu: guard `%s' names none of exists, file, module, "
		          "embedder or ipc", key);
		return;
	}

	if (yaml_mapping_has_member(guard, "is"))
		out->is = g_strdup(yaml_mapping_get_string_member(guard, "is"));
	if (yaml_mapping_has_member(guard, "not")
	    && yaml_mapping_get_boolean_member(guard, "not"))
		out->negate = !out->negate;
}

static gboolean
parse_action(YamlMapping *map, GowlAction *out_action, gchar **out_arg)
{
	GEnumClass  *klass;
	GEnumValue  *val;
	const gchar *name;
	g_autofree gchar *norm = NULL;

	/*
	 * The three shorthands first.  They exist because they are what
	 * the shipped tree is mostly made of, and `spawn: firefox' reads
	 * as what it does where `action: spawn' plus `arg: firefox' reads
	 * as a form to be filled in.
	 */
	if (yaml_mapping_has_member(map, "spawn")) {
		*out_action = GOWL_ACTION_SPAWN;
		*out_arg    = g_strdup(yaml_mapping_get_string_member(map, "spawn"));
		return TRUE;
	}
	if (yaml_mapping_has_member(map, "command")) {
		*out_action = GOWL_ACTION_IPC_COMMAND;
		*out_arg    = g_strdup(yaml_mapping_get_string_member(map, "command"));
		return TRUE;
	}
	if (yaml_mapping_has_member(map, "elisp")) {
		*out_action = GOWL_ACTION_CUSTOM;
		*out_arg    = g_strdup(yaml_mapping_get_string_member(map, "elisp"));
		return TRUE;
	}
	if (!yaml_mapping_has_member(map, "action"))
		return FALSE;

	name = yaml_mapping_get_string_member(map, "action");
	if (name == NULL)
		return FALSE;
	norm = g_strdup(name);
	g_strdelimit(norm, "_", '-');

	klass = (GEnumClass *)g_type_class_ref(GOWL_TYPE_ACTION);
	val   = g_enum_get_value_by_nick(klass, norm);
	g_type_class_unref(klass);
	if (val == NULL) {
		g_warning("menu: unknown action `%s'", name);
		return FALSE;
	}

	*out_action = val->value;
	*out_arg    = yaml_mapping_has_member(map, "arg")
		? g_strdup(yaml_mapping_get_string_member(map, "arg"))
		: NULL;
	return TRUE;
}

static void parse_items(GowlMenu *self, YamlSequence *seq,
                        GowlMenuEntry *parent, gint depth);

/*
 * Apply one mapping onto @e.
 *
 * Every field is optional, and a field that is absent is LEFT ALONE
 * rather than reset.  That is what makes the user's file an overlay: a
 * three-line entry that renames a shipped row keeps the row's icon, its
 * guards and its action, and keeps its place in the list.
 */
static void
apply_entry(GowlMenu *self, YamlMapping *map, GowlMenuEntry *e, gint depth)
{
	if (yaml_mapping_has_member(map, "icon")) {
		g_free(e->icon);
		e->icon = g_strdup(yaml_mapping_get_string_member(map, "icon"));
	}
	if (yaml_mapping_has_member(map, "label")) {
		g_free(e->label);
		e->label = g_strdup(yaml_mapping_get_string_member(map, "label"));
	}
	if (yaml_mapping_has_member(map, "title")) {
		g_free(e->title);
		e->title = g_strdup(yaml_mapping_get_string_member(map, "title"));
	}
	if (yaml_mapping_has_member(map, "desc")) {
		g_free(e->detail);
		e->detail = g_strdup(yaml_mapping_get_string_member(map, "desc"));
	}
	if (yaml_mapping_has_member(map, "target")) {
		g_free(e->target);
		e->target = g_strdup(yaml_mapping_get_string_member(map, "target"));
	}
	if (yaml_mapping_has_member(map, "provider")) {
		g_free(e->provider);
		e->provider = g_strdup(yaml_mapping_get_string_member(map, "provider"));
	}
	if (yaml_mapping_has_member(map, "keep-open"))
		e->keep_open = yaml_mapping_get_boolean_member(map, "keep-open");
	if (yaml_mapping_has_member(map, "private"))
		e->is_private = yaml_mapping_get_boolean_member(map, "private");
	if (yaml_mapping_has_member(map, "search"))
		e->search_rows = yaml_mapping_get_boolean_member(map, "search");

	if (yaml_mapping_has_member(map, "aliases")) {
		YamlSequence *seq = yaml_mapping_get_sequence_member(map, "aliases");

		if (seq != NULL) {
			guint len = yaml_sequence_get_length(seq);
			guint i;
			GPtrArray *out = g_ptr_array_new();

			for (i = 0; i < len; i++) {
				const gchar *s = yaml_sequence_get_string_element(seq, i);

				if (s != NULL && *s != '\0')
					g_ptr_array_add(out, g_strdup(s));
			}
			g_ptr_array_add(out, NULL);
			g_strfreev(e->aliases);
			e->aliases = (GStrv)g_ptr_array_free(out, FALSE);
		}
	}

	{
		GowlAction action = GOWL_ACTION_NONE;
		g_autofree gchar *arg = NULL;

		if (parse_action(map, &action, &arg)) {
			e->has_action = TRUE;
			e->action     = action;
			g_free(e->arg);
			e->arg        = g_steal_pointer(&arg);
		}
	}

	parse_guard(map, "when", &e->when);
	parse_guard(map, "checked", &e->checked);
	parse_guard(map, "disabled", &e->disabled);

	if (yaml_mapping_has_member(map, "items")) {
		YamlSequence *seq = yaml_mapping_get_sequence_member(map, "items");

		if (seq != NULL)
			parse_items(self, seq, e, depth + 1);
	}
}

static GowlMenuEntry *
child_by_id(GowlMenuEntry *parent, const gchar *id)
{
	guint i;

	for (i = 0; parent != NULL && i < parent->children->len; i++) {
		GowlMenuEntry *c = g_ptr_array_index(parent->children, i);

		if (g_strcmp0(c->id, id) == 0)
			return c;
	}
	return NULL;
}

static void
parse_items(GowlMenu *self, YamlSequence *seq, GowlMenuEntry *parent,
            gint depth)
{
	guint len;
	guint i;

	if (depth > GOWL_MENU_MAX_DEPTH) {
		g_warning("menu: tree deeper than %d levels at `%s'; stopping",
		          GOWL_MENU_MAX_DEPTH,
		          parent->route != NULL ? parent->route : "root");
		return;
	}

	len = yaml_sequence_get_length(seq);
	for (i = 0; i < len; i++) {
		YamlMapping *map = yaml_sequence_get_mapping_element(seq, i);
		g_autofree gchar *id = NULL;
		GowlMenuEntry *e;

		if (map == NULL)
			continue;

		if (yaml_mapping_has_member(map, "id"))
			id = g_strdup(yaml_mapping_get_string_member(map, "id"));
		if (id == NULL || *id == '\0') {
			g_free(id);
			id = slugify(yaml_mapping_has_member(map, "label")
			             ? yaml_mapping_get_string_member(map, "label")
			             : NULL);
		}

		e = child_by_id(parent, id);
		if (e == NULL) {
			g_autofree gchar *route = parent->route != NULL
				? g_strdup_printf("%s.%s", parent->route, id)
				: g_strdup(id);

			e = entry_new(id, route);
			if (e->label == NULL)
				e->label = g_strdup(id);
			g_ptr_array_add(parent->children, e);
		}
		apply_entry(self, map, e, depth);
	}
}

/* Rebuild the route and alias indexes after a load. */
static void
reindex_entry(GowlMenu *self, GowlMenuEntry *e)
{
	guint i;

	if (e->route != NULL) {
		g_autofree gchar *norm = route_normalise(e->route);

		g_hash_table_replace(self->by_route, e->route, e);
		/* The normalised spelling too, so `Style.Backdrop' and
		 * `style_backdrop' both land without a second lookup path. */
		if (g_strcmp0(norm, e->route) != 0)
			g_hash_table_replace(self->by_alias,
			                     g_steal_pointer(&norm),
			                     g_strdup(e->route));
		if (e->aliases != NULL) {
			gint a;

			for (a = 0; e->aliases[a] != NULL; a++) {
				gchar *alias = route_normalise(e->aliases[a]);

				g_hash_table_replace(self->by_alias, alias,
				                     g_strdup(e->route));
			}
		}
		/* The leaf segment is an alias too: `backdrop' reaches
		 * `style.backdrop' when nothing else claims the word.  Declared
		 * routes and declared aliases both win over this, which is why
		 * it is inserted only when the key is free. */
		if (!g_hash_table_contains(self->by_alias, e->id)
		    && !g_hash_table_contains(self->by_route, e->id)) {
			g_hash_table_replace(self->by_alias,
			                     route_normalise(e->id),
			                     g_strdup(e->route));
		}
	}

	for (i = 0; i < e->children->len; i++)
		reindex_entry(self, g_ptr_array_index(e->children, i));
}

static void
reindex(GowlMenu *self)
{
	g_hash_table_remove_all(self->by_route);
	g_hash_table_remove_all(self->by_alias);
	reindex_entry(self, self->root);
	g_hash_table_remove_all(self->provider_cache);
	self->serial++;
}

static gboolean
load_root_mapping(GowlMenu *self, YamlMapping *mapping, gboolean merge,
                  const gchar *what, GError **error)
{
	YamlSequence *seq;

	if (mapping == NULL || !yaml_mapping_has_member(mapping, "menu")) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s has no top-level `menu:' sequence", what);
		return FALSE;
	}
	seq = yaml_mapping_get_sequence_member(mapping, "menu");
	if (seq == NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s: `menu:' is not a sequence", what);
		return FALSE;
	}

	if (!merge) {
		/* The indexes point INTO the tree, so they go first: freeing
		 * the root while they still hold its routes leaves every key
		 * in both tables dangling for as long as the parse runs. */
		g_hash_table_remove_all(self->by_route);
		g_hash_table_remove_all(self->by_alias);
		g_clear_pointer(&self->root, entry_free);
		self->root = entry_new(NULL, NULL);
	}
	parse_items(self, seq, self->root, 1);
	reindex(self);
	return TRUE;
}

gboolean
gowl_menu_load_data(GowlMenu *self, const gchar *yaml, gboolean merge,
                    GError **error)
{
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;

	g_return_val_if_fail(GOWL_IS_MENU(self), FALSE);
	g_return_val_if_fail(yaml != NULL, FALSE);

	parser = yaml_parser_new();
	if (!yaml_parser_load_from_data(parser, yaml, -1, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "menu document is not a mapping");
		return FALSE;
	}
	return load_root_mapping(self, yaml_node_get_mapping(root), merge,
	                         "menu document", error);
}

gboolean
gowl_menu_load_file(GowlMenu *self, const gchar *path, gboolean merge,
                    GError **error)
{
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;

	g_return_val_if_fail(GOWL_IS_MENU(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s: root is not a mapping", path);
		return FALSE;
	}
	if (!load_root_mapping(self, yaml_node_get_mapping(root), merge,
	                       path, error))
		return FALSE;

	if (self->source == NULL) {
		self->source = g_strdup(path);
	} else {
		gchar *joined = g_strdup_printf("%s:%s", self->source, path);

		g_free(self->source);
		self->source = joined;
	}
	return TRUE;
}

/*
 * Where the shipped tree is looked for.
 *
 * Spelled out rather than taken from GOWL_DATADIR because this file is
 * also compiled into a tree that has not been installed, and because a
 * distribution that moves the prefix still wants the in-tree copy to
 * work when somebody runs the binary out of build/.
 */
static gchar *
find_system_menu(void)
{
	const gchar * const dirs[] = {
		GOWL_DATADIR "/gowl",
		"/usr/local/share/gowl",
		"/usr/share/gowl",
		NULL
	};
	const gchar *env;
	gint i;

	env = g_getenv("GOWL_MENU_FILE");
	if (env != NULL && *env != '\0' && g_file_test(env, G_FILE_TEST_EXISTS))
		return g_strdup(env);

	for (i = 0; dirs[i] != NULL; i++) {
		g_autofree gchar *path = g_build_filename(dirs[i], "menu.yaml", NULL);

		if (g_file_test(path, G_FILE_TEST_EXISTS))
			return g_steal_pointer(&path);
	}

	/*
	 * The in-tree copy, for a development build that has not been
	 * installed.
	 *
	 * An ABSOLUTE path baked in at compile time, not `data/menu.yaml'
	 * relative to the working directory: the process doing the looking
	 * is not always gowl.  Under `cmacs --gowl' the compositor is the
	 * editor, started from the editor's tree, and a relative path then
	 * finds nothing -- which does not fail, it just leaves the menu
	 * empty, and an empty menu is a key that does nothing.
	 */
#ifdef GOWL_DEV_DATADIR
	{
		g_autofree gchar *path = g_build_filename(GOWL_DEV_DATADIR,
		                                          "menu.yaml", NULL);

		if (g_file_test(path, G_FILE_TEST_EXISTS))
			return g_steal_pointer(&path);
	}
#endif
	{
		g_autofree gchar *path = g_build_filename("data", "menu.yaml", NULL);

		if (g_file_test(path, G_FILE_TEST_EXISTS))
			return g_steal_pointer(&path);
	}
	return NULL;
}

static gchar *
user_menu_path(void)
{
	return g_build_filename(g_get_user_config_dir(), "gowl", "menu.yaml",
	                        NULL);
}

gboolean
gowl_menu_load(GowlMenu *self, GError **error)
{
	g_autofree gchar *system_path = NULL;
	g_autofree gchar *user_path = NULL;
	gboolean loaded = FALSE;

	g_return_val_if_fail(GOWL_IS_MENU(self), FALSE);

	g_clear_pointer(&self->source, g_free);
	g_hash_table_remove_all(self->by_route);
	g_hash_table_remove_all(self->by_alias);
	g_clear_pointer(&self->root, entry_free);
	self->root = entry_new(NULL, NULL);
	reindex(self);

	system_path = find_system_menu();
	if (system_path != NULL) {
		g_autoptr(GError) local = NULL;

		if (gowl_menu_load_file(self, system_path, TRUE, &local))
			loaded = TRUE;
		else
			g_warning("menu: %s", local->message);
	}

	user_path = user_menu_path();
	if (g_file_test(user_path, G_FILE_TEST_EXISTS)) {
		g_autoptr(GError) local = NULL;

		/*
		 * A user file that will not parse leaves the shipped tree
		 * standing.  The alternative -- an empty menu because of one
		 * missing colon -- takes away the surface you would use to
		 * find out what went wrong.
		 */
		if (gowl_menu_load_file(self, user_path, TRUE, &local))
			loaded = TRUE;
		else
			g_warning("menu: %s: %s", user_path, local->message);
	}

	if (!loaded) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "no menu.yaml found in %s or %s",
		            GOWL_DATADIR "/gowl", user_path);
		return FALSE;
	}
	return TRUE;
}

/* ────────────────────────────────────────────────────────────────────
 * Lookup
 * ──────────────────────────────────────────────────────────────────── */

static GowlMenuEntry *
lookup(GowlMenu *self, const gchar *route)
{
	if (route == NULL || *route == '\0'
	    || g_ascii_strcasecmp(route, "root") == 0)
		return self->root;
	return g_hash_table_lookup(self->by_route, route);
}

gchar *
gowl_menu_resolve(GowlMenu *self, const gchar *route)
{
	g_autofree gchar *norm = NULL;
	const gchar *hit;

	g_return_val_if_fail(GOWL_IS_MENU(self), g_strdup("root"));

	if (route == NULL || *route == '\0'
	    || g_ascii_strcasecmp(route, "root") == 0
	    || g_ascii_strcasecmp(route, "menu") == 0)
		return g_strdup("root");

	/* An exact route beats every alias, so a submenu can never be
	 * shadowed by something that happens to share its name. */
	if (g_hash_table_contains(self->by_route, route))
		return g_strdup(route);

	norm = route_normalise(route);
	if (g_hash_table_contains(self->by_route, norm))
		return g_steal_pointer(&norm);

	hit = g_hash_table_lookup(self->by_alias, norm);
	if (hit != NULL)
		return g_strdup(hit);

	/* Unknown: hand it back unchanged.  The caller then reports what
	 * was actually asked for rather than silently opening the root. */
	return g_strdup(route);
}

gboolean
gowl_menu_has_route(GowlMenu *self, const gchar *route)
{
	g_return_val_if_fail(GOWL_IS_MENU(self), FALSE);
	return lookup(self, route) != NULL;
}

guint
gowl_menu_n_entries(GowlMenu *self)
{
	g_return_val_if_fail(GOWL_IS_MENU(self), 0);
	return g_hash_table_size(self->by_route);
}

gboolean
gowl_menu_is_submenu(GowlMenu *self, const gchar *route)
{
	GowlMenuEntry *e;

	g_return_val_if_fail(GOWL_IS_MENU(self), FALSE);
	e = lookup(self, route);
	if (e == NULL)
		return FALSE;
	/*
	 * The root is a list by definition, even an empty one.  Answering
	 * FALSE for it sends the caller down the "this is an action" path,
	 * where an entry with no action does nothing and says nothing --
	 * so a menu whose file could not be found is indistinguishable
	 * from a key that is not bound.
	 */
	if (e == self->root)
		return TRUE;
	return e->children->len > 0 || e->provider != NULL || e->target != NULL;
}

/**
 * gowl_menu_is_private:
 * @self: a #GowlMenu
 * @route: (nullable): a route
 *
 * Whether @route is a `private: true' entry, or a row of one: its rows
 * are listed when it is opened and nowhere else.  The panel uses this
 * to filter what is typed inside it instead of searching everywhere.
 *
 * Returns: %TRUE for a private submenu or one of its rows
 */
gboolean
gowl_menu_is_private(GowlMenu *self, const gchar *route)
{
	GowlMenuEntry *e;
	g_autofree gchar *parent = NULL;

	g_return_val_if_fail(GOWL_IS_MENU(self), FALSE);

	if (route == NULL || *route == '\0')
		return FALSE;
	e = lookup(self, route);
	if (e != NULL && e->is_private)
		return TRUE;
	/* a row under one: declared (`Forget') or made by its provider */
	parent = gowl_menu_get_parent(self, route);
	e = parent != NULL ? lookup(self, parent) : NULL;
	return e != NULL && e->is_private;
}

gchar *
gowl_menu_get_title(GowlMenu *self, const gchar *route)
{
	GowlMenuEntry *e;

	g_return_val_if_fail(GOWL_IS_MENU(self), g_strdup("Menu"));
	e = lookup(self, route);
	if (e == NULL || e == self->root)
		return g_strdup("Menu");
	if (e->title != NULL)
		return g_strdup(e->title);
	return g_strdup(e->label != NULL ? e->label : e->id);
}

gchar *
gowl_menu_get_parent(GowlMenu *self, const gchar *route)
{
	const gchar *dot;

	g_return_val_if_fail(GOWL_IS_MENU(self), NULL);
	if (route == NULL || *route == '\0'
	    || g_ascii_strcasecmp(route, "root") == 0)
		return NULL;
	dot = strrchr(route, '.');
	if (dot == NULL)
		return g_strdup("root");
	return g_strndup(route, (gsize)(dot - route));
}

/* ────────────────────────────────────────────────────────────────────
 * Guard evaluation
 * ──────────────────────────────────────────────────────────────────── */

/*
 * An IPC reply reduced to yes or no.
 *
 * Replies are `OK <something>' for a command and a bare word for a
 * query, so the `OK ' is stripped before comparing -- otherwise every
 * `is:' in the tree would have to carry it, which is a detail of the
 * transport leaking into the menu file.
 */
static gboolean
ipc_reply_matches(const gchar *reply, const gchar *want)
{
	const gchar *body;
	g_autofree gchar *trimmed = NULL;

	if (reply == NULL)
		return FALSE;
	trimmed = g_strdup(reply);
	g_strstrip(trimmed);
	if (g_str_has_prefix(trimmed, "ERROR"))
		return FALSE;

	body = trimmed;
	if (g_str_has_prefix(body, "OK "))
		body += 3;
	else if (g_strcmp0(body, "OK") == 0)
		body += 2;

	if (want != NULL)
		return g_ascii_strcasecmp(body, want) == 0;

	return *body != '\0'
	       && g_ascii_strcasecmp(body, "no") != 0
	       && g_ascii_strcasecmp(body, "off") != 0
	       && g_ascii_strcasecmp(body, "false") != 0
	       && g_ascii_strcasecmp(body, "none") != 0
	       && g_strcmp0(body, "0") != 0;
}

static gboolean
guard_eval(const GowlMenuGuard *g, GowlCompositor *comp)
{
	gboolean answer = TRUE;

	switch (g->kind) {
	case GOWL_MENU_GUARD_NONE:
		return TRUE;
	case GOWL_MENU_GUARD_CONST:
		answer = g->truth;
		break;
	case GOWL_MENU_GUARD_EXISTS: {
		g_autofree gchar *found = g->key != NULL
			? g_find_program_in_path(g->key) : NULL;

		answer = found != NULL;
		break;
	}
	case GOWL_MENU_GUARD_FILE: {
		g_autofree gchar *path = NULL;

		if (g->key == NULL)
			return FALSE;
		if (g_str_has_prefix(g->key, "~/"))
			path = g_build_filename(g_get_home_dir(), g->key + 2, NULL);
		else
			path = g_strdup(g->key);
		answer = g_file_test(path, G_FILE_TEST_EXISTS);
		break;
	}
	case GOWL_MENU_GUARD_MODULE: {
		GowlModuleManager *mgr;

		if (comp == NULL || g->key == NULL)
			return FALSE;
		mgr = gowl_compositor_get_module_manager(comp);
		answer = mgr != NULL
		         && gowl_module_manager_find_module(mgr, g->key) != NULL;
		break;
	}
	case GOWL_MENU_GUARD_EMBEDDER:
		answer = comp != NULL && comp->custom_action_func != NULL;
		break;
	case GOWL_MENU_GUARD_IPC: {
		g_autofree gchar *reply = NULL;

		if (comp == NULL || g->key == NULL)
			return FALSE;
		reply = gowl_compositor_ipc_command(comp, g->key);
		answer = ipc_reply_matches(reply, g->is);
		break;
	}
	default:
		return TRUE;
	}

	return g->negate ? !answer : answer;
}

/* ────────────────────────────────────────────────────────────────────
 * Providers
 * ──────────────────────────────────────────────────────────────────── */

static void
provider_add(GPtrArray *out, const gchar *id, const gchar *icon,
             const gchar *label, const gchar *detail, const gchar *value,
             gboolean checked, GowlAction action, gchar *arg)
{
	GowlMenuProviderRow *r = g_new0(GowlMenuProviderRow, 1);

	r->id      = slugify(id != NULL ? id : label);
	r->icon    = g_strdup(icon);
	r->label   = g_strdup(label);
	r->detail  = g_strdup(detail);
	r->value   = g_strdup(value);
	r->checked = checked;
	r->action  = action;
	r->arg     = arg;                    /* transfer full */
	g_ptr_array_add(out, r);
}

/*
 * The launcher.
 *
 * Desktop entries, which is the only list of "programs on this machine"
 * that is both complete and curated -- a $PATH scan finds six hundred
 * things nobody launches by name.  The command line has its field codes
 * stripped: %U and friends are placeholders for files being opened,
 * which a menu never has.
 */
static gchar *
strip_field_codes(const gchar *cmdline)
{
	GString *out;
	const gchar *p;

	if (cmdline == NULL)
		return NULL;
	out = g_string_new(NULL);
	for (p = cmdline; *p != '\0'; p++) {
		if (p[0] == '%' && p[1] != '\0') {
			if (p[1] == '%') {
				g_string_append_c(out, '%');
				p++;
				continue;
			}
			if (g_ascii_isalpha(p[1])) {
				p++;
				continue;
			}
		}
		g_string_append_c(out, *p);
	}
	g_strstrip(out->str);
	g_string_set_size(out, strlen(out->str));
	return g_string_free(out, FALSE);
}

static gint
app_row_compare(gconstpointer a, gconstpointer b)
{
	const GowlMenuProviderRow *ra = *(GowlMenuProviderRow * const *)a;
	const GowlMenuProviderRow *rb = *(GowlMenuProviderRow * const *)b;

	return g_utf8_collate(ra->label != NULL ? ra->label : "",
	                      rb->label != NULL ? rb->label : "");
}

static void
provider_apps(GPtrArray *out)
{
	GList *apps, *l;

	apps = g_app_info_get_all();
	for (l = apps; l != NULL; l = l->next) {
		GAppInfo *info = l->data;
		g_autofree gchar *cmd = NULL;
		GIcon *icon;

		if (!g_app_info_should_show(info))
			continue;
		cmd = strip_field_codes(g_app_info_get_commandline(info));
		if (cmd == NULL || *cmd == '\0')
			continue;
		icon = g_app_info_get_icon(info);
		/*
		 * The NAME, not the pixels.  g_icon_to_string() gives the
		 * themed name a desktop entry's `Icon=' carries, or an
		 * absolute path when it carries one of those -- and both are
		 * what an icon-theme lookup takes.  Loading it here would
		 * put an image decoder in the model and decode 180 icons to
		 * draw fourteen.
		 */
		provider_add(out, g_app_info_get_id(info), "\xf3\xb0\x80\xbb",
		             g_app_info_get_display_name(info),
		             g_app_info_get_description(info), NULL, FALSE,
		             GOWL_ACTION_SPAWN, g_steal_pointer(&cmd));
		if (icon != NULL) {
			GowlMenuProviderRow *row =
				g_ptr_array_index(out, out->len - 1);

			row->icon_name = g_icon_to_string(icon);
		}
	}
	g_list_free_full(apps, g_object_unref);
	g_ptr_array_sort(out, app_row_compare);
}

static void
provider_windows(GPtrArray *out, GowlCompositor *comp)
{
	GList *l;
	GowlClient *focused;

	if (comp == NULL)
		return;
	focused = gowl_compositor_get_focused_client(comp);
	/* Borrowed: the compositor owns both the list and the clients, so
	 * nothing here is freed. */
	for (l = gowl_compositor_get_clients(comp); l != NULL; l = l->next) {
		GowlClient *c = l->data;
		const gchar *title;
		const gchar *app_id;
		g_autofree gchar *id = NULL;

		if (c == NULL)
			continue;
		/* Only windows a row can take you to.  A staged (agent)
		 * window is off every window list until the person presents
		 * it (stage.org); an embedded one belongs to its host; a
		 * hidden overlay is its module's to show; a swallowed
		 * terminal hides behind the program it started.  They were
		 * all listed, as rows that did nothing when chosen. */
		if (c->isstaged || c->isembedded || c->isswallowed
		    || (c->isoverlay && !c->overlay_visible))
			continue;
		title  = gowl_client_get_title(c);
		app_id = gowl_client_get_app_id(c);
		id     = g_strdup_printf("%u", gowl_client_get_id(c));
		/* focus-client id:N is show_client(): its tags viewed, its
		 * output selected, focus given, a minimized one restored.
		 * The row ran `focus ID', which is a program's activation
		 * request: under the default `smart' policy a window on
		 * another tag or output was only marked urgent. */
		provider_add(out, id, "\xf3\xb0\xa3\x86",
		             title != NULL && *title != '\0'
		                 ? title
		                 : (app_id != NULL ? app_id : "window"),
		             app_id, NULL, c == focused,
		             GOWL_ACTION_FOCUS_CLIENT,
		             g_strdup_printf("id:%s", id));
	}
}

static void
provider_layouts(GPtrArray *out, GowlCompositor *comp)
{
	GList *names, *l;
	GowlLayoutEntry *current;
	const gchar *now = NULL;

	if (comp == NULL)
		return;
	current = gowl_layout_get(comp, NULL);
	if (current != NULL)
		now = current->name;

	names = gowl_layout_list(comp);
	for (l = names; l != NULL; l = l->next) {
		const gchar *name = l->data;

		provider_add(out, name, "\xf3\xb1\x82\xac", name, NULL, NULL,
		             g_strcmp0(name, now) == 0,
		             GOWL_ACTION_SET_LAYOUT, g_strdup(name));
	}
	g_list_free(names);
}

static void
provider_tags(GPtrArray *out, GowlCompositor *comp)
{
	GowlMonitor *mon;
	guint32 active = 0;
	gint i;

	if (comp == NULL)
		return;
	mon = gowl_compositor_get_selected_monitor(comp);
	if (mon != NULL)
		active = gowl_monitor_get_tags(mon);

	for (i = 1; i <= 9; i++) {
		g_autofree gchar *label = g_strdup_printf("Tag %d", i);
		g_autofree gchar *id = g_strdup_printf("%d", i);
		guint32 mask = 1u << (i - 1);

		provider_add(out, id, "\xf3\xb0\x93\xb9", label, NULL, NULL,
		             (active & mask) != 0, GOWL_ACTION_TAG_VIEW,
		             g_strdup_printf("%u", mask));
	}
}

static void
provider_backdrops(GPtrArray *out, GowlCompositor *comp)
{
	GEnumClass *klass;
	const gchar *now = NULL;
	guint i;

	if (comp != NULL)
		now = gowl_config_backdrop_style_name(
			gowl_compositor_get_backdrop_style(comp));

	klass = (GEnumClass *)g_type_class_ref(GOWL_TYPE_BACKDROP_STYLE);
	for (i = 0; i < klass->n_values; i++) {
		const gchar *nick = klass->values[i].value_nick;

		provider_add(out, nick, "\xef\x80\xbe", nick, NULL, NULL,
		             g_strcmp0(nick, now) == 0,
		             GOWL_ACTION_IPC_COMMAND,
		             g_strdup_printf("backdrop %s", nick));
	}
	g_type_class_unref(klass);
}

/*
 * Programs on $PATH: every executable, by the name a shell would run.
 *
 * The first directory that has a name wins, as it does in a shell, so
 * the row runs what typing the name would.  Rows are sorted by name.
 * Their ids are the name slugified -- and slugify folds `g++' and `g'
 * alike, so a collision gets -2, -3 in sorted order: activation finds a
 * provider row again by its route, and two rows on one route would run
 * whichever came first.  Cached like the application list, since a
 * $PATH scan is thousands of stats and search runs providers on every
 * keystroke.
 */
static void
provider_path(GPtrArray *out)
{
	g_autoptr(GHashTable) found = NULL;
	g_autoptr(GHashTable) slugs = NULL;
	g_autoptr(GList) names = NULL;
	g_auto(GStrv) dirs = NULL;
	const gchar *env;
	const gchar *home;
	GList *l;
	guint i;

	env = g_getenv("PATH");
	if (env == NULL || *env == '\0')
		return;
	found = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	dirs = g_strsplit(env, G_SEARCHPATH_SEPARATOR_S, -1);
	for (i = 0; dirs[i] != NULL; i++) {
		g_autoptr(GDir) dir = NULL;
		const gchar *entry;

		if (*dirs[i] == '\0')
			continue;
		dir = g_dir_open(dirs[i], 0, NULL);
		if (dir == NULL)
			continue;
		while ((entry = g_dir_read_name(dir)) != NULL) {
			g_autofree gchar *full = NULL;

			if (entry[0] == '.' || g_hash_table_contains(found, entry))
				continue;
			full = g_build_filename(dirs[i], entry, NULL);
			if (g_file_test(full, G_FILE_TEST_IS_DIR)
			    || !g_file_test(full, G_FILE_TEST_IS_EXECUTABLE))
				continue;
			g_hash_table_insert(found, g_strdup(entry),
			                    g_steal_pointer(&full));
		}
	}

	home = g_get_home_dir();
	slugs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	names = g_hash_table_get_keys(found);
	names = g_list_sort(names, (GCompareFunc)g_strcmp0);
	for (l = names; l != NULL; l = l->next) {
		const gchar *name = l->data;
		const gchar *full = g_hash_table_lookup(found, name);
		g_autofree gchar *base = slugify(name);
		g_autofree gchar *id = g_strdup(base);
		g_autofree gchar *where = g_path_get_dirname(full);
		g_autofree gchar *shown = NULL;
		gsize n = strlen(home);
		guint k = 2;

		while (g_hash_table_contains(slugs, id)) {
			g_free(id);
			id = g_strdup_printf("%s-%u", base, k++);
		}
		g_hash_table_add(slugs, g_strdup(id));
		shown = n > 1 && g_str_has_prefix(where, home)
		        && (where[n] == '/' || where[n] == '\0')
			? g_strdup_printf("~%s", where + n) : g_strdup(where);
		provider_add(out, id, "\xef\x84\xa0", name, shown, NULL, FALSE,
		             GOWL_ACTION_SPAWN, g_shell_quote(full));
	}
}

/*
 * Macros: everything the macro module can run by name -- files on its
 * search path, macros registered from C, and ones defined over IPC
 * (which is what cmacs's Elisp macros are).  Asked of the module over
 * IPC, like any other client would, so the menu links nothing of it and
 * shows nothing when it is not loaded; menu.yaml has the row for that.
 * Choosing a row is `macro-run NAME' with the detail `menu', which is
 * how a macro can tell it was picked here.
 */
static void
provider_macros(GPtrArray *out, GowlCompositor *comp)
{
	g_autofree gchar *reply = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonArray *list;
	const gchar *home;
	guint i;

	if (comp == NULL)
		return;
	reply = gowl_compositor_ipc_command(comp, "macro-list");
	if (reply == NULL || !g_str_has_prefix(reply, "OK "))
		return;
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, reply + 3, -1, NULL))
		return;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_ARRAY(root))
		return;

	home = g_get_home_dir();
	list = json_node_get_array(root);
	for (i = 0; i < json_array_get_length(list); i++) {
		JsonObject *m = json_array_get_object_element(list, i);
		const gchar *name;
		const gchar *kind;
		const gchar *path;
		const gchar *icon;
		g_autofree gchar *detail = NULL;
		g_autofree gchar *quoted = NULL;
		gboolean held;

		if (m == NULL)
			continue;
		name = json_object_get_string_member_with_default(m, "name", NULL);
		if (name == NULL || *name == '\0')
			continue;
		kind = json_object_get_string_member_with_default(m, "kind", "");
		path = json_object_get_string_member_with_default(m, "path", NULL);
		held = json_object_get_boolean_member_with_default(m, "held-back",
		                                                   FALSE);

		/* What it is, on the second line: where a file lives (with ~),
		   or what kind of name it is */
		if (g_strcmp0(kind, "file") == 0 && path != NULL) {
			gsize n = strlen(home);

			detail = n > 1 && g_str_has_prefix(path, home)
			         && path[n] == '/'
				? g_strdup_printf("~%s", path + n) : g_strdup(path);
			icon = "\xf3\xb0\x85\xa9";               /* code */
		} else if (g_strcmp0(kind, "custom") == 0) {
			detail = g_strdup("Elisp");
			icon = "\xee\x98\xb2";                   /* emacs */
		} else if (g_strcmp0(kind, "registered") == 0) {
			detail = g_strdup("C, registered");
			icon = "\xf3\xb0\x90\x8a";               /* play */
		} else {
			detail = g_strdup_printf("defined: %s", kind);
			icon = "\xf3\xb0\x90\x8a";
		}

		quoted = g_shell_quote(name);
		provider_add(out, name, icon, name, detail,
		             held ? "held back" : NULL, FALSE,
		             GOWL_ACTION_IPC_COMMAND,
		             g_strdup_printf("macro-run --detail=menu -- %s", quoted));
	}
}

/*
 * The clipboard history, from the clipboard module's index.
 *
 * Every line is `ID<TAB>MIME<TAB>BYTES<TAB>PREVIEW', newest first.  The
 * entry that lists these is `private: true' in the shipped menu.yaml,
 * because a clipboard holds whatever was last copied -- a password out
 * of a password manager included -- and a menu that searched it would
 * put that on the screen for anyone who typed two letters of it.
 */
static void
provider_clipboard(GPtrArray *out, GowlCompositor *comp)
{
	g_autofree gchar *reply = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	if (comp == NULL)
		return;
	reply = gowl_compositor_ipc_command(comp, "clipboard-list");
	if (reply == NULL || g_str_has_prefix(reply, "ERROR"))
		return;
	lines = g_strsplit(reply, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_auto(GStrv) f = NULL;
		g_autofree gchar *id = NULL;
		g_autofree gchar *size = NULL;
		g_autofree gchar *detail = NULL;
		guint64 n;
		gboolean image;

		f = g_strsplit(lines[i], "\t", 4);
		if (g_strv_length(f) < 4
		    || g_ascii_strtoull(f[0], NULL, 10) == 0)
			continue;
		n = g_ascii_strtoull(f[2], NULL, 10);
		image = g_str_has_prefix(f[1], "image/");
		size = g_format_size(n);
		detail = g_strdup_printf("%s, %s",
		                         *f[1] != '\0' ? f[1] : "text", size);
		/* `c<ID>' rather than the preview: two entries can read the
		   same, and the id is what clipboard-copy wants anyway */
		id = g_strdup_printf("c%s", f[0]);
		provider_add(out, id,
		             image ? "\xf3\xb0\x8b\xa9"      /* image */
		                   : "\xf3\xb0\x85\x8d",     /* clipboard */
		             f[3], detail, NULL, FALSE, GOWL_ACTION_IPC_COMMAND,
		             g_strdup_printf("clipboard-copy %s", f[0]));
	}
}

/*
 * The sticker library (src/stickers), as rows.
 *
 * `stickers' lists the whole library, `stickers:recent' and
 * `stickers:favorites' what their names say, and `stickers:COLLECTION'
 * or `stickers:COLLECTION/PACK' one part of it -- so a menu.yaml can
 * give a favourite pack its own entry.  Each row's icon is the image
 * itself (the card's icon worker reads an absolute path as a file),
 * and choosing it runs `sticker-paste ID', which the stickers module
 * turns into a paste or a copy by its rules.
 *
 * The store is read here rather than asked over IPC like the clipboard
 * is: it is libgowl's, so the menu lists stickers even before the
 * module is loaded -- choosing one then says the module is missing.
 */
static void
provider_stickers(GPtrArray *out, const gchar *filter)
{
	GowlStickerStore *store;
	g_autoptr(GPtrArray) list = NULL;
	guint i;

	store = gowl_sticker_store_get_default();
	gowl_sticker_store_refresh(store);

	if (filter == NULL || *filter == '\0') {
		list = gowl_sticker_store_search(store, NULL, 0);
	} else if (g_strcmp0(filter, "recent") == 0) {
		list = gowl_sticker_store_recent(store, 40);
	} else if (g_strcmp0(filter, "favorites") == 0 ||
	           g_strcmp0(filter, "favourites") == 0) {
		list = gowl_sticker_store_favorites(store, 0);
	} else {
		g_autoptr(GPtrArray) all = NULL;
		const gchar *slash;
		g_autofree gchar *col = NULL;
		const gchar *pack;

		/* COLLECTION or COLLECTION/PACK, in library order. */
		slash = strchr(filter, '/');
		col = slash ? g_strndup(filter, (gsize)(slash - filter)) : g_strdup(filter);
		pack = slash ? slash + 1 : NULL;
		all = gowl_sticker_store_list_collections(store);
		list = g_ptr_array_new_with_free_func(g_object_unref);
		for (i = 0; i < all->len; i++) {
			GowlStickerCollection *c;
			GPtrArray *packs;
			guint j;

			c = g_ptr_array_index(all, i);
			if (g_strcmp0(gowl_sticker_collection_get_id(c), col) != 0)
				continue;
			packs = gowl_sticker_collection_get_packs(c);
			for (j = 0; j < packs->len; j++) {
				GowlStickerPack *p;
				GPtrArray *st;
				guint k;

				p = g_ptr_array_index(packs, j);
				if (pack != NULL && g_strcmp0(gowl_sticker_pack_get_id(p), pack) != 0)
					continue;
				st = gowl_sticker_pack_get_stickers(p);
				for (k = 0; k < st->len; k++)
					g_ptr_array_add(list, g_object_ref(g_ptr_array_index(st, k)));
			}
		}
	}

	for (i = 0; i < list->len; i++) {
		GowlSticker *s;
		GowlMenuProviderRow *r;
		g_autofree gchar *id = NULL;
		g_autofree gchar *detail = NULL;

		s = g_ptr_array_index(list, i);
		id = g_strdup_printf("s-%s", gowl_sticker_get_id(s));
		detail = g_strdup_printf("%s \xc2\xb7 %s%s",
		                         gowl_sticker_get_pack_name(s),
		                         gowl_sticker_get_collection_name(s),
		                         gowl_sticker_get_animated(s) ? " \xc2\xb7 animated" : "");
		provider_add(out, id, "\xf3\xb0\x8b\xa9",          /* image */
		             gowl_sticker_get_name(s), detail, NULL,
		             gowl_sticker_get_favorite(s), GOWL_ACTION_IPC_COMMAND,
		             g_strdup_printf("sticker-paste %s", gowl_sticker_get_id(s)));
		r = g_ptr_array_index(out, out->len - 1);
		r->icon_name = g_strdup(gowl_sticker_get_path(s));
	}
}

/*
 * emoji_route_id:
 *
 * A route-safe id for emoji text: its UTF-8 bytes in hex.  Stable, so
 * re-running the provider to act on a row finds the same row.
 */
static gchar *
emoji_route_id(const gchar *text)
{
	GString *out;
	const gchar *p;

	out = g_string_new("e-");
	for (p = text; *p != '\0'; p++)
		g_string_append_printf(out, "%02x", (guint)(guchar)*p);
	return g_string_free(out, FALSE);
}

/* The detail line of an emoji row: its group, and that it is yours. */
static gchar *
emoji_detail(GowlEmoji *e)
{
	return g_strdup_printf("%s%s", gowl_emoji_get_group(e),
	                       gowl_emoji_get_custom(e) ? " \xc2\xb7 yours" : "");
}

/*
 * Every emoji (src/emoji), as rows.
 *
 * `emoji' lists them all in Unicode order, `emoji:recent' and
 * `emoji:favorites' what their names say, and `emoji:GROUP' one group
 * by name or slug (`emoji:smileys', `emoji:kaomoji' for your own
 * group).  Each row's icon is the emoji itself, and choosing it runs
 * `emoji-insert TEXT', which the emoji module types through gabbrev.
 *
 * Like the sticker library, the index is libgowl's, so the menu lists
 * emoji even before the module is loaded.  The skin tone it shows is
 * the module's (it sets the shared index's tone).
 */
static void
provider_emoji(GPtrArray *out, const gchar *filter)
{
	GowlEmojiIndex *idx;
	g_autoptr(GPtrArray) list = NULL;
	guint i;

	idx = gowl_emoji_index_get_default();
	if (filter == NULL || *filter == '\0')
		list = gowl_emoji_index_search(idx, NULL, 0);
	else if (g_strcmp0(filter, "recent") == 0)
		list = gowl_emoji_index_recent(idx, 40);
	else if (g_strcmp0(filter, "favorites") == 0 ||
	         g_strcmp0(filter, "favourites") == 0)
		list = gowl_emoji_index_favorites(idx);
	else
		list = gowl_emoji_index_list_group(idx, filter);

	for (i = 0; i < list->len; i++) {
		GowlEmoji *e;
		g_autofree gchar *id = NULL;
		g_autofree gchar *detail = NULL;

		e = g_ptr_array_index(list, i);
		id = emoji_route_id(gowl_emoji_get_base_text(e));
		detail = emoji_detail(e);
		provider_add(out, id, gowl_emoji_get_text(e),
		             gowl_emoji_get_name(e), detail, NULL,
		             gowl_emoji_get_favorite(e), GOWL_ACTION_IPC_COMMAND,
		             g_strdup_printf("emoji-insert %s", gowl_emoji_get_text(e)));
	}
}

/*
 * The keybindings, read out of the running compositor.
 *
 * Nothing here is a list somebody wrote: every row comes from the live
 * config at the moment the submenu opens, so a bind added from Elisp a
 * second ago, or a reload that changed one, is what you see.  Each row
 * says what the key DOES, not only what it is called:
 *
 *   - its description when it has one, otherwise one made from the
 *     action and its argument;
 *   - on the second line, what kind of thing runs -- and the callouts
 *     that matter: a MACRO (resolved through the macro module, so it
 *     says whether it is a C file and where, an Elisp macro, or one
 *     registered from C, and whether it is held back), CUSTOM CODE (an
 *     Elisp form under cmacs), a program, a module command, a key mode;
 *   - and whether it works while locked, fires on release, or belongs
 *     to a key mode.
 *
 * Besides the config's keys: the macro module's own stop key, the
 * mouse buttons and touchpad gestures, and per-device input-remap
 * targets that run a macro, a command or an action.  Choosing a row
 * runs what the key runs.
 */

#define KB_ICON_KEY    "\xef\x84\x9c"        /* keyboard */
#define KB_ICON_MACRO  "\xf3\xb0\x90\x8a"    /* play */
#define KB_ICON_CODE   "\xee\x98\xb2"        /* lambda-ish: code */
#define KB_ICON_RUN    "\xef\x84\xa0"        /* terminal */
#define KB_ICON_MOUSE  "\xf3\xb0\x8d\xbd"    /* mouse */
#define KB_ICON_HAND   "\xf3\xb0\x86\xbd"    /* gesture */
#define KB_ICON_REMAP  "\xf3\xb0\x8c\x8c"    /* device */

/* What the macro module knows of each name: kind, path, held back. */
typedef struct {
	gchar    *kind;
	gchar    *path;
	gboolean  held;
} KbMacro;

static void
kb_macro_free(gpointer data)
{
	KbMacro *m = data;

	g_free(m->kind);
	g_free(m->path);
	g_free(m);
}

/* name -> KbMacro, from `macro-list'; empty when the module is off. */
static GHashTable *
kb_macros(GowlCompositor *comp)
{
	GHashTable *out;
	g_autofree gchar *reply = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonArray *list;
	guint i;

	out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                            kb_macro_free);
	reply = gowl_compositor_ipc_command(comp, "macro-list");
	if (reply == NULL || !g_str_has_prefix(reply, "OK "))
		return out;
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, reply + 3, -1, NULL))
		return out;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_ARRAY(root))
		return out;
	list = json_node_get_array(root);
	for (i = 0; i < json_array_get_length(list); i++) {
		JsonObject *o = json_array_get_object_element(list, i);
		const gchar *name;
		KbMacro *m;

		if (o == NULL)
			continue;
		name = json_object_get_string_member_with_default(o, "name", NULL);
		if (name == NULL || g_hash_table_contains(out, name))
			continue;
		m = g_new0(KbMacro, 1);
		m->kind = g_strdup(json_object_get_string_member_with_default(o,
			"kind", ""));
		m->path = g_strdup(json_object_get_string_member_with_default(o,
			"path", NULL));
		m->held = json_object_get_boolean_member_with_default(o,
			"held-back", FALSE);
		g_hash_table_insert(out, g_strdup(name), m);
	}
	return out;
}

/* @path with the home directory as ~. */
static gchar *
kb_tilde(const gchar *path)
{
	const gchar *home = g_get_home_dir();
	gsize n = strlen(home);

	if (path != NULL && n > 1 && g_str_has_prefix(path, home)
	    && path[n] == '/')
		return g_strdup_printf("~%s", path + n);
	return g_strdup(path);
}

/* At most @max characters of @text, on one line, with an ellipsis. */
static gchar *
kb_short(const gchar *text, glong max)
{
	g_autofree gchar *flat = NULL;

	if (text == NULL)
		return g_strdup("");
	flat = g_strdelimit(g_strdup(text), "\n\t\r", ' ');
	if (g_utf8_strlen(flat, -1) <= max)
		return g_steal_pointer(&flat);
	{
		gchar *end = g_utf8_offset_to_pointer(flat, max - 1);
		g_autofree gchar *head = g_strndup(flat, (gsize)(end - flat));

		return g_strdup_printf("%s\xe2\x80\xa6", head);
	}
}

/* The action's nick: "tag-view", "spawn", ... */
static const gchar *
kb_action_nick(gint action)
{
	GEnumClass *klass;
	GEnumValue *v;
	const gchar *nick;

	klass = (GEnumClass *)g_type_class_ref(GOWL_TYPE_ACTION);
	v = g_enum_get_value(klass, action);
	nick = v != NULL ? v->value_nick : "action";
	g_type_class_unref(klass);
	return nick;
}

/* The macro an argument runs (`macro-run [--opts] [--] NAME ...'), or
   NULL; the rest of the line, if any, in @rest. */
static gchar *
kb_macro_of(const gchar *arg, gchar **rest)
{
	g_auto(GStrv) argv = NULL;
	guint i;

	*rest = NULL;
	if (arg == NULL || !g_str_has_prefix(arg, "macro-run"))
		return NULL;
	if (!g_shell_parse_argv(arg, NULL, &argv, NULL))
		return NULL;
	for (i = 1; argv[i] != NULL && g_str_has_prefix(argv[i], "--"); i++)
		if (g_strcmp0(argv[i], "--") == 0) {
			i++;
			break;
		}
	if (argv[i] == NULL)
		return NULL;
	if (argv[i + 1] != NULL)
		*rest = g_strjoinv(" ", &argv[i + 1]);
	return g_strdup(argv[i]);
}

/*
 * What an action with @arg runs, for people: the generated label when
 * there is no description, the second line always, and an icon.
 * @is_code is set for a macro or custom code -- the `code' view.
 */
static void
kb_describe(
	GowlCompositor *comp,
	GHashTable     *macros,
	gint            action,
	const gchar    *arg,
	gchar         **out_label,
	gchar         **out_detail,
	const gchar   **out_icon,
	gboolean       *is_code
){
	g_autofree gchar *rest = NULL;
	g_autofree gchar *macro = NULL;
	g_autofree gchar *shortarg = kb_short(arg, 60);

	*is_code = FALSE;
	*out_icon = KB_ICON_KEY;

	macro = action == GOWL_ACTION_IPC_COMMAND ? kb_macro_of(arg, &rest)
	                                          : NULL;
	if (macro != NULL) {
		KbMacro *m = g_hash_table_lookup(macros, macro);
		g_autofree gchar *where = NULL;

		*is_code = TRUE;
		*out_icon = KB_ICON_MACRO;
		if (m == NULL)
			where = g_strdup(g_hash_table_size(macros) == 0
			                 ? "the macro module is not loaded"
			                 : "not found on the macro path");
		else if (g_strcmp0(m->kind, "file") == 0 && m->path != NULL) {
			g_autofree gchar *t = kb_tilde(m->path);

			where = g_strdup_printf("C file %s", t);
		} else if (g_strcmp0(m->kind, "custom") == 0)
			where = g_strdup("Elisp");
		else if (g_strcmp0(m->kind, "registered") == 0)
			where = g_strdup("C, registered");
		else
			where = g_strdup_printf("defined: %s", m->kind);
		*out_label = rest != NULL
			? g_strdup_printf("Run macro %s %s", macro, rest)
			: g_strdup_printf("Run macro %s", macro);
		*out_detail = g_strdup_printf("Macro %s \xe2\x80\x94 %s%s", macro,
		                              where, m != NULL && m->held
		                              ? " \xc2\xb7 held back" : "");
		return;
	}

	switch (action) {
	case GOWL_ACTION_CUSTOM:
		*is_code = TRUE;
		*out_icon = KB_ICON_CODE;
		*out_label = g_strdup_printf("Custom: %s", shortarg);
		/* Under cmacs a custom action is an Elisp form; standalone it
		   is whatever the embedder's handler makes of the string. */
		*out_detail = comp != NULL && comp->custom_action_func != NULL
			? g_strdup_printf("Custom code (Elisp): %s", shortarg)
			: g_strdup_printf("Custom action: %s", shortarg);
		return;
	case GOWL_ACTION_SPAWN:
		*out_icon = KB_ICON_RUN;
		*out_label = g_strdup_printf("Run %s", shortarg);
		*out_detail = g_strdup_printf("Runs the program: %s", shortarg);
		return;
	case GOWL_ACTION_IPC_COMMAND:
		*out_label = g_strdup(shortarg);
		*out_detail = g_strdup_printf("Module command: %s", shortarg);
		return;
	case GOWL_ACTION_MODE:
		*out_label = g_strdup_printf("Key mode %s", shortarg);
		*out_detail = g_strdup_printf("Enters key mode %s", shortarg);
		return;
	default:
		*out_label = *shortarg != '\0'
			? g_strdup_printf("%s %s", kb_action_nick(action), shortarg)
			: g_strdup(kb_action_nick(action));
		*out_detail = *shortarg != '\0'
			? g_strdup_printf("gowl: %s %s", kb_action_nick(action),
			                  shortarg)
			: g_strdup_printf("gowl: %s", kb_action_nick(action));
		return;
	}
}

/* A description, unless it is empty. */
static const gchar *
kb_desc(const gchar *desc)
{
	return desc != NULL && *desc != '\0' ? desc : NULL;
}

/*
 * provider_keybinds:
 * @code_only: only keys that run a macro or custom code
 *
 * Every key the config binds, default mode first and then each key
 * mode, then the macro module's own stop key.
 */
static void
provider_keybinds(GPtrArray *out, GowlCompositor *comp, gboolean code_only)
{
	g_autoptr(GHashTable) macros = NULL;
	GArray *kbs;
	GowlConfig *config;
	guint pass;
	guint i;

	if (comp == NULL)
		return;
	config = gowl_compositor_get_config(comp);
	if (config == NULL)
		return;
	kbs = gowl_config_get_keybinds(config);
	macros = kb_macros(comp);

	/* pass 0: the default mode; pass 1: binds that belong to a mode */
	for (pass = 0; pass < 2; pass++) {
		for (i = 0; kbs != NULL && i < kbs->len; i++) {
			GowlKeybindEntry *kb = &g_array_index(kbs, GowlKeybindEntry, i);
			g_autofree gchar *key = NULL;
			g_autofree gchar *id = NULL;
			g_autofree gchar *value = NULL;
			g_autofree gchar *label = NULL;
			g_autofree gchar *detail = NULL;
			GString *full;
			const gchar *icon;
			gboolean code;

			if ((pass == 0) != (kb->mode == NULL))
				continue;
			kb_describe(comp, macros, kb->action, kb->arg, &label, &detail,
			            &icon, &code);
			if (code_only && !code)
				continue;
			key = gowl_keybind_to_string(kb->modifiers, kb->keysym);
			value = kb->mode != NULL
				? g_strdup_printf("%s (%s)", key, kb->mode)
				: g_strdup(key);
			id = kb->mode != NULL ? g_strdup_printf("%s-%s", kb->mode, key)
			                      : g_strdup(key);
			full = g_string_new(detail);
			if (kb->mode != NULL)
				g_string_append_printf(full, " \xc2\xb7 in %s mode",
				                       kb->mode);
			if (kb->flags & GOWL_KEYBIND_FLAG_LOCKED)
				g_string_append(full, " \xc2\xb7 works while locked");
			if (kb->flags & GOWL_KEYBIND_FLAG_RELEASE)
				g_string_append(full, " \xc2\xb7 on release");
			provider_add(out, id, icon,
			             kb_desc(kb->desc) != NULL ? kb->desc : label,
			             full->str, value, FALSE, (GowlAction)kb->action,
			             g_strdup(kb->arg));
			g_string_free(full, TRUE);
		}
	}

	/* The macro module's own key: not in the config, but a key */
	if (!code_only) {
		g_autofree gchar *reply = gowl_compositor_ipc_command(comp,
			"macro-status");

		if (reply != NULL && g_str_has_prefix(reply, "OK ")) {
			g_autoptr(JsonParser) p = json_parser_new();

			if (json_parser_load_from_data(p, reply + 3, -1, NULL)
			    && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p))) {
				const gchar *stop =
					json_object_get_string_member_with_default(
						json_node_get_object(json_parser_get_root(p)),
						"stop-key", NULL);

				if (stop != NULL && *stop != '\0'
				    && g_strcmp0(stop, "none") != 0)
					provider_add(out, "macro-stop-key", KB_ICON_MACRO,
					             "Stop every running macro",
					             "The macro module's stop key "
					             "(stop-key) \xc2\xb7 only while one "
					             "runs", stop, FALSE,
					             GOWL_ACTION_IPC_COMMAND,
					             g_strdup("macro-stop"));
			}
		}
	}
}

/* A pointer button's name: BTN_LEFT, wheel up, ... */
static gchar *
kb_button_name(guint button)
{
	switch (button) {
	case GOWL_BUTTON_WHEEL_UP:    return g_strdup("Wheel up");
	case GOWL_BUTTON_WHEEL_DOWN:  return g_strdup("Wheel down");
	case GOWL_BUTTON_WHEEL_LEFT:  return g_strdup("Wheel left");
	case GOWL_BUTTON_WHEEL_RIGHT: return g_strdup("Wheel right");
	case 0x110:                   return g_strdup("Left button");
	case 0x111:                   return g_strdup("Right button");
	case 0x112:                   return g_strdup("Middle button");
	case 0x113:                   return g_strdup("Side button");
	case 0x114:                   return g_strdup("Extra button");
	default:                      return g_strdup_printf("Button %u", button);
	}
}

/* The `mousebinds:' section. */
static void
provider_mousebinds(GPtrArray *out, GowlCompositor *comp)
{
	g_autoptr(GHashTable) macros = NULL;
	GowlConfig *config;
	GArray *mbs;
	guint i;

	if (comp == NULL || (config = gowl_compositor_get_config(comp)) == NULL)
		return;
	mbs = gowl_config_get_mousebinds(config);
	macros = kb_macros(comp);
	for (i = 0; mbs != NULL && i < mbs->len; i++) {
		GowlMousebindEntry *mb = &g_array_index(mbs, GowlMousebindEntry, i);
		g_autofree gchar *mods = gowl_keybind_to_string(mb->modifiers, 0);
		g_autofree gchar *btn = kb_button_name(mb->button);
		g_autofree gchar *value = NULL;
		g_autofree gchar *id = NULL;
		g_autofree gchar *label = NULL;
		g_autofree gchar *detail = NULL;
		const gchar *icon;
		gboolean code;
		GowlAction run;

		kb_describe(comp, macros, mb->action, mb->arg, &label, &detail,
		            &icon, &code);
		/* gowl_keybind_to_string() with no key names it NoSymbol: keep
		   the modifiers ("Super+"), drop that */
		if (g_str_has_suffix(mods, "NoSymbol"))
			mods[strlen(mods) - strlen("NoSymbol")] = '\0';
		value = mods != NULL && *mods != '\0'
			? g_strdup_printf("%s%s%s", mods,
			                  g_str_has_suffix(mods, "+") ? "" : "+", btn)
			: g_strdup(btn);
		id = g_strdup_printf("mouse-%u-%u", mb->modifiers, mb->button);
		/* the window grabs need a pointer on a window: not from here */
		run = mb->action == GOWL_ACTION_MOVE_WINDOW
		      || mb->action == GOWL_ACTION_RESIZE_WINDOW
			? GOWL_ACTION_NONE : (GowlAction)mb->action;
		provider_add(out, id, code ? icon : KB_ICON_MOUSE,
		             kb_desc(mb->desc) != NULL ? mb->desc : label, detail,
		             value, FALSE, run, g_strdup(mb->arg));
	}
}

/* The `gestures:' section. */
static void
provider_gestures(GPtrArray *out, GowlCompositor *comp)
{
	static const gchar *const dirs[] = {
		"", "left", "right", "up", "down", "in", "out"
	};
	g_autoptr(GHashTable) macros = NULL;
	GowlConfig *config;
	GArray *gs;
	guint i;

	if (comp == NULL || (config = gowl_compositor_get_config(comp)) == NULL)
		return;
	gs = gowl_config_get_gestures(config);
	macros = kb_macros(comp);
	for (i = 0; gs != NULL && i < gs->len; i++) {
		GowlGestureEntry *g = &g_array_index(gs, GowlGestureEntry, i);
		g_autofree gchar *value = NULL;
		g_autofree gchar *id = NULL;
		g_autofree gchar *label = NULL;
		g_autofree gchar *detail = NULL;
		const gchar *icon;
		const gchar *dir;
		gboolean code;

		dir = g->direction >= 0 && g->direction < (gint)G_N_ELEMENTS(dirs)
			? dirs[g->direction] : "?";
		kb_describe(comp, macros, g->action, g->arg, &label, &detail,
		            &icon, &code);
		value = g_strdup_printf("%u-finger %s %s", g->fingers,
		                        g->kind == GOWL_GESTURE_PINCH ? "pinch"
		                                                      : "swipe",
		                        dir);
		id = g_strdup_printf("gesture-%d-%d-%u", g->kind, g->direction,
		                     g->fingers);
		provider_add(out, id, code ? icon : KB_ICON_HAND,
		             kb_desc(g->desc) != NULL ? g->desc : label, detail,
		             value, FALSE, (GowlAction)g->action, g_strdup(g->arg));
	}
}

/*
 * Per-device input remapping: the targets that run something -- a
 * macro, a module command, an action -- rather than turn one key into
 * another.  Read back from each rule's YAML (`inputremap-list'), so it
 * is the rules in force, config and runtime alike.
 */
static void
provider_input_remaps(GPtrArray *out, GowlCompositor *comp)
{
	g_autoptr(GHashTable) macros = NULL;
	g_autofree gchar *reply = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonArray *rules;
	guint i;

	if (comp == NULL)
		return;
	reply = gowl_compositor_ipc_command(comp, "inputremap-list");
	if (reply == NULL || !g_str_has_prefix(reply, "OK "))
		return;
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, reply + 3, -1, NULL))
		return;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_ARRAY(root))
		return;
	macros = kb_macros(comp);
	rules = json_node_get_array(root);
	for (i = 0; i < json_array_get_length(rules); i++) {
		JsonObject *o = json_array_get_object_element(rules, i);
		const gchar *yaml;
		GowlInputRemapRule *rule;
		GArray *inputs;
		guint k;

		yaml = o != NULL ? json_object_get_string_member_with_default(o,
			"yaml", NULL) : NULL;
		if (yaml == NULL)
			continue;
		rule = gowl_input_remap_rule_new_from_yaml(yaml, NULL);
		if (rule == NULL)
			continue;
		inputs = gowl_input_remap_rule_get_inputs(rule);
		for (k = 0; inputs != NULL && k < inputs->len; k++) {
			guint32 in = g_array_index(inputs, guint32, k);
			const GowlInputRemapTarget *t =
				gowl_input_remap_rule_lookup(rule, in);
			GowlInputRemapTargetKind kind;
			g_autofree gchar *name = NULL;
			g_autofree gchar *id = NULL;
			g_autofree gchar *value = NULL;
			g_autofree gchar *label = NULL;
			g_autofree gchar *detail = NULL;
			g_autofree gchar *full = NULL;
			const gchar *icon;
			gboolean code;
			gint action;
			g_autofree gchar *arg = NULL;

			if (t == NULL)
				continue;
			kind = gowl_input_remap_target_get_kind(t);
			if (kind == GOWL_INPUT_REMAP_TARGET_MACRO) {
				const gchar *margs = gowl_input_remap_target_get_macro_args(t);
				g_autofree gchar *q = g_shell_quote(
					gowl_input_remap_target_get_arg(t));

				action = GOWL_ACTION_IPC_COMMAND;
				arg = margs != NULL && *margs != '\0'
					? g_strdup_printf("macro-run -- %s %s", q, margs)
					: g_strdup_printf("macro-run -- %s", q);
			} else if (kind == GOWL_INPUT_REMAP_TARGET_COMMAND) {
				action = GOWL_ACTION_IPC_COMMAND;
				arg = g_strdup(gowl_input_remap_target_get_arg(t));
			} else if (kind == GOWL_INPUT_REMAP_TARGET_ACTION) {
				action = gowl_input_remap_target_get_action(t);
				arg = g_strdup(gowl_input_remap_target_get_arg(t));
			} else {
				continue;    /* key to key: a remap, not a binding */
			}
			name = gowl_input_remap_code_to_name(in);
			kb_describe(comp, macros, action, arg, &label, &detail, &icon,
			            &code);
			value = g_strdup_printf("%s: %s",
			                        gowl_input_remap_rule_get_name(rule),
			                        name != NULL ? name : "?");
			id = g_strdup_printf("remap-%s-%u",
			                     gowl_input_remap_rule_get_name(rule), in);
			full = g_strdup_printf("%s \xc2\xb7 device input, rule %s",
			                       detail,
			                       gowl_input_remap_rule_get_name(rule));
			provider_add(out, id, code ? icon : KB_ICON_REMAP, label, full,
			             value, FALSE, (GowlAction)action,
			             g_steal_pointer(&arg));
		}
		gowl_input_remap_rule_unref(rule);
	}
}

static void
provider_tray(GPtrArray *out)
{
	g_autoptr(GPtrArray) items = NULL;
	guint i;

	items = gowl_tray_dup_items(gowl_tray_get_default());
	for (i = 0; items != NULL && i < items->len; i++) {
		GowlTrayItem *item = g_ptr_array_index(items, i);
		const gchar *label = item->title != NULL && *item->title != '\0'
			? item->title : item->id;

		provider_add(out, item->key, "\xf3\xb1\x8a\x94", label, item->status,
		             NULL, FALSE, GOWL_ACTION_IPC_COMMAND,
		             g_strdup_printf("tray activate %s", item->key));
	}
}

/*
 * Run a provider by name.
 *
 * An unknown name produces no rows rather than an error: the menu file
 * is data, a typo in it should cost that submenu and nothing else, and
 * the warning says which name was not recognised.
 */
static GPtrArray *
provider_run(GowlMenu *self, const gchar *name, GowlCompositor *comp)
{
	GPtrArray *out;
	gint64 ttl = provider_ttl(name);
	gint64 now = g_get_monotonic_time();

	if (ttl > 0 && self != NULL) {
		CachedRows *hit = g_hash_table_lookup(self->provider_cache, name);

		if (hit != NULL && now - hit->when < ttl)
			return g_ptr_array_ref(hit->rows);
	}

	out = g_ptr_array_new_with_free_func(provider_row_free);

	if (g_strcmp0(name, "apps") == 0)
		provider_apps(out);
	else if (g_strcmp0(name, "windows") == 0)
		provider_windows(out, comp);
	else if (g_strcmp0(name, "layouts") == 0)
		provider_layouts(out, comp);
	else if (g_strcmp0(name, "tags") == 0)
		provider_tags(out, comp);
	else if (g_strcmp0(name, "backdrops") == 0)
		provider_backdrops(out, comp);
	else if (g_strcmp0(name, "keybinds") == 0)
		provider_keybinds(out, comp, FALSE);
	else if (g_strcmp0(name, "keybinds-code") == 0)
		provider_keybinds(out, comp, TRUE);
	else if (g_strcmp0(name, "mousebinds") == 0)
		provider_mousebinds(out, comp);
	else if (g_strcmp0(name, "gestures") == 0)
		provider_gestures(out, comp);
	else if (g_strcmp0(name, "input-remaps") == 0)
		provider_input_remaps(out, comp);
	else if (g_strcmp0(name, "tray") == 0)
		provider_tray(out);
	else if (g_strcmp0(name, "macros") == 0)
		provider_macros(out, comp);
	else if (g_strcmp0(name, "path") == 0)
		provider_path(out);
	else if (g_strcmp0(name, "clipboard") == 0)
		provider_clipboard(out, comp);
	else if (g_strcmp0(name, "stickers") == 0)
		provider_stickers(out, NULL);
	else if (g_str_has_prefix(name, "stickers:"))
		provider_stickers(out, name + 9);
	else if (g_strcmp0(name, "emoji") == 0)
		provider_emoji(out, NULL);
	else if (g_str_has_prefix(name, "emoji:"))
		provider_emoji(out, name + 6);
	else
		g_warning("menu: unknown provider `%s'", name);

	if (ttl > 0 && self != NULL) {
		CachedRows *entry = g_new0(CachedRows, 1);

		entry->rows = g_ptr_array_ref(out);
		entry->when = now;
		g_hash_table_replace(self->provider_cache, g_strdup(name), entry);
	}
	return out;
}

/* ────────────────────────────────────────────────────────────────────
 * Listing
 * ──────────────────────────────────────────────────────────────────── */

static gboolean entry_visible(GowlMenuEntry *e, GowlCompositor *comp);

static guint
count_visible_children(GowlMenuEntry *e, GowlCompositor *comp)
{
	guint i, n = 0;

	for (i = 0; i < e->children->len; i++) {
		GowlMenuEntry *c = g_ptr_array_index(e->children, i);

		if (entry_visible(c, comp))
			n++;
	}
	return n;
}

/*
 * Whether a row is offered at all.
 *
 * Its own `when:' first, and then the rule that a submenu whose every
 * child is hidden goes with them.  Without that second half a machine
 * with no laptop hardware still has a Hardware submenu, and entering it
 * finds an empty list -- which reads as a broken menu rather than as a
 * machine that has none of those things.
 *
 * A PROVIDER-backed submenu stays regardless, because its rows are made
 * when it is opened: "no windows are open" is a true and useful answer,
 * and deciding it in advance would mean running every provider on every
 * open of every level.
 */
static gboolean
entry_visible(GowlMenuEntry *e, GowlCompositor *comp)
{
	if (!guard_eval(&e->when, comp))
		return FALSE;
	if (e->children->len == 0 || e->provider != NULL || e->has_action)
		return TRUE;
	return count_visible_children(e, comp) > 0;
}

static GowlMenuRow *
row_from_entry(GowlMenuEntry *e, GowlCompositor *comp, const gchar *detail)
{
	GowlMenuRow *row = g_new0(GowlMenuRow, 1);

	row->route    = g_strdup(e->route);
	row->icon     = g_strdup(e->icon);
	row->label    = g_strdup(e->label != NULL ? e->label : e->id);
	row->detail   = g_strdup(detail != NULL ? detail : e->detail);
	row->submenu  = e->children->len > 0 || e->provider != NULL
	                || e->target != NULL;
	row->runnable = e->has_action;
	/*
	 * No guard means NOT ticked, where no `when:' guard means visible.
	 * The asymmetry is the whole point: absence of a rule is permission
	 * to show a row and is not a claim about what it is set to.  Read
	 * the other way round, every row in the menu wears a tick.
	 */
	row->checked  = e->checked.kind != GOWL_MENU_GUARD_NONE
	                && guard_eval(&e->checked, comp);
	row->disabled = e->disabled.kind != GOWL_MENU_GUARD_NONE
	                && guard_eval(&e->disabled, comp);
	row->children = count_visible_children(e, comp);
	/*
	 * A disabled row reads as "you already have this", which is the
	 * same thing the tick means everywhere else in the tree -- so it
	 * gets the same tick rather than a second convention.
	 */
	if (row->disabled)
		row->checked = TRUE;
	return row;
}

static GowlMenuRow *
row_from_provider(GowlMenuEntry *parent, GowlMenuProviderRow *p)
{
	GowlMenuRow *row = g_new0(GowlMenuRow, 1);

	row->route     = g_strdup_printf("%s.%s", parent->route, p->id);
	row->icon      = g_strdup(p->icon);
	row->icon_name = g_strdup(p->icon_name);
	row->label   = g_strdup(p->label);
	row->detail  = g_strdup(p->detail);
	row->value   = g_strdup(p->value);
	row->checked  = p->checked;
	row->runnable = TRUE;
	/* A row that pastes a sticker says which, so the card can draw the
	 * list as pictures; the action is the only place that is written. */
	if (p->action == GOWL_ACTION_IPC_COMMAND && p->arg != NULL
	    && g_str_has_prefix(p->arg, "sticker-paste ")
	    && p->arg[14] != '\0')
		row->sticker = g_strdup(p->arg + 14);
	/* Likewise an emoji: the card draws those as a grid of glyphs. */
	if (p->action == GOWL_ACTION_IPC_COMMAND && p->arg != NULL
	    && g_str_has_prefix(p->arg, "emoji-insert ")
	    && p->arg[13] != '\0')
		row->emoji = g_strdup(p->arg + 13);
	return row;
}

GPtrArray *
gowl_menu_list(GowlMenu *self, GowlCompositor *comp, const gchar *route)
{
	GowlMenuEntry *e;
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(GOWL_IS_MENU(self), NULL);

	out = g_ptr_array_new_with_free_func((GDestroyNotify)gowl_menu_row_free);
	e = lookup(self, route);
	if (e == NULL)
		return out;

	/* A link lists what it points at, so a row can appear in two places
	 * without its children being declared twice. */
	if (e->target != NULL && e->children->len == 0 && e->provider == NULL) {
		GowlMenuEntry *target = lookup(self, e->target);

		if (target != NULL && target != e)
			e = target;
	}

	for (i = 0; i < e->children->len; i++) {
		GowlMenuEntry *c = g_ptr_array_index(e->children, i);

		if (!entry_visible(c, comp))
			continue;
		g_ptr_array_add(out, row_from_entry(c, comp, NULL));
	}

	if (e->provider != NULL) {
		g_autoptr(GPtrArray) rows = provider_run(self, e->provider, comp);

		for (i = 0; rows != NULL && i < rows->len; i++) {
			g_ptr_array_add(out, row_from_provider(
				e, g_ptr_array_index(rows, i)));
		}
	}
	return out;
}

static gboolean run_entry_action(GowlCompositor *comp, GowlAction action,
                                 const gchar *arg);

/* ────────────────────────────────────────────────────────────────────
 * Matching
 * ──────────────────────────────────────────────────────────────────── */

/* Whether the character before @p in @text starts a word: the start of
 * the string, or after a space, a dash, an underscore, a dot or a
 * slash.  Case changes count too, so `nS' finds the S of nonSteam. */
static gboolean
match_word_start(const gchar *text, const gchar *p)
{
	const gchar *prev;
	gunichar before, here;

	if (p == text)
		return TRUE;
	prev = g_utf8_prev_char(p);
	before = g_utf8_get_char(prev);
	here = g_utf8_get_char(p);
	if (g_unichar_isspace(before) || before == '-' || before == '_'
	    || before == '.' || before == '/' || before == '(' || before == ':')
		return TRUE;
	return g_unichar_islower(before) && g_unichar_isupper(here);
}

/* Contiguous match of @needle (lower-cased characters) at @p.  Fills
 * @positions and returns TRUE when every character matched. */
static gboolean
match_here(const gchar *p, const gunichar *needle, guint n, GArray *positions,
           const gchar *text)
{
	guint i;

	for (i = 0; i < n; i++) {
		gunichar c;

		if (*p == '\0')
			return FALSE;
		c = g_unichar_tolower(g_utf8_get_char(p));
		if (c != needle[i])
			return FALSE;
		if (positions != NULL) {
			guint off = (guint)(p - text);

			g_array_append_val(positions, off);
		}
		p = g_utf8_next_char(p);
	}
	return TRUE;
}

/* Whether @want[0..n) can be found in order, with gaps, from @from. */
static gboolean
match_subseq_possible(const gchar *from, const gunichar *want, guint n)
{
	const gchar *q = from;
	guint i;

	for (i = 0; i < n; i++) {
		for (; *q != '\0'; q = g_utf8_next_char(q)) {
			if (g_unichar_tolower(g_utf8_get_char(q)) == want[i])
				break;
		}
		if (*q == '\0')
			return FALSE;
		q = g_utf8_next_char(q);
	}
	return TRUE;
}

static gint match_one_word(const gchar *label, const gunichar *want,
                           guint n, GArray *positions);

gint
gowl_menu_match(const gchar *label, const gchar *needle, GArray *positions)
{
	g_autofree gunichar *want = NULL;
	guint n = 0;
	const gchar *p;
	gint worst = -1;
	gboolean any = FALSE;

	if (positions != NULL)
		g_array_set_size(positions, 0);
	if (label == NULL || needle == NULL)
		return -1;

	/*
	 * Word by word.  A space in what was typed separates words, each
	 * of which must be found somewhere in the label on its own; the
	 * row's tier is that of its worst word, and the letters lit are
	 * every word's.  `cath ray' therefore finds "Cathode ray tube"
	 * although the two are not adjacent in it.
	 */
	want = g_new0(gunichar, strlen(needle) + 1);
	for (p = needle; ; p = g_utf8_next_char(p)) {
		gunichar c = (*p != '\0') ? g_utf8_get_char(p) : 0;

		if (c != 0 && !g_unichar_isspace(c)) {
			want[n++] = g_unichar_tolower(c);
			continue;
		}
		if (n > 0) {
			gint tier = match_one_word(label, want, n, positions);

			if (tier < 0) {
				if (positions != NULL)
					g_array_set_size(positions, 0);
				return -1;
			}
			worst = MAX(worst, tier);
			any = TRUE;
			n = 0;
		}
		if (c == 0)
			break;
	}
	return any ? worst : -1;
}

/* One word of the needle against the whole label.  Positions are
 * APPENDED, so a multi-word match accumulates them. */
static gint
match_one_word(const gchar *label, const gunichar *want, guint n,
               GArray *positions)
{
	const gchar *p;
	gboolean whole;
	guint i;
	guint start_len = positions != NULL ? positions->len : 0;

	/* Exact and prefix: one contiguous run from the start. */
	if (match_here(label, want, n, positions, label)) {
		whole = (label[0] != '\0');
		for (p = label, i = 0; *p != '\0'; p = g_utf8_next_char(p))
			i++;
		if (whole && i == n)
			return 0;
		return 10;
	}
	if (positions != NULL)
		g_array_set_size(positions, start_len);

	/* Word start, then anywhere. */
	{
		const gchar *first_any = NULL;

		for (p = label; *p != '\0'; p = g_utf8_next_char(p)) {
			if (match_here(p, want, n, NULL, label)) {
				if (match_word_start(label, p)) {
					match_here(p, want, n, positions, label);
					return 20;
				}
				if (first_any == NULL)
					first_any = p;
			}
		}
		if (first_any != NULL) {
			match_here(first_any, want, n, positions, label);
			return 30;
		}
	}

	/*
	 * In order with gaps.  Greedy, but each needle character prefers
	 * a word start when one is ahead in the label AND the rest of the
	 * needle can still be found after it -- so `nsg' on "Add a
	 * Non-Steam Game" lands on N, S and G, while `cath' on "Cathode
	 * ray tube" does not jump its t to "tube" and lose the h.
	 */
	if (!match_subseq_possible(label, want, n))
		return -1;
	{
		const gchar *cur = label;

		for (i = 0; i < n; i++) {
			const gchar *hit = NULL;
			const gchar *q;

			for (q = cur; *q != '\0'; q = g_utf8_next_char(q)) {
				gunichar c = g_unichar_tolower(g_utf8_get_char(q));

				if (c != want[i])
					continue;
				if (hit == NULL)
					hit = q;
				if (match_word_start(label, q)
				    && match_subseq_possible(g_utf8_next_char(q),
				                             want + i + 1, n - i - 1)) {
					hit = q;
					break;
				}
			}
			if (hit == NULL) {
				if (positions != NULL)
					g_array_set_size(positions, start_len);
				return -1;
			}
			if (positions != NULL) {
				guint off = (guint)(hit - label);

				g_array_append_val(positions, off);
			}
			cur = g_utf8_next_char(hit);
		}
	}
	return 40;
}

/* ────────────────────────────────────────────────────────────────────
 * The calculator
 *
 * A recursive-descent evaluator over doubles.  Small on purpose: the
 * menu answers "what is 17 * 23" so a terminal need not be opened for
 * it, and every operator past that is a reason to open one.
 * ──────────────────────────────────────────────────────────────────── */

typedef struct {
	const gchar *p;
	gboolean     ok;
	gint         depth;
} CalcState;

static gdouble calc_expr(CalcState *st);

static void
calc_skip(CalcState *st)
{
	while (*st->p == ' ' || *st->p == '\t')
		st->p++;
}

static gdouble
calc_atom(CalcState *st)
{
	gdouble v = 0.0;

	calc_skip(st);
	if (++st->depth > 64) {
		st->ok = FALSE;
		return 0.0;
	}

	if (*st->p == '(') {
		st->p++;
		v = calc_expr(st);
		calc_skip(st);
		if (*st->p != ')') {
			st->ok = FALSE;
		} else {
			st->p++;
		}
	} else if (*st->p == '-') {
		st->p++;
		v = -calc_atom(st);
	} else if (*st->p == '+') {
		st->p++;
		v = calc_atom(st);
	} else if (g_ascii_isdigit(*st->p) || *st->p == '.') {
		gchar *end = NULL;

		v = g_ascii_strtod(st->p, &end);
		if (end == st->p)
			st->ok = FALSE;
		st->p = end;
	} else if (g_ascii_isalpha(*st->p)) {
		const gchar *start = st->p;
		g_autofree gchar *name = NULL;

		while (g_ascii_isalpha(*st->p))
			st->p++;
		name = g_ascii_strdown(start, st->p - start);
		calc_skip(st);
		if (g_strcmp0(name, "pi") == 0) {
			v = G_PI;
		} else if (g_strcmp0(name, "e") == 0) {
			v = G_E;
		} else if (*st->p == '(') {
			gdouble arg;

			st->p++;
			arg = calc_expr(st);
			calc_skip(st);
			if (*st->p != ')') {
				st->ok = FALSE;
			} else {
				st->p++;
			}
			if (g_strcmp0(name, "sqrt") == 0)
				v = sqrt(arg);
			else if (g_strcmp0(name, "abs") == 0)
				v = fabs(arg);
			else if (g_strcmp0(name, "floor") == 0)
				v = floor(arg);
			else if (g_strcmp0(name, "ceil") == 0)
				v = ceil(arg);
			else if (g_strcmp0(name, "round") == 0)
				v = round(arg);
			else
				st->ok = FALSE;
		} else {
			st->ok = FALSE;
		}
	} else {
		st->ok = FALSE;
	}

	/* Postfix power binds tightest and to the right: 2^3^2 is 2^9. */
	calc_skip(st);
	if (st->ok && (*st->p == '^' || (st->p[0] == '*' && st->p[1] == '*'))) {
		gdouble ex;

		st->p += (*st->p == '^') ? 1 : 2;
		ex = calc_atom(st);
		v = pow(v, ex);
	}
	st->depth--;
	return v;
}

static gdouble
calc_term(CalcState *st)
{
	gdouble v = calc_atom(st);

	for (;;) {
		gchar op;
		gdouble rhs;

		calc_skip(st);
		op = *st->p;
		if (op != '*' && op != '/' && op != '%' && op != 'x')
			return v;
		if (op == 'x' && !g_ascii_isdigit(st->p[1]) && st->p[1] != ' '
		    && st->p[1] != '(')
			return v;
		if (op == '*' && st->p[1] == '*')
			return v;       /* power, handled in the atom */
		st->p++;
		rhs = calc_atom(st);
		if (op == '*' || op == 'x') {
			v *= rhs;
		} else if (op == '/') {
			if (rhs == 0.0)
				st->ok = FALSE;
			else
				v /= rhs;
		} else {
			if (rhs == 0.0)
				st->ok = FALSE;
			else
				v = fmod(v, rhs);
		}
	}
}

static gdouble
calc_expr(CalcState *st)
{
	gdouble v = calc_term(st);

	for (;;) {
		gchar op;

		calc_skip(st);
		op = *st->p;
		if (op != '+' && op != '-')
			return v;
		st->p++;
		if (op == '+')
			v += calc_term(st);
		else
			v -= calc_term(st);
	}
}

gboolean
gowl_menu_calc(const gchar *expression, gdouble *out)
{
	CalcState st;
	gdouble v;

	if (expression == NULL || out == NULL)
		return FALSE;
	st.p = expression;
	st.ok = TRUE;
	st.depth = 0;
	calc_skip(&st);
	if (*st.p == '\0')
		return FALSE;
	v = calc_expr(&st);
	calc_skip(&st);
	if (!st.ok || *st.p != '\0' || isnan(v) || isinf(v))
		return FALSE;
	*out = v;
	return TRUE;
}

gchar *
gowl_menu_format_number(gdouble value)
{
	gchar buf[G_ASCII_DTOSTR_BUF_SIZE];
	gchar *dot;

	if (value == floor(value) && fabs(value) < 1e15)
		return g_strdup_printf("%" G_GINT64_FORMAT, (gint64)value);

	g_ascii_formatd(buf, sizeof buf, "%.10g", value);
	/* %g already drops trailing zeros unless it chose exponent form;
	 * a stray `1.5000' cannot occur, but a `2.' can be tidied. */
	dot = strrchr(buf, '.');
	if (dot != NULL && strchr(buf, 'e') == NULL) {
		gchar *end = buf + strlen(buf) - 1;

		while (end > dot && *end == '0')
			*end-- = '\0';
		if (end == dot)
			*end = '\0';
	}
	return g_strdup(buf);
}

/* ────────────────────────────────────────────────────────────────────
 * History: what was chosen, how often, and when
 * ──────────────────────────────────────────────────────────────────── */

typedef struct {
	guint  count;
	gint64 last;      /* seconds since the epoch */
} UseRecord;

#define GOWL_MENU_HISTORY_MAX (200)

static gchar *
history_path(void)
{
	const gchar *env = g_getenv("GOWL_MENU_HISTORY");

	if (g_getenv("GOWL_MENU_NO_HISTORY") != NULL)
		return NULL;
	if (env != NULL && *env != '\0')
		return g_strdup(env);
	return g_build_filename(g_get_user_state_dir(), "gowl",
	                        "menu-recent.tsv", NULL);
}

static void
history_ensure(GowlMenu *self)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_auto(GStrv) lines = NULL;
	gint i;

	if (self->history != NULL)
		return;
	self->history = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                      g_free, g_free);
	path = history_path();
	if (path == NULL || !g_file_get_contents(path, &body, NULL, NULL))
		return;

	lines = g_strsplit(body, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_auto(GStrv) f = g_strsplit(lines[i], "\t", 3);
		UseRecord *rec;

		if (g_strv_length(f) < 3 || f[0][0] == '\0')
			continue;
		rec = g_new0(UseRecord, 1);
		rec->count = (guint)g_ascii_strtoull(f[1], NULL, 10);
		rec->last  = g_ascii_strtoll(f[2], NULL, 10);
		g_hash_table_replace(self->history, g_strdup(f[0]), rec);
	}
}

static gint
history_by_recency(gconstpointer a, gconstpointer b, gpointer user_data)
{
	GHashTable *history = user_data;
	const UseRecord *ra = g_hash_table_lookup(history, *(const gchar **)a);
	const UseRecord *rb = g_hash_table_lookup(history, *(const gchar **)b);

	if (ra->last != rb->last)
		return (rb->last > ra->last) ? 1 : -1;
	return (gint)rb->count - (gint)ra->count;
}

/* The routes, most recent first. */
static GPtrArray *
history_routes(GowlMenu *self)
{
	GPtrArray *routes = g_ptr_array_new();
	GHashTableIter iter;
	gpointer k;

	history_ensure(self);
	g_hash_table_iter_init(&iter, self->history);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		g_ptr_array_add(routes, k);
	g_ptr_array_sort_with_data(routes, history_by_recency, self->history);
	return routes;
}

static void
history_save(GowlMenu *self)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(GPtrArray) routes = NULL;
	g_autoptr(GString) out = NULL;
	guint i;

	path = history_path();
	if (path == NULL)
		return;
	dir = g_path_get_dirname(path);
	if (g_mkdir_with_parents(dir, 0700) != 0)
		return;

	/* Bounded: the two hundred most recent.  A menu remembers what
	 * you use, not everything you have ever pressed. */
	routes = history_routes(self);
	out = g_string_new(NULL);
	for (i = 0; i < routes->len && i < GOWL_MENU_HISTORY_MAX; i++) {
		const gchar *route = g_ptr_array_index(routes, i);
		const UseRecord *rec = g_hash_table_lookup(self->history, route);

		g_string_append_printf(out, "%s\t%u\t%" G_GINT64_FORMAT "\n",
		                       route, rec->count, rec->last);
	}
	g_file_set_contents(path, out->str, -1, NULL);

	/* The table in memory is bounded the same way.  Only the file was,
	 * so every route ever chosen stayed in it, re-sorted on every
	 * activation.  From the end: the routes are borrowed from the table
	 * and the ones still to be read must stay alive. */
	for (i = routes->len; i > GOWL_MENU_HISTORY_MAX; i--)
		g_hash_table_remove(self->history,
		                    g_ptr_array_index(routes, i - 1));
}

/*
 * Providers whose row ids mean nothing in another session: a window id
 * restarts from 1 with every session, a tray item's key names a bus
 * connection, a clipboard row an entry of a history that moves.  A
 * route through one of them is not remembered -- written to
 * menu-recent.tsv it came back next session as a "Recent" row for
 * whatever unrelated window now had that id -- and one already in the
 * file is not shown.
 */
static gboolean
provider_ids_are_session_local(const gchar *provider)
{
	return g_strcmp0(provider, "windows") == 0
	       || g_strcmp0(provider, "tray") == 0
	       || g_strcmp0(provider, "clipboard") == 0;
}

void
gowl_menu_note_used(GowlMenu *self, const gchar *route)
{
	UseRecord *rec;

	g_return_if_fail(GOWL_IS_MENU(self));
	if (route == NULL || *route == '\0'
	    || g_str_has_prefix(route, "calc:")
	    || g_str_has_prefix(route, "run:")
	    || g_str_has_prefix(route, "open:")
	    /* An emoji keeps its own, shared recents (`:' alone). */
	    || g_str_has_prefix(route, "emoji:"))
		return;

	/* "Keeps nothing" means nothing in memory either: one process
	 * running many menus (the tests) must not see one's choices in
	 * another's Recent rows. */
	{
		g_autofree gchar *path = history_path();

		if (path == NULL)
			return;
	}

	history_ensure(self);
	rec = g_hash_table_lookup(self->history, route);
	if (rec == NULL) {
		rec = g_new0(UseRecord, 1);
		g_hash_table_replace(self->history, g_strdup(route), rec);
	}
	rec->count++;
	rec->last = g_get_real_time() / G_USEC_PER_SEC;
	history_save(self);
}

guint
gowl_menu_get_uses(GowlMenu *self, const gchar *route)
{
	const UseRecord *rec;

	g_return_val_if_fail(GOWL_IS_MENU(self), 0);
	if (route == NULL)
		return 0;
	history_ensure(self);
	rec = g_hash_table_lookup(self->history, route);
	return rec != NULL ? rec->count : 0;
}

void
gowl_menu_forget_history(GowlMenu *self)
{
	g_autofree gchar *path = NULL;

	g_return_if_fail(GOWL_IS_MENU(self));
	history_ensure(self);
	g_hash_table_remove_all(self->history);
	path = history_path();
	if (path != NULL)
		g_unlink(path);
}

static GowlMenuRow *row_from_entry(GowlMenuEntry *e, GowlCompositor *comp,
                                   const gchar *detail);
static GowlMenuRow *row_from_provider(GowlMenuEntry *parent,
                                      GowlMenuProviderRow *p);
static GPtrArray *provider_run(GowlMenu *self, const gchar *name,
                               GowlCompositor *comp);
static gboolean entry_visible(GowlMenuEntry *e, GowlCompositor *comp);
static gchar *path_text(GowlMenu *self, GowlMenuEntry *e);

/* The row @route stands for today, or NULL when it no longer exists:
 * a declared entry that is still visible, or a provider row whose
 * provider still makes it. */
static GowlMenuRow *
row_for_route(GowlMenu *self, GowlCompositor *comp, const gchar *route)
{
	GowlMenuEntry *e = lookup(self, route);

	if (e != NULL && e != self->root) {
		GowlMenuRow *row;
		g_autofree gchar *path = NULL;

		if (!entry_visible(e, comp))
			return NULL;
		path = path_text(self, e);
		row = row_from_entry(e, comp, path);
		return row;
	}

	{
		g_autofree gchar *parent_route = gowl_menu_get_parent(self, route);
		GowlMenuEntry *parent = parent_route != NULL
			? lookup(self, parent_route) : NULL;
		const gchar *leaf = strrchr(route, '.');
		g_autoptr(GPtrArray) rows = NULL;
		guint i;

		if (parent == NULL || parent->provider == NULL || leaf == NULL
		    || parent->is_private
		    || provider_ids_are_session_local(parent->provider))
			return NULL;
		rows = provider_run(self, parent->provider, comp);
		for (i = 0; rows != NULL && i < rows->len; i++) {
			GowlMenuProviderRow *pr = g_ptr_array_index(rows, i);

			if (g_strcmp0(pr->id, leaf + 1) == 0) {
				GowlMenuRow *row = row_from_provider(parent, pr);
				g_autofree gchar *above = path_text(self, parent);

				g_free(row->detail);
				row->detail = (above != NULL && *above != '\0')
					? g_strdup_printf("%s / %s", above,
					                  parent->label != NULL
					                  ? parent->label : parent->id)
					: g_strdup(parent->label != NULL
					           ? parent->label : parent->id);
				return row;
			}
		}
	}
	return NULL;
}

GPtrArray *
gowl_menu_recent(GowlMenu *self, GowlCompositor *comp, guint max)
{
	GPtrArray *out;
	g_autoptr(GPtrArray) routes = NULL;
	guint i;

	g_return_val_if_fail(GOWL_IS_MENU(self), NULL);

	out = g_ptr_array_new_with_free_func((GDestroyNotify)gowl_menu_row_free);
	routes = history_routes(self);
	for (i = 0; i < routes->len && out->len < max; i++) {
		GowlMenuRow *row = row_for_route(self, comp,
		                                 g_ptr_array_index(routes, i));

		if (row != NULL)
			g_ptr_array_add(out, row);
	}
	return out;
}

/* ────────────────────────────────────────────────────────────────────
 * Rows made from what was typed
 *
 * `=2*21' is a sum, `!make' is a command, and `example.org' or
 * `~/notes' is somewhere to open.  Each becomes one row at the top of
 * the results with a route of its own kind, so choosing it needs no
 * entry in the tree.
 * ──────────────────────────────────────────────────────────────────── */

static gboolean
looks_like_url(const gchar *text)
{
	const gchar *dot;

	if (g_str_has_prefix(text, "http://") || g_str_has_prefix(text, "https://"))
		return strlen(text) > 8;
	if (g_str_has_prefix(text, "www."))
		return strlen(text) > 5;
	/* host.tld with a plausible tld and no spaces */
	if (strchr(text, ' ') != NULL || strchr(text, '/') != NULL)
		return FALSE;
	dot = strrchr(text, '.');
	if (dot == NULL || dot == text || strlen(dot) < 3 || strlen(dot) > 7)
		return FALSE;
	for (dot++; *dot != '\0'; dot++)
		if (!g_ascii_isalpha(*dot))
			return FALSE;
	return TRUE;
}

static gboolean
looks_like_path(const gchar *text, gchar **expanded)
{
	g_autofree gchar *path = NULL;

	if (g_str_has_prefix(text, "~/"))
		path = g_build_filename(g_get_home_dir(), text + 2, NULL);
	else if (g_strcmp0(text, "~") == 0)
		path = g_strdup(g_get_home_dir());
	else if (text[0] == '/')
		path = g_strdup(text);
	else
		return FALSE;
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return FALSE;
	if (expanded != NULL)
		*expanded = g_steal_pointer(&path);
	return TRUE;
}

/* Whether @text is arithmetic without the `=' -- digits and operators
 * only, with at least one operator, so `2+2' answers and `1password'
 * does not. */
static gboolean
looks_like_sum(const gchar *text)
{
	const gchar *p;
	gboolean op = FALSE, digit = FALSE;

	for (p = text; *p != '\0'; p++) {
		if (g_ascii_isdigit(*p) || *p == '.')
			digit = TRUE;
		else if (strchr("+-*/%^() ", *p) != NULL)
			op = op || (*p != ' ' && *p != '(' && *p != ')');
		else
			return FALSE;
	}
	return digit && op;
}

static GowlMenuRow *
special_row(const gchar *route, const gchar *icon, const gchar *label,
            const gchar *detail)
{
	GowlMenuRow *row = g_new0(GowlMenuRow, 1);

	row->route    = g_strdup(route);
	row->icon     = g_strdup(icon);
	row->label    = g_strdup(label);
	row->detail   = g_strdup(detail);
	row->runnable = TRUE;
	return row;
}

/*
 * module_missing:
 *
 * TRUE when a compositor is there and module @name is not loaded and
 * active in it.
 * Without a compositor (a test, a front end listing the model) nobody
 * can tell, so the prefix searches answer as if it were.
 */
static gboolean
module_missing(GowlCompositor *comp, const gchar *name)
{
	GowlModuleManager *mgr;
	GowlModule *mod;

	if (comp == NULL)
		return FALSE;
	mgr = gowl_compositor_get_module_manager(comp);
	if (mgr == NULL)
		return FALSE;
	mod = gowl_module_manager_find_module(mgr, name);
	/* Loaded but switched off (cmacs's gowl-disable-module) is off. */
	return mod == NULL || !gowl_module_get_is_active(mod);
}

/*
 * module_off_row:
 *
 * The one row a prefix search shows when its module is not loaded --
 * standalone gowl has emoji and stickers off until the config turns
 * them on -- so the prefix is not a dead end.  The ordinary search
 * results follow it.
 */
static GowlMenuRow *
module_off_row(const gchar *route, const gchar *icon, const gchar *what,
               const gchar *module)
{
	g_autofree gchar *label = g_strdup_printf("%s are off", what);
	g_autofree gchar *detail = g_strdup_printf(
		"add modules.%s.enabled: true to gowl.yaml (docs/%s.org)",
		module, module);
	GowlMenuRow *row = special_row(route, icon, label, detail);

	row->disabled = TRUE;
	return row;
}

/*
 * emoji_rows:
 *
 * `:fire' -- the emoji index searched for what follows the colon; `:'
 * alone, the ones you used last (or, before you have used any, the
 * smileys).  Each row carries its text in @emoji, so the card draws
 * them as a grid of glyphs.
 */
static void
emoji_rows(GPtrArray *out, const gchar *q)
{
	GowlEmojiIndex *idx;
	g_autoptr(GPtrArray) hits = NULL;
	guint i;

	idx = gowl_emoji_index_get_default();
	if (*q == '\0') {
		hits = gowl_emoji_index_recent(idx, 40);
		if (hits->len == 0) {
			g_ptr_array_unref(hits);
			hits = gowl_emoji_index_list_group(idx, "smileys");
		}
	} else {
		hits = gowl_emoji_index_search(idx, q, 80);
	}
	for (i = 0; i < hits->len; i++) {
		GowlEmoji *e = g_ptr_array_index(hits, i);
		g_autofree gchar *route = NULL;
		g_autofree gchar *detail = NULL;
		GowlMenuRow *row;

		route = g_strdup_printf("emoji:%s", gowl_emoji_get_text(e));
		detail = emoji_detail(e);
		row = special_row(route, gowl_emoji_get_text(e),
		                  gowl_emoji_get_name(e), detail);
		row->emoji = g_strdup(gowl_emoji_get_text(e));
		row->checked = gowl_emoji_get_favorite(e);
		g_ptr_array_add(out, row);
	}
	if (hits->len == 0) {
		GowlMenuRow *row = special_row("emoji:", "\xf3\xb0\x9e\x85",
			"No emoji matches", "names and keywords: `:fire', `:thumbs up'");

		row->disabled = TRUE;
		g_ptr_array_add(out, row);
	}
}

/*
 * special_rows:
 *
 * The rows the typed text itself means.  Returns TRUE when they are
 * the whole answer (a `=' sum, a `!' command, a `:' emoji or `;'
 * sticker search), FALSE when the ordinary search should follow.
 */
static gboolean
special_rows(GPtrArray *out, GowlCompositor *comp, const gchar *text)
{
	g_autofree gchar *trimmed = g_strdup(text);

	g_strstrip(trimmed);
	if (*trimmed == '\0')
		return FALSE;

	/* A sum, explicit with `=' or implied by its shape. */
	if (trimmed[0] == '=' || looks_like_sum(trimmed)) {
		const gchar *expr = trimmed[0] == '=' ? trimmed + 1 : trimmed;
		gdouble v;

		if (gowl_menu_calc(expr, &v)) {
			g_autofree gchar *num = gowl_menu_format_number(v);
			g_autofree gchar *route = g_strdup_printf("calc:%s", num);
			g_autofree gchar *detail = NULL;
			g_autofree gchar *shown = g_strdup(expr);

			g_strstrip(shown);
			detail = g_strdup_printf("%s  =  %s  \xc2\xb7  Return copies it",
			                         shown, num);
			g_ptr_array_add(out, special_row(route, "\xf3\xb0\x83\xac",
			                                 num, detail));
		} else if (trimmed[0] == '=') {
			GowlMenuRow *row = special_row("calc:", "\xf3\xb0\x83\xac",
				"Calculator", "+ - * / % ^  ( )  sqrt abs pi e");

			row->disabled = TRUE;
			g_ptr_array_add(out, row);
		}
		if (trimmed[0] == '=')
			return TRUE;
	}

	/* An emoji: `:fire' searches every emoji, and your own. */
	if (trimmed[0] == ':') {
		const gchar *q = trimmed + 1;

		if (module_missing(comp, "emoji")) {
			g_ptr_array_add(out, module_off_row("emoji:",
				"\xf3\xb0\x9e\x85", "Emoji", "emoji"));
			return FALSE;
		}
		while (*q == ' ')
			q++;
		emoji_rows(out, q);
		return TRUE;
	}

	/* A sticker: `;objection' searches the sticker library. */
	if (trimmed[0] == ';') {
		GowlStickerStore *store;
		g_autoptr(GPtrArray) hits = NULL;
		const gchar *q = trimmed + 1;
		guint i;

		if (module_missing(comp, "stickers")) {
			g_ptr_array_add(out, module_off_row("sticker:",
				"\xf3\xb0\x8b\xa9", "Stickers", "stickers"));
			return FALSE;
		}
		while (*q == ' ')
			q++;
		store = gowl_sticker_store_get_default();
		gowl_sticker_store_refresh(store);
		if (gowl_sticker_store_count(store) == 0) {
			GowlMenuRow *row = special_row("sticker:", "\xf3\xb0\x8b\xa9",
				"No stickers yet",
				"gowl-sticker import PACK.zip, or M-x cmacs-stickers");

			row->disabled = TRUE;
			g_ptr_array_add(out, row);
			return TRUE;
		}
		hits = gowl_sticker_store_search(store, q, 40);
		for (i = 0; i < hits->len; i++) {
			GowlSticker *st = g_ptr_array_index(hits, i);
			g_autofree gchar *route = NULL;
			g_autofree gchar *detail = NULL;
			GowlMenuRow *row;

			route = g_strdup_printf("sticker:%s", gowl_sticker_get_id(st));
			detail = g_strdup_printf("%s \xc2\xb7 %s%s",
				gowl_sticker_get_pack_name(st),
				gowl_sticker_get_collection_name(st),
				gowl_sticker_get_animated(st) ? " \xc2\xb7 animated" : "");
			row = special_row(route, "\xf3\xb0\x8b\xa9",
			                  gowl_sticker_get_name(st), detail);
			row->icon_name = g_strdup(gowl_sticker_get_path(st));
			row->sticker = g_strdup(gowl_sticker_get_id(st));
			row->checked = gowl_sticker_get_favorite(st);
			g_ptr_array_add(out, row);
		}
		if (hits->len == 0) {
			GowlMenuRow *row = special_row("sticker:", "\xf3\xb0\x8b\xa9",
				"No sticker matches", "names, tags, moods, packs");

			row->disabled = TRUE;
			g_ptr_array_add(out, row);
		}
		return TRUE;
	}

	/* A command to run. */
	if (trimmed[0] == '!' || trimmed[0] == '>') {
		const gchar *cmd = trimmed + 1;

		while (*cmd == ' ')
			cmd++;
		if (*cmd != '\0') {
			g_autofree gchar *route = g_strdup_printf("run:%s", cmd);
			g_autofree gchar *label = g_strdup_printf("Run  %s", cmd);

			g_ptr_array_add(out, special_row(route, "\xef\x84\xa0",
				label, "in a shell, detached"));
		} else {
			GowlMenuRow *row = special_row("run:", "\xef\x84\xa0",
				"Run a command", "type it after the !");

			row->disabled = TRUE;
			g_ptr_array_add(out, row);
		}
		return TRUE;
	}

	/* Somewhere to open. */
	{
		g_autofree gchar *path = NULL;

		if (looks_like_url(trimmed)) {
			g_autofree gchar *url = g_str_has_prefix(trimmed, "http")
				? g_strdup(trimmed)
				: g_strdup_printf("https://%s", trimmed);
			g_autofree gchar *route = g_strdup_printf("open:%s", url);

			g_ptr_array_add(out, special_row(route, "\xf3\xb0\x96\x9f",
				"Open in the browser", url));
		} else if (looks_like_path(trimmed, &path)) {
			g_autofree gchar *route = g_strdup_printf("open:%s", path);

			g_ptr_array_add(out, special_row(route, "\xef\x81\xbb",
				g_file_test(path, G_FILE_TEST_IS_DIR)
					? "Open the folder" : "Open the file",
				path));
		}
	}
	return FALSE;
}

/* Act on one of the rows above.  Returns FALSE when @route is not one. */
static gboolean
activate_special(GowlCompositor *comp, const gchar *route,
                 GowlMenuResult *result)
{
	if (route == NULL)
		return FALSE;

	if (g_str_has_prefix(route, "calc:")) {
		const gchar *num = route + 5;
		GowlSeat *seat = comp != NULL ? gowl_compositor_get_seat(comp) : NULL;

		*result = GOWL_MENU_RESULT_NONE;
		if (*num == '\0')
			return TRUE;
		/* Onto the clipboard, and the card stays: the number is
		 * still wanted on screen while it is being pasted. */
		if (seat != NULL)
			gowl_seat_set_clipboard(seat, num);
		*result = GOWL_MENU_RESULT_RAN_OPEN;
		return TRUE;
	}
	if (g_str_has_prefix(route, "run:")) {
		const gchar *cmd = route + 4;
		g_autofree gchar *line = NULL;
		g_autofree gchar *quoted = NULL;

		*result = GOWL_MENU_RESULT_NONE;
		if (*cmd == '\0')
			return TRUE;
		/* Through a shell, so pipes and $HOME mean what they do at a
		 * prompt; the spawn action is the same one a keybind uses. */
		quoted = g_shell_quote(cmd);
		line = g_strdup_printf("sh -c %s", quoted);
		if (run_entry_action(comp, GOWL_ACTION_SPAWN, line))
			*result = GOWL_MENU_RESULT_RAN;
		return TRUE;
	}
	if (g_str_has_prefix(route, "sticker:")) {
		const gchar *id = route + 8;
		g_autofree gchar *line = NULL;

		*result = GOWL_MENU_RESULT_NONE;
		if (*id == '\0')
			return TRUE;
		/* The stickers module decides paste or copy for the window
		 * that had focus before the card opened. */
		line = g_strdup_printf("sticker-paste %s", id);
		if (run_entry_action(comp, GOWL_ACTION_IPC_COMMAND, line))
			*result = GOWL_MENU_RESULT_RAN;
		return TRUE;
	}
	if (g_str_has_prefix(route, "emoji:")) {
		const gchar *text = route + 6;
		g_autofree gchar *line = NULL;

		*result = GOWL_MENU_RESULT_NONE;
		if (*text == '\0')
			return TRUE;
		/* The emoji module types it into the window that had focus
		 * before the card opened (or copies it, by its rules). */
		line = g_strdup_printf("emoji-insert %s", text);
		if (run_entry_action(comp, GOWL_ACTION_IPC_COMMAND, line))
			*result = GOWL_MENU_RESULT_RAN;
		return TRUE;
	}
	if (g_str_has_prefix(route, "open:")) {
		const gchar *target = route + 5;
		g_autofree gchar *quoted = NULL;
		g_autofree gchar *line = NULL;

		*result = GOWL_MENU_RESULT_NONE;
		if (*target == '\0')
			return TRUE;
		quoted = g_shell_quote(target);
		line = g_strdup_printf("xdg-open %s", quoted);
		if (run_entry_action(comp, GOWL_ACTION_SPAWN, line))
			*result = GOWL_MENU_RESULT_RAN;
		return TRUE;
	}
	return FALSE;
}

/* ────────────────────────────────────────────────────────────────────
 * Search
 * ──────────────────────────────────────────────────────────────────── */

typedef struct {
	GowlMenuRow *row;
	gint         score;
	guint        order;
} SearchHit;

static GowlMenuRow *row_from_provider(GowlMenuEntry *parent,
                                      GowlMenuProviderRow *p);

/*
 * How well one row answers one query.
 *
 * Lower is better.  The tiers are deliberately coarse -- exact, prefix,
 * substring, description -- because a finer ranking over a list this
 * small is a ranking nobody can predict, and a menu whose first row
 * moves for reasons you cannot see is worse than one that is merely
 * alphabetical.
 */
static gint
search_score(const gchar *label, const gchar *detail, const gchar *path,
             const gchar *needle)
{
	g_autofree gchar *d = g_utf8_casefold(detail != NULL ? detail : "", -1);
	g_autofree gchar *p = g_utf8_casefold(path != NULL ? path : "", -1);
	gint tier;

	/* The label, through the matcher the rows are highlighted by, so
	 * what ranks and what lights up are the same thing. */
	tier = gowl_menu_match(label, needle, NULL);
	if (tier >= 0)
		return tier;
	if (*d != '\0' && strstr(d, needle) != NULL)
		return 50;
	if (strstr(p, needle) != NULL)
		return 70;
	return -1;
}

/* A rank bonus for what has been chosen before.  Within a tier only:
 * frecency reorders equals, it never promotes a worse match. */
static gint
search_use_bonus(GowlMenu *self, const gchar *route)
{
	guint uses = gowl_menu_get_uses(self, route);

	return (gint)MIN(uses, 20u) * 10;
}

static gint
search_compare(gconstpointer a, gconstpointer b)
{
	const SearchHit *ha = a;
	const SearchHit *hb = b;

	if (ha->score != hb->score)
		return ha->score - hb->score;
	return (gint)ha->order - (gint)hb->order;
}

/* The breadcrumb a search result carries, so a row found from the root
 * still says where it lives. */
static gchar *
path_text(GowlMenu *self, GowlMenuEntry *e)
{
	GString *out = g_string_new(NULL);
	g_autofree gchar *parent_route = gowl_menu_get_parent(self, e->route);
	GowlMenuEntry *p = parent_route != NULL ? lookup(self, parent_route) : NULL;
	GPtrArray *stack = g_ptr_array_new();
	guint i;

	while (p != NULL && p != self->root) {
		g_autofree gchar *up = NULL;

		g_ptr_array_add(stack, p);
		up = gowl_menu_get_parent(self, p->route);
		p  = up != NULL ? lookup(self, up) : NULL;
	}
	for (i = stack->len; i > 0; i--) {
		GowlMenuEntry *node = g_ptr_array_index(stack, i - 1);

		if (out->len > 0)
			g_string_append(out, " / ");
		g_string_append(out, node->label != NULL ? node->label : node->id);
	}
	g_ptr_array_free(stack, TRUE);
	return g_string_free(out, FALSE);
}

static void
search_walk(GowlMenu *self, GowlMenuEntry *e, GowlCompositor *comp,
            const gchar *needle, GArray *hits, guint *order)
{
	guint i;

	for (i = 0; i < e->children->len; i++) {
		GowlMenuEntry *c = g_ptr_array_index(e->children, i);
		g_autofree gchar *path = NULL;
		gint score;

		if (!entry_visible(c, comp))
			continue;

		path  = path_text(self, c);
		score = search_score(c->label != NULL ? c->label : c->id,
		                     c->detail, path, needle);
		if (score >= 0) {
			SearchHit hit;

			/* A submenu is a slightly worse answer than a leaf
			 * that matched as well: choosing it costs another
			 * keystroke and the leaf is what was asked for. */
			hit.row   = row_from_entry(c, comp, path);
			hit.score = score * 1000
			            + (hit.row->submenu ? 2 : 0)
			            + 250 - search_use_bonus(self, c->route)
			            + (gint)(*order % 200);
			hit.order = *order;
			g_array_append_val(hits, hit);
		}
		(*order)++;

		/*
		 * And what the submenu would MAKE if it were opened.
		 *
		 * Without this, typing finds every row somebody wrote in
		 * menu.yaml and none of the two hundred applications on the
		 * machine -- which is the half of the list people actually
		 * search for.  The cost is the providers themselves; the
		 * expensive one is cached (provider_ttl), which is what
		 * makes this affordable on every keystroke.
		 */
		/* A private submenu's rows are not searched: finding it by its
		 * own name above, and opening it, is the way in. */
		if (c->provider != NULL && !c->is_private && c->search_rows) {
			g_autoptr(GPtrArray) made =
				provider_run(self, c->provider, comp);
			/* The path TO the provider's submenu, which is its
			 * own ancestors plus itself -- path_text() gives
			 * only the ancestors, and a row under a top-level
			 * submenu would otherwise read " / Apps". */
			g_autofree gchar *above = path_text(self, c);
			g_autofree gchar *child_path = NULL;
			guint k;

			child_path = (above != NULL && *above != '\0')
				? g_strdup_printf("%s / %s", above,
				                  c->label != NULL ? c->label : c->id)
				: g_strdup(c->label != NULL ? c->label : c->id);

			for (k = 0; made != NULL && k < made->len; k++) {
				GowlMenuProviderRow *pr =
					g_ptr_array_index(made, k);
				SearchHit hit;
				gint s2;

				s2 = search_score(pr->label, pr->detail,
				                  child_path, needle);
				if (s2 < 0)
					continue;
				hit.row   = row_from_provider(c, pr);
				g_free(hit.row->detail);
				hit.row->detail = g_strdup(child_path);
				/*
				 * A provider row loses every tie to a
				 * declared one that matched as well.  An
				 * application called `Settings' must not
				 * take the route the Setup menu is reached
				 * by, which is the mistake omarchy documents
				 * having made.
				 */
				hit.score = s2 * 1000 + 700
				            - search_use_bonus(self, hit.row->route)
				            + (gint)(*order % 200);
				hit.order = *order;
				g_array_append_val(hits, hit);
				(*order)++;
			}
		}

		search_walk(self, c, comp, needle, hits, order);
	}
}

GPtrArray *
gowl_menu_search(GowlMenu *self, GowlCompositor *comp, const gchar *text)
{
	g_autoptr(GArray) hits = NULL;
	g_autofree gchar *needle = NULL;
	GPtrArray *out;
	guint order = 0;
	guint i;

	g_return_val_if_fail(GOWL_IS_MENU(self), NULL);

	out = g_ptr_array_new_with_free_func((GDestroyNotify)gowl_menu_row_free);
	if (text == NULL || *text == '\0')
		return out;

	needle = g_utf8_casefold(text, -1);
	g_strstrip(needle);
	if (*needle == '\0')
		return out;

	/* What the text itself means comes first: a sum, a command or a
	 * place to open answers before anything that merely contains the
	 * letters. */
	if (special_rows(out, comp, text))
		return out;
	if (text[0] == '=' || text[0] == '!' || text[0] == '>')
		return out;

	hits = g_array_new(FALSE, FALSE, sizeof(SearchHit));
	search_walk(self, self->root, comp, needle, hits, &order);
	g_array_sort(hits, search_compare);

	for (i = 0; i < hits->len; i++)
		g_ptr_array_add(out, g_array_index(hits, SearchHit, i).row);
	return out;
}

/* ────────────────────────────────────────────────────────────────────
 * Activation
 * ──────────────────────────────────────────────────────────────────── */

static gboolean
run_entry_action(GowlCompositor *comp, GowlAction action, const gchar *arg)
{
	GowlKeybindEntry kb;

	if (comp == NULL)
		return FALSE;

	memset(&kb, 0, sizeof kb);
	kb.action = action;
	kb.arg    = (gchar *)(arg != NULL && *arg != '\0' ? arg : NULL);
	return gowl_compositor_run_keybind_entry(comp, &kb);
}

/*
 * A provider row, acted on by re-running its provider.
 *
 * The rows are not stored, so the only way to know what `apps.firefox'
 * means is to ask the provider again -- which is also the only CORRECT
 * way, since the list may have changed between being drawn and being
 * chosen, and acting on a stale row is how a menu closes a window that
 * is no longer the one under the cursor.
 */
static GowlMenuResult
activate_provider_row(GowlMenu *self, GowlCompositor *comp,
                      GowlMenuEntry *parent, const gchar *leaf)
{
	g_autoptr(GPtrArray) rows = NULL;
	guint i;

	rows = provider_run(self, parent->provider, comp);
	for (i = 0; rows != NULL && i < rows->len; i++) {
		GowlMenuProviderRow *r = g_ptr_array_index(rows, i);
		gboolean keep_open;

		if (g_strcmp0(r->id, leaf) != 0)
			continue;
		/* Read before running: see the note in gowl_menu_activate(). */
		keep_open = parent->keep_open;
		if (!run_entry_action(comp, r->action, r->arg))
			return GOWL_MENU_RESULT_NONE;
		return keep_open ? GOWL_MENU_RESULT_RAN_OPEN
		                 : GOWL_MENU_RESULT_RAN;
	}
	return GOWL_MENU_RESULT_NONE;
}

GowlMenuResult
gowl_menu_activate(GowlMenu *self, GowlCompositor *comp, const gchar *route,
                   gchar **out_route)
{
	GowlMenuEntry *e;

	g_return_val_if_fail(GOWL_IS_MENU(self), GOWL_MENU_RESULT_NONE);

	if (out_route != NULL)
		*out_route = NULL;

	{
		GowlMenuResult special = GOWL_MENU_RESULT_NONE;

		if (activate_special(comp, route, &special))
			return special;
	}

	e = lookup(self, route);
	if (e == NULL) {
		/* Not in the tree: it may be a row a provider made up, whose
		 * parent is. */
		g_autofree gchar *parent_route = gowl_menu_get_parent(self, route);
		GowlMenuEntry *parent = parent_route != NULL
			? lookup(self, parent_route) : NULL;
		const gchar *leaf = strrchr(route != NULL ? route : "", '.');

		if (parent != NULL && parent->provider != NULL && leaf != NULL) {
			GowlMenuResult r;
			/* Read and copied BEFORE the row runs, as the tree-entry
			 * branch below does and for its reason: a provider row
			 * can carry any action (the keybinds provider runs the
			 * bind's own), one that reloads the menu frees `parent',
			 * and @route may be a string the reload frees too.  The
			 * flag was read after the run: a use-after-free in the
			 * compositor process. */
			gboolean remember = !parent->is_private
				&& !provider_ids_are_session_local(parent->provider);
			g_autofree gchar *used = g_strdup(route);
			g_autofree gchar *row_id = g_strdup(leaf + 1);

			r = activate_provider_row(self, comp, parent, row_id);

			/* Not remembered for a private submenu: "recent" is on
			 * the front page, and what was pasted from the
			 * clipboard is not the front page's business.  Nor for
			 * a provider whose ids do not outlive the session. */
			if (r != GOWL_MENU_RESULT_NONE && remember)
				gowl_menu_note_used(self, used);
			return r;
		}
		return GOWL_MENU_RESULT_NONE;
	}

	/* A link opens what it points at. */
	if (e->target != NULL && !e->has_action) {
		if (out_route != NULL)
			*out_route = g_strdup(e->target);
		return GOWL_MENU_RESULT_OPEN;
	}

	if (e->children->len > 0 || e->provider != NULL) {
		if (out_route != NULL)
			*out_route = g_strdup(e->route != NULL ? e->route : "root");
		return GOWL_MENU_RESULT_OPEN;
	}

	if (!e->has_action)
		return GOWL_MENU_RESULT_NONE;
	if (e->disabled.kind != GOWL_MENU_GUARD_NONE
	    && guard_eval(&e->disabled, comp))
		return GOWL_MENU_RESULT_NONE;

	/*
	 * EVERYTHING IS READ OUT OF THE ENTRY BEFORE ANYTHING RUNS, and
	 * the argument is copied.
	 *
	 * What a row does can reload this tree -- `Reload this menu' is a
	 * shipped row, and any `spawn:' that writes menu.yaml has the same
	 * effect a moment later -- and a reload frees every entry.  Reading
	 * `e->keep_open' after the call, or handing the dispatcher a
	 * pointer into `e->arg' while it runs, is then a read of freed
	 * memory in the compositor process: under `cmacs --gowl' that is
	 * the whole desktop.
	 */
	{
		GowlAction action = e->action;
		gboolean keep_open = e->keep_open;
		g_autofree gchar *arg = g_strdup(e->arg);
		g_autofree gchar *used = g_strdup(e->route);

		if (!run_entry_action(comp, action, arg))
			return GOWL_MENU_RESULT_NONE;
		/* After the run, from a copy: the run may have reloaded the
		 * tree and `e' with it.  A keep-open row (volume up) is not
		 * recorded -- pressing it nine times is one choice. */
		if (!keep_open)
			gowl_menu_note_used(self, used);
		return keep_open ? GOWL_MENU_RESULT_RAN_OPEN
		                 : GOWL_MENU_RESULT_RAN;
	}
}
