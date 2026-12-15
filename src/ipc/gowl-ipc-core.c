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
 * The compositor's own IPC commands: what a script asks the socket.
 *
 * Every reply is one line.  Queries answer JSON on one line (a client
 * reads a line and parses it); everything else answers `OK ...' or
 * `ERROR ...'.  Anything not known here goes to the modules through
 * gowl_compositor_run_command(), which is how `expo', `screenshot-area'
 * and `scratchpad-toggle' reach their module, so the socket speaks the
 * same names a keybind's `ipc-command' action does.
 *
 * The events a subscriber receives are pushed from the compositor as
 * things happen: see docs/ipc.org for the list.
 */

#include "../core/gowl-core-private.h"
#include "../core/gowl-layout-registry.h"
#include "gowl-ipc.h"
#include "../config/gowl-keybind.h"
#include "../tray/gowl-tray.h"
#include "../core/gowl-pointer-confine.h"
#include <json-glib/json-glib.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <string.h>
#include <stdlib.h>

static gchar *
json_finish(JsonBuilder *b)
{
	JsonGenerator *gen = json_generator_new();
	JsonNode *root = json_builder_get_root(b);
	gchar *out;

	json_generator_set_root(gen, root);
	json_generator_set_pretty(gen, FALSE);
	out = json_generator_to_data(gen, NULL);
	json_node_unref(root);
	g_object_unref(gen);
	g_object_unref(b);
	return out;
}

/*
 * Adds a string a client or the system chose -- a title, an app id, a
 * mode name -- repaired to valid UTF-8 first.  json-glib writes what it
 * is given byte for byte, so a Latin-1 X11 title made the whole reply
 * invalid JSON.  Valid strings, nearly all, cost one scan.
 */
static void
add_text(JsonBuilder *b, const gchar *s)
{
	g_autofree gchar *valid = NULL;

	if (s == NULL)
		s = "";
	if (!g_utf8_validate(s, -1, NULL)) {
		valid = g_utf8_make_valid(s, -1);
		s = valid;
	}
	json_builder_add_string_value(b, s);
}

/*
 * gowl_compositor_ipc_refuse_locked:
 * @self: the compositor
 * @error: (out) (optional): set to %GOWL_IPC_ERROR_REFUSED when locked
 *
 * The one check every IPC path that acts on the screen makes while the
 * session is locked: focusing, viewing tags, running a keybind or an
 * action (which can spawn, close, move or type), keys, the pointer,
 * screenshots.  Both dialects ask this, so they cannot disagree about
 * what a locked session allows.  Queries stay answerable -- a bar still
 * draws over a lock screen's edges, and `locked' must be askable.
 *
 * Not in a header: every header under src/ipc is installed as public
 * API, and this is not.  gowl-ipc-methods.c declares it itself.
 *
 * Returns: %TRUE when the session is locked and the caller must refuse
 */
gboolean
gowl_compositor_ipc_refuse_locked(GowlCompositor *self, GError **error)
{
	if (!gowl_compositor_is_locked(self))
		return FALSE;
	g_set_error_literal(error, GOWL_IPC_ERROR, GOWL_IPC_ERROR_REFUSED,
	                    "the session is locked");
	return TRUE;
}

/*
 * gowl_compositor_ipc_mode_declared:
 * @self: the compositor
 * @mode: a key mode name
 *
 * Whether entering @mode leaves any key bound.  `default' always does;
 * any other mode exists only as the `mode:' of a keybind or a mode a
 * module declared (gowl_compositor_declare_key_modes()).  Entering one
 * no bind declares -- a typo, `mode resise' -- silently disabled every
 * default-mode bind, with no bind to leave it by: the keyboard reached
 * applications and nothing else until a script put it back.
 *
 * Shared with gowl-ipc-methods.c like gowl_compositor_ipc_refuse_locked().
 *
 * Returns: %TRUE when @mode is `default' (or empty), or some keybind
 *   or module declares it
 */
gboolean
gowl_compositor_ipc_mode_declared(GowlCompositor *self, const gchar *mode)
{
	/* Keybinds' modes and those a module declared (the hotkey
	 * module's `modes:'), which the docs promise can be entered from
	 * either side and which this used to refuse. */
	return gowl_compositor_key_mode_is_declared(self, mode);
}

/*
 * The text commands that act on the screen, refused while the session
 * is locked: they focus, switch tags, press keys or run actions behind
 * the lock screen.  `tray' only for its verbs that click (its `list' is
 * a query).  Module commands are refused unless they are queries: see
 * module_queries_while_locked below.
 */
static const gchar *const refused_while_locked[] = {
	"focus", "view", "dispatch", "action", NULL
};

/*
 * The module commands the socket still runs while the session is
 * locked: queries, and the bar's slots.  Every other module command is
 * refused, the same way the core's own actions are.
 *
 * Module commands used to be "the modules' own business", and none of
 * the modules asks whether the session is locked: `macro-run' replayed
 * keys and clicks into the windows behind the lock screen, the
 * screenshot commands captured what the lock is hiding, `expo' and the
 * switcher drew the desktop over it, `hotkey-send' typed.  A list of
 * what may run is the safe way round: a command a module adds later is
 * refused until someone decides it is harmless, instead of acting
 * until someone notices it should not.
 *
 * In-process callers (cmacs's gowl_compositor_run_command(), keybinds
 * marked `locked') do not come through here: a locked keybind is the
 * user at the keyboard, which is what the lock is for.
 */
