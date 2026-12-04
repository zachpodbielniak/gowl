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
 * gowl-module-emoji.c - Put an emoji into the window you are in.
 *
 * The index is libgowl's (src/emoji): every Unicode emoji compiled in,
 * your own entries from emoji.yaml, and use counts shared with cmacs
 * and gowl-emoji.  This module is what acts on it.  Picking an emoji --
 * from the Super+space menu (`:fire'), from gowl-msg, from cmacs --
 * ends in `emoji-insert TEXT', and the module decides what that means
 * for the focused window:
 *
 *   INSERT  the text is typed through gabbrev (`gabbrev-insert TEXT'):
 *           a text-input-v3 commit where the window takes one, else a
 *           paste with the right chord (Ctrl+Shift+V in a terminal),
 *           the clipboard put back afterwards.  An emoji is text, so
 *           unlike a sticker it works in terminals too.
 *   COPY    the text goes on the clipboard and a toast says so: when
 *           paste_mode is `copy', for anything copy_only_apps names,
 *           when focus moved before it could insert, or when gabbrev
 *           refused (it is not loaded, or the window is a password
 *           prompt on its deny list).
 *   EMACS   under cmacs, a window that is Emacs's own frame: the module
 *           raises `EVENT emoji insert-emacs TEXT' and cmacs inserts
 *           the text at point itself.
 *
 * Settings (modules.emoji in gowl.yaml, or cmacs's cmacs-gowl-emoji-*
 * variables):
 *
 *   skin_tone       none|light|medium-light|medium|medium-dark|dark
 *   paste_mode      auto | copy                       (auto)
 *   copy_only_apps  globs that only copy              (none)
 *   toast_on_copy   say so when it only copied        (true)
 *   emacs_insert    hand Emacs frames to cmacs        (true)
 *   custom_file     your entries                      ($XDG_CONFIG_HOME/gowl/emoji.yaml)
 *
 * Everything runs on the compositor's thread; nothing touches GLib's
 * default main context (tests/test-glib-context-guard.sh).  A paste
 * waits for a launcher's keyboard grab on a wl_event_loop timer.
 *
 * IPC (replies "OK ..." or "ERROR ..."):
 *
 *   emoji-insert TEXT|NAME     insert (or copy, by the rules) into the focused window
 *   emoji-copy TEXT|NAME       put it on the clipboard
 *   emoji-search [QUERY]       matches as JSON (empty: recent first)
 *   emoji-recent [N]           the last used, as JSON
 *   emoji-favorite TEXT on|off
 *   emoji-reload               read emoji.yaml and the stats again
 *   emoji-status               counts, problems, settings (JSON)
 *   emoji-config               the effective settings (JSON)
 *   emoji-rule-test APP_ID     what an insert would do there, and why
 *
 * Events (the text is always last; it may hold spaces):
 *   EVENT emoji inserted TEXT, copied TEXT, insert-emacs TEXT,
 *   failed TEXT.
 */

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-emoji"

#include <glib-object.h>
#include <gmodule.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>

#include "module/gowl-module.h"
#include "interfaces/gowl-ipc-handler.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-shutdown-handler.h"
#include "core/gowl-compositor.h"
#include "core/gowl-client.h"
#include "core/gowl-seat.h"
#include "core/gowl-app-class.h"
#include "emoji/gowl-emoji.h"

#define EMOJI_PREFIX        "emoji-"
#define EMOJI_GRAB_WAIT_MS  (25)
#define EMOJI_GRAB_TRIES    (80)    /* two seconds for a launcher to let go */
#define EMOJI_SEARCH_LIMIT  (200)

typedef enum {
	PASTE_MODE_AUTO = 0,
	PASTE_MODE_COPY
} PasteMode;

typedef enum {
	ACT_INSERT = 0,
	ACT_COPY,
	ACT_EMACS
} Action;

#define GOWL_TYPE_MODULE_EMOJI (gowl_module_emoji_get_type())
G_DECLARE_FINAL_TYPE(GowlModuleEmoji, gowl_module_emoji,
                     GOWL, MODULE_EMOJI, GowlModule)

struct _GowlModuleEmoji {
	GowlModule         parent_instance;

	GowlCompositor    *compositor;    /* weak */
	GowlEmojiIndex    *index;
	gboolean           active;
	GPtrArray         *pending;       /* Pending*: waiting out a grab */

	/* settings */
	GowlEmojiTone      tone;
	PasteMode          paste_mode;
	gchar            **copy_only;
	gboolean           toast_on_copy;
	gboolean           emacs_insert;
	gchar             *custom_file;
};

/*
 * Pending:
 *
 * An insert waiting for a launcher to let go of the keyboard -- the
 * menu card the emoji was picked from is still closing.
 */
typedef struct {
	GowlModuleEmoji        *self;      /* borrowed: pending is ours */
	gchar                  *text;
	guint                   client_id;
	guint                   tries;
	struct wl_event_source *source;
} Pending;

static void emo_ipc_init(GowlIpcHandlerInterface *iface);
static void emo_startup_init(GowlStartupHandlerInterface *iface);
static void emo_shutdown_init(GowlShutdownHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleEmoji, gowl_module_emoji, GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_IPC_HANDLER, emo_ipc_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER, emo_startup_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_SHUTDOWN_HANDLER, emo_shutdown_init))

static void
pending_free(gpointer p)
{
	Pending *w;

	w = p;
	if (w->source != NULL)
		wl_event_source_remove(w->source);
	g_free(w->text);
	g_free(w);
}

/* ------------------------------------------------------------------ */
/* Rules                                                              */
/* ------------------------------------------------------------------ */

/*
 * decide:
 *
 * What an insert into a window with @app_id does, and (for COPY) why,
 * in words the rule-test command and the toast both use.
 */
static Action
decide(
	GowlModuleEmoji  *self,
	const gchar      *app_id,
	gboolean          is_emacs,
	gchar           **reason
){
	const gchar *hit;

	*reason = NULL;
	if (is_emacs && self->emacs_insert)
		return ACT_EMACS;
	if (self->paste_mode == PASTE_MODE_COPY) {
		*reason = g_strdup("paste_mode is copy");
		return ACT_COPY;
	}
	if (app_id == NULL || app_id[0] == '\0') {
		*reason = g_strdup("no window has focus");
		return ACT_COPY;
	}
	if (self->copy_only != NULL &&
	    gowl_app_class_match_any((const gchar * const *)self->copy_only,
	                             app_id, NULL, NULL, &hit)) {
		*reason = g_strdup_printf("`%s' matches copy_only_apps `%s'",
		                          app_id, hit);
		return ACT_COPY;
	}
	return ACT_INSERT;
}

