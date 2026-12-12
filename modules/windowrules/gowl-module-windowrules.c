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

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-windowrules"

#include <glib-object.h>
#include <gmodule.h>
#include <string.h>
#include <stdlib.h>

#include "module/gowl-module.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-keybind-handler.h"
#include "config/gowl-config.h"
#include "config/gowl-keybind.h"
#include "core/gowl-compositor.h"
#include "core/gowl-client.h"
#include "core/gowl-monitor.h"
#include "core/gowl-core-private.h"

/**
 * GowlModuleWindowrules:
 *
 * Applies #GowlRuleEntry entries from the gowl config to newly
 * mapped clients, and provides keybinds for managing floating
 * windows at runtime.
 *
 * The module connects to the compositor's %client-pre-map signal
 * (emitted before the new client is assigned a monitor) and
 * walks @gowl_config_get_rules(), applying the first matching
 * rule.  A matched rule may set the client's floating state,
 * target tag bitmask, target monitor, and explicit geometry.
 *
 * After map, the module also connects each client's "set-title"
 * signal so that apps which update their title post-map (for
 * example Zoom showing a "Join Meeting" window) still get their
 * title-based rule applied.
 *
 * Keybinds are read from the `windowrules:` module config
 * section in config.yaml.  Defaults (if the section is absent)
 * are:
 *
 *   toggle-float:       (none -- see below)
 *   center-float:       Super+c
 *   move-float-left:    Super+Shift+Left
 *   move-float-right:   Super+Shift+Right
 *   move-float-up:      Super+Shift+Up
 *   move-float-down:    Super+Shift+Down
 *   grow-float-w:       Super+Ctrl+Right
 *   shrink-float-w:     Super+Ctrl+Left
 *   grow-float-h:       Super+Ctrl+Down
 *   shrink-float-h:     Super+Ctrl+Up
 */

#define GOWL_TYPE_MODULE_WINDOWRULES (gowl_module_windowrules_get_type())
G_DECLARE_FINAL_TYPE(GowlModuleWindowrules, gowl_module_windowrules,
                     GOWL, MODULE_WINDOWRULES, GowlModule)

/**
 * WRActionKind:
 *
 * Enumerates the float-management actions the module can bind
 * to keys.  Used as the index into the @binds array.
 */
typedef enum {
	WR_TOGGLE_FLOAT = 0,
	WR_CENTER_FLOAT,
	WR_MOVE_LEFT,
	WR_MOVE_RIGHT,
	WR_MOVE_UP,
	WR_MOVE_DOWN,
	WR_GROW_W,
	WR_SHRINK_W,
	WR_GROW_H,
	WR_SHRINK_H,
	WR_ACTION_COUNT
} WRActionKind;

/**
 * WRBind:
 * @active: %TRUE if the bind has been configured
 * @modifiers: modifier bitmask
 * @keysym: XKB keysym
 *
 * Parsed keybind entry for one action.
 */
typedef struct {
	gboolean active;
	guint    modifiers;
	guint    keysym;
} WRBind;

struct _GowlModuleWindowrules {
	GowlModule       parent_instance;

	/* A weak pointer: GObject clears it when the compositor goes,
	 * which is how wr_detach() knows there is nothing left to
	 * disconnect. */
	GowlCompositor  *compositor;
	gulong           pre_map_handler_id;
	WRBind           binds[WR_ACTION_COUNT];

	/* Step pixels for move/resize — configurable via YAML, default
	 * 32 pixels per key press. */
	gint             step_px;
};

static void wr_startup_init(GowlStartupHandlerInterface *iface);
static void wr_keybind_init(GowlKeybindHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleWindowrules, gowl_module_windowrules,
	GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER,
		wr_startup_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_KEYBIND_HANDLER,
		wr_keybind_init))

/*
 * WrClientState:
 * @title_handler: the client's "set-title" handler; connected once per
 *   window, however many times it maps (a window hidden to a tray and
 *   shown again maps every time, and used to gain a handler each time)
 * @module: the module instance @title_handler was connected for.  The
 *   state lives on the CLIENT and outlives a module reload; the handler
 *   is connected against the MODULE and does not -- GLib disconnects it
 *   when the old instance goes, leaving a stale id here.  The new
 *   instance checks both (wr_attach_client()) and connects again,
 *   where a bare "id != 0" test used to make every existing window
 *   lose its title rules for good after one reload.
 * The signature of the rule that last matched (wr_rule_signature(),
 *   %NULL for none) is kept beside it, under #WR_MATCHED_KEY with
 *   g_free() as its destructor, so nothing on the client ever calls
 *   back into this module to be freed.  Not an index: a config
 *   reload that inserts or reorders rules made the edge detection
 *   compare unrelated rules, and not a pointer: the reloaded entries
 *   may land at the addresses of the freed ones.
 * @flags_set: the rule flags that rule turned on, and so takes away
 *   again when it stops matching
 *
 * Per-window bookkeeping, kept on the client as object data.  Rules are
 * edge-triggered after the map: a title change does something only when
 * it changes WHICH rule matches, so the user's own changes (tiling a
 * window a rule floated, leaving a fullscreen a rule set) stand until
 * then.
 */