static const gchar *const module_queries_while_locked[] = {
	/* lists, states, counts */
	"macro-list", "macro-info", "macro-status", "macro-dirs",
	"macro-triggers", "macro-log",
	"broadcast-list", "broadcast-status",
	"inputremap-list", "inputremap-status", "inputremap-devices",
	"inputremap-pads", "inputremap-log",
	"hotkey-help", "hotkey-status", "hotkey-list", "hotkey-problems",
	"hotkey-contexts", "hotkey-functions", "hotkey-timers",
	"gabbrev-status", "gabbrev-list", "gabbrev-builtin",
	"emoji-search", "emoji-recent", "emoji-status",
	"sticker-search", "sticker-status",
	"floatdesk-status",
	"clipboard-list", "clipboard-path",
	"hints-list", "menu-list", "menu-state", "menu-path",
	"switcher-list", "notify-count",
	"bar-plugins", "bar-widgets", "bar-quarantined", "bar-slot-list",
	/* The bar's slots are text a script keeps current (a clock, a
	 * build status); refusing them would only leave stale text on
	 * the bar until the unlock. */
	"bar-slot-set", "bar-slot-clear", "bar-slot-remove",
	NULL
};

static gboolean
module_command_allowed_while_locked(const gchar *word)
{
	guint i;

	for (i = 0; module_queries_while_locked[i] != NULL; i++)
		if (g_strcmp0(word, module_queries_while_locked[i]) == 0)
			return TRUE;
	return FALSE;
}

static gboolean
text_refused_while_locked(const gchar *word, const gchar *args)
{
	guint i;

	for (i = 0; refused_while_locked[i] != NULL; i++)
		if (g_strcmp0(word, refused_while_locked[i]) == 0)
			return TRUE;
	return g_strcmp0(word, "tray") == 0 && args != NULL && *args != '\0'
	       && !g_str_has_prefix(args, "list");
}

static void
add_client(JsonBuilder *b, GowlClient *c)
{
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "id");
	json_builder_add_int_value(b, c->id);
	json_builder_set_member_name(b, "app_id");
	add_text(b, c->app_id);
	json_builder_set_member_name(b, "title");
	add_text(b, c->title);
	json_builder_set_member_name(b, "pid");
	json_builder_add_int_value(b, gowl_client_get_pid(c));
	json_builder_set_member_name(b, "tags");
	json_builder_add_int_value(b, c->tags);
	json_builder_set_member_name(b, "monitor");
	json_builder_add_string_value(b,
		c->mon != NULL && c->mon->wlr_output != NULL
		? c->mon->wlr_output->name : "");
	json_builder_set_member_name(b, "floating");
	json_builder_add_boolean_value(b, c->isfloating);
	json_builder_set_member_name(b, "fullscreen");
	json_builder_add_boolean_value(b, c->isfullscreen);
	json_builder_set_member_name(b, "urgent");
	json_builder_add_boolean_value(b, c->isurgent);
	json_builder_set_member_name(b, "sticky");
	json_builder_add_boolean_value(b, c->issticky);
	json_builder_set_member_name(b, "above");
	json_builder_add_boolean_value(b, c->isabove);
	json_builder_set_member_name(b, "xwayland");
	json_builder_add_boolean_value(b, gowl_client_get_xwayland(c));
	json_builder_set_member_name(b, "x");
	json_builder_add_int_value(b, c->geom.x);
	json_builder_set_member_name(b, "y");
	json_builder_add_int_value(b, c->geom.y);
	json_builder_set_member_name(b, "width");
	json_builder_add_int_value(b, c->geom.width);
	json_builder_set_member_name(b, "height");
	json_builder_add_int_value(b, c->geom.height);
	json_builder_end_object(b);
}

static guint32
occupied_tags(GowlCompositor *self, GowlMonitor *m, guint32 *urgent)
{
	guint32 occ = 0;
	GList *l;

	*urgent = 0;
	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;

		if (c->mon != m || c->isembedded || c->isoverlay)
			continue;
		occ |= c->tags;
		if (c->isurgent)
			*urgent |= c->tags;
	}
	return occ;
}