/* ------------------------------------------------------------------ */
/* Doing it                                                           */
/* ------------------------------------------------------------------ */

static void
notify(
	GowlModuleEmoji *self,
	const gchar     *summary,
	const gchar     *body
){
	g_autofree gchar *s = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *line = NULL;

	if (self->compositor == NULL)
		return;
	s = g_strdelimit(g_strdup(summary), "|\n", ' ');
	b = g_strdelimit(g_strdup(body != NULL ? body : ""), "|\n", ' ');
	line = g_strdup_printf("bar-notify %s|%s", s, b);
	g_free(gowl_compositor_run_command(self->compositor, line));
	g_signal_emit_by_name(self->compositor, "toast-requested",
	                      gowl_compositor_get_selected_monitor(self->compositor),
	                      s);
}

/*
 * do_copy:
 *
 * The text on the clipboard, plainly: the user asked for it, so the
 * clipboard history may keep it (not transient).  @reason is why it
 * copied instead of inserting, or NULL when copying was what was asked.
 */
static void
do_copy(
	GowlModuleEmoji *self,
	const gchar     *text,
	const gchar     *reason
){
	GowlSeat *seat;
	g_autofree gchar *body = NULL;

	seat = self->compositor ? gowl_compositor_get_seat(self->compositor) : NULL;
	if (seat == NULL) {
		gowl_compositor_emit_module_event(self->compositor, "emoji",
		                                  "failed %s", text);
		return;
	}
	gowl_seat_set_clipboard(seat, text);
	gowl_compositor_emit_module_event(self->compositor, "emoji", "copied %s",
	                                  text);
	if (reason != NULL && self->toast_on_copy) {
		body = g_strdup_printf("%s -- %s", text, reason);
		notify(self, "Emoji copied", body);
	}
}

static gint retry_insert(gpointer data);