typedef struct {
	gulong    title_handler;
	gpointer  module;
	guint     flags_set;
} WrClientState;

#define WR_STATE_KEY   "gowl-windowrules-state"
#define WR_MATCHED_KEY "gowl-windowrules-matched"

/* Forward declarations */
static gint wr_find_rule(GowlModuleWindowrules *self,
                         GowlClient            *c,
                         gboolean               initial);
static guint wr_apply_rule(GowlModuleWindowrules *self,
                           GowlClient            *c,
                           GowlRuleEntry         *rule,
                           gboolean               initial);
static void wr_on_client_pre_map(GowlCompositor *compositor,
                                  GowlClient     *c,
                                  gpointer        user_data);
static void wr_on_client_set_title(GowlClient  *c,
                                    const gchar *title,
                                    gpointer     user_data);
static void wr_attach_client(GowlModuleWindowrules *self,
                             GowlClient            *c);

/* --- Helpers --- */

/**
 * wr_rule_entry_matches:
 * @rule: a rule entry from the config
 * @app_id: (nullable): the client's app_id
 * @title: (nullable): the client's title
 *
 * Tests a config #GowlRuleEntry against client identity strings.
 * The entry stores its pattern strings plus a @regex_mode flag;
 * we compile the regex on the fly per-match (rules are iterated
 * infrequently, so we prioritise correctness over caching here).
 * Glob mode uses g_pattern_match_simple().
 *
 * Returns: %TRUE if the client matches
 */
static gboolean
wr_rule_entry_matches(
	GowlRuleEntry *rule,
	const gchar   *app_id,
	const gchar   *title
){
	gboolean app_id_ok;
	gboolean title_ok;

	app_id_ok = TRUE;
	title_ok = TRUE;

	/* `initial-title' is matched exactly as `title' is; the caller
	 * decides whether this is the moment it may be looked at. */
	if (rule->initial_title != NULL) {
		gboolean ok;

		if (title == NULL)
			return FALSE;
		if (rule->regex_mode) {
			GRegex *rx = g_regex_new(rule->initial_title,
			                          G_REGEX_OPTIMIZE, 0, NULL);
			ok = (rx != NULL && g_regex_match(rx, title, 0, NULL));
			if (rx != NULL)
				g_regex_unref(rx);
		} else {
			ok = g_pattern_match_simple(rule->initial_title, title);
		}
		if (!ok)
			return FALSE;
	}

	if (rule->app_id != NULL) {
		if (app_id == NULL)
			return FALSE;
		if (rule->regex_mode) {
			GRegex *rx = g_regex_new(rule->app_id,
			                          G_REGEX_OPTIMIZE, 0, NULL);
			app_id_ok = (rx != NULL &&
			             g_regex_match(rx, app_id, 0, NULL));
			if (rx != NULL)
				g_regex_unref(rx);
		} else {
			app_id_ok = g_pattern_match_simple(rule->app_id, app_id);
		}
	}

	if (!app_id_ok)
		return FALSE;

	if (rule->title != NULL) {
		if (title == NULL)
			return FALSE;
		if (rule->regex_mode) {
			GRegex *rx = g_regex_new(rule->title,
			                          G_REGEX_OPTIMIZE, 0, NULL);
			title_ok = (rx != NULL &&
			            g_regex_match(rx, title, 0, NULL));
			if (rx != NULL)
				g_regex_unref(rx);
		} else {
			title_ok = g_pattern_match_simple(rule->title, title);
		}
	}

	return title_ok;
}

/**
 * wr_parse_bind:
 * @self: the module
 * @action: which action slot to populate
 * @str: the keybind string, e.g. "Super+space"
 *
 * Parses @str into modifier/keysym and stores into the
 * @binds[@action] slot.  Logs a warning on parse failure.
 */
static void
wr_parse_bind(
	GowlModuleWindowrules *self,
	WRActionKind           action,
	const gchar           *str
){
	guint mods;
	guint sym;

	if (str == NULL || str[0] == '\0')
		return;

	if (!gowl_keybind_parse(str, &mods, &sym)) {
		g_warning("windowrules: could not parse keybind '%s'", str);
		return;
	}

	self->binds[action].active    = TRUE;
	self->binds[action].modifiers = mods;
	self->binds[action].keysym    = sym;
	g_debug("windowrules: bound %s -> action %d", str, (gint)action);
}