static void
add_monitor(GowlCompositor *self, JsonBuilder *b, GowlMonitor *m)
{
	GowlLayoutEntry *layout = gowl_layout_get(self, m);
	guint32 urgent;
	guint32 occ = occupied_tags(self, m, &urgent);

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b,
		m->wlr_output != NULL ? m->wlr_output->name : "");
	/* From the display's EDID: bytes a monitor chose. */
	json_builder_set_member_name(b, "make");
	add_text(b, m->wlr_output != NULL ? m->wlr_output->make : NULL);
	json_builder_set_member_name(b, "model");
	add_text(b, m->wlr_output != NULL ? m->wlr_output->model : NULL);
	json_builder_set_member_name(b, "serial");
	add_text(b, m->wlr_output != NULL ? m->wlr_output->serial : NULL);
	json_builder_set_member_name(b, "focused");
	json_builder_add_boolean_value(b, m == self->selmon);
	json_builder_set_member_name(b, "enabled");
	json_builder_add_boolean_value(b,
		m->wlr_output != NULL && m->wlr_output->enabled);
	json_builder_set_member_name(b, "powered_off");
	json_builder_add_boolean_value(b, m->powered_off);
	json_builder_set_member_name(b, "hdr");
	json_builder_add_boolean_value(b, gowl_monitor_get_hdr(m));
	json_builder_set_member_name(b, "hdr_capable");
	json_builder_add_boolean_value(b, gowl_monitor_supports_hdr(m));
	/* Both, because a false `hdr_capable' has two quite different
	 * causes: the display not offering BT.2020 and PQ, which is a cable
	 * or a refresh rate, and this renderer not being able to convert
	 * colour for it, which is a build.  With only the first reported
	 * there is no way to tell them apart from outside. */
	json_builder_set_member_name(b, "hdr_display_capable");
	json_builder_add_boolean_value(b, gowl_monitor_hdr_display_capable(m));
	/* What the display says about its own brightness, from its EDID.
	 * Reported because it is what gowl declares as the mastering
	 * display when HDR goes on, and because "HDR looks dim" is
	 * usually this number disagreeing with the panel.  0 means the
	 * EDID stated none. */
	{
		const GowlEdidHdr *e = gowl_monitor_get_edid_hdr(m);

		json_builder_set_member_name(b, "hdr_max_luminance");
		json_builder_add_double_value(b,
			e != NULL ? e->max_luminance : 0.0);
		json_builder_set_member_name(b, "hdr_min_luminance");
		json_builder_add_double_value(b,
			e != NULL ? e->min_luminance : 0.0);
		json_builder_set_member_name(b, "hdr_max_frame_average");
		json_builder_add_double_value(b,
			e != NULL ? e->max_frame_average : 0.0);
	}
	/* Bits per channel HDR is actually being driven at.  10 is what it
	 * is for; 8 means every 10-bit format was refused and the picture
	 * will band.  0 when HDR is off. */
	json_builder_set_member_name(b, "hdr_bpc");
	json_builder_add_int_value(b, gowl_monitor_get_hdr(m)
		? (m->hdr_format != 0 ? 10 : 8) : 0);
	json_builder_set_member_name(b, "x");
	json_builder_add_int_value(b, m->m.x);
	json_builder_set_member_name(b, "y");
	json_builder_add_int_value(b, m->m.y);
	json_builder_set_member_name(b, "width");
	json_builder_add_int_value(b, m->m.width);
	json_builder_set_member_name(b, "height");
	json_builder_add_int_value(b, m->m.height);
	json_builder_set_member_name(b, "tags");
	json_builder_add_int_value(b, m->tagset[m->seltags]);
	json_builder_set_member_name(b, "occupied");
	json_builder_add_int_value(b, occ);
	json_builder_set_member_name(b, "urgent");
	json_builder_add_int_value(b, urgent);
	json_builder_set_member_name(b, "layout");
	json_builder_add_string_value(b,
		layout != NULL && layout->name != NULL ? layout->name : "");
	json_builder_set_member_name(b, "mfact");
	json_builder_add_double_value(b, m->mfact);
	json_builder_set_member_name(b, "nmaster");
	json_builder_add_int_value(b, m->nmaster);
	json_builder_end_object(b);
}

static GowlClient *
client_by_id(GowlCompositor *self, const gchar *arg)
{
	guint64 id;
	gchar *end = NULL;
	GList *l;

	if (arg == NULL || *arg == '\0')
		return NULL;
	/* All digits and within a window id's range: a (guint) cast made
	 * `close 4294967297' close window 1. */
	id = g_ascii_strtoull(arg, &end, 10);
	while (end != NULL && g_ascii_isspace(*end))
		end++;
	if (end == arg || *end != '\0' || !g_ascii_isdigit(*arg)
	    || id > G_MAXUINT)
		return NULL;
	for (l = self->clients; l != NULL; l = l->next)
		if (((GowlClient *)l->data)->id == id)
			return (GowlClient *)l->data;
	return NULL;
}

static GowlMonitor *
monitor_by_name(GowlCompositor *self, const gchar *arg)
{
	GList *l;

	if (arg == NULL || *arg == '\0')
		return self->selmon;
	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;

		if (m->wlr_output != NULL
		    && g_strcmp0(m->wlr_output->name, arg) == 0)
			return m;
	}
	return NULL;
}

/* Runs a keybind action by nick with an argument: `action tag-view 4'. */
static gchar *
run_action(GowlCompositor *self, const gchar *args)
{
	g_auto(GStrv) parts = NULL;
	GEnumClass *klass;
	GEnumValue *val;
	g_autofree gchar *norm = NULL;
	GowlKeybindEntry kb;
	gboolean ok;

	if (args == NULL || *args == '\0')
		return g_strdup("ERROR action needs a name");
	parts = g_strsplit(args, " ", 2);
	norm = g_strdup(parts[0]);
	g_strdelimit(norm, "_", '-');
	klass = (GEnumClass *)g_type_class_ref(GOWL_TYPE_ACTION);
	val = g_enum_get_value_by_nick(klass, norm);
	g_type_class_unref(klass);
	if (val == NULL)
		return g_strdup_printf("ERROR unknown action '%s'", parts[0]);

	memset(&kb, 0, sizeof kb);
	kb.action = val->value;
	kb.arg = (parts[1] != NULL && *parts[1] != '\0') ? parts[1] : NULL;
	/* The `mode' command's refusal, with its words: the action itself
	 * refuses too (it does nothing), but "did nothing" hides why. */
	if (kb.action == GOWL_ACTION_MODE
	    && !gowl_compositor_ipc_mode_declared(self, kb.arg)) {
		g_autofree gchar *reply = g_strdup_printf(
			"ERROR no keybind is in mode '%s'", kb.arg);

		return g_utf8_make_valid(reply, -1);
	}
	ok = gowl_compositor_run_keybind_entry(self, &kb);
	return g_strdup(ok ? "OK" : "ERROR action did nothing");
}