/*
 * insert_now:
 *
 * Type @w's text through gabbrev into the focused window -- after a
 * launcher's grab is gone, and only if focus is still on the window it
 * was picked for; otherwise (or if gabbrev refuses) copy.  Takes @w.
 */
static void
insert_now(Pending *w)
{
	GowlModuleEmoji *self;
	GowlClient *c;
	g_autofree gchar *line = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *reason = NULL;

	self = w->self;
	if (self->compositor == NULL || !self->active) {
		g_ptr_array_remove(self->pending, w);
		return;
	}

	if (gowl_compositor_keyboard_is_grabbed(self->compositor) &&
	    w->tries < EMOJI_GRAB_TRIES) {
		w->tries++;
		if (w->source == NULL)
			w->source = wl_event_loop_add_timer(
				gowl_compositor_get_event_loop(self->compositor),
				retry_insert, w);
		if (w->source != NULL) {
			wl_event_source_timer_update(w->source, EMOJI_GRAB_WAIT_MS);
			return;
		}
	}

	c = gowl_compositor_get_focused_client(self->compositor);
	if (c == NULL || (w->client_id != 0 && gowl_client_get_id(c) != w->client_id)) {
		do_copy(self, w->text, "focus moved before it could insert");
		g_ptr_array_remove(self->pending, w);
		return;
	}

	line = g_strdup_printf("gabbrev-insert %s", w->text);
	reply = gowl_compositor_run_command(self->compositor, line);
	if (reply == NULL || !g_str_has_prefix(reply, "OK")) {
		reason = g_strdup_printf("could not insert: %s",
		                         reply ? reply : "the gabbrev module is not loaded");
		do_copy(self, w->text, reason);
		g_ptr_array_remove(self->pending, w);
		return;
	}
	gowl_compositor_emit_module_event(self->compositor, "emoji", "inserted %s",
	                                  w->text);
	g_ptr_array_remove(self->pending, w);
}

/* The grab-wait timer: try again. */
static gint
retry_insert(gpointer data)
{
	insert_now(data);
	return 0;
}

/*
 * resolve:
 *
 * What @arg means: an emoji (any tone) or your entry's text, or a name
 * (`fire', `thumbs up', `:thumbs_up:').  Text the index does not know
 * is taken as it is when it is not plain ASCII -- a newer emoji than
 * the table, a symbol -- so the CLI can insert anything.  NULL when
 * @arg is an unknown plain-ASCII name.
 */
static gchar *
resolve(
	GowlModuleEmoji *self,
	const gchar     *arg
){
	g_autoptr(GowlEmoji) e = NULL;
	const gchar *p;

	e = gowl_emoji_index_lookup(self->index, arg);
	if (e != NULL)
		return g_strdup(gowl_emoji_get_text(e));
	for (p = arg; *p != '\0'; p++)
		if ((guchar)*p >= 0x80)
			return g_strdup(arg);
	return NULL;
}

/*
 * start:
 *
 * Common to insert and copy: resolve, decide, count the use, act.
 */
static gchar *
start(
	GowlModuleEmoji *self,
	const gchar     *arg,
	gboolean         copy_only
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *reason = NULL;
	GowlClient *c;
	const gchar *app_id;
	gboolean is_emacs;
	Action a;
	Pending *w;

	if (arg == NULL || *arg == '\0')
		return g_strdup_printf("ERROR usage: emoji-%s TEXT|NAME",
		                       copy_only ? "copy" : "insert");
	if (strpbrk(arg, "\n\r") != NULL)
		return g_strdup("ERROR an emoji is one line");
	text = resolve(self, arg);
	if (text == NULL)
		return g_strdup_printf("ERROR no emoji `%s'", arg);

	c = gowl_compositor_get_focused_client(self->compositor);
	app_id = c ? gowl_client_get_app_id(c) : NULL;
	/* Under cmacs the compositor runs inside Emacs, so Emacs's frames
	   are this process's own windows. */
	is_emacs = c != NULL && gowl_client_get_pid(c) == getpid();
	a = copy_only ? ACT_COPY : decide(self, app_id, is_emacs, &reason);
	gowl_emoji_index_note_used(self->index, text);

	if (a == ACT_EMACS) {
		gowl_compositor_emit_module_event(self->compositor, "emoji",
		                                  "insert-emacs %s", text);
		return g_strdup_printf("OK emacs %s", text);
	}
	if (a == ACT_COPY) {
		do_copy(self, text, copy_only ? NULL : reason);
		return g_strdup_printf("OK copy %s", text);
	}

	w = g_new0(Pending, 1);
	w->self = self;
	w->text = g_strdup(text);
	w->client_id = c ? gowl_client_get_id(c) : 0;
	g_ptr_array_add(self->pending, w);
	insert_now(w);
	return g_strdup_printf("OK insert %s", text);
}