/**
 * wr_apply_defaults:
 * @self: the module
 *
 * Populates any unset binds with the documented defaults.
 */
static void
wr_apply_defaults(GowlModuleWindowrules *self)
{
	static const gchar *defaults[WR_ACTION_COUNT] = {
		/*
		 * NO DEFAULT KEY, where this used to claim Super+space.
		 *
		 * The compositor has its own `toggle_float' action bound to
		 * Super+Shift+f, and two keys for one operation is not the
		 * problem -- the problem is that they were not the same
		 * operation.  A config keybind is consulted before any module
		 * sees the key, so while the shipped config also bound
		 * Super+space this one never ran; the moment that bind went
		 * away it would have started running instead, and quietly done
		 * LESS (see wr_dispatch_action).
		 *
		 * Still configurable: `windowrules: { toggle-float: ... }'
		 * binds it to whatever you like.
		 */
		"",                    /* WR_TOGGLE_FLOAT */
		"Super+c",             /* WR_CENTER_FLOAT */
		"Super+Shift+Left",    /* WR_MOVE_LEFT */
		"Super+Shift+Right",   /* WR_MOVE_RIGHT */
		"Super+Shift+Up",      /* WR_MOVE_UP */
		"Super+Shift+Down",    /* WR_MOVE_DOWN */
		"Super+Ctrl+Right",    /* WR_GROW_W */
		"Super+Ctrl+Left",     /* WR_SHRINK_W */
		"Super+Ctrl+Down",     /* WR_GROW_H */
		"Super+Ctrl+Up"        /* WR_SHRINK_H */
	};
	gint i;

	for (i = 0; i < WR_ACTION_COUNT; i++) {
		if (!self->binds[i].active)
			wr_parse_bind(self, (WRActionKind)i, defaults[i]);
	}
}

/* --- Attaching to the compositor --- */

/**
 * wr_detach:
 * @self: the module
 *
 * Takes the module off the compositor it was started with: the
 * #GowlCompositor::client-pre-map handler, then the weak pointer.  Safe
 * at any point and any number of times.
 *
 * The module manager is released after the compositor -- the
 * compositor only borrows it -- and deactivates every module that is
 * still active, so this routinely runs with the compositor already
 * finalized.  By then GObject has cleared @self->compositor through the
 * weak pointer and destroyed the handler along with the instance it was
 * connected to: there is nothing left to disconnect, and nothing that
 * may be touched.  With a borrowed pointer here, every teardown ended
 * by disconnecting a handler from freed memory.
 */
static void
wr_detach(GowlModuleWindowrules *self)
{
	if (self->compositor != NULL) {
		if (self->pre_map_handler_id != 0)
			g_signal_handler_disconnect(self->compositor,
			                            self->pre_map_handler_id);
		g_object_remove_weak_pointer(G_OBJECT(self->compositor),
		                             (gpointer *)&self->compositor);
		self->compositor = NULL;
	}
	self->pre_map_handler_id = 0;
}

/* --- GowlModule virtual methods --- */

static gboolean
wr_activate(GowlModule *mod)
{
	(void)mod;
	return TRUE;
}

static void
wr_deactivate(GowlModule *mod)
{
	wr_detach(GOWL_MODULE_WINDOWRULES(mod));
}

static const gchar *
wr_get_name(GowlModule *mod)
{
	(void)mod;
	return "windowrules";
}

static const gchar *
wr_get_description(GowlModule *mod)
{
	(void)mod;
	return "Apply float/tag/monitor rules and float-management keybinds";
}

static const gchar *
wr_get_version(GowlModule *mod)
{
	(void)mod;
	return "0.1.0";
}

/**
 * wr_configure:
 * @mod: the module
 * @config: (nullable): per-module GHashTable settings
 *
 * Reads keybind entries and step-pixel count from the YAML
 * module config.  Unset fields fall back to defaults applied in
 * wr_on_startup().
 */