static const gchar *const help_text =
	"clients | focused | monitors | tags [OUTPUT] | layouts | layout [NAME] | "
	"mode [NAME] | keybinds | keyboard-layout [next|prev|N] | "
	"focus ID | close ID | view TAGMASK [OUTPUT] | "
	"dispatch KEY | action NAME [ARG] | power on|off|toggle | "
	"hdr [on|off|toggle] [OUTPUT] | "
	"backdrop [none|blur|glass|water|rain|snow|leaves|fizz|next|prev] | "
	"crt [on|off|toggle] | hdr-state [OUTPUT] | "
	"pointer-confine [on|off|toggle|state] | "
	"tray [list|activate|menu|secondary KEY] | "
	"tag-transition [NAME|next|prev|random|none|list] | "
	"lock | locked | "
	"reload | version | ping | subscribe | help";

/**
 * gowl_compositor_ipc_command:
 * @self: the compositor
 * @line: the command line, without newline
 *
 * The socket's commands.  Core queries and actions here; anything
 * else goes to the modules.
 *
 * Returns: (transfer full) (nullable): the reply line, %NULL for an
 *   unknown command
 */
static gchar *ipc_command_full(GowlCompositor *self, const gchar *line,
                               gboolean external);

gchar *
gowl_compositor_ipc_command(
	GowlCompositor *self,
	const gchar    *line
){
	return ipc_command_full(self, line, FALSE);
}

/**
 * gowl_compositor_ipc_command_external:
 * @self: the compositor
 * @line: the command line, without newline
 *
 * gowl_compositor_ipc_command() for a caller outside the compositor:
 * the socket (text commands and the wire protocol's gowl.command).
 * The one difference is the lock: while the session is locked, a module
 * command that is not a query is refused (see
 * module_queries_while_locked).  In-process callers -- a hotkey's ipc
 * action, the menu's rows, an embedder -- act for the person at the
 * keyboard, and the module refusal used to catch them too.
 *
 * Returns: (transfer full) (nullable): the reply line, %NULL for an
 *   unknown command
 */
gchar *
gowl_compositor_ipc_command_external(
	GowlCompositor *self,
	const gchar    *line
){
	return ipc_command_full(self, line, TRUE);
}