/* ------------------------------------------------------------------ */
/* IPC                                                                */
/* ------------------------------------------------------------------ */

static void
add_emoji_json(
	JsonBuilder *b,
	GowlEmoji   *e
){
	const gchar * const *kw;
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "text");
	json_builder_add_string_value(b, gowl_emoji_get_text(e));
	json_builder_set_member_name(b, "base");
	json_builder_add_string_value(b, gowl_emoji_get_base_text(e));
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, gowl_emoji_get_name(e));
	json_builder_set_member_name(b, "group");
	json_builder_add_string_value(b, gowl_emoji_get_group(e));
	json_builder_set_member_name(b, "group_slug");
	json_builder_add_string_value(b, gowl_emoji_get_group_slug(e));
	json_builder_set_member_name(b, "subgroup");
	json_builder_add_string_value(b, gowl_emoji_get_subgroup(e));
	json_builder_set_member_name(b, "custom");
	json_builder_add_boolean_value(b, gowl_emoji_get_custom(e));
	json_builder_set_member_name(b, "favorite");
	json_builder_add_boolean_value(b, gowl_emoji_get_favorite(e));
	json_builder_set_member_name(b, "uses");
	json_builder_add_int_value(b, gowl_emoji_get_use_count(e));
	json_builder_set_member_name(b, "keywords");
	json_builder_begin_array(b);
	kw = gowl_emoji_get_keywords(e);
	for (i = 0; kw != NULL && kw[i] != NULL; i++)
		json_builder_add_string_value(b, kw[i]);
	json_builder_end_array(b);
	json_builder_end_object(b);
}

static gchar *
builder_text(JsonBuilder *b)
{
	g_autoptr(JsonGenerator) gen = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *text = NULL;

	root = json_builder_get_root(b);
	gen = json_generator_new();
	json_generator_set_root(gen, root);
	text = json_generator_to_data(gen, NULL);
	return g_strdup_printf("OK %s", text);
}

static gchar *
list_json(GPtrArray *list)
{
	g_autoptr(JsonBuilder) b = NULL;
	guint i;

	b = json_builder_new();
	json_builder_begin_array(b);
	for (i = 0; i < list->len; i++)
		add_emoji_json(b, g_ptr_array_index(list, i));
	json_builder_end_array(b);
	return builder_text(b);
}

static gchar *
cmd_search(
	GowlModuleEmoji *self,
	const gchar     *query
){
	g_autoptr(GPtrArray) hits = NULL;

	if (query == NULL || *query == '\0')
		hits = gowl_emoji_index_recent(self->index, 40);
	else
		hits = gowl_emoji_index_search(self->index, query, EMOJI_SEARCH_LIMIT);
	return list_json(hits);
}

static gchar *
cmd_recent(
	GowlModuleEmoji *self,
	const gchar     *arg
){
	g_autoptr(GPtrArray) list = NULL;
	guint n;

	n = (arg != NULL && *arg != '\0') ? (guint)g_ascii_strtoull(arg, NULL, 10) : 40;
	list = gowl_emoji_index_recent(self->index, n);
	return list_json(list);
}

static void
add_config(
	GowlModuleEmoji *self,
	JsonBuilder     *b
){
	guint i;

	json_builder_set_member_name(b, "skin_tone");
	json_builder_add_string_value(b, gowl_emoji_tone_to_string(self->tone));
	json_builder_set_member_name(b, "paste_mode");
	json_builder_add_string_value(b, self->paste_mode == PASTE_MODE_COPY
	                                 ? "copy" : "auto");
	json_builder_set_member_name(b, "copy_only_apps");
	json_builder_begin_array(b);
	for (i = 0; self->copy_only != NULL && self->copy_only[i] != NULL; i++)
		json_builder_add_string_value(b, self->copy_only[i]);
	json_builder_end_array(b);
	json_builder_set_member_name(b, "toast_on_copy");
	json_builder_add_boolean_value(b, self->toast_on_copy);
	json_builder_set_member_name(b, "emacs_insert");
	json_builder_add_boolean_value(b, self->emacs_insert);
	json_builder_set_member_name(b, "custom_file");
	json_builder_add_string_value(b, gowl_emoji_index_get_custom_file(self->index));
	json_builder_set_member_name(b, "stats_file");
	json_builder_add_string_value(b, gowl_emoji_index_get_stats_path(self->index));
}