static void
wr_configure(GowlModule *mod, gpointer config)
{
	GowlModuleWindowrules *self;
	GHashTable *settings;
	const gchar *val;

	self = GOWL_MODULE_WINDOWRULES(mod);
	if (config == NULL)
		return;

	settings = (GHashTable *)config;

	val = (const gchar *)g_hash_table_lookup(settings, "toggle-float");
	wr_parse_bind(self, WR_TOGGLE_FLOAT, val);
	val = (const gchar *)g_hash_table_lookup(settings, "center-float");
	wr_parse_bind(self, WR_CENTER_FLOAT, val);
	val = (const gchar *)g_hash_table_lookup(settings, "move-float-left");
	wr_parse_bind(self, WR_MOVE_LEFT, val);
	val = (const gchar *)g_hash_table_lookup(settings, "move-float-right");
	wr_parse_bind(self, WR_MOVE_RIGHT, val);
	val = (const gchar *)g_hash_table_lookup(settings, "move-float-up");
	wr_parse_bind(self, WR_MOVE_UP, val);
	val = (const gchar *)g_hash_table_lookup(settings, "move-float-down");
	wr_parse_bind(self, WR_MOVE_DOWN, val);
	val = (const gchar *)g_hash_table_lookup(settings, "grow-float-w");
	wr_parse_bind(self, WR_GROW_W, val);
	val = (const gchar *)g_hash_table_lookup(settings, "shrink-float-w");
	wr_parse_bind(self, WR_SHRINK_W, val);
	val = (const gchar *)g_hash_table_lookup(settings, "grow-float-h");
	wr_parse_bind(self, WR_GROW_H, val);
	val = (const gchar *)g_hash_table_lookup(settings, "shrink-float-h");
	wr_parse_bind(self, WR_SHRINK_H, val);

	val = (const gchar *)g_hash_table_lookup(settings, "step-px");
	if (val != NULL) {
		gint v = atoi(val);
		if (v > 0)
			self->step_px = v;
	}
}

/* --- Rule application --- */

/* The config's rule array, or %NULL when there is nothing to match. */
static GPtrArray *
wr_rules(GowlModuleWindowrules *self)
{
	GowlConfig *cfg;
	GPtrArray  *rules;

	if (self->compositor == NULL)
		return NULL;
	cfg = gowl_compositor_get_config(self->compositor);
	if (cfg == NULL)
		return NULL;
	rules = gowl_config_get_rules(cfg);
	return (rules != NULL && rules->len > 0) ? rules : NULL;
}

/**
 * wr_find_rule:
 * @self: the module
 * @c: the client to evaluate
 * @initial: whether the window is mapping (initial-title rules count)
 *
 * Returns: the index of the first rule whose matchers all hold for @c
 *   as it is now, or -1
 */
static gint
wr_find_rule(
	GowlModuleWindowrules *self,
	GowlClient            *c,
	gboolean               initial
){
	GPtrArray   *rules;
	const gchar *app_id;
	const gchar *title;
	guint        i;

	if (c == NULL || (rules = wr_rules(self)) == NULL)
		return -1;

	app_id = gowl_client_get_app_id(c);
	title  = gowl_client_get_title(c);

	for (i = 0; i < rules->len; i++) {
		GowlRuleEntry *rule;

		rule = (GowlRuleEntry *)g_ptr_array_index(rules, i);
		/* A rule on the initial title is only for the moment the
		 * window maps: a browser renaming itself per tab must not
		 * re-trigger it. */
		if (rule->initial_title != NULL && !initial)
			continue;
		if (rule->xwayland >= 0
		    && (rule->xwayland != 0) != gowl_client_get_xwayland(c))
			continue;
		if (rule->pid > 0 && (gint)gowl_client_get_pid(c) != rule->pid)
			continue;
		/* State matchers: what the window already is.  A rule can
		 * then say "every floating window gets no shadow" without
		 * naming any of them.  Read live, so a rule re-applied from
		 * a title change sees the state the window is in now. */
		if (rule->match_floating >= 0
		    && (rule->match_floating != 0) != gowl_client_get_floating(c))
			continue;
		if (rule->match_fullscreen >= 0
		    && (rule->match_fullscreen != 0) != gowl_client_get_fullscreen(c))
			continue;
		/* `on-tag': only while that tag is the one being viewed on
		 * the window's monitor -- "when I am on tag 3, open this
		 * floating".  A window with no monitor yet is judged by the
		 * selected one, which is where it is about to land. */
		if (rule->on_tag > 0) {
			GowlMonitor *rm = gowl_client_get_monitor(c);
			guint32 viewed;

			if (rm == NULL)
				rm = gowl_compositor_get_selected_monitor(self->compositor);
			if (rm == NULL)
				continue;
			viewed = gowl_monitor_get_tags(rm);
			if ((viewed & (1u << (rule->on_tag - 1))) == 0)
				continue;
		}
		if (!wr_rule_entry_matches(rule, app_id, title))
			continue;

		g_debug("windowrules: match app_id=%s title=%s "
		        "float=%d tags=0x%x mon=%d",
		        app_id ? app_id : "(null)",
		        title  ? title  : "(null)",
		        (gint)rule->floating,
		        (guint)rule->tags,
		        rule->monitor);
		return (gint)i;
	}
	return -1;
}