static gchar *
ipc_command_full(
	GowlCompositor *self,
	const gchar    *line,
	gboolean        external
){
	g_autofree gchar *word = NULL;
	const gchar *args = NULL;
	const gchar *space;
	JsonBuilder *b;
	GList *l;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(line != NULL, NULL);

	space = strchr(line, ' ');
	if (space != NULL) {
		word = g_strndup(line, (gsize)(space - line));
		args = space + 1;
		while (*args == ' ')
			args++;
	} else {
		word = g_strdup(line);
	}

	if (text_refused_while_locked(word, args)) {
		g_autoptr(GError) error = NULL;

		if (gowl_compositor_ipc_refuse_locked(self, &error))
			return g_strdup_printf("ERROR %s", error->message);
	}

	if (g_strcmp0(word, "help") == 0)
		return g_strdup(help_text);
	if (g_strcmp0(word, "ping") == 0)
		return g_strdup("pong");
	if (g_strcmp0(word, "version") == 0)
		return g_strdup("gowl " GOWL_VERSION);
	/* Asked with no argument this is the state; `lock' and `unlock' are
	 * the commands further down.  A bar, a test, or a script that wants
	 * to know whether the screen is covered reads this. */
	if (g_strcmp0(word, "locked") == 0)
		return g_strdup(gowl_compositor_is_locked(self)
		                ? "locked" : "unlocked");

	if (g_strcmp0(word, "clients") == 0) {
		b = json_builder_new();
		json_builder_begin_array(b);
		for (l = self->clients; l != NULL; l = l->next) {
			GowlClient *c = (GowlClient *)l->data;

			if (!c->isembedded)
				add_client(b, c);
		}
		json_builder_end_array(b);
		return json_finish(b);
	}
	if (g_strcmp0(word, "focused") == 0) {
		GowlClient *c = gowl_compositor_get_focused_client(self);

		if (c == NULL)
			return g_strdup("null");
		b = json_builder_new();
		add_client(b, c);
		return json_finish(b);
	}
	if (g_strcmp0(word, "monitors") == 0) {
		b = json_builder_new();
		json_builder_begin_array(b);
		for (l = self->monitors; l != NULL; l = l->next)
			add_monitor(self, b, (GowlMonitor *)l->data);
		json_builder_end_array(b);
		return json_finish(b);
	}
	if (g_strcmp0(word, "profile") == 0 || g_strcmp0(word, "profiles") == 0) {
		const gchar *active = gowl_compositor_get_output_profile(self);

		b = json_builder_new();
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "active");
		if (active != NULL)
			json_builder_add_string_value(b, active);
		else
			json_builder_add_null_value(b);
		json_builder_set_member_name(b, "profiles");
		json_builder_begin_array(b);
		for (l = self->config != NULL
		         ? gowl_config_get_output_profiles(self->config) : NULL;
		     l != NULL; l = l->next) {
			const GowlOutputProfile *p = (const GowlOutputProfile *)l->data;
			GHashTableIter iter;
			gpointer k;

			json_builder_begin_object(b);
			json_builder_set_member_name(b, "name");
			json_builder_add_string_value(b, p->name);
			json_builder_set_member_name(b, "outputs");
			json_builder_begin_array(b);
			g_hash_table_iter_init(&iter, p->outputs);
			while (g_hash_table_iter_next(&iter, &k, NULL))
				json_builder_add_string_value(b, (const gchar *)k);
			json_builder_end_array(b);
			json_builder_end_object(b);
		}
		json_builder_end_array(b);
		json_builder_end_object(b);
		return json_finish(b);
	}
	if (g_strcmp0(word, "tags") == 0) {
		GowlMonitor *m = monitor_by_name(self, args);
		guint32 urgent, occ;

		if (m == NULL)
			return g_strdup("ERROR no such output");
		occ = occupied_tags(self, m, &urgent);
		b = json_builder_new();
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "active");
		json_builder_add_int_value(b, m->tagset[m->seltags]);
		json_builder_set_member_name(b, "occupied");
		json_builder_add_int_value(b, occ);
		json_builder_set_member_name(b, "urgent");
		json_builder_add_int_value(b, urgent);
		json_builder_end_object(b);
		return json_finish(b);
	}
	if (g_strcmp0(word, "layouts") == 0) {
		GList *names = gowl_layout_list(self);

		b = json_builder_new();
		json_builder_begin_array(b);
		for (l = names; l != NULL; l = l->next)
			json_builder_add_string_value(b, (const gchar *)l->data);
		json_builder_end_array(b);
		g_list_free(names);
		return json_finish(b);
	}
	if (g_strcmp0(word, "layout") == 0) {
		GowlLayoutEntry *e;

		if (args != NULL && *args != '\0')
			return g_strdup(gowl_layout_set(self, NULL, args)
			                ? "OK" : "ERROR no such layout");
		e = gowl_layout_get(self, NULL);
		return g_strdup(e != NULL && e->name != NULL ? e->name : "");
	}
	if (g_strcmp0(word, "mode") == 0) {
		g_autofree gchar *reply = NULL;

		if (args != NULL && *args != '\0') {
			if (!gowl_compositor_ipc_mode_declared(self, args)) {
				reply = g_strdup_printf("ERROR no keybind is in "
				                        "mode '%s'", args);
				return g_utf8_make_valid(reply, -1);
			}
			gowl_compositor_set_key_mode(self, args);
		}
		return g_utf8_make_valid(gowl_compositor_get_key_mode(self), -1);
	}
	if (g_strcmp0(word, "keybinds") == 0) {
		GArray *kbs = self->config != NULL
		              ? gowl_config_get_keybinds(self->config) : NULL;
		GEnumClass *klass = (GEnumClass *)g_type_class_ref(GOWL_TYPE_ACTION);
		guint i;

		b = json_builder_new();
		json_builder_begin_array(b);
		for (i = 0; kbs != NULL && i < kbs->len; i++) {
			GowlKeybindEntry *kb = &g_array_index(kbs, GowlKeybindEntry, i);
			g_autofree gchar *key =
				gowl_keybind_to_string(kb->modifiers, kb->keysym);
			GEnumValue *v = g_enum_get_value(klass, kb->action);

			json_builder_begin_object(b);
			json_builder_set_member_name(b, "key");
			json_builder_add_string_value(b, key);
			json_builder_set_member_name(b, "action");
			json_builder_add_string_value(b, v != NULL ? v->value_nick : "");
			json_builder_set_member_name(b, "arg");
			add_text(b, kb->arg);
			json_builder_set_member_name(b, "desc");
			add_text(b, kb->desc);
			json_builder_set_member_name(b, "mode");
			add_text(b, kb->mode != NULL ? kb->mode : "default");
			json_builder_end_object(b);
		}
		json_builder_end_array(b);
		g_type_class_unref(klass);
		return json_finish(b);
	}
	if (g_strcmp0(word, "keyboard-layout") == 0) {
		const gchar *name;
		guint index = 0;

		if (args != NULL && *args != '\0')
			gowl_compositor_switch_keyboard_layout(self, args);
		name = gowl_compositor_get_keyboard_layout(self, &index);
		b = json_builder_new();
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "name");
		json_builder_add_string_value(b, name != NULL ? name : "");
		json_builder_set_member_name(b, "index");
		json_builder_add_int_value(b, index);
		json_builder_end_object(b);
		return json_finish(b);
	}
	if (g_strcmp0(word, "focus") == 0) {
		GowlClient *c = client_by_id(self, args);

		if (c == NULL)
			return g_strdup("ERROR no such client");
		gowl_compositor_activate_client(self, c);
		return g_strdup("OK");
	}
	if (g_strcmp0(word, "close") == 0) {
		GowlClient *c = client_by_id(self, args);

		if (c == NULL)
			return g_strdup("ERROR no such client");
		gowl_client_close(c);
		return g_strdup("OK");
	}
	if (g_strcmp0(word, "view") == 0) {
		g_auto(GStrv) parts = args != NULL ? g_strsplit(args, " ", 2) : NULL;
		GowlMonitor *m;
		guint32 mask;

		if (parts == NULL || parts[0] == NULL)
			return g_strdup("ERROR view needs a tag mask");
		mask = (guint32)strtoul(parts[0], NULL, 10);
		m = monitor_by_name(self, parts[1]);
		if (m == NULL)
			return g_strdup("ERROR no such output");
		if (mask == 0)
			return g_strdup("ERROR tag mask must not be 0");
		/* Only tags that exist: `view 1024' on nine tags used to show
		 * an empty tag no keybind leads back from. */
		mask &= gowl_compositor_get_tag_mask(self);
		if (mask == 0)
			return g_strdup("ERROR no such tag (see tag-count)");
		gowl_monitor_set_tags(m, mask);
		self->selmon = m;
		gowl_compositor_focus_client(self, focustop_public(self, m), TRUE);
		gowl_compositor_arrange(self, m);
		return g_strdup("OK");
	}
	if (g_strcmp0(word, "dispatch") == 0) {
		guint mods, sym;

		if (args == NULL || !gowl_keybind_parse(args, &mods, &sym))
			return g_strdup("ERROR dispatch needs a key such as Super+Return");
		return g_strdup(gowl_compositor_dispatch_keybind(self, mods, sym)
		                ? "OK" : "ERROR nothing bound");
	}
	if (g_strcmp0(word, "action") == 0)
		return run_action(self, args);
	if (g_strcmp0(word, "power") == 0) {
		gboolean on;

		if (args != NULL && g_ascii_strcasecmp(args, "on") == 0)
			on = TRUE;
		else if (args != NULL && g_ascii_strcasecmp(args, "off") == 0)
			on = FALSE;
		else
			on = gowl_compositor_any_output_powered_off(self);
		gowl_compositor_set_outputs_powered(self, on);
		return g_strdup(on ? "OK on" : "OK off");
	}
	if (g_strcmp0(word, "hdr") == 0) {
		/* `hdr [on|off|toggle] [OUTPUT]' -- the selected output when
		 * no name is given, which is what a keybind or a bar toggle
		 * means by it. */
		g_auto(GStrv) parts = args != NULL && *args != '\0'
			? g_strsplit(args, " ", 2) : NULL;
		const gchar *want = parts != NULL ? parts[0] : NULL;
		const gchar *out = parts != NULL && parts[1] != NULL
			? g_strstrip(parts[1]) : NULL;
		GowlMonitor *m;
		gboolean on;

		m = out != NULL ? monitor_by_name(self, out) : self->selmon;
		if (m == NULL)
			return g_strdup("ERROR no such output");
		if (want == NULL || g_ascii_strcasecmp(want, "toggle") == 0)
			on = !gowl_monitor_get_hdr(m);
		else if (g_ascii_strcasecmp(want, "on") == 0)
			on = TRUE;
		else if (g_ascii_strcasecmp(want, "off") == 0)
			on = FALSE;
		else
			return g_strdup("ERROR expected on, off or toggle");

		if (on && !gowl_monitor_supports_hdr(m))
			return g_strdup("ERROR the output cannot do HDR");
		if (!gowl_monitor_set_hdr(m, on))
			return g_strdup("ERROR the output refused the change");
		return g_strdup(gowl_monitor_get_hdr(m) ? "OK on" : "OK off");
	}
	if (g_strcmp0(word, "crt") == 0) {
		/*
		 * The tube, as a query as well as a switch.
		 *
		 * `toggle-crt' has been bindable since the module landed, but
		 * there was no way to ASK -- which a bar toggle, a menu row
		 * and a status script all need, and which is why a menu row
		 * could show the tube on while it was off.
		 */
		gboolean on;

		if (args == NULL || *args == '\0')
			return g_strdup(gowl_compositor_get_crt(self) ? "OK on"
			                                              : "OK off");
		if (g_ascii_strcasecmp(args, "toggle") == 0)
			on = !gowl_compositor_get_crt(self);
		else if (g_ascii_strcasecmp(args, "on") == 0)
			on = TRUE;
		else if (g_ascii_strcasecmp(args, "off") == 0)
			on = FALSE;
		else
			return g_strdup("ERROR expected on, off or toggle");
		gowl_compositor_set_crt(self, on);
		return g_strdup(gowl_compositor_get_crt(self) ? "OK on" : "OK off");
	}
	if (g_strcmp0(word, "pointer-confine") == 0) {
		/*
		 * The compositor's pointer confinement: query and switch.
		 *
		 *   pointer-confine            JSON: active, the window, why,
		 *                              focus pin, the box, and any
		 *                              client constraint overriding it
		 *   pointer-confine state      bare `on' or `off' -- what the
		 *                              bar's toggle widget reads, which
		 *                              takes "OK off" as on
		 *   pointer-confine on|off|toggle
		 *                              the action, replying the state
		 *
		 * Switching goes through the action, so a release from here is
		 * exactly a release from the key: a ruled window is not taken
		 * straight back by its rule.
		 */
		GowlClient *cc;

		if (args != NULL && g_ascii_strcasecmp(args, "state") == 0)
			return g_strdup(gowl_compositor_pointer_confine_is_active(self)
			                ? "on" : "off");
		if (args != NULL && *args != '\0') {
			GowlKeybindEntry kb;
			g_autofree gchar *arg = NULL;

			if (g_ascii_strcasecmp(args, "on") != 0
			    && g_ascii_strcasecmp(args, "off") != 0
			    && g_ascii_strcasecmp(args, "toggle") != 0)
				return g_strdup("ERROR expected on, off, toggle "
				                "or state");
			/* The entry's arg is not const; "toggle" is no arg. */
			if (g_ascii_strcasecmp(args, "toggle") != 0)
				arg = g_strdup(args);
			memset(&kb, 0, sizeof kb);
			kb.action = GOWL_ACTION_TOGGLE_POINTER_CONFINE;
			kb.arg = arg;
			gowl_compositor_run_keybind_entry(self, &kb);
			if (g_ascii_strcasecmp(args, "on") == 0
			    && !gowl_compositor_pointer_confine_is_active(self))
				return g_strdup("ERROR no focused window to "
				                "confine to");
			return g_strdup(gowl_compositor_pointer_confine_is_active(self)
			                ? "OK on" : "OK off");
		}

		{
			JsonBuilder *b = json_builder_new();
			struct wlr_pointer_constraint_v1 *pc;
			gint bx, by, bw, bh;

			cc = gowl_compositor_get_pointer_confine_client(self);
			pc = gowl_compositor_get_active_pointer_constraint(self);
			json_builder_begin_object(b);
			json_builder_set_member_name(b, "active");
			json_builder_add_boolean_value(b, cc != NULL);
			json_builder_set_member_name(b, "client");
			if (cc != NULL)
				json_builder_add_int_value(b, cc->id);
			else
				json_builder_add_null_value(b);
			json_builder_set_member_name(b, "app_id");
			add_text(b, cc != NULL ? cc->app_id : NULL);
			json_builder_set_member_name(b, "title");
			add_text(b, cc != NULL ? cc->title : NULL);
			json_builder_set_member_name(b, "by_rule");
			json_builder_add_boolean_value(b,
				cc != NULL && self->confine_by_rule);
			json_builder_set_member_name(b, "focus_pin");
			json_builder_add_boolean_value(b,
				gowl_compositor_pointer_confine_pins_focus(self));
			json_builder_set_member_name(b, "escape");
			json_builder_add_string_value(b, self->config != NULL
				? gowl_config_get_pointer_confine_escape(self->config)
				: GOWL_POINTER_CONFINE_DEFAULT_ESCAPE);
			/* A client's own constraint is in charge while it holds
			 * one; say so, or a cursor that will not move looks like
			 * this feature misbehaving. */
			json_builder_set_member_name(b, "client_constraint");
			if (pc == NULL)
				json_builder_add_null_value(b);
			else
				json_builder_add_string_value(b,
					pc->type == WLR_POINTER_CONSTRAINT_V1_LOCKED
					? "locked" : "confined");
			json_builder_set_member_name(b, "box");
			if (gowl_compositor_get_pointer_confine_box(self, &bx, &by,
			                                            &bw, &bh)) {
				json_builder_begin_object(b);
				json_builder_set_member_name(b, "x");
				json_builder_add_int_value(b, bx);
				json_builder_set_member_name(b, "y");
				json_builder_add_int_value(b, by);
				json_builder_set_member_name(b, "width");
				json_builder_add_int_value(b, bw);
				json_builder_set_member_name(b, "height");
				json_builder_add_int_value(b, bh);
				json_builder_end_object(b);
			} else {
				json_builder_add_null_value(b);
			}
			json_builder_end_object(b);
			return json_finish(b);
		}
	}
	if (g_strcmp0(word, "tray") == 0) {
		/*
		 * The system tray from a script.  cmacs has had the register
		 * through its own bindings since it landed; the socket had
		 * nothing, so `gowl tray' could not tell you what was in it
		 * and nothing outside cmacs could click one.
		 */
		g_auto(GStrv) parts = args != NULL && *args != '\0'
			? g_strsplit(args, " ", 2) : NULL;
		const gchar *verb = parts != NULL ? parts[0] : "list";
		const gchar *key = parts != NULL && parts[1] != NULL
			? g_strstrip(parts[1]) : NULL;
		GowlTray *tray = gowl_tray_get_default();
		g_autoptr(GPtrArray) items = NULL;
		guint i;

		if (verb == NULL || *verb == '\0')
			verb = "list";

		if (g_strcmp0(verb, "list") == 0) {
			items = gowl_tray_dup_items(tray);
			b = json_builder_new();
			json_builder_begin_array(b);
			for (i = 0; items != NULL && i < items->len; i++) {
				GowlTrayItem *it = g_ptr_array_index(items, i);

				json_builder_begin_object(b);
				/* All four come from the item's own
				 * D-Bus properties. */
				json_builder_set_member_name(b, "key");
				add_text(b, it->key);
				json_builder_set_member_name(b, "id");
				add_text(b, it->id);
				json_builder_set_member_name(b, "title");
				add_text(b, it->title);
				json_builder_set_member_name(b, "status");
				add_text(b, it->status);
				json_builder_end_object(b);
			}
			json_builder_end_array(b);
			return json_finish(b);
		}
		if (key == NULL || *key == '\0')
			return g_strdup("ERROR tray activate|menu|secondary needs a key");
		if (g_strcmp0(verb, "activate") == 0)
			gowl_tray_activate(tray, key, 0, 0);
		else if (g_strcmp0(verb, "menu") == 0)
			gowl_tray_context_menu(tray, key, 0, 0);
		else if (g_strcmp0(verb, "secondary") == 0)
			gowl_tray_secondary_activate(tray, key, 0, 0);
		else
			return g_strdup("ERROR expected list, activate, menu or secondary");
		return g_strdup("OK");
	}
	if (g_strcmp0(word, "hdr-state") == 0) {
		/*
		 * HDR, asked rather than changed.
		 *
		 * `hdr' with no argument TOGGLES, which is right for a key and
		 * wrong for anything that wants to know -- a bar indicator, a
		 * status line, a menu row's tick.  Those had no way to ask
		 * without changing the thing they were asking about.
		 */
		GowlMonitor *m = args != NULL && *args != '\0'
			? monitor_by_name(self, args) : self->selmon;

		if (m == NULL)
			return g_strdup("ERROR no such output");
		return g_strdup(gowl_monitor_get_hdr(m) ? "OK on" : "OK off");
	}
	if (g_strcmp0(word, "backdrop") == 0) {
		/*
		 * What shows through a translucent window.  No argument reports
		 * it; "next" or "prev" cycles; a style name sets it.  The same
		 * call Super+Shift+" makes, so a script and the key cannot
		 * disagree about what is on.
		 */
		const gchar      *want = args != NULL && *args != '\0' ? args : NULL;
		GowlBackdropStyle style;

		if (want == NULL) {
			return g_strdup_printf("OK %s",
				gowl_config_backdrop_style_name(
					gowl_compositor_get_backdrop_style(self)));
		}
		if (g_ascii_strcasecmp(want, "next") == 0)
			gowl_compositor_cycle_backdrop_style(self, 1);
		else if (g_ascii_strcasecmp(want, "prev") == 0)
			gowl_compositor_cycle_backdrop_style(self, -1);
		else if (gowl_config_backdrop_style_from_name(want, &style))
			gowl_compositor_set_backdrop_style(self, style);
		else
			return g_strdup("ERROR expected none, blur, glass, water, "
			                "rain, snow, leaves, fizz, next or prev");
		return g_strdup_printf("OK %s",
			gowl_config_backdrop_style_name(
				gowl_compositor_get_backdrop_style(self)));
	}
	if (g_strcmp0(word, "tag-transition") == 0) {
		/*
		 * What a tag switch looks like.  No argument reports the
		 * selection; `list' the loaded transitions as JSON; a name,
		 * "random", "none", "next" or "prev" selects, which is what
		 * Super+: does.
		 */
		if (args == NULL || *args == '\0')
			return g_strdup_printf("OK %s",
				gowl_compositor_get_tag_transition(self));
		if (g_strcmp0(args, "list") == 0) {
			g_auto(GStrv) names = gowl_compositor_list_tag_transitions(self);
			guint i;

			b = json_builder_new();
			json_builder_begin_array(b);
			for (i = 0; names != NULL && names[i] != NULL; i++)
				json_builder_add_string_value(b, names[i]);
			json_builder_add_string_value(b, "random");
			json_builder_end_array(b);
			return json_finish(b);
		}
		if (!gowl_compositor_set_tag_transition(self, args))
			return g_strdup_printf("ERROR no transition '%s' is loaded",
			                       args);
		return g_strdup_printf("OK %s",
			gowl_compositor_get_tag_transition(self));
	}
	if (g_strcmp0(word, "lock") == 0) {
		/* The same call the keybind makes, so `gowl-msg lock' and
		 * Super+Shift+l are the same lock -- and a script can reach it
		 * without knowing whether the lock is a separate program or
		 * the built-in module. */
		gowl_compositor_lock_session(self);
		return g_strdup("OK");
	}
	if (g_strcmp0(word, "unlock") == 0) {
		/* There is no unlock from the socket.  It used to open the
		 * session with no password -- and any process of the user's
		 * can reach the socket, including one left running by
		 * whoever walked away from the machine and anything started
		 * since, which is exactly who a lock screen is locked
		 * against.  The session opens through the lock program
		 * (PAM) or `loginctl unlock-session' (polkit).  Nothing in
		 * gowl or cmacs used this (cmacs's `gowl-unlock' calls the
		 * compositor directly). */
		return g_strdup("ERROR the socket cannot unlock the session; "
		                "unlock through the lock screen, or "
		                "`loginctl unlock-session'");
	}
	if (g_strcmp0(word, "reload") == 0
	    || g_strcmp0(word, "reload_config") == 0
	    || g_strcmp0(word, "reload-config") == 0) {
		GowlKeybindEntry kb;

		memset(&kb, 0, sizeof kb);
		kb.action = GOWL_ACTION_RELOAD_CONFIG;
		gowl_compositor_run_keybind_entry(self, &kb);
		return g_strdup(self->config != NULL
		                && gowl_config_get_problem_count(self->config) > 0
		                ? "OK with problems" : "OK");
	}

	/* A module's command, or nothing -- and while locked, only one that
	 * answers a question.  See module_command_allowed_while_locked(). */
	if (external && !module_command_allowed_while_locked(word)) {
		g_autoptr(GError) error = NULL;

		if (gowl_compositor_ipc_refuse_locked(self, &error))
			return g_strdup_printf("ERROR %s", error->message);
	}
	return gowl_compositor_run_command(self, line);
}