static gchar *
cmd_status(GowlModuleEmoji *self)
{
	g_autoptr(JsonBuilder) b = NULL;
	g_autofree gchar *problem = NULL;
	g_auto(GStrv) groups = NULL;
	guint i;

	problem = gowl_emoji_index_dup_problem(self->index);
	groups = gowl_emoji_index_list_groups(self->index);
	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "unicode");
	json_builder_add_string_value(b, gowl_emoji_unicode_version());
	json_builder_set_member_name(b, "emoji");
	json_builder_add_int_value(b, gowl_emoji_index_count(self->index));
	json_builder_set_member_name(b, "custom");
	json_builder_add_int_value(b, gowl_emoji_index_count_custom(self->index));
	json_builder_set_member_name(b, "groups");
	json_builder_begin_array(b);
	for (i = 0; groups[i] != NULL; i++)
		json_builder_add_string_value(b, groups[i]);
	json_builder_end_array(b);
	json_builder_set_member_name(b, "problem");
	if (problem != NULL)
		json_builder_add_string_value(b, problem);
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "config");
	json_builder_begin_object(b);
	add_config(self, b);
	json_builder_end_object(b);
	json_builder_end_object(b);
	return builder_text(b);
}

static gchar *
cmd_config(GowlModuleEmoji *self)
{
	g_autoptr(JsonBuilder) b = NULL;

	b = json_builder_new();
	json_builder_begin_object(b);
	add_config(self, b);
	json_builder_end_object(b);
	return builder_text(b);
}

static gchar *
cmd_rule_test(
	GowlModuleEmoji *self,
	const gchar     *app_id
){
	g_autofree gchar *reason = NULL;

	if (app_id == NULL || *app_id == '\0')
		return g_strdup("ERROR usage: emoji-rule-test APP_ID");
	if (decide(self, app_id, FALSE, &reason) == ACT_INSERT)
		return g_strdup_printf("OK insert through gabbrev (no rule makes "
		                       "`%s' copy-only)", app_id);
	return g_strdup_printf("OK copy (%s)", reason);
}

/* emoji-favorite TEXT on|off: the text may hold spaces (a kaomoji). */
static gchar *
cmd_favorite(
	GowlModuleEmoji *self,
	const gchar     *args
){
	g_autofree gchar *arg = NULL;
	g_autofree gchar *text = NULL;
	const gchar *sp;
	gboolean on;

	sp = args ? strrchr(args, ' ') : NULL;
	if (sp == NULL)
		return g_strdup("ERROR usage: emoji-favorite TEXT on|off");
	on = g_strcmp0(sp + 1, "on") == 0;
	if (!on && g_strcmp0(sp + 1, "off") != 0)
		return g_strdup("ERROR usage: emoji-favorite TEXT on|off");
	arg = g_strndup(args, (gsize)(sp - args));
	text = resolve(self, arg);
	if (text == NULL)
		return g_strdup_printf("ERROR no emoji `%s'", arg);
	if (!gowl_emoji_index_set_favorite(self->index, text, on))
		return g_strdup_printf("ERROR `%s' cannot be stored", text);
	return g_strdup_printf("OK %s %s", on ? "on" : "off", text);
}