/**
 * wr_apply_rule:
 * @self: the module
 * @c: the client
 * @rule: the rule that now matches it
 * @initial: whether the window is mapping
 *
 * Carries out @rule on @c once.  Called at map, and after it only when
 * a title change makes @rule the matching one (see #WrClientState).
 *
 * Returns: the rule flags this turned on that @c did not have
 */
static guint
wr_apply_rule(
	GowlModuleWindowrules *self,
	GowlClient            *c,
	GowlRuleEntry         *rule,
	gboolean               initial
){
	guint gained = 0;

	if (rule->floating && !gowl_client_get_floating(c)) {
		/* Before the map the flag is what on_client_map() reads.
		 * After it, the flag alone left the window in its tile box
		 * in the tiling layer until some unrelated arrange; the
		 * compositor's setter restacks and re-tiles. */
		if (!initial && self->compositor != NULL && c->scene != NULL)
			gowl_compositor_set_client_floating(self->compositor,
			                                    c, TRUE);
		else
			gowl_client_set_floating(c, TRUE);
	}
	if (rule->sticky && !gowl_client_get_sticky(c))
		gowl_client_set_sticky(c, TRUE);
	/* Fullscreen set before placement is honoured by the
	 * compositor's setmon(); after it, by the state change -- but
	 * not over the user having taken the window out of fullscreen
	 * (which is what fullscreen_denied records). */
	if (rule->fullscreen && !gowl_client_get_fullscreen(c)
	    && (initial || !c->fullscreen_denied))
		gowl_client_set_fullscreen(c, TRUE);
	/* Pinned, not just set: the rule's opacity has to survive
	 * focus dimming, which otherwise rewrites it on the next
	 * focus change. */
	if (rule->opacity > 0.0)
		gowl_client_set_pinned_alpha(c, (gfloat)rule->opacity);
	{
		guint flags = gowl_client_get_rule_flags(c);
		guint before = flags;

		if (rule->no_blur)
			flags |= GOWL_CLIENT_RULE_NO_BLUR;
		if (rule->no_shadow)
			flags |= GOWL_CLIENT_RULE_NO_SHADOW;
		if (rule->no_anim)
			flags |= GOWL_CLIENT_RULE_NO_ANIM;
		if (rule->idle_inhibit)
			flags |= GOWL_CLIENT_RULE_IDLE_INHIBIT;
		/* Read by the compositor on every focus change, not
		 * just at map: a rule that matches on a later title
		 * still takes the pointer the moment it is set. */
		if (rule->confine_pointer)
			flags |= GOWL_CLIENT_RULE_CONFINE_POINTER;
		if (rule->no_swallow)
			flags |= GOWL_CLIENT_RULE_NO_SWALLOW;
		if (rule->no_focus && initial)
			flags |= GOWL_CLIENT_RULE_NO_FOCUS;
		/* The opposite of no-focus, and it wins: a rule that
		 * says both was written by someone who changed their
		 * mind about the second one. */
		if (rule->focus && initial) {
			flags |= GOWL_CLIENT_RULE_FOCUS;
			flags &= ~(guint)GOWL_CLIENT_RULE_NO_FOCUS;
		}
		gained = flags & ~before;
		gowl_client_set_rule_flags(c, flags);
	}

	/* Stash initial-placement overrides via the public
	 * setter; the compositor consumes these inside
	 * on_client_map() after client-pre-map returns.
	 * Post-map invocations (from set-title) still write
	 * the fields but the compositor no longer reads
	 * them — the tag/monitor components of a late match
	 * are best-effort; the floating flip is live via
	 * gowl_client_set_floating() above. */
	{
		gboolean geom_set = FALSE;

		if (rule->floating &&
		    (rule->width > 0 || rule->height > 0
		     || rule->width_pct > 0.0 || rule->height_pct > 0.0)) {
			gint gx, gy, gw, gh;

			gowl_client_get_geometry(c, &gx, &gy, &gw, &gh);
			/* Percentages first, so an explicit pixel size in
			 * the same rule is the one that stands. */
			if (rule->width_pct > 0.0 || rule->height_pct > 0.0) {
				GowlMonitor *rm = gowl_client_get_monitor(c);
				gint ax, ay, aw, ah;

				if (rm == NULL)
					rm = gowl_compositor_get_selected_monitor(
						self->compositor);
				if (rm != NULL) {
					gowl_monitor_get_window_area(rm, &ax, &ay,
					                             &aw, &ah);
					if (rule->width_pct > 0.0)
						gw = (gint)(aw * rule->width_pct + 0.5);
					if (rule->height_pct > 0.0)
						gh = (gint)(ah * rule->height_pct + 0.5);
				}
			}
			if (rule->width > 0)
				gw = rule->width;
			if (rule->height > 0)
				gh = rule->height;
			gowl_client_set_geometry(c, gx, gy, gw, gh);
			geom_set = TRUE;
		}

		gowl_client_set_rule_overrides(
			c,
			(rule->tags != 0) ? rule->tags : 0,
			(rule->monitor >= 0) ? rule->monitor : -1,
			geom_set);
	}

	return gained;
}

/* @c's bookkeeping, made on first use. */
static WrClientState *
wr_client_state(GowlClient *c)
{
	WrClientState *st;

	st = g_object_get_data(G_OBJECT(c), WR_STATE_KEY);
	if (st == NULL) {
		st = g_new0(WrClientState, 1);
		g_object_set_data_full(G_OBJECT(c), WR_STATE_KEY, st, g_free);
	}
	return st;
}

/*
 * wr_rule_signature:
 * @rule: a rule
 *
 * What the rule IS, as a string: every field, matchers and actions.
 * Two config loads that contain the same rule give it the same
 * signature wherever it sits in the list; a rule the user edited is a
 * different rule, and is applied on the next title change that makes
 * it the match.
 *
 * Returns: (transfer full): the signature
 */
static gchar *
wr_rule_signature(const GowlRuleEntry *rule)
{
	return g_strdup_printf(
		"%s\x1f%s\x1f%s\x1f%u %d %d %d %d %d %d %d %d %d %d %d "
		"%.6g %d %d %d %d %d %d %d %d %.6g %.6g %d %d",
		rule->app_id != NULL ? rule->app_id : "\x1e",
		rule->title != NULL ? rule->title : "\x1e",
		rule->initial_title != NULL ? rule->initial_title : "\x1e",
		(guint)rule->tags, (gint)rule->floating, rule->monitor,
		rule->width, rule->height, (gint)rule->center,
		(gint)rule->regex_mode, (gint)rule->sticky, rule->xwayland,
		rule->pid, (gint)rule->no_focus, (gint)rule->fullscreen,
		rule->opacity, (gint)rule->no_blur, (gint)rule->no_shadow,
		(gint)rule->no_anim, (gint)rule->idle_inhibit,
		rule->match_floating, rule->match_fullscreen, rule->on_tag,
		(gint)rule->focus, rule->width_pct, rule->height_pct,
		(gint)rule->confine_pointer, (gint)rule->no_swallow);
}

/**
 * wr_evaluate:
 * @self: the module
 * @c: the client
 * @initial: whether the window is mapping
 *
 * At map the first matching rule is applied, as it always was.  After
 * it, only a change of WHICH rule matches does anything: the flags the
 * old rule turned on are taken away again (a title rule's
 * confine-pointer or idle-inhibit no longer outlives the title), and the
 * new rule is applied once.  A title change that leaves the same rule
 * matching -- a terminal retitling on every command -- re-applies
 * nothing, so a window the user tiled is not re-floated.
 */
static void
wr_evaluate(
	GowlModuleWindowrules *self,
	GowlClient            *c,
	gboolean               initial
){
	WrClientState *st;
	GPtrArray     *rules;
	GowlRuleEntry *rule = NULL;
	gint           idx;
	guint          gained;
	gchar         *sig = NULL;

	if (self->compositor == NULL || c == NULL)
		return;
	st = wr_client_state(c);
	idx = wr_find_rule(self, c, initial);
	rules = wr_rules(self);
	if (idx >= 0 && rules != NULL && (guint)idx < rules->len) {
		rule = (GowlRuleEntry *)g_ptr_array_index(rules, (guint)idx);
		sig = wr_rule_signature(rule);
	}
	if (!initial &&
	    g_strcmp0(sig, g_object_get_data(G_OBJECT(c), WR_MATCHED_KEY)) == 0) {
		g_free(sig);
		return;
	}

	if (st->flags_set != 0) {
		gowl_client_set_rule_flags(c, gowl_client_get_rule_flags(c)
		                              & ~st->flags_set);
		st->flags_set = 0;
	}
	g_object_set_data_full(G_OBJECT(c), WR_MATCHED_KEY, sig, g_free);
	if (rule == NULL)
		return;

	gained = wr_apply_rule(self, c, rule, initial);
	/* An initial-title rule is for the map alone and never matches
	 * again, so what it set is the window's for good: nothing to take
	 * back when a later title change moves off it. */
	st->flags_set = rule->initial_title != NULL ? 0 : gained;
}

/* --- GowlStartupHandler --- */