static gchar *
emo_handle_command(
	GowlIpcHandler *handler,
	const gchar    *command,
	const gchar    *args
){
	GowlModuleEmoji *self;
	const gchar *verb;
	const gchar *a;

	if (command == NULL || !g_str_has_prefix(command, EMOJI_PREFIX))
		return NULL;
	self = GOWL_MODULE_EMOJI(handler);
	verb = command + strlen(EMOJI_PREFIX);
	a = args != NULL ? args : "";

	if (self->index == NULL || !self->active)
		return g_strdup("ERROR the emoji module is not active");
	if (g_strcmp0(verb, "search") == 0)
		return cmd_search(self, a);
	if (g_strcmp0(verb, "recent") == 0)
		return cmd_recent(self, a);
	if (g_strcmp0(verb, "status") == 0)
		return cmd_status(self);
	if (g_strcmp0(verb, "config") == 0)
		return cmd_config(self);
	if (g_strcmp0(verb, "rule-test") == 0)
		return cmd_rule_test(self, a);
	if (g_strcmp0(verb, "favorite") == 0)
		return cmd_favorite(self, a);
	if (g_strcmp0(verb, "reload") == 0) {
		g_autoptr(GError) err = NULL;

		if (!gowl_emoji_index_reload(self->index, &err))
			return g_strdup_printf("ERROR %s", err->message);
		return g_strdup_printf("OK %u emoji, %u of your own",
		                       gowl_emoji_index_count(self->index),
		                       gowl_emoji_index_count_custom(self->index));
	}
	if (g_strcmp0(verb, "insert") == 0 || g_strcmp0(verb, "copy") == 0) {
		if (self->compositor == NULL)
			return g_strdup("ERROR the emoji module has not started");
		return start(self, a, g_strcmp0(verb, "copy") == 0);
	}
	return g_strdup_printf("ERROR unknown command %s; the emoji module knows "
	                       "emoji-insert, -copy, -search, -recent, -favorite, "
	                       "-reload, -status, -config and -rule-test", command);
}

static void
emo_ipc_init(GowlIpcHandlerInterface *iface)
{
	iface->handle_command = emo_handle_command;
}

/* ------------------------------------------------------------------ */
/* Settings                                                           */
/* ------------------------------------------------------------------ */

/*
 * setting:
 *
 * A setting by its YAML name (`copy_only_apps') or its dashed name
 * (`copy-only-apps'), which is how cmacs spells them.
 */
static const gchar *
setting(
	GHashTable  *settings,
	const gchar *name
){
	g_autofree gchar *dashed = NULL;
	const gchar *v;

	v = g_hash_table_lookup(settings, name);
	if (v != NULL)
		return v;
	dashed = g_strdelimit(g_strdup(name), "_", '-');
	return g_hash_table_lookup(settings, dashed);
}

/*
 * split_list:
 *
 * A list setting: YAML sequences arrive joined by newlines, a scalar
 * may use commas.  Empty items are dropped; "" is an empty list.
 */
static gchar **
split_list(const gchar *v)
{
	g_auto(GStrv) parts = NULL;
	GPtrArray *out;
	guint i;

	parts = g_strsplit_set(v, ",\n", -1);
	out = g_ptr_array_new();
	for (i = 0; parts[i] != NULL; i++) {
		g_strstrip(parts[i]);
		if (parts[i][0] != '\0')
			g_ptr_array_add(out, g_strdup(parts[i]));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

static gboolean
truthy(const gchar *v)
{
	return v != NULL && (g_ascii_strcasecmp(v, "true") == 0 ||
	                     g_ascii_strcasecmp(v, "yes") == 0 ||
	                     g_strcmp0(v, "1") == 0 || g_ascii_strcasecmp(v, "on") == 0);
}

/* Hand the settings the index keeps to it. */
static void
apply_to_index(GowlModuleEmoji *self)
{
	if (self->index == NULL)
		return;
	gowl_emoji_index_set_tone(self->index, self->tone);
	if (self->custom_file != NULL &&
	    g_strcmp0(self->custom_file,
	              gowl_emoji_index_get_custom_file(self->index)) != 0)
		gowl_emoji_index_set_custom_file(self->index, self->custom_file);
}

static void
emo_configure(
	GowlModule *module,
	gpointer    config
){
	GowlModuleEmoji *self;
	GHashTable *settings;
	const gchar *v;

	self = GOWL_MODULE_EMOJI(module);
	settings = config;
	if (settings == NULL)
		return;

	if ((v = setting(settings, "skin_tone")) != NULL &&
	    !gowl_emoji_tone_from_string(v, &self->tone))
		g_warning("emoji: skin_tone `%s' is not none, light, medium-light, "
		          "medium, medium-dark or dark", v);
	if ((v = setting(settings, "paste_mode")) != NULL) {
		if (g_ascii_strcasecmp(v, "copy") == 0)
			self->paste_mode = PASTE_MODE_COPY;
		else if (g_ascii_strcasecmp(v, "auto") == 0)
			self->paste_mode = PASTE_MODE_AUTO;
		else
			g_warning("emoji: paste_mode `%s' is not auto or copy", v);
	}
	if ((v = setting(settings, "copy_only_apps")) != NULL) {
		g_strfreev(self->copy_only);
		self->copy_only = split_list(v);
	}
	if ((v = setting(settings, "toast_on_copy")) != NULL)
		self->toast_on_copy = truthy(v);
	if ((v = setting(settings, "emacs_insert")) != NULL)
		self->emacs_insert = truthy(v);
	if ((v = setting(settings, "custom_file")) != NULL) {
		g_free(self->custom_file);
		self->custom_file = *v != '\0' ? g_strdup(v) : NULL;
	}
	apply_to_index(self);
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

static gboolean
emo_activate(GowlModule *module)
{
	GowlModuleEmoji *self;

	self = GOWL_MODULE_EMOJI(module);
	if (self->index == NULL)
		self->index = g_object_ref(gowl_emoji_index_get_default());
	apply_to_index(self);
	self->active = TRUE;
	return TRUE;
}

static void
emo_deactivate(GowlModule *module)
{
	GowlModuleEmoji *self;

	self = GOWL_MODULE_EMOJI(module);
	self->active = FALSE;
	/* Pending inserts hold event-loop timers: drop them now. */
	g_ptr_array_set_size(self->pending, 0);
}

static const gchar *
emo_get_name(GowlModule *module)
{
	return "emoji";
}

static const gchar *
emo_get_description(GowlModule *module)
{
	return "Emoji: insert one into the focused window, or copy it";
}

static const gchar *
emo_get_version(GowlModule *module)
{
	return "1.0.0";
}

static void
emo_on_startup(
	GowlStartupHandler *handler,
	gpointer            compositor
){
	GowlModuleEmoji *self;

	self = GOWL_MODULE_EMOJI(handler);
	if (self->compositor == NULL) {
		self->compositor = GOWL_COMPOSITOR(compositor);
		g_object_add_weak_pointer(G_OBJECT(compositor),
		                          (gpointer *)&self->compositor);
	}
}

static void
emo_startup_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = emo_on_startup;
}

static void
emo_on_shutdown(
	GowlShutdownHandler *handler,
	gpointer             compositor
){
	GowlModuleEmoji *self;

	self = GOWL_MODULE_EMOJI(handler);
	self->active = FALSE;
	g_ptr_array_set_size(self->pending, 0);
}

static void
emo_shutdown_init(GowlShutdownHandlerInterface *iface)
{
	iface->on_shutdown = emo_on_shutdown;
}

static void
gowl_module_emoji_finalize(GObject *object)
{
	GowlModuleEmoji *self;

	self = GOWL_MODULE_EMOJI(object);
	g_ptr_array_unref(self->pending);
	g_clear_object(&self->index);
	g_strfreev(self->copy_only);
	g_free(self->custom_file);
	if (self->compositor != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->compositor),
		                             (gpointer *)&self->compositor);
	G_OBJECT_CLASS(gowl_module_emoji_parent_class)->finalize(object);
}

static void
gowl_module_emoji_class_init(GowlModuleEmojiClass *klass)
{
	GObjectClass *object_class;
	GowlModuleClass *module_class;

	object_class = G_OBJECT_CLASS(klass);
	module_class = GOWL_MODULE_CLASS(klass);
	object_class->finalize = gowl_module_emoji_finalize;
	module_class->activate = emo_activate;
	module_class->deactivate = emo_deactivate;
	module_class->get_name = emo_get_name;
	module_class->get_description = emo_get_description;
	module_class->get_version = emo_get_version;
	module_class->configure = emo_configure;
}

static void
gowl_module_emoji_init(GowlModuleEmoji *self)
{
	self->pending = g_ptr_array_new_with_free_func(pending_free);
	self->paste_mode = PASTE_MODE_AUTO;
	self->toast_on_copy = TRUE;
	self->emacs_insert = TRUE;
}

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_EMOJI;
}