/**
 * wr_on_client_pre_map:
 * @compositor: the compositor
 * @c: the newly created client
 * @user_data: GowlModuleWindowrules *
 *
 * Signal handler invoked by the compositor just before a new
 * client is placed.  Applies matching rules and subscribes to
 * the client's set-title signal for post-map re-evaluation.
 */
static void
wr_on_client_pre_map(
	GowlCompositor *compositor,
	GowlClient     *c,
	gpointer        user_data
){
	GowlModuleWindowrules *self;

	(void)compositor;
	self = (GowlModuleWindowrules *)user_data;

	wr_evaluate(self, c, TRUE);
	wr_attach_client(self, c);
}

/**
 * wr_on_client_set_title:
 * @c: the client whose title changed
 * @title: the new title string
 * @user_data: GowlModuleWindowrules *
 *
 * Re-runs rule matching when a client's title changes.  The
 * floating flip takes effect immediately via
 * gowl_client_set_floating() which the compositor implements as
 * an arrange-friendly state change.  Tag/monitor overrides
 * stored in pending_rule_* are best-effort (no re-placement
 * path exists after the initial setmon).
 */
static void
wr_on_client_set_title(
	GowlClient  *c,
	const gchar *title,
	gpointer     user_data
){
	GowlModuleWindowrules *self;

	(void)title;
	self = (GowlModuleWindowrules *)user_data;
	wr_evaluate(self, c, FALSE);
}

/*
 * wr_attach_client:
 * @self: the module
 * @c: a client
 *
 * Makes sure @c's "set-title" reaches THIS module instance, so rules
 * matching on title still apply after a post-map rename -- once per
 * window, not once per map.  Connected against the module, so it goes
 * when the module does; it goes with the client in any case.  A
 * handler of an earlier instance that is somehow still alive is taken
 * off first, so a title change is never evaluated twice.
 */
static void
wr_attach_client(GowlModuleWindowrules *self, GowlClient *c)
{
	WrClientState *st;

	st = wr_client_state(c);
	if (st->title_handler != 0 &&
	    g_signal_handler_is_connected(c, st->title_handler)) {
		if (st->module == (gpointer)self)
			return;
		g_signal_handler_disconnect(c, st->title_handler);
	}
	st->title_handler = g_signal_connect_object(
		c, "set-title", G_CALLBACK(wr_on_client_set_title), self, 0);
	st->module = self;
}

static void
wr_on_startup(GowlStartupHandler *handler, gpointer compositor)
{
	GowlModuleWindowrules *self;

	self = GOWL_MODULE_WINDOWRULES(handler);

	/* Already started with this compositor: a second dispatch would
	 * connect the pre-map handler twice. */
	if (self->compositor == (GowlCompositor *)compositor)
		return;
	wr_detach(self);

	/* Weak, so that a deactivate after the compositor is gone finds
	 * NULL here instead of freed memory: see wr_detach(). */
	self->compositor = GOWL_COMPOSITOR(compositor);
	g_object_add_weak_pointer(G_OBJECT(compositor),
	                          (gpointer *)&self->compositor);

	wr_apply_defaults(self);

	self->pre_map_handler_id = g_signal_connect(
		self->compositor, "client-pre-map",
		G_CALLBACK(wr_on_client_pre_map), self);

	/* Windows that mapped before this instance started -- every one
	 * of them after a module reload -- never pass client-pre-map
	 * again, so they are attached here or never. */
	{
		GList *l;

		for (l = gowl_compositor_get_clients(self->compositor);
		     l != NULL; l = l->next)
			if (GOWL_IS_CLIENT(l->data))
				wr_attach_client(self, GOWL_CLIENT(l->data));
	}

	g_debug("windowrules: startup, compositor=%p, %d default binds",
	        (gpointer)self->compositor, WR_ACTION_COUNT);
}

static void
wr_startup_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = wr_on_startup;
}

/* --- GowlKeybindHandler --- */

/**
 * wr_find_action:
 * @self: the module
 * @modifiers: modifier bitmask from the key event
 * @keysym: keysym from the key event
 *
 * Linear scan of the binds array to find which action (if any)
 * matches the key event.  There are only 10 actions, so this is
 * cheaper than a hash lookup.
 *
 * Returns: the action index, or -1 if no match
 */
static gint
wr_find_action(
	GowlModuleWindowrules *self,
	guint                  modifiers,
	guint                  keysym
){
	gint i;

	for (i = 0; i < WR_ACTION_COUNT; i++) {
		if (!self->binds[i].active)
			continue;
		if (self->binds[i].modifiers == modifiers &&
		    self->binds[i].keysym == keysym)
			return i;
	}
	return -1;
}

/**
 * wr_dispatch_action:
 * @self: the module
 * @action: which float action to perform
 *
 * Performs the action on the currently focused client.  If no
 * client is focused, the action is a no-op.  Non-floating
 * clients are ignored for move/resize actions but can still be
 * toggled via WR_TOGGLE_FLOAT.
 */
static void
wr_dispatch_action(
	GowlModuleWindowrules *self,
	WRActionKind           action
){
	GowlClient *c;
	gint        x, y, w, h;
	gint        step;

	if (self->compositor == NULL)
		return;
	c = gowl_compositor_get_focused_client(self->compositor);
	if (c == NULL)
		return;

	step = self->step_px > 0 ? self->step_px : 32;

	if (action == WR_TOGGLE_FLOAT) {
		/*
		 * The COMPOSITOR's setter, not the client's.
		 *
		 * gowl_client_set_floating() only flips the flag -- its own
		 * header says callers outside the compositor should not use it
		 * -- so a window toggled that way stayed parented in the tile
		 * layer and the layout was never re-run: it kept its tiled
		 * geometry, still counted against the windows around it, and
		 * looked floating only once something else happened to
		 * re-arrange.  This one reparents between the scene layers and
		 * re-tiles what is left, which is what the operation means.
		 */
		gowl_compositor_set_floating(self->compositor, c,
		                             !gowl_client_get_floating(c));
		return;
	}

	/* Remaining actions only apply to floating clients. */
	if (!gowl_client_get_floating(c))
		return;

	gowl_client_get_geometry(c, &x, &y, &w, &h);

	switch (action) {
	case WR_CENTER_FLOAT: {
		gpointer mptr = gowl_client_get_monitor(c);
		if (mptr != NULL) {
			gint mx, my, mw, mh;
			gowl_monitor_get_window_area((GowlMonitor *)mptr,
			                              &mx, &my, &mw, &mh);
			x = mx + (mw - w) / 2;
			y = my + (mh - h) / 2;
		}
		break;
	}
	case WR_MOVE_LEFT:   x -= step; break;
	case WR_MOVE_RIGHT:  x += step; break;
	case WR_MOVE_UP:     y -= step; break;
	case WR_MOVE_DOWN:   y += step; break;
	case WR_GROW_W:      w += step; break;
	case WR_SHRINK_W:    if (w - step > 64) w -= step; break;
	case WR_GROW_H:      h += step; break;
	case WR_SHRINK_H:    if (h - step > 64) h -= step; break;
	default: return;
	}

	gowl_client_set_geometry(c, x, y, w, h);
}

static gboolean
wr_handle_key(
	GowlKeybindHandler *handler,
	guint               modifiers,
	guint               keysym,
	gboolean            pressed
){
	GowlModuleWindowrules *self;
	gint                   action;

	if (!pressed)
		return FALSE;

	self = GOWL_MODULE_WINDOWRULES(handler);
	action = wr_find_action(self, modifiers, keysym);
	if (action < 0)
		return FALSE;

	wr_dispatch_action(self, (WRActionKind)action);
	return TRUE;
}

static void
wr_keybind_init(GowlKeybindHandlerInterface *iface)
{
	iface->handle_key = wr_handle_key;
}

/* --- GObject lifecycle --- */

static void
gowl_module_windowrules_finalize(GObject *object)
{
	/* A module finalized while its compositor lives must take its weak
	 * pointer back, or GObject writes NULL into freed memory when the
	 * compositor goes. */
	wr_detach(GOWL_MODULE_WINDOWRULES(object));

	G_OBJECT_CLASS(gowl_module_windowrules_parent_class)->finalize(object);
}

static void
gowl_module_windowrules_class_init(GowlModuleWindowrulesClass *klass)
{
	GObjectClass    *object_class;
	GowlModuleClass *mod_class;

	object_class = G_OBJECT_CLASS(klass);
	mod_class = GOWL_MODULE_CLASS(klass);

	object_class->finalize = gowl_module_windowrules_finalize;

	mod_class->activate        = wr_activate;
	mod_class->deactivate      = wr_deactivate;
	mod_class->get_name        = wr_get_name;
	mod_class->get_description = wr_get_description;
	mod_class->get_version     = wr_get_version;
	mod_class->configure       = wr_configure;
}

static void
gowl_module_windowrules_init(GowlModuleWindowrules *self)
{
	gint i;

	self->compositor = NULL;
	self->pre_map_handler_id = 0;
	self->step_px = 32;
	for (i = 0; i < WR_ACTION_COUNT; i++) {
		self->binds[i].active = FALSE;
		self->binds[i].modifiers = 0;
		self->binds[i].keysym = 0;
	}
}

/* --- Shared-object entry point --- */

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_WINDOWRULES;
}
