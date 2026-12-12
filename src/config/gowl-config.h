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

#ifndef GOWL_CONFIG_H
#define GOWL_CONFIG_H

#include <glib-object.h>

#include "boxed/gowl-palette.h"
/* For GowlBackdropStyle, which `window-backdrop' resolves to. */
#include "gowl-enums.h"
#include "boxed/gowl-input-remap-rule.h"
#include "boxed/gowl-broadcast.h"

G_BEGIN_DECLS

#define GOWL_TYPE_CONFIG (gowl_config_get_type())

G_DECLARE_FINAL_TYPE(GowlConfig, gowl_config, GOWL, CONFIG, GObject)

/* --- GowlKeybindEntry --- */

/**
 * GowlKeybindEntry:
 * @modifiers: bitmask of #GowlKeyMod flags
 * @keysym: XKB keysym value
 * @action: a #GowlAction value
 * @arg: (nullable): optional argument string for the action
 * @desc: (nullable): human-readable description of what the bind
 *        does, for cheatsheets and menus.  %NULL when the bind was
 *        registered without one.
 *
 * A single keybind mapping stored in the config.
 */
typedef struct {
	guint  modifiers;
	guint  keysym;
	gint   action;
	gchar *arg;
	gchar *desc;
	/* The key mode the bind belongs to, or %NULL for the default
	 * mode.  A bind in a mode is only consulted while that mode is
	 * entered (the `mode' action). */
	gchar *mode;
	/* #GowlKeybindFlags */
	guint  flags;
} GowlKeybindEntry;

/**
 * GowlKeybindFlags:
 * @GOWL_KEYBIND_FLAG_NONE: an ordinary bind: on press, not while locked,
 *   repeating while held
 * @GOWL_KEYBIND_FLAG_LOCKED: also runs while the session is locked --
 *   media keys, brightness
 * @GOWL_KEYBIND_FLAG_RELEASE: runs on the key's release rather than
 *   its press
 * @GOWL_KEYBIND_FLAG_NO_REPEAT: does not repeat while the key is held
 *
 * Per-bind switches, the YAML keys `locked', `release' and `repeat'.
 */
typedef enum {
	GOWL_KEYBIND_FLAG_NONE      = 0,
	GOWL_KEYBIND_FLAG_LOCKED    = 1 << 0,
	GOWL_KEYBIND_FLAG_RELEASE   = 1 << 1,
	GOWL_KEYBIND_FLAG_NO_REPEAT = 1 << 2
} GowlKeybindFlags;

/**
 * GowlMousebindEntry:
 * @modifiers: modifier bitmask (#GowlKeyMod flags)
 * @button: a BTN_* code, or a %GOWL_BUTTON_WHEEL_* value for a wheel step
 * @action: a #GowlAction
 * @arg: (nullable): the action's argument
 * @desc: (nullable): human-readable description
 *
 * A pointer button bound to an action: the `mousebinds:' section.
 * `move-window' and `resize-window' start the interactive grabs that
 * were once hard-wired to Super+Button1 and Super+Button3; any other
 * action runs as it would from a key.
 */
typedef struct {
	guint  modifiers;
	guint  button;
	gint   action;
	gchar *arg;
	gchar *desc;
} GowlMousebindEntry;

/**
 * GowlGestureEntry:
 * @kind: swipe or pinch (#GowlGestureKind)
 * @direction: which way (#GowlGestureDirection)
 * @fingers: how many fingers
 * @action: a #GowlAction
 * @arg: (nullable): the action's argument
 * @desc: (nullable): human-readable description
 *
 * A touchpad gesture bound to an action: the `gestures:' section.  A
 * finger count with any gesture bound is taken from the modules and
 * the applications for every gesture of that count.
 */
typedef struct {
	gint   kind;
	gint   direction;
	guint  fingers;
	gint   action;
	gchar *arg;
	gchar *desc;
} GowlGestureEntry;

/**
 * GowlInputConfigEntry:
 * @match: what devices it applies to: `touchpad', `pointer' (or
 *   `mouse'), `keyboard', `*', or a glob on the device's name
 * @settings: (element-type utf8 utf8): setting name to value, both
 *   strings, as written in the file
 *
 * One block of the `input:' section.  Entries apply in file order to
 * every device they match, later ones overriding earlier ones, so a
 * `touchpad' block followed by a named one refines it.
 */
typedef struct {
	gchar      *match;
	GHashTable *settings;
} GowlInputConfigEntry;

/* --- GowlRuleEntry --- */

/**
 * GowlDropdownEntry:
 * @name: identifier used to toggle the dropdown (e.g. "term").
 *        Duplicates across entries are disallowed.
 * @spawn_cmd: shell command spawned on first toggle.  Interpreted
 *             by g_spawn_command_line_async().
 * @keybind: keybind string parsed via gowl_keybind_parse(), e.g.
 *           "Super+grave".  May be %NULL, in which case the
 *           dropdown is only toggleable via the elisp API.
 * @width_pct: dropdown width as a fraction of the output width
 *             (0.0 – 1.0).  0.0 means "not set".
 * @height_pct: dropdown height as a fraction of the output
 *              height (0.0 – 1.0).
 * @width_abs: absolute width in pixels, takes precedence over
 *             @width_pct when non-zero.
 * @height_abs: absolute height in pixels, takes precedence over
 *              @height_pct when non-zero.
 * @anchor: 0=top, 1=bottom, 2=left, 3=right.  Controls which
 *          edge of the output the dropdown attaches to.
 *
 * A dropdown (Guake-style toggleable terminal/window) entry.
 */
typedef struct {
	gchar    *name;
	gchar    *spawn_cmd;
	gchar    *keybind;
	gdouble   width_pct;
	gdouble   height_pct;
	gint      width_abs;
	gint      height_abs;
	gint      anchor;
} GowlDropdownEntry;

/**
 * GowlRuleEntry:
 * @app_id: (nullable): Wayland app_id to match, or %NULL for any
 * @title: (nullable): window title pattern to match, or %NULL for any
 * @tags: bitmask of tags to assign when matched
 * @floating: whether the matched client should float
 * @monitor: monitor index to place the client on, or -1 for default
 * @width: explicit width in pixels for floated matches, or 0 to
 *         keep the client's natural size
 * @height: explicit height in pixels for floated matches, or 0
 *          to keep the client's natural size
 * @center: when @floating is %TRUE, center the client on its
 *          target monitor's usable area
 * @regex_mode: when %TRUE, interpret @app_id and @title as PCRE
 *              regexes (via #GRegex) rather than shell globs
 * @sticky: pin the matched client to every tag of its monitor
 * @initial_title: (nullable): title pattern matched only at map time,
 *   never on a later title change (a browser's tab titles)
 * @xwayland: -1 any, 1 only X11 clients, 0 only Wayland clients
 * @pid: the client's process id to match, or 0 for any
 * @no_focus: do not give the client the keyboard when it maps
 * @fullscreen: open the client fullscreen
 * @opacity: opacity 0.05..1.0, or 0 to leave it
 * @no_blur: no frosted backdrop behind it (blur module)
 * @no_shadow: no drop shadow (blur module)
 * @no_anim: no open/close/move animation (animation module)
 * @idle_inhibit: while visible, hold the idle and dpms timers off as
 *   an idle-inhibit-v1 inhibitor would
 * @confine_pointer: confine the pointer to the window whenever it has
 *   the keyboard (compositor-initiated; see
 *   gowl_compositor_confine_pointer())
 * @no_swallow: the window neither swallows a terminal nor is swallowed
 *   (swallow module)
 *
 * A window rule entry stored in the config.
 */
typedef struct {
	gchar    *app_id;
	gchar    *title;
	guint32   tags;
	gboolean  floating;
	gint      monitor;
	gint      width;
	gint      height;
	gboolean  center;
	gboolean  regex_mode;
	gboolean  sticky;
	gchar    *initial_title;
	gint      xwayland;
	gint      pid;
	gboolean  no_focus;
	gboolean  fullscreen;
	gdouble   opacity;
	gboolean  no_blur;
	gboolean  no_shadow;
	gboolean  no_anim;
	gboolean  idle_inhibit;
	gint      match_floating;    /* -1 unset, 0 tiled only, 1 floating only */
	gint      match_fullscreen;  /* -1 unset, 0 windowed only, 1 fullscreen */
	gint      on_tag;            /* 0 unset, else the tag (1-9) that must be viewed */
	gboolean  focus;             /* take the keyboard when it maps */
	gdouble   width_pct;         /* width as a fraction of the usable area */
	gdouble   height_pct;        /* height as a fraction of the usable area */
	gboolean  confine_pointer;   /* keep the pointer in it while focused */
	gboolean  no_swallow;        /* never swallow, never be swallowed */
} GowlRuleEntry;

/* --- GowlMonitorConfig --- */

/**
 * GowlMonitorConfig:
 * @width: preferred width in pixels, or 0 for "unset" (use the
 *         output's preferred mode).  Only honoured when paired
 *         with a non-zero @height.
 * @height: preferred height in pixels, or 0 for "unset".
 * @refresh: refresh rate in Hz (e.g. 60.0), or 0.0 for "unset" /
 *           "preferred refresh".  Internally converted to mHz when
 *           applied via wlroots.
 * @x: preferred X position in layout coordinates, or %G_MININT
 *     for "unset".  0 is a valid value (top-left), hence the
 *     out-of-band sentinel.
 * @y: preferred Y position, or %G_MININT for "unset".
 * @scale: HiDPI scale factor (e.g. 1.0, 1.5, 2.0), or 0.0 for
 *         "unset" (leave the compositor default).
 * @transform: wl_output transform code, 0..7, or -1 for "unset".
 *             0=normal, 1=90, 2=180, 3=270, 4=flipped,
 *             5=flipped-90, 6=flipped-180, 7=flipped-270.
 * @enabled: tri-state -1=unset, 0=disabled, 1=enabled.
 * @vrr: adaptive sync: -1 unset, 0 off, 1 on, 2 on demand (only
 *       while a fullscreen window declares game or video content).
 * @hdr: -1 unset, 0 SDR, 1 HDR (BT.2020 + PQ at 10 bits).  Only
 *       applied to an output that advertises both; one that does not
 *       is left in SDR and says so.
 *
 * A per-output configuration parsed from the YAML `monitors:`
 * mapping.  Every field is independently optional so callers may
 * cherry-pick what to override (e.g. only `transform:` for a
 * tablet that boots in the wrong orientation).  The compositor
 * applies each set field to the corresponding #GowlMonitor when
 * the output comes online and again on `reload_config`.
 */
typedef struct {
	gint     width;
	gint     height;
	gdouble  refresh;
	gint     x;
	gint     y;
	gdouble  scale;
	gint     transform;
	gint     enabled;
	gint     vrr;
	gint     hdr;
} GowlMonitorConfig;

/**
 * GowlOutputProfile:
 * @name: the profile's name, the key under `profiles:`
 * @outputs: maps an output key (connector name such as "eDP-1", or
 *           a "Make Model Serial" / "Make Model" description) to a
 *           #GowlMonitorConfig
 *
 * A named set of outputs that must all be connected for the profile
 * to be in force, with the configuration each one gets while it is.
 * Modelled on kanshi: a laptop has a "docked" profile naming the
 * panel and the desk monitor, and a "mobile" one naming the panel
 * alone; whichever matches the connected outputs first, in file
 * order, wins.  The compositor picks the profile again whenever an
 * output comes or goes.
 */
typedef struct {
	gchar      *name;
	GHashTable *outputs;
} GowlOutputProfile;

/* --- Property IDs (for GObject property enumeration) --- */

/**
 * GowlConfigProp:
 * @GOWL_CONFIG_PROP_BORDER_WIDTH: "border-width" property.
 * @GOWL_CONFIG_PROP_BORDER_COLOR_FOCUS: "border-color-focus" property.
 * @GOWL_CONFIG_PROP_BORDER_COLOR_UNFOCUS: "border-color-unfocus" property.
 * @GOWL_CONFIG_PROP_BORDER_COLOR_URGENT: "border-color-urgent" property.
 * @GOWL_CONFIG_PROP_MFACT: "mfact" property.
 * @GOWL_CONFIG_PROP_NMASTER: "nmaster" property.
 * @GOWL_CONFIG_PROP_TAG_COUNT: "tag-count" property.
 * @GOWL_CONFIG_PROP_REPEAT_RATE: "repeat-rate" property.
 * @GOWL_CONFIG_PROP_REPEAT_DELAY: "repeat-delay" property.
 * @GOWL_CONFIG_PROP_TERMINAL: "terminal" property.
 * @GOWL_CONFIG_PROP_MENU: "menu" property.
 * @GOWL_CONFIG_PROP_SLOPPYFOCUS: "sloppyfocus" property.
 * @GOWL_CONFIG_PROP_MANAGE_LID: "manage-lid" property.
 * @GOWL_CONFIG_PROP_XKB_LAYOUT: "xkb-layout" property, e.g. "us,de".
 * @GOWL_CONFIG_PROP_XKB_VARIANT: "xkb-variant" property.
 * @GOWL_CONFIG_PROP_XKB_MODEL: "xkb-model" property.
 * @GOWL_CONFIG_PROP_XKB_OPTIONS: "xkb-options" property, e.g.
 *   "grp:alt_shift_toggle,caps:escape".
 * @GOWL_CONFIG_PROP_XKB_RULES: "xkb-rules" property.
 * @GOWL_CONFIG_PROP_XKB_FILE: "xkb-file" property: a complete keymap
 *   file, which overrides the five above.
 * @GOWL_CONFIG_PROP_IDLE_TIMEOUT: "idle-timeout" property.  Seconds of
 *   no input before the idle manager reports the session idle; 0 never.
 * @GOWL_CONFIG_PROP_DPMS_TIMEOUT: "dpms-timeout" property.  Seconds of
 *   no input before every output is powered off; 0 never.
 * @GOWL_CONFIG_PROP_HDR_ENCODE: "hdr-encode" property.  Encode the
 *   desktop for PQ where the renderer cannot convert colour.
 * @GOWL_CONFIG_PROP_HDR_BPC: "hdr-bpc" property.  0 asks for ten bits
 *   and settles for eight; 8 never asks.
 * @GOWL_CONFIG_PROP_HDR_SDR_WHITE: "hdr-sdr-white" property.  Where SDR
 *   white lands in the HDR signal, in cd/m2.
 * @GOWL_CONFIG_PROP_HDR_UNMANAGED: "hdr-unmanaged" property.  Allow HDR
 *   where the compositor cannot convert colour for it.
 * @GOWL_CONFIG_PROP_HDR_ADVERTISE_PQ: "hdr-advertise-pq" property.  Tell
 *   clients PQ and BT.2020 content is accepted.
 *
 *   THE FIVE ABOVE ARE PROPERTIES and not merely YAML keys on purpose.
 *   An embedder that owns its own configuration -- cmacs does, and
 *   deliberately never reads ~/.config/gowl/config.yaml -- can only
 *   reach a setting through the property system.  A plain field with a
 *   getter is unreachable there, which is a setting that does not exist
 *   for half the people who have this compositor.
 * @GOWL_CONFIG_PROP_ALLOW_TEARING: "allow-tearing" property.  Let a
 *   fullscreen window that asks for it be presented with tearing.
 * @GOWL_CONFIG_PROP_FOCUS_ON_ACTIVATE: "focus-on-activate" property.
 *   What a window's request to be activated does: "smart", "urgent",
 *   "focus" or "none".
 * @GOWL_CONFIG_PROP_POINTER_CONFINE_FOCUS_PIN: "pointer-confine-focus-pin"
 *   property.  While the compositor confines the pointer to a window,
 *   sloppy focus, newly mapped windows and activation requests from
 *   other programs cannot take the keyboard from it.
 * @GOWL_CONFIG_PROP_POINTER_CONFINE_ESCAPE: "pointer-confine-escape"
 *   property.  The key that always ends a compositor confinement.
 * @GOWL_CONFIG_PROP_INPUT_RECORDING: "input-recording" property.
 *   Consent for recording real input.  Deliberately separate from the
 *   switches that gate input *injection*.
 * @GOWL_CONFIG_PROP_INPUT_RECORDING_DENY_APPS:
 *   "input-recording-deny-apps" property.  Extra glob patterns whose
 *   matching focused window suspends recording.
 * @GOWL_CONFIG_PROP_LOG_LEVEL: "log-level" property.
 * @GOWL_CONFIG_PROP_LOG_FILE: "log-file" property.
 * @GOWL_CONFIG_PROP_EVALUATE_GOWL_CONFIG_WITH_CMACS:
 *   "evaluate-gowl-config-with-cmacs" property.  cmacs-only semantic:
 *   when %FALSE, cmacs `--gowl` startup resets all other values in the
 *   config back to defaults after parsing.  Ignored by gowl's
 *   standalone main.
 * @GOWL_CONFIG_PROP_EVALUATE_C_CONFIG_WITH_CMACS:
 *   "evaluate-c-config-with-cmacs" property.  cmacs-only semantic:
 *   when %FALSE, cmacs `--gowl` startup skips loading the user's C
 *   config entirely.  Ignored by gowl's standalone main.
 * @GOWL_CONFIG_PROP_NO_FX_APPS: "no-fx-apps" property.  Comma-separated
 *   app_ids and process names that get no window effects, added to a
 *   built-in list.
 * @GOWL_CONFIG_PROP_LAST: sentinel; total number of properties.
 *
 * Property identifiers for #GowlConfig GObject properties.
 */
typedef enum {
	GOWL_CONFIG_PROP_0 = 0,
	GOWL_CONFIG_PROP_BORDER_WIDTH,
	GOWL_CONFIG_PROP_BORDER_COLOR_FOCUS,
	GOWL_CONFIG_PROP_BORDER_COLOR_UNFOCUS,
	GOWL_CONFIG_PROP_BORDER_COLOR_URGENT,
	GOWL_CONFIG_PROP_MFACT,
	GOWL_CONFIG_PROP_NMASTER,
	GOWL_CONFIG_PROP_TAG_COUNT,
	GOWL_CONFIG_PROP_REPEAT_RATE,
	GOWL_CONFIG_PROP_REPEAT_DELAY,
	GOWL_CONFIG_PROP_TERMINAL,
	GOWL_CONFIG_PROP_MENU,
	GOWL_CONFIG_PROP_SLOPPYFOCUS,
	GOWL_CONFIG_PROP_MANAGE_LID,
	GOWL_CONFIG_PROP_XKB_LAYOUT,
	GOWL_CONFIG_PROP_XKB_VARIANT,
	GOWL_CONFIG_PROP_XKB_MODEL,
	GOWL_CONFIG_PROP_XKB_OPTIONS,
	GOWL_CONFIG_PROP_XKB_RULES,
	GOWL_CONFIG_PROP_XKB_FILE,
	GOWL_CONFIG_PROP_IDLE_TIMEOUT,
	GOWL_CONFIG_PROP_DPMS_TIMEOUT,
	GOWL_CONFIG_PROP_ALLOW_TEARING,
	GOWL_CONFIG_PROP_FOCUS_ON_ACTIVATE,
	GOWL_CONFIG_PROP_POINTER_CONFINE_FOCUS_PIN,
	GOWL_CONFIG_PROP_POINTER_CONFINE_ESCAPE,
	GOWL_CONFIG_PROP_INPUT_RECORDING,
	GOWL_CONFIG_PROP_INPUT_RECORDING_DENY_APPS,
	GOWL_CONFIG_PROP_LOG_LEVEL,
	GOWL_CONFIG_PROP_LOG_FILE,
	GOWL_CONFIG_PROP_EVALUATE_GOWL_CONFIG_WITH_CMACS,
	GOWL_CONFIG_PROP_EVALUATE_C_CONFIG_WITH_CMACS,
	GOWL_CONFIG_PROP_HDR_ENCODE,
	GOWL_CONFIG_PROP_HDR_BPC,
	GOWL_CONFIG_PROP_HDR_SDR_WHITE,
	GOWL_CONFIG_PROP_HDR_UNMANAGED,
	GOWL_CONFIG_PROP_HDR_ADVERTISE_PQ,
	GOWL_CONFIG_PROP_NO_FX_APPS,
	GOWL_CONFIG_PROP_LAST
} GowlConfigProp;

/* --- Signals --- */

/**
 * GowlConfig signals:
 *
 * "changed"  - emitted when a config property changes.
 *              Signature: void handler(GowlConfig *config,
 *                                      const gchar *property_name,
 *                                      gpointer user_data);
 *
 * "reloaded" - emitted after a full configuration reload completes.
 *              Signature: void handler(GowlConfig *config,
 *                                      gpointer user_data);
 */

/* --- Construction --- */

/**
 * gowl_config_new:
 *
 * Creates a new #GowlConfig with all default values.
 *
 * Returns: (transfer full): a new #GowlConfig
 */
GowlConfig *gowl_config_new(void);

/* --- YAML Loading --- */

/**
 * gowl_config_load_yaml:
 * @self: a #GowlConfig
 * @path: filesystem path to a YAML configuration file
 * @error: (nullable): return location for a #GError
 *
 * Loads configuration from the YAML file at @path, applying
 * values on top of the current configuration.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
gowl_config_load_yaml(
	GowlConfig   *self,
	const gchar  *path,
	GError      **error
);

/**
 * gowl_config_load_yaml_from_search_path:
 * @self: a #GowlConfig
 * @error: (nullable): return location for a #GError
 *
 * Searches for a config.yaml configuration file in the following
 * directories (first match wins):
 *   1. ./data/
 *   2. ~/.config/gowl/
 *   3. /etc/gowl/
 *   4. /usr/local/gowl/
 *
 * If no file is found, the config retains its defaults and the
 * function returns %TRUE (no error).
 *
 * Returns: %TRUE on success, %FALSE if a file was found but invalid
 */
/**
 * gowl_config_load_rules_d:
 * @self: a #GowlConfig
 * @config_path: the config file that was loaded
 *
 * Loads window rules from `rules.d/' beside @config_path, one file per
 * application, in sorted order, merged after the main config's flat
 * `rules:' list.  A broken fragment warns and is skipped rather than
 * failing the load.
 *
 * Returns: how many files were loaded.
 */
guint gowl_config_load_rules_d(GowlConfig *self, const gchar *config_path);

gboolean
gowl_config_load_yaml_from_search_path(
	GowlConfig  *self,
	GError     **error
);

/* --- YAML Generation --- */

/**
 * gowl_config_generate_yaml:
 * @self: a #GowlConfig
 *
 * Serialises the current configuration state to a YAML string
 * suitable for writing to disk.
 *
 * Returns: (transfer full): a newly allocated YAML string; free with g_free()
 */
gchar *gowl_config_generate_yaml(GowlConfig *self);

/* --- Property Getters --- */

/**
 * gowl_config_get_border_width:
 * @self: a #GowlConfig
 *
 * Returns: the border width in pixels
 */
gint gowl_config_get_border_width(GowlConfig *self);

/**
 * gowl_config_get_border_color_focus:
 * @self: a #GowlConfig
 *
 * The value is fully resolved: a `border-color-focus: accent' in the
 * config file comes back here as the palette's literal, because every
 * caller wants something it can paint with.  The unresolved spec is
 * still on the `border-color-focus' GObject property, which is what
 * the generated config writes back out.
 *
 * Returns: (transfer none): the focused border colour hex string
 */
const gchar *gowl_config_get_border_color_focus(GowlConfig *self);

/**
 * gowl_config_get_border_color_unfocus:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none): the unfocused border colour hex string
 */
const gchar *gowl_config_get_border_color_unfocus(GowlConfig *self);

/**
 * gowl_config_get_border_color_urgent:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none): the urgent border colour hex string
 */
const gchar *gowl_config_get_border_color_urgent(GowlConfig *self);

/**
 * gowl_config_get_mfact:
 * @self: a #GowlConfig
 *
 * Returns: the master area factor (0.0 - 1.0)
 */
gdouble gowl_config_get_mfact(GowlConfig *self);

/**
 * gowl_config_get_scroll_column_width:
 * @self: a #GowlConfig
 *
 * Column width in the scrolling layout, as a fraction of the usable
 * width.  0.5 shows two columns at a time; 1.0 shows one.  Named after
 * Hyprland's `scrolling.column_width' so a config translates.
 *
 * Returns: the fraction, clamped by the layout to 0.05 - 1.0.
 */
gdouble gowl_config_get_scroll_column_width(GowlConfig *self);

/**
 * gowl_config_get_animations:
 * @self: a #GowlConfig
 *
 * Returns: %TRUE when windows slide to new positions instead of
 *   snapping. Position and size animate together; see gowl-animation.c.
 */
gboolean gowl_config_get_animations(GowlConfig *self);

/**
 * gowl_config_get_animation_duration:
 * @self: a #GowlConfig
 *
 * Returns: how long a slide takes, in milliseconds.  0 disables.
 */
gint gowl_config_get_animation_duration(GowlConfig *self);

/**
 * gowl_config_get_animation_curve:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none): the easing curve's name.  See
 *   gowl_curve_eval() for the set.
 */
const gchar *gowl_config_get_animation_curve(GowlConfig *self);

/**
 * gowl_config_get_nmaster:
 * @self: a #GowlConfig
 *
 * Returns: the number of master windows
 */
gint gowl_config_get_nmaster(GowlConfig *self);

/**
 * gowl_config_get_tag_count:
 * @self: a #GowlConfig
 *
 * Returns: the number of tags (workspaces)
 */
gint gowl_config_get_tag_count(GowlConfig *self);

/**
 * gowl_config_get_repeat_rate:
 * @self: a #GowlConfig
 *
 * Returns: the keyboard repeat rate (keys per second)
 */
gint gowl_config_get_repeat_rate(GowlConfig *self);

/**
 * gowl_config_get_repeat_delay:
 * @self: a #GowlConfig
 *
 * Returns: the keyboard repeat delay (milliseconds)
 */
gint gowl_config_get_repeat_delay(GowlConfig *self);

/**
 * gowl_config_get_terminal:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none): the terminal command string
 */
const gchar *gowl_config_get_terminal(GowlConfig *self);

/**
 * gowl_config_get_menu:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none): the menu / launcher command string
 */
const gchar *gowl_config_get_menu(GowlConfig *self);

/**
 * gowl_config_get_sloppyfocus:
 * @self: a #GowlConfig
 *
 * Returns: %TRUE if sloppy (mouse-follows-focus) is enabled
 */
gboolean gowl_config_get_sloppyfocus(GowlConfig *self);

/**
 * gowl_config_get_manage_lid:
 * @self: a #GowlConfig
 *
 * Returns: %TRUE if laptop-lid output management is enabled.  When on,
 *   an internal panel (eDP/LVDS/DSI) is powered off while the lid is
 *   shut and at least one external display is connected.
 */
gboolean gowl_config_get_manage_lid(GowlConfig *self);

/**
 * gowl_config_get_xkb_layout:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (nullable): the XKB layout list, or %NULL to
 *   take it from the XKB_DEFAULT_LAYOUT environment / the system default
 */
const gchar *gowl_config_get_xkb_layout  (GowlConfig *self);
/**
 * gowl_config_get_xkb_variant:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (nullable): the XKB variant list, or %NULL
 */
const gchar *gowl_config_get_xkb_variant (GowlConfig *self);
/**
 * gowl_config_get_xkb_model:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (nullable): the XKB model, or %NULL
 */
const gchar *gowl_config_get_xkb_model   (GowlConfig *self);
/**
 * gowl_config_get_xkb_options:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (nullable): the XKB options, or %NULL
 */
const gchar *gowl_config_get_xkb_options (GowlConfig *self);
/**
 * gowl_config_get_xkb_rules:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (nullable): the XKB rules, or %NULL
 */
const gchar *gowl_config_get_xkb_rules   (GowlConfig *self);
/**
 * gowl_config_get_xkb_file:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (nullable): a keymap file that replaces the
 *   rules/model/layout/variant/options set, or %NULL
 */
const gchar *gowl_config_get_xkb_file    (GowlConfig *self);

/**
 * gowl_config_get_idle_timeout:
 * @self: a #GowlConfig
 *
 * Returns: seconds of no input before the session counts as idle, or 0
 *   for never.  An idle-inhibit client (a video player) holds it off.
 */
gint gowl_config_get_idle_timeout(GowlConfig *self);

/**
 * gowl_config_get_dpms_timeout:
 * @self: a #GowlConfig
 *
 * Returns: seconds of no input before every output is powered off, or
 *   0 for never.  Any input powers them back on.
 */
gint gowl_config_get_dpms_timeout(GowlConfig *self);

/**
 * gowl_config_get_allow_tearing:
 * @self: a #GowlConfig
 *
 * Returns: %TRUE if a fullscreen window that asks for tearing
 *   (tearing-control-v1, a game) may be page-flipped without vsync.
 */
gboolean gowl_config_get_allow_tearing(GowlConfig *self);

/**
 * gowl_config_get_focus_on_activate:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none): the activation policy: "smart" focuses a
 *   window that is visible on the selected monitor and marks any other
 *   urgent; "urgent" only ever marks; "focus" views the window's tags
 *   and focuses it; "none" ignores the request.
 */
const gchar *gowl_config_get_focus_on_activate(GowlConfig *self);

/**
 * gowl_config_get_pointer_confine_focus_pin:
 * @self: a #GowlConfig
 *
 * Returns: %TRUE if keyboard focus is pinned to a window the
 *   compositor has confined the pointer to.  On by default: for a game
 *   being streamed it is the focus change, not the cursor, that switches
 *   the stream to the desktop.
 */
gboolean gowl_config_get_pointer_confine_focus_pin(GowlConfig *self);

/**
 * gowl_config_get_pointer_confine_escape:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none): the key that always ends a compositor
 *   pointer confinement, as a keybind string ("Super+Ctrl+Escape" by
 *   default).  Checked before every bind, key mode and
 *   keyboard-shortcuts-inhibit, and only while a confinement is active.
 */
const gchar *gowl_config_get_pointer_confine_escape(GowlConfig *self);

/**
 * gowl_config_get_input_recording:
 * @self: a #GowlConfig
 *
 * Returns whether input recording has been consented to.  Off unless
 * the config says otherwise; see docs/input-recording.org.
 *
 * Returns: %TRUE when a recording may be started
 */
gboolean gowl_config_get_input_recording(GowlConfig *self);

/**
 * gowl_config_get_input_recording_deny_apps:
 * @self: a #GowlConfig
 *
 * Returns the comma-separated extra deny patterns, possibly empty.
 * These are added to the recorder's built-in list of credential
 * prompts, never substituted for it.
 *
 * Returns: (transfer none): the pattern list
 */
const gchar *gowl_config_get_input_recording_deny_apps(GowlConfig *self);

/**
 * gowl_config_set_security_context_allow:
 * @self: a #GowlConfig
 * @app_id: a sandboxed application's id, as its sandbox reports it
 *   in wp_security_context_v1 (a Flatpak's is its application id,
 *   e.g. "com.obsproject.Studio")
 * @interfaces: (array zero-terminated=1) (nullable): privileged
 *   global interface names it may bind after all, e.g.
 *   "zwlr_screencopy_manager_v1"; %NULL or empty to remove the entry
 *
 * The `security-context: allow:' section, one application at a time
 * -- for a C config, and what the YAML section is read into.  A
 * sandboxed client is kept from every privileged global (see "Sandboxed
 * clients" in docs/architecture.org); this hands named ones back to one
 * application: an input method (Fcitx 5) its zwp_input_method_manager_v2
 * and virtual keyboard, a clipboard manager its data-control, OBS its
 * screencopy.  Empty by default.
 */
void gowl_config_set_security_context_allow (GowlConfig          *self,
                                             const gchar         *app_id,
                                             const gchar * const *interfaces);

/**
 * gowl_config_get_security_context_allow:
 * @self: a #GowlConfig
 * @app_id: (nullable): a sandboxed application's id
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): the
 *   privileged interfaces @app_id may bind, or %NULL for none
 */
const gchar * const *gowl_config_get_security_context_allow (GowlConfig  *self,
                                                            const gchar *app_id);

/**
 * gowl_config_get_log_level:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none): the log level string (e.g. "warning", "debug")
 */
const gchar *gowl_config_get_log_level(GowlConfig *self);

/**
 * gowl_config_get_log_file:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none): the log file path, or "stderr" for stderr only
 */
const gchar *gowl_config_get_log_file(GowlConfig *self);

/**
 * gowl_config_get_evaluate_gowl_config_with_cmacs:
 * @self: a #GowlConfig
 *
 * Reads the root-level cmacs evaluation gate.  When %FALSE, cmacs
 * `--gowl` startup resets all other config values to their defaults
 * after the YAML / C config load, preventing user customisations from
 * affecting the embedded compositor.  Standalone and nested gowl
 * ignore this flag; it is semantically a cmacs-only hint carried
 * through the #GowlConfig property surface so it is introspectable.
 *
 * Returns: %TRUE if cmacs should honour this config
 */
gboolean
gowl_config_get_evaluate_gowl_config_with_cmacs(GowlConfig *self);

/**
 * gowl_config_set_evaluate_gowl_config_with_cmacs:
 * @self: a #GowlConfig
 * @value: new value
 *
 * Sets the root-level cmacs evaluation gate.  Emits `notify::
 * evaluate-gowl-config-with-cmacs` when the value changes.
 */
void
gowl_config_set_evaluate_gowl_config_with_cmacs(GowlConfig *self,
                                                 gboolean    value);

/**
 * gowl_config_get_evaluate_c_config_with_cmacs:
 * @self: a #GowlConfig
 *
 * Reads the C-config evaluation gate.  When %FALSE, cmacs `--gowl`
 * startup skips loading the user's C config entirely.  Independent
 * from #gowl_config_get_evaluate_gowl_config_with_cmacs so a user can
 * apply YAML but not C, or C but not YAML, or neither.  Standalone
 * and nested gowl ignore this flag.
 *
 * Returns: %TRUE if cmacs should load the C config
 */
gboolean
gowl_config_get_evaluate_c_config_with_cmacs(GowlConfig *self);

/**
 * gowl_config_set_evaluate_c_config_with_cmacs:
 * @self: a #GowlConfig
 * @value: new value
 *
 * Sets the C-config evaluation gate.  Emits `notify::
 * evaluate-c-config-with-cmacs` when the value changes.
 */
void
gowl_config_set_evaluate_c_config_with_cmacs(GowlConfig *self,
                                              gboolean    value);

/**
 * gowl_config_reset_values_to_defaults:
 * @self: a #GowlConfig
 *
 * Resets every config property except the two cmacs evaluation gates
 * (`evaluate-gowl-config-with-cmacs` and
 * `evaluate-c-config-with-cmacs`) back to its compile-time default.
 * Also clears keybinds, rules, dropdowns, and module configs.  Used
 * by cmacs `--gowl` when `evaluate-gowl-config-with-cmacs` is %FALSE
 * to discard YAML-loaded customisations while keeping the gates
 * themselves observable.
 */
void gowl_config_reset_values_to_defaults(GowlConfig *self);

/* --- Keybinds --- */

/**
 * gowl_config_add_keybind:
 * @self: a #GowlConfig
 * @modifiers: bitmask of #GowlKeyMod flags
 * @keysym: XKB keysym value
 * @action: a #GowlAction value
 * @arg: (nullable): optional argument string for the action
 *
 * Appends a keybind entry to the configuration, with no description.
 * Equivalent to gowl_config_add_keybind_full() with @desc %NULL.
 */
void
gowl_config_add_keybind(
	GowlConfig  *self,
	guint        modifiers,
	guint        keysym,
	gint         action,
	const gchar *arg
);

/**
 * gowl_config_add_keybind_full:
 * @self: a #GowlConfig
 * @modifiers: bitmask of #GowlKeyMod flags
 * @keysym: XKB keysym value
 * @action: a #GowlAction value
 * @arg: (nullable): optional argument string for the action
 * @desc: (nullable): human-readable description of the bind
 *
 * Appends a keybind entry carrying a description.  The description is
 * never consulted during dispatch; it exists so that a cheatsheet or
 * menu can render what a bind does instead of an action number.
 */
void
gowl_config_add_keybind_full(
	GowlConfig  *self,
	guint        modifiers,
	guint        keysym,
	gint         action,
	const gchar *arg,
	const gchar *desc
);

/**
 * gowl_config_add_keybind_ex:
 * @self: a #GowlConfig
 * @modifiers: modifier bitmask
 * @keysym: XKB keysym
 * @action: a #GowlAction
 * @arg: (nullable): the action's argument
 * @desc: (nullable): human-readable description
 * @mode: (nullable): the key mode the bind belongs to; %NULL or
 *   "default" for the default mode
 * @flags: #GowlKeybindFlags
 *
 * The whole keybind: gowl_config_add_keybind_full() is this with no
 * mode and no flags.
 */
void
gowl_config_add_keybind_ex(
	GowlConfig  *self,
	guint        modifiers,
	guint        keysym,
	gint         action,
	const gchar *arg,
	const gchar *desc,
	const gchar *mode,
	guint        flags
);

/**
 * gowl_config_add_mousebind:
 * @self: a #GowlConfig
 * @modifiers: modifier bitmask
 * @button: BTN_* code or a %GOWL_BUTTON_WHEEL_* value
 * @action: a #GowlAction
 * @arg: (nullable): the action's argument
 * @desc: (nullable): human-readable description
 *
 * Appends a pointer bind.  A bind for the same modifiers and button
 * replaces the earlier one, so the two the config starts with
 * (Super+Button1 move-window, Super+Button3 resize-window) can be
 * redefined.
 */
void gowl_config_add_mousebind (GowlConfig *self, guint modifiers,
                                guint button, gint action,
                                const gchar *arg, const gchar *desc);

/**
 * gowl_config_remove_mousebind:
 * @self: a #GowlConfig
 * @modifiers: modifier bitmask
 * @button: the button
 *
 * Returns: how many binds were removed
 */
guint gowl_config_remove_mousebind (GowlConfig *self, guint modifiers,
                                    guint button);

/**
 * gowl_config_clear_mousebinds:
 * @self: a #GowlConfig
 *
 * Removes every pointer bind, the two defaults included.
 */
void gowl_config_clear_mousebinds (GowlConfig *self);

/**
 * gowl_config_get_mousebinds:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (element-type GowlMousebindEntry): the
 *   pointer binds, in order
 */
GArray *gowl_config_get_mousebinds (GowlConfig *self);

/**
 * gowl_config_add_gesture:
 * @self: a #GowlConfig
 * @kind: #GowlGestureKind
 * @direction: #GowlGestureDirection
 * @fingers: finger count
 * @action: a #GowlAction
 * @arg: (nullable): the action's argument
 * @desc: (nullable): human-readable description
 *
 * Appends a gesture bind, replacing one for the same gesture.
 */
void gowl_config_add_gesture (GowlConfig *self, gint kind, gint direction,
                              guint fingers, gint action,
                              const gchar *arg, const gchar *desc);

/**
 * gowl_config_clear_gestures:
 * @self: a #GowlConfig
 */
void gowl_config_clear_gestures (GowlConfig *self);

/**
 * gowl_config_get_gestures:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (element-type GowlGestureEntry): the
 *   gesture binds, in order
 */
GArray *gowl_config_get_gestures (GowlConfig *self);

/**
 * gowl_config_add_input_setting:
 * @self: a #GowlConfig
 * @match: the device match (see #GowlInputConfigEntry)
 * @key: the setting, e.g. "tap", "accel-profile"
 * @value: its value as a string, e.g. "true", "flat"
 *
 * Adds one setting to the `input:' block for @match, creating the
 * block at the end of the list if there is none.
 */
void gowl_config_add_input_setting (GowlConfig *self, const gchar *match,
                                    const gchar *key, const gchar *value);

/**
 * gowl_config_clear_input_settings:
 * @self: a #GowlConfig
 */
void gowl_config_clear_input_settings (GowlConfig *self);

/**
 * gowl_config_get_input_configs:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (element-type GowlInputConfigEntry): the
 *   `input:' blocks, in file order
 */
GPtrArray *gowl_config_get_input_configs (GowlConfig *self);

/**
 * gowl_config_lookup_input_setting:
 * @self: a #GowlConfig
 * @device_name: the device's name as libinput reports it
 * @device_class: "touchpad", "pointer" or "keyboard"
 * @key: the setting
 *
 * The value that applies to a device: the last matching block that
 * sets @key wins.  `*' matches everything, the class name matches
 * every device of that class, and anything else is a glob on the
 * device name.
 *
 * Returns: (transfer none) (nullable): the value, or %NULL if no block
 *   sets it
 */
const gchar *gowl_config_lookup_input_setting (GowlConfig  *self,
                                               const gchar *device_name,
                                               const gchar *device_class,
                                               const gchar *key);

/**
 * gowl_config_add_input_remap_rule:
 * @self: a #GowlConfig
 * @rule: a per-device remap rule
 *
 * Adds @rule to the `input-remap:' list, replacing a rule of the same
 * name.  The C-config equivalent of an `input-remap:' entry; see
 * docs/input-remap.org.  Inert unless the inputremap module is loaded.
 */
void       gowl_config_add_input_remap_rule    (GowlConfig         *self,
                                                GowlInputRemapRule *rule);

/**
 * gowl_config_remove_input_remap_rule:
 * @self: a #GowlConfig
 * @name: a rule name
 *
 * Returns: %TRUE when a rule was removed
 */
gboolean   gowl_config_remove_input_remap_rule (GowlConfig         *self,
                                                const gchar        *name);

/**
 * gowl_config_clear_input_remap_rules:
 * @self: a #GowlConfig
 */
void       gowl_config_clear_input_remap_rules (GowlConfig         *self);

/**
 * gowl_config_get_input_remap_rules:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (element-type GowlInputRemapRule): the rules
 */
GPtrArray *gowl_config_get_input_remap_rules   (GowlConfig         *self);

/**
 * gowl_config_add_broadcast_team:
 * @self: a #GowlConfig
 * @team: a team; the config takes its own reference
 *
 * Adds a team to `broadcast: teams:', replacing one of the same name.
 */
void       gowl_config_add_broadcast_team      (GowlConfig         *self,
                                                GowlBroadcastTeam  *team);

/**
 * gowl_config_remove_broadcast_team:
 * @self: a #GowlConfig
 * @name: the team's name
 *
 * Returns: %TRUE when removed
 */
gboolean   gowl_config_remove_broadcast_team   (GowlConfig         *self,
                                                const gchar        *name);

/**
 * gowl_config_get_broadcast_teams:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (element-type GowlBroadcastTeam): the teams
 */
GPtrArray *gowl_config_get_broadcast_teams     (GowlConfig         *self);

/**
 * gowl_config_add_broadcast_rule:
 * @self: a #GowlConfig
 * @rule: a rule; the config takes its own reference
 *
 * Adds a rule to `broadcast: rules:', replacing one of the same name.
 */
void       gowl_config_add_broadcast_rule      (GowlConfig         *self,
                                                GowlBroadcastRule  *rule);

/**
 * gowl_config_remove_broadcast_rule:
 * @self: a #GowlConfig
 * @name: the rule's name
 *
 * Returns: %TRUE when removed
 */
gboolean   gowl_config_remove_broadcast_rule   (GowlConfig         *self,
                                                const gchar        *name);

/**
 * gowl_config_get_broadcast_rules:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (element-type GowlBroadcastRule): the rules
 */
GPtrArray *gowl_config_get_broadcast_rules     (GowlConfig         *self);

/**
 * gowl_config_clear_broadcast:
 * @self: a #GowlConfig
 *
 * Removes every broadcast team and rule.
 */
void       gowl_config_clear_broadcast         (GowlConfig         *self);

/**
 * gowl_config_get_gabbrev_nodes:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (element-type YamlNode): the `gabbrev:' sections
 */
GPtrArray   *gowl_config_get_gabbrev_nodes      (GowlConfig         *self);

/**
 * gowl_config_add_gabbrev_yaml:
 * @self: a #GowlConfig
 * @yaml: a `gabbrev:' section's contents
 * @error: return location for a parse error
 *
 * Returns: %TRUE when added
 */
gboolean     gowl_config_add_gabbrev_yaml       (GowlConfig         *self,
                                                 const gchar        *yaml,
                                                 GError            **error);

/**
 * gowl_config_get_gabbrev_base_dir:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (nullable): the config file's directory
 */
const gchar *gowl_config_get_gabbrev_base_dir   (GowlConfig         *self);

/**
 * gowl_config_clear_gabbrev:
 * @self: a #GowlConfig
 *
 * Removes every `gabbrev:' section.
 */
void         gowl_config_clear_gabbrev          (GowlConfig         *self);

/**
 * gowl_config_get_hotkey_nodes:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (element-type YamlNode): the `hotkey:' sections
 */
GPtrArray   *gowl_config_get_hotkey_nodes       (GowlConfig         *self);

/**
 * gowl_config_add_hotkey_yaml:
 * @self: a #GowlConfig
 * @yaml: a `hotkey:' section's contents
 * @error: return location for a parse error
 *
 * Returns: %TRUE when added
 */
gboolean     gowl_config_add_hotkey_yaml        (GowlConfig         *self,
                                                 const gchar        *yaml,
                                                 GError            **error);

/**
 * gowl_config_get_hotkey_base_dir:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (nullable): the config file's directory
 */
const gchar *gowl_config_get_hotkey_base_dir    (GowlConfig         *self);

/**
 * gowl_config_clear_hotkey:
 * @self: a #GowlConfig
 *
 * Removes every `hotkey:' section.
 */
void         gowl_config_clear_hotkey           (GowlConfig         *self);

/**
 * gowl_config_get_keybinds:
 * @self: a #GowlConfig
 *
 * Gets the array of configured keybinds.
 *
 * Returns: (transfer none) (element-type GowlKeybindEntry): the keybind
 *          array. Do not free.
 */
GArray *gowl_config_get_keybinds(GowlConfig *self);

/**
 * gowl_config_remove_keybind:
 * @self: a #GowlConfig
 * @modifiers: bitmask of #GowlKeyMod flags
 * @keysym: XKB keysym value
 *
 * Removes every keybind entry matching @modifiers + @keysym (action
 * and arg are not compared).  Returns the number removed.
 */
guint gowl_config_remove_keybind(GowlConfig *self,
                                  guint       modifiers,
                                  guint       keysym);

/**
 * gowl_config_clear_keybinds:
 * @self: a #GowlConfig
 *
 * Removes every keybind from the config.
 */
void gowl_config_clear_keybinds(GowlConfig *self);

/* --- Rules --- */

/**
 * gowl_config_add_rule:
 * @self: a #GowlConfig
 * @app_id: (nullable): app_id pattern or %NULL for any
 * @title: (nullable): title pattern or %NULL for any
 * @tags: tag bitmask to assign
 * @floating: whether the matched client should float
 * @monitor: target monitor index, or -1 for default
 *
 * Appends a window rule entry to the configuration.
 */
void
gowl_config_add_rule(
	GowlConfig  *self,
	const gchar *app_id,
	const gchar *title,
	guint32      tags,
	gboolean     floating,
	gint         monitor
);

/**
 * gowl_config_add_rule_full:
 * @self: a #GowlConfig
 * @app_id: (nullable): app_id pattern or %NULL for any
 * @title: (nullable): title pattern or %NULL for any
 * @tags: tag bitmask to assign
 * @floating: whether the matched client should float
 * @monitor: target monitor index, or -1 for default
 * @width: explicit width in pixels for floated matches, or 0
 * @height: explicit height in pixels for floated matches, or 0
 * @center: center the client on its monitor when floating
 * @regex_mode: interpret @app_id and @title as PCRE regexes
 *
 * Appends a window rule entry with every tunable field exposed.
 * gowl_config_add_rule() is a thin wrapper that defaults the v2
 * fields to glob mode with no geometry override.
 */
void
gowl_config_add_rule_full(
	GowlConfig  *self,
	const gchar *app_id,
	const gchar *title,
	guint32      tags,
	gboolean     floating,
	gint         monitor,
	gint         width,
	gint         height,
	gboolean     center,
	gboolean     regex_mode
);

/**
 * gowl_config_get_problem_count:
 * @self: a #GowlConfig
 *
 * Returns: how many problems the last YAML load found: keys no
 *   section knows, values no key accepts.  Each was also logged as a
 *   warning naming the key and, where one is close, the key that was
 *   probably meant.  `gowl --check-config' exits non-zero on any.
 */
guint gowl_config_get_problem_count (GowlConfig *self);

/**
 * gowl_config_add_rule_entry:
 * @self: a #GowlConfig
 * @entry: a filled-in #GowlRuleEntry; its strings are copied
 *
 * Appends a window rule with every field, including the ones
 * gowl_config_add_rule_full() predates (@sticky).
 *
 * Prepare @entry with gowl_rule_entry_init(): two of its fields mean
 * something other than "unset" when zero, so a `memset' alone builds a
 * rule that matches only Wayland windows on monitor 0.
 */
void gowl_config_add_rule_entry (GowlConfig *self, const GowlRuleEntry *entry);

/**
 * gowl_rule_entry_init:
 * @entry: a #GowlRuleEntry to prepare
 *
 * Zeroes @entry and writes the defaults that are not zero: @monitor
 * -1 (any), @center %TRUE, @xwayland -1 (either kind of window), and
 * @match_floating / @match_fullscreen -1 (match either state).
 * @xwayland is the one that bites -- 0 there is a real value meaning
 * "native Wayland only", so a zeroed entry silently refuses to match
 * X11 windows.
 */
void gowl_rule_entry_init (GowlRuleEntry *entry);

/**
 * gowl_config_remove_rule:
 * @self: a #GowlConfig
 * @app_id: (nullable): app_id pattern to match the rule by, or %NULL
 * @title: (nullable): title pattern to match the rule by, or %NULL
 *
 * Removes the first rule whose @app_id and @title strings match
 * the arguments exactly (both %NULL matches the first rule with
 * no app_id and no title).  Returns the number of rules removed
 * (0 or 1).
 */
guint
gowl_config_remove_rule(
	GowlConfig  *self,
	const gchar *app_id,
	const gchar *title
);

/**
 * gowl_config_clear_rules:
 * @self: a #GowlConfig
 *
 * Removes every rule from the config.  Useful when an elisp
 * customisation wants to fully replace the set of rules inherited
 * from YAML.
 */
void gowl_config_clear_rules (GowlConfig *self);

/* --- Dropdown management --- */

/**
 * gowl_config_add_dropdown:
 * @self: a #GowlConfig
 * @name: unique dropdown identifier
 * @spawn_cmd: command to spawn on first toggle
 * @keybind: (nullable): keybind string, or %NULL for elisp-only
 * @width_pct: fractional width (0.0 – 1.0), or 0 if using @width_abs
 * @height_pct: fractional height (0.0 – 1.0), or 0 if using @height_abs
 * @width_abs: absolute width in pixels, or 0 if using @width_pct
 * @height_abs: absolute height in pixels, or 0 if using @height_pct
 * @anchor: 0=top, 1=bottom, 2=left, 3=right
 *
 * Appends a dropdown entry to the config.  Used by YAML parsing
 * and runtime customisation from elisp.
 */
void
gowl_config_add_dropdown(
	GowlConfig  *self,
	const gchar *name,
	const gchar *spawn_cmd,
	const gchar *keybind,
	gdouble      width_pct,
	gdouble      height_pct,
	gint         width_abs,
	gint         height_abs,
	gint         anchor
);

/**
 * gowl_config_remove_dropdown:
 * @self: a #GowlConfig
 * @name: the dropdown name to remove
 *
 * Removes the dropdown entry whose @name matches exactly.
 *
 * Returns: 1 if removed, 0 if not found
 */
guint gowl_config_remove_dropdown (GowlConfig  *self,
                                    const gchar *name);

/**
 * gowl_config_get_dropdowns:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none) (element-type GowlDropdownEntry): the
 *          dropdowns array.  Do not free.
 */
GPtrArray *gowl_config_get_dropdowns (GowlConfig *self);

/**
 * gowl_config_get_rules:
 * @self: a #GowlConfig
 *
 * Gets the array of configured window rules.
 *
 * Returns: (transfer none) (element-type GowlRuleEntry): the rules
 *          array. Do not free.
 */
GPtrArray *gowl_config_get_rules(GowlConfig *self);

/* --- Module Configuration --- */

/**
 * gowl_config_get_module_config:
 * @self: a #GowlConfig
 * @module_name: the name of the module (e.g. "vanitygaps")
 *
 * Returns the per-module settings hash table from the YAML config's
 * `modules:` section.  Keys and values are strings.
 *
 * Returns: (transfer none) (nullable): a #GHashTable, or %NULL
 */
GHashTable *gowl_config_get_module_config(GowlConfig  *self,
                                           const gchar *module_name);

/**
 * gowl_config_get_all_module_configs:
 * @self: a #GowlConfig
 *
 * Returns the entire module configuration table mapping module
 * names to their settings hash tables.
 *
 * Returns: (transfer none) (nullable): a #GHashTable, or %NULL
 */
GHashTable *gowl_config_get_all_module_configs(GowlConfig *self);

/* --- Monitor Configuration --- */

/**
 * gowl_config_get_monitor_config:
 * @self: a #GowlConfig
 * @name: the output name (e.g. "eDP-1", "HDMI-A-1")
 *
 * Returns the per-output configuration parsed from the YAML
 * `monitors:` section, or %NULL if no entry exists for @name.
 * The returned pointer is owned by @self and remains valid until
 * the next YAML load or until @self is destroyed.
 *
 * Returns: (transfer none) (nullable): a #GowlMonitorConfig
 */
const GowlMonitorConfig *
gowl_config_get_monitor_config(GowlConfig  *self,
                                const gchar *name);

/**
 * gowl_config_get_monitor_names:
 * @self: a #GowlConfig
 *
 * Lists every output name that has an entry in the YAML
 * `monitors:` mapping.  Useful for reload-config code that
 * needs to re-apply configs to currently-attached outputs.
 *
 * Returns: (transfer container) (element-type utf8): a #GList of
 *          internal string pointers (owned by @self); the caller
 *          must g_list_free() the list itself but not the strings
 */
GList *gowl_config_get_monitor_names(GowlConfig *self);

/**
 * gowl_config_get_output_profiles:
 * @self: a #GowlConfig
 *
 * The `profiles:` section, in file order.
 *
 * Returns: (transfer none) (element-type GowlOutputProfile): a list
 *          of #GowlOutputProfile owned by @self
 */
GList *gowl_config_get_output_profiles(GowlConfig *self);

/**
 * gowl_config_output_key_matches:
 * @key: a key from `monitors:` or a profile's outputs
 * @name: the connector name of an output
 * @make: (nullable): its make
 * @model: (nullable): its model
 * @serial: (nullable): its serial
 *
 * Whether @key names this output: the connector name, "Make Model
 * Serial", or "Make Model", compared case-insensitively, and "*"
 * matches anything.
 *
 * Returns: %TRUE if it matches
 */
gboolean gowl_config_output_key_matches(const gchar *key,
                                        const gchar *name,
                                        const gchar *make,
                                        const gchar *model,
                                        const gchar *serial);

/**
 * gowl_config_lookup_monitor_config:
 * @self: a #GowlConfig
 * @profile: (nullable): the output profile in force, if any
 * @name: the connector name of an output
 * @make: (nullable): its make
 * @model: (nullable): its model
 * @serial: (nullable): its serial
 *
 * The configuration for an output: the active profile's entry for
 * it if there is one, otherwise the `monitors:` entry whose key
 * matches (see gowl_config_output_key_matches()).
 *
 * Returns: (transfer none) (nullable): a #GowlMonitorConfig
 */
/**
 * gowl_monitor_config_init:
 * @mc: a #GowlMonitorConfig to prepare
 *
 * Zeroes @mc and writes the out-of-band "unset" sentinels: @x and @y
 * become %G_MININT (0 being a valid position), @transform, @enabled
 * and @vrr become -1.  A caller building a config by hand -- an
 * embedder, a test -- must start here, or a zeroed struct would read
 * as "position 0,0, disabled, no adaptive sync".
 */
void gowl_monitor_config_init (GowlMonitorConfig *mc);

/**
 * gowl_config_set_monitor_config:
 * @self: a #GowlConfig
 * @key: an output key: a connector name ("eDP-1"), a description
 *       ("Make Model" or "Make Model Serial"), or "*"
 * @mc: (nullable): the configuration, copied; %NULL removes the entry
 *
 * Sets the `monitors:' entry for @key, as the YAML section does.  This
 * is the embedder's door into the same table: `cmacs --gowl' loads no
 * YAML, so without it a monitor could only be configured by writing a
 * file and reloading it.
 */
void gowl_config_set_monitor_config (GowlConfig              *self,
                                     const gchar             *key,
                                     const GowlMonitorConfig *mc);

/**
 * gowl_config_add_output_profile:
 * @self: a #GowlConfig
 * @name: the profile's name
 *
 * Returns the `profiles:' entry called @name, creating an empty one at
 * the end of the list if there is none.  Order is the order profiles
 * were added, and the first whose outputs are all connected wins, so a
 * "docked" profile added before "mobile" behaves as it would written
 * above it in the file.
 *
 * Returns: (transfer none): the profile, owned by @self
 */
GowlOutputProfile *
gowl_config_add_output_profile (GowlConfig *self, const gchar *name);

/**
 * gowl_output_profile_set_output:
 * @profile: a #GowlOutputProfile
 * @key: an output key, as gowl_config_set_monitor_config() takes
 * @mc: (nullable): what the output gets while the profile is in force,
 *      copied; %NULL means "must be connected, settings from
 *      `monitors:'"
 *
 * Adds or replaces one output of @profile.
 */
void gowl_output_profile_set_output (GowlOutputProfile       *profile,
                                     const gchar             *key,
                                     const GowlMonitorConfig *mc);

/**
 * gowl_config_remove_output_profile:
 * @self: a #GowlConfig
 * @name: the profile to remove
 *
 * Returns: %TRUE if a profile called @name was removed
 */
gboolean
gowl_config_remove_output_profile (GowlConfig *self, const gchar *name);

const GowlMonitorConfig *
gowl_config_lookup_monitor_config(GowlConfig              *self,
                                  const GowlOutputProfile *profile,
                                  const gchar             *name,
                                  const gchar             *make,
                                  const gchar             *model,
                                  const gchar             *serial);

gint gowl_config_get_animation_duration_open  (GowlConfig *self);
gint gowl_config_get_animation_duration_close (GowlConfig *self);
const gchar *gowl_config_get_animation_curve_open (GowlConfig *self);
/**
 * gowl_config_get_animation_curve_close:
 * @self: a #GowlConfig
 *
 * Returns: (transfer none): the curve a closing window's squeeze
 *   follows; "almost-linear" by default, since an ease-out made a
 *   closing window all but vanish in its first frame
 */
const gchar *gowl_config_get_animation_curve_close (GowlConfig *self);
gdouble gowl_config_get_animation_popin_scale (GowlConfig *self);
/* Squash/stretch and settling motion: 0 disables jiggle, 1 is normal,
 * 2 doubles it. Invalid YAML values leave the previous setting intact. */
gdouble gowl_config_get_animation_jiggle_strength (GowlConfig *self);

/* --- Tag transitions ---
 *
 * What a tag switch looks like.  Every transition module -- the cube,
 * slide, fade, the sphere and the rest -- registers a name with the
 * compositor (gowl_compositor_register_tag_transition()), and only the
 * one this names runs; "random" picks one of the loaded ones at each
 * switch, and "none" switches instantly.  Super+: (cycle_tag_transition)
 * steps through them at runtime.  See docs/transitions.org. */

/* The transition's name, lower case.  Default "cube". */
const gchar *gowl_config_get_tag_transition (GowlConfig *self);
void gowl_config_set_tag_transition (GowlConfig *self, const gchar *name);

/* How long a transition takes, in ms (the cube keeps cube-duration).
 * Each transition scales this by what suits it -- a page turn is slower
 * than a fade.  0 switches instantly.  Default 460. */
gint gowl_config_get_tag_transition_duration (GowlConfig *self);
void gowl_config_set_tag_transition_duration (GowlConfig *self, gint ms);

/* The easing curve, from the animation-curve set.  Default
 * "ease-in-out-cubic". */
const gchar *gowl_config_get_tag_transition_curve (GowlConfig *self);

/* Also animate outputs other than the focused one.  Default FALSE, as
 * for the cube. */
gboolean gowl_config_get_tag_transition_all_monitors (GowlConfig *self);

/* --- Desktop cube (modules/cube) ---
 *
 * A tag switch rotates the desktop as one face of a solid instead of
 * cutting to it.  These live here, next to the animation keys, for the
 * same reason those do: they are user-facing presentation settings and
 * a module has no config schema of its own.  The `cube' module is what
 * reads them, and with the module unloaded they are inert. */

/* Master switch.  Defaults to TRUE, so loading the module is the whole
 * opt-in; set FALSE to keep the module loaded but silent. */
gboolean gowl_config_get_cube (GowlConfig *self);

/* Duration of a ONE-face rotation, in milliseconds.  A longer jump does
 * not multiply this --- see `cube-step-duration'.  0 disables the cube. */
gint gowl_config_get_cube_duration (GowlConfig *self);

/* Added per EXTRA face beyond the first, in milliseconds.  Tag 1 -> 4 is
 * three faces, so it runs cube-duration + 2 * cube-step-duration.  Scaling
 * the whole duration by the step count instead would make a four-tag jump
 * feel like a stall; adding a fraction keeps every intermediate tag
 * legible without the trip outstaying its welcome. */
gint gowl_config_get_cube_step_duration (GowlConfig *self);

/* Easing curve name, from the shared set in gowl-easing.h. */
const gchar *gowl_config_get_cube_curve (GowlConfig *self);

/* Sides of the prism, 3..12.  4 is a cube.  Tags are mapped onto the
 * sides as it turns, so this is independent of how many tags exist. */
gint gowl_config_get_cube_faces (GowlConfig *self);

/* Camera pull-back at mid-rotation, 1.0..3.0.  1.0 keeps the front face
 * screen-filling throughout, which hides the corner; the default pulls
 * back far enough to show the solid and returns before it lands. */
gdouble gowl_config_get_cube_zoom (GowlConfig *self);

/* Camera elevation in degrees, -30..30.  A few degrees above the equator
 * shows the top cap, which is most of what makes it read as a solid. */
gdouble gowl_config_get_cube_pitch (GowlConfig *self);

/* How far faces darken as they turn away, 0..1.  0 is flat and unreadable
 * as 3D; 1 takes the edge-on face to black. */
gdouble gowl_config_get_cube_shading (GowlConfig *self);

/* Floor reflection strength, 0..1.  0 disables the second pass. */
gdouble gowl_config_get_cube_reflection (GowlConfig *self);

/* Directional blur at speed, 0..1, scaled by angular velocity. */
gdouble gowl_config_get_cube_motion_blur (GowlConfig *self);

/* Backdrop behind the solid, as a colour spec or palette name. */
const gchar *gowl_config_get_cube_backdrop_color (GowlConfig *self);

/* Draw top and bottom caps.  Cheap, and the difference between a solid
 * and two floating rectangles. */
gboolean gowl_config_get_cube_caps (GowlConfig *self);

/* Rotate on a monitor other than the one whose tags changed.  Off by
 * default: a cube on an unrelated screen is a distraction, not feedback. */
gboolean gowl_config_get_cube_all_monitors (GowlConfig *self);

/* Drive the rotation directly with a three-finger touchpad swipe.  A
 * claimed gesture never reaches the focused client, so this also decides
 * whether applications see three-finger swipes at all. */
gboolean gowl_config_get_cube_gesture (GowlConfig *self);

/* --- The system tray (src/tray) ---
 *
 * Whether gowl is the machine's StatusNotifierItem watcher and host:
 * the thing that lets Zoom, Deskflow, the Proton bridge and the rest
 * have a tray icon at all.  Off by default in standalone gowl and on
 * under cmacs --gowl, which sets it itself.
 *
 * Owning the register is separate from DRAWING it.  The `tray' bar
 * widget is what puts the icons on a screen, and a session may
 * reasonably want the register without the widget --- an application
 * that cannot find a watcher hides its icon entirely, which is worse
 * than showing it somewhere unexpected.
 */
gboolean gowl_config_get_tray (GowlConfig *self);
void     gowl_config_set_tray (GowlConfig *self, gboolean on);

/* --- The seat's keyboard capability ---
 *
 * By default (%FALSE) the seat advertises wl_keyboard while a keyboard
 * exists: a physical one, a device claimed by an input remapper, or a
 * virtual keyboard some client created (an on-screen keyboard, wtype, a
 * remote).  %TRUE advertises it always.
 *
 * That is for a machine with no keyboard at all -- a tablet, a headset,
 * a headless session hosting real applications.  A toolkit only binds
 * wl_keyboard while the capability is there, and learns that its window
 * has focus (and so enables its text input) from wl_keyboard.enter; and
 * a key typed by a program that creates a virtual keyboard, types and
 * exits (wtype) is gone before a client that waited for the capability
 * could bind.  With the capability always on, the client is already
 * listening.  The `force-seat-keyboard' key; GOWL_SEAT_KEYBOARD in the
 * environment overrides it either way (docs/configuration.org).
 */
gboolean gowl_config_get_force_seat_keyboard (GowlConfig *self);
void     gowl_config_set_force_seat_keyboard (GowlConfig *self, gboolean on);

/* --- Cathode ray tube (modules/crt) ---
 *
 * The one effect that is not behind a window: it captures the finished
 * output and puts the whole of it back through a tube.  `crt' is off by
 * default; it is the last stop on the Super+Shift+" tour of looks, and
 * the `toggle_crt' action is there for anybody who wants a key of its
 * own (nothing is bound to it by default).
 *
 * Every key below except the plain ones comes from `crt-preset' unless
 * it is given explicitly, exactly as the animated backdrops work.
 */

/* Whether the screen is on a tube at all. */
gboolean     gowl_config_get_crt (GowlConfig *self);
void         gowl_config_set_crt (GowlConfig *self, gboolean on);

/* Which tube: "flat", "trinitron", "consumer", "broadcast" or
 * "arcade".  These differ in more than one number each, because the
 * machines did. */
const gchar *gowl_config_get_crt_preset (GowlConfig *self);
void         gowl_config_set_crt_preset (GowlConfig *self,
                                         const gchar *name);
gboolean     gowl_config_crt_preset_valid (const gchar *name);
const gchar * const *gowl_config_crt_preset_names (void);

/* What sits between the guns and the phosphor. */
GowlCrtMask  gowl_config_get_crt_mask_kind (GowlConfig *self);
void         gowl_config_set_crt_mask_kind (GowlConfig *self,
                                            GowlCrtMask kind);
gboolean     gowl_config_crt_mask_from_name (const gchar *name,
                                             GowlCrtMask *out);
const gchar *gowl_config_crt_mask_to_name (GowlCrtMask kind);

/* Scan lines down the raster, 0 for one per four output pixels. */
gint         gowl_config_get_crt_lines (GowlConfig *self);
/* Output pixels per phosphor triad, 0 to scale it to the output. */
gint         gowl_config_get_crt_mask_size (GowlConfig *self);
/* How the halation glow is built: how far the capture is shrunk before
 * it is blurred, and how many box passes it gets. */
gint         gowl_config_get_crt_glow_scale (GowlConfig *self);
gint         gowl_config_get_crt_glow_passes (GowlConfig *self);

/* 1/R of the faceplate with R in half screen widths, and the vertical
 * share of it --- 1 is a sphere, 0 is a cylinder, which is a Trinitron. */
gdouble      gowl_config_get_crt_curvature (GowlConfig *self);
gdouble      gowl_config_get_crt_curvature_y (GowlConfig *self);
/* How deep the dark glass between scan lines cuts, and the spot's width
 * at black and how much wider it gets at full white. */
gdouble      gowl_config_get_crt_scanline (GowlConfig *self);
gdouble      gowl_config_get_crt_beam (GowlConfig *self);
gdouble      gowl_config_get_crt_beam_bloom (GowlConfig *self);
/* Phosphor triad depth. */
gdouble      gowl_config_get_crt_mask (GowlConfig *self);
/* Halation: light that left the phosphor and came back out elsewhere. */
gdouble      gowl_config_get_crt_bloom (GowlConfig *self);
gdouble      gowl_config_get_crt_bloom_cut (GowlConfig *self);
/* The edges of the glass, the rim's radius, and how far the red and
 * blue guns miss at the corner in output pixels. */
gdouble      gowl_config_get_crt_vignette (GowlConfig *self);
gdouble      gowl_config_get_crt_corner (GowlConfig *self);
gdouble      gowl_config_get_crt_convergence (GowlConfig *self);
/* The slow bright bar drifting up a tired tube. */
gdouble      gowl_config_get_crt_hum (GowlConfig *self);
/* The tube's transfer exponent, and a gain to pay the vignette back. */
gdouble      gowl_config_get_crt_gamma (GowlConfig *self);
gdouble      gowl_config_get_crt_brightness (GowlConfig *self);

/* The three worth reaching without a config reload. */
void         gowl_config_set_crt_curvature (GowlConfig *self,
                                            gdouble curvature);
void         gowl_config_set_crt_scanline (GowlConfig *self, gdouble depth);
void         gowl_config_set_crt_mask (GowlConfig *self, gdouble depth);

/* --- Magnifier (modules/magnifier) ---
 *
 * Screen zoom: hold the modifier and scroll to magnify the whole output
 * around the pointer. */

gboolean     gowl_config_get_magnifier (GowlConfig *self);
/* How far in it will go, 1.0 (off) to 32.0. */
gdouble      gowl_config_get_magnifier_max (GowlConfig *self);
/* Multiplier per wheel click, 1.01 to 4.0. */
gdouble      gowl_config_get_magnifier_step (GowlConfig *self);
/* Milliseconds for the zoom and pan to catch up; 0 is instant. */
gint         gowl_config_get_magnifier_smoothing (GowlConfig *self);
/* Keep the pointer in view by panning the magnified image with it. */
gboolean     gowl_config_get_magnifier_follow_cursor (GowlConfig *self);
/* Linear sampling.  FALSE shows the actual pixels, which is what
 * somebody magnifying to inspect them wants. */
gboolean     gowl_config_get_magnifier_smooth (GowlConfig *self);
/* Modifier held to zoom with the wheel: "Super", "Alt", "Ctrl" or
 * "Shift".  A scroll the magnifier claims never reaches the client, so
 * this must be a combination applications do not use. */
const gchar *gowl_config_get_magnifier_modifier (GowlConfig *self);

/* --- Expo (modules/expo) ---
 *
 * All tags at once, as a grid of live thumbnails. */

gboolean     gowl_config_get_expo (GowlConfig *self);
/* Milliseconds to zoom out and back. */
gint         gowl_config_get_expo_duration (GowlConfig *self);
const gchar *gowl_config_get_expo_curve (GowlConfig *self);
/* Tags shown, 1..9.  Fewer means bigger tiles. */
gint         gowl_config_get_expo_tags (GowlConfig *self);
/* Columns in the grid; 0 chooses a near-square arrangement. */
gint         gowl_config_get_expo_columns (GowlConfig *self);
/* Gap between tiles as a fraction of a tile, 0.0 to 0.4. */
gdouble      gowl_config_get_expo_gap (GowlConfig *self);
/* Corner radius as a fraction of a tile, 0.0 to 0.3. */
gdouble      gowl_config_get_expo_corner (GowlConfig *self);
/* How much dimmer an unselected tag is, 0.0 to 1.0. */
gdouble      gowl_config_get_expo_dim (GowlConfig *self);
/* Hide tags with no windows on them. */
gboolean     gowl_config_get_expo_hide_empty (GowlConfig *self);
const gchar *gowl_config_get_expo_backdrop_color (GowlConfig *self);

/* --- Window switcher (modules/switcher) --- */

gboolean     gowl_config_get_switcher (GowlConfig *self);
/* Milliseconds to slide from one card to the next. */
gint         gowl_config_get_switcher_duration (GowlConfig *self);
const gchar *gowl_config_get_switcher_curve (GowlConfig *self);
/* Card width as a fraction of the output, 0.2 to 1.0. */
gdouble      gowl_config_get_switcher_scale (GowlConfig *self);
/* How far apart the cards sit, as a fraction of a card, 0.3 to 2.0. */
gdouble      gowl_config_get_switcher_spacing (GowlConfig *self);
/* Degrees the off-centre cards turn away, 0 to 80.  0 is a flat strip. */
gdouble      gowl_config_get_switcher_angle (GowlConfig *self);
/* Reflection under the cards, 0.0 to 1.0. */
gdouble      gowl_config_get_switcher_reflection (GowlConfig *self);
/* Show windows from every tag rather than only the visible ones. */
gboolean     gowl_config_get_switcher_all_tags (GowlConfig *self);
const gchar *gowl_config_get_switcher_backdrop_color (GowlConfig *self);

/* --- Blur and shadows (modules/blur) --- */

/* Blur the desktop behind translucent windows. */
gboolean     gowl_config_get_blur (GowlConfig *self);
/* How much smaller the blur is computed, 1 to 8.  Higher is cheaper and
 * softer. */
gint         gowl_config_get_blur_downscale (GowlConfig *self);
/* Box passes, 1 to 6.  More is smoother and slower. */
gint         gowl_config_get_blur_passes (GowlConfig *self);
/* Brightness applied to the blurred backdrop, 0.2 to 2.0. */
gdouble      gowl_config_get_blur_brightness (GowlConfig *self);
/* --- What shows through a translucent window (modules/blur,
 *     modules/liquidglass) ---
 *
 * The two modules draw into the same place in the same window's scene
 * tree, so they are alternatives rather than layers: one setting both of
 * them read is what makes `cycle-backdrop' a single key.  The older
 * boolean `blur' key is a different setting -- it switches the blur
 * module's backdrop off entirely, whatever style is selected. */

GowlBackdropStyle gowl_config_get_backdrop_style (GowlConfig *self);
void              gowl_config_set_backdrop_style (GowlConfig        *self,
                                                  GowlBackdropStyle  style);
/* (transfer none): the config spelling of @style, as `window-backdrop'
 * takes it and IPC reports it.  Static; do not free. */
const gchar *gowl_config_backdrop_style_name (GowlBackdropStyle style);
/* Parse a config spelling, case- and underscore-insensitively. */
gboolean     gowl_config_backdrop_style_from_name (const gchar       *name,
                                                   GowlBackdropStyle *out);

/* --- Liquid glass (modules/liquidglass) ---
 *
 * Lengths are LOGICAL pixels; the module scales them by the output's
 * scale.  See #GowlFxGlassParams in fx/gowl-fx.h, which each of these
 * feeds, for what they do optically. */

/* Width of the bent zone along the edge, 1 to 400.  Clamped to half the
 * short side at render time: past that the direction field the corners
 * are steered by turns inside out. */
gdouble      gowl_config_get_glass_bevel (GowlConfig *self);
/* Slab depth, 0 to 400.  This is what decides how far the edge pulls the
 * wallpaper, not the bevel. */
gdouble      gowl_config_get_glass_thickness (GowlConfig *self);
/* Cap on how fast the displacement decays, 0.2 to 4 px/px.  ABOVE 1 the
 * field folds and the wallpaper shows up twice along the rim, which is
 * where the liquid look comes from. */
gdouble      gowl_config_get_glass_slope (GowlConfig *self);
/* Bevel cross-section: "circle", "squircle" or "lip". */
const gchar *gowl_config_get_glass_shape (GowlConfig *self);
/* Chromatic aberration in PIXELS of channel separation, 0 to 8.  A
 * material constant, unrelated to how strong the lens is. */
gdouble      gowl_config_get_glass_dispersion (GowlConfig *self);
/* How much light the edge sends back, 0 to 4. */
gdouble      gowl_config_get_glass_rim (GowlConfig *self);
/* How much the edge darkens, 0 to 2. */
gdouble      gowl_config_get_glass_shade (GowlConfig *self);
/* How far the shading and the sheen reach, 0.5 to 64 px.  Absolute on
 * purpose; scaling it with the bevel turns a wide rim into a grey band. */
gdouble      gowl_config_get_glass_edge_width (GowlConfig *self);
/* Saturation inside the bevel ring, 0 to 3.  The centre is never
 * touched; below 1 cleans up the colour folding and dispersion muddy. */
gdouble      gowl_config_get_glass_saturation (GowlConfig *self);
/* How much of the UNFROSTED wallpaper the ring shows, 0 to 1.  Thick
 * glass diffuses and a lens does not, and the ring is the lens. */
gdouble      gowl_config_get_glass_clarity (GowlConfig *self);
/* How much of that clarity the FLAT MIDDLE keeps, 0 to 1.  At 0 the
 * middle is pure frost --- which is the blur module's job, and is what
 * made glass look like blur. */
gdouble      gowl_config_get_glass_centre_clarity (GowlConfig *self);
/* Whole-surface magnification, 0 to 0.5.  The slab is very slightly
 * domed rather than flat; a flat one cannot do anything to its own
 * middle at all. */
gdouble      gowl_config_get_glass_lens (GowlConfig *self);
/* Strength of the highlight the dome catches.  Does nothing without
 * `glass-lens': a flat surface has no slope to catch anything. */
gdouble      gowl_config_get_glass_sheen (GowlConfig *self);
/* Light direction in degrees: 0 straight above, positive clockwise. */
gdouble      gowl_config_get_glass_light (GowlConfig *self);
const gchar *gowl_config_get_glass_tint (GowlConfig *self);
/* Brightness applied to the glass, 0.2 to 2.0. */
gdouble      gowl_config_get_glass_brightness (GowlConfig *self);
/* Opacity of the glass itself, 0.0 to 1.0. */
gdouble      gowl_config_get_glass_opacity (GowlConfig *self);
/* How much smaller the frost is computed, 1 to 8, and how many box
 * passes, 1 to 6.  The frost is what the flat centre of the slab shows. */
gint         gowl_config_get_glass_frost (GowlConfig *self);
gint         gowl_config_get_glass_frost_passes (GowlConfig *self);

/* --- Liquid water (modules/liquidwater) ---
 *
 * `water-preset' names a whole tuned set --- "pool", "fountain", "pond",
 * "sea", "storm" --- and every getter below returns what that preset
 * says unless the config named an override for it.  The five spans what
 * the effect is for; the numbers in one only mean anything together, and
 * a pool's height over a sea's wavelength is not a calmer sea but a flat
 * pane with a slow wobble.
 *
 * Lengths are LOGICAL pixels, scaled by the output's scale at render
 * time. */

const gchar *gowl_config_get_water_preset (GowlConfig *self);
void         gowl_config_set_water_preset (GowlConfig *self,
                                           const gchar *name);
gboolean     gowl_config_water_preset_valid (const gchar *name);
/* (array zero-terminated=1) (transfer none): every preset name, for a
 * completion list.  Static; do not free. */
const gchar * const *gowl_config_water_preset_names (void);

/* One knob over the whole preset, 0 to 3.  Scales the wave height, the
 * choppiness, how far the water bends what is behind it and the foam ---
 * the four that together mean "how rough is it".  1.0 is the preset as
 * tuned. */
gdouble      gowl_config_get_water_intensity (GowlConfig *self);
void         gowl_config_set_water_intensity (GowlConfig *self,
                                              gdouble intensity);

/* Wave height in pixels.  What reaches the refraction is the SLOPE, so
 * this and `wavelength' together are what decide how much it bends. */
gdouble      gowl_config_get_water_amplitude (GowlConfig *self);
/* The longest wave's length in pixels; the finer octaves derive from it. */
gdouble      gowl_config_get_water_wavelength (GowlConfig *self);
/* 0 is a pure swell; towards 1 the troughs flatten and the crests
 * narrow, which is what wind does to one. */
gdouble      gowl_config_get_water_choppiness (GowlConfig *self);
/* How far the refracted ray travels before it reaches the wallpaper, in
 * pixels.  Runs to hundreds: the displacement is roughly this times a
 * quarter of the surface slope, so a shallow setting is no refraction at
 * all. */
gdouble      gowl_config_get_water_depth (GowlConfig *self);
/* How many expanding rings, 0 to 6.  A calm pool IS its ripples; a sea
 * has none. */
gdouble      gowl_config_get_water_drops (GowlConfig *self);
/* How tall those rings are, relative to the wave height.  Preset only. */
gdouble      gowl_config_get_water_drop_amp (GowlConfig *self);
/* How far from the window's edge the water calms, in pixels.  0 runs the
 * waves straight into the edge. */
gdouble      gowl_config_get_water_shore (GowlConfig *self);
/* The glint on the crests, and how tight it is (the latter preset only).
 * A surface that refracts but never catches the light reads as warped
 * glass, not as a liquid. */
gdouble      gowl_config_get_water_specular (GowlConfig *self);
gdouble      gowl_config_get_water_shine (GowlConfig *self);
/* Light gathered where the surface is concave --- computed from the
 * curvature, not painted, which is why it moves with the waves. */
gdouble      gowl_config_get_water_caustics (GowlConfig *self);
/* Whitecaps on the crests, 0 to 1. */
gdouble      gowl_config_get_water_foam (GowlConfig *self);
/* How much the surface reflects at grazing angles, 0 to 1. */
gdouble      gowl_config_get_water_fresnel (GowlConfig *self);
/* How fast it runs; 1.0 is the preset's own rate. */
gdouble      gowl_config_get_water_speed (GowlConfig *self);
/* How much of the tint the water takes out of the light.  Preset only. */
gdouble      gowl_config_get_water_absorption (GowlConfig *self);

/* How often the surface is redrawn, 0 to 144; 0 means every frame the
 * output offers.  This is the one effect that never settles, so it is
 * also the one with a frame rate. */
gint         gowl_config_get_water_fps (GowlConfig *self);
void         gowl_config_set_water_fps (GowlConfig *self, gint fps);
/* How much smaller than the window the surface is rendered, 1 to 4. */
gint         gowl_config_get_water_scale (GowlConfig *self);
const gchar *gowl_config_get_water_tint (GowlConfig *self);
/* How much of the UNFROSTED wallpaper shows through, 0 to 1. */
gdouble      gowl_config_get_water_clarity (GowlConfig *self);
gdouble      gowl_config_get_water_opacity (GowlConfig *self);
gdouble      gowl_config_get_water_brightness (GowlConfig *self);
/* Light direction in degrees: 0 straight above, positive clockwise. */
gdouble      gowl_config_get_water_light (GowlConfig *self);
/* How much smaller the frost is computed, 1 to 8, and how many box
 * passes, 1 to 6. */
gint         gowl_config_get_water_frost (GowlConfig *self);
gint         gowl_config_get_water_frost_passes (GowlConfig *self);

/* --- Liquid rain (modules/liquidrain) ---
 *
 * `rain-preset' names a whole tuned set --- "mist", "drizzle", "shower",
 * "downpour", "storm" --- and every getter below returns what that
 * preset says unless the config named an override for it.
 *
 * `rain-cell' is the ruler: a drop is between a tenth and a third of a
 * cell across, and most cells hold nothing.  Raising `rain-density'
 * without raising the cell gives a finer mist rather than heavier rain,
 * which is why the two are set together in a preset.
 *
 * Lengths are LOGICAL pixels, scaled by the output's scale at render
 * time. */

const gchar *gowl_config_get_rain_preset (GowlConfig *self);
void         gowl_config_set_rain_preset (GowlConfig *self,
                                          const gchar *name);
gboolean     gowl_config_rain_preset_valid (const gchar *name);
/* (array zero-terminated=1) (transfer none): every preset name, for a
 * completion list.  Static; do not free. */
const gchar * const *gowl_config_rain_preset_names (void);

/* One knob over the whole preset, 0 to 3.  Scales how many drops there
 * are, how many of them are running and how fast they fall --- the three
 * that together mean "how hard is it raining".  It deliberately leaves
 * the DROP SIZE alone: scaling that as well would not be heavier rain,
 * it would be the same rain on a smaller window.  1.0 is the preset as
 * tuned. */
gdouble      gowl_config_get_rain_intensity (GowlConfig *self);
void         gowl_config_set_rain_intensity (GowlConfig *self,
                                             gdouble intensity);

/* Pixels per cell of the fine resting-drop layer: the one number that
 * means "how big is the rain". */
gdouble      gowl_config_get_rain_cell (GowlConfig *self);
/* How many cells hold a drop at all, 0 to 1.  Well under half on
 * purpose --- a jittered grid reads as random only while it is sparse. */
gdouble      gowl_config_get_rain_density (GowlConfig *self);
/* How domed a drop is.  1 is a hemisphere; lower is a bead that has
 * spread out, higher is a marble. */
gdouble      gowl_config_get_rain_bulge (GowlConfig *self);
/* How far the refracted ray travels before it reaches the wallpaper, in
 * multiples of the drop's OWN RADIUS -- so it means the same thing to
 * the smallest drop as to the largest, and does not scale with the
 * render.  Around 2.5 turns what is behind a drop upside down, which is
 * the most recognisable thing a water drop does; below 1 merely shifts
 * it. */
gdouble      gowl_config_get_rain_depth (GowlConfig *self);
/* How many columns have a drop running down them, 0 to 1, and how wide
 * a column is in pixels. */
gdouble      gowl_config_get_rain_runs (GowlConfig *self);
gdouble      gowl_config_get_rain_run_width (GowlConfig *self);
/* How long the wet trail behind a running head is, in pixels. */
gdouble      gowl_config_get_rain_run_length (GowlConfig *self);
/* How much of that trail is left behind as residual drops, 0 to 1.  A
 * clean wet stripe is what a finger leaves; rain leaves beads. */
gdouble      gowl_config_get_rain_beads (GowlConfig *self);
/* How frosted the DRY pane is, 0 to 1.  The drops lift this, which is
 * the whole reason the effect does not look like the blur with spots
 * painted on it. */
gdouble      gowl_config_get_rain_fog (GowlConfig *self);
/* The glint on each drop, and how tight it is (the latter preset only). */
gdouble      gowl_config_get_rain_specular (GowlConfig *self);
gdouble      gowl_config_get_rain_shine (GowlConfig *self);
/* How much darker the edge of a drop is than its middle.  Preset only. */
gdouble      gowl_config_get_rain_rim (GowlConfig *self);
/* The ring a landing drop throws, 0 to 1. */
gdouble      gowl_config_get_rain_impact (GowlConfig *self);
/* How fast the running drops fall; 1.0 is the preset's own rate. */
gdouble      gowl_config_get_rain_speed (GowlConfig *self);

/* --- Bokeh: the blur module's other kernel ---
 *
 * `window-backdrop: bokeh' softens the same one output-sized picture of
 * the wallpaper with a DISC rather than a Gaussian, which is what a lens
 * does: an out-of-focus point of light becomes the shape of the
 * aperture, evenly filled and hard-edged.
 *
 * `bokeh-highlight' is the one that decides whether any of it is
 * visible.  A wallpaper has no values above 1.0, so the dynamic range a
 * real lens works with has to be put back by hand; at 0 this is a box
 * blur with hard edges. */
gdouble      gowl_config_get_bokeh_radius (GowlConfig *self);
void         gowl_config_set_bokeh_radius (GowlConfig *self, gdouble px);
gint         gowl_config_get_bokeh_downscale (GowlConfig *self);
void         gowl_config_set_bokeh_downscale (GowlConfig *self, gint n);
gint         gowl_config_get_bokeh_samples (GowlConfig *self);
void         gowl_config_set_bokeh_samples (GowlConfig *self, gint n);
/* Aperture blades; under 3 is a circle, which is a lens wide open. */
gint         gowl_config_get_bokeh_blades (GowlConfig *self);
void         gowl_config_set_bokeh_blades (GowlConfig *self, gint n);
gdouble      gowl_config_get_bokeh_rotation (GowlConfig *self);
void         gowl_config_set_bokeh_rotation (GowlConfig *self, gdouble deg);
gdouble      gowl_config_get_bokeh_highlight (GowlConfig *self);
void         gowl_config_set_bokeh_highlight (GowlConfig *self, gdouble k);
gdouble      gowl_config_get_bokeh_threshold (GowlConfig *self);
void         gowl_config_set_bokeh_threshold (GowlConfig *self, gdouble t);
/* Spherical aberration: how much brighter the rim of a disc is than its
 * middle.  0 is corrected glass; 1 is a soap-bubble bokeh. */
gdouble      gowl_config_get_bokeh_edge (GowlConfig *self);
void         gowl_config_set_bokeh_edge (GowlConfig *self, gdouble k);
gdouble      gowl_config_get_bokeh_brightness (GowlConfig *self);
void         gowl_config_set_bokeh_brightness (GowlConfig *self, gdouble k);

/* The storm.  `storm' as a backdrop style is this forced on over
 * whatever rain the config asks for; `rain-lightning' switches it on
 * for the plain `rain' style too.  The rate is the MEAN seconds between
 * strikes, not a fixed interval: the gaps are exponential around it. */
gboolean     gowl_config_get_rain_lightning (GowlConfig *self);
void         gowl_config_set_rain_lightning (GowlConfig *self, gboolean on);
gdouble      gowl_config_get_rain_lightning_rate (GowlConfig *self);
void         gowl_config_set_rain_lightning_rate (GowlConfig *self,
                                                  gdouble seconds);
gdouble      gowl_config_get_rain_lightning_power (GowlConfig *self);
void         gowl_config_set_rain_lightning_power (GowlConfig *self,
                                                   gdouble power);
/* How much of the tint the water takes out of the light, and how long a
 * resting drop lives in seconds.  Both preset only. */
gdouble      gowl_config_get_rain_absorption (GowlConfig *self);
gdouble      gowl_config_get_rain_life (GowlConfig *self);

/* How often the pane is redrawn, 0 to 144; 0 means every frame the
 * output offers. */
gint         gowl_config_get_rain_fps (GowlConfig *self);
void         gowl_config_set_rain_fps (GowlConfig *self, gint fps);
/* How much smaller than the window the rain is rendered, 1 to 4. */
gint         gowl_config_get_rain_scale (GowlConfig *self);
const gchar *gowl_config_get_rain_tint (GowlConfig *self);
/* How much of the frost a drop lifts, 0 to 1. */
gdouble      gowl_config_get_rain_clarity (GowlConfig *self);
gdouble      gowl_config_get_rain_opacity (GowlConfig *self);
gdouble      gowl_config_get_rain_brightness (GowlConfig *self);
/* Light direction in degrees: 0 straight above, positive clockwise. */
gdouble      gowl_config_get_rain_light (GowlConfig *self);
/* How much smaller the frost is computed, 1 to 8, and how many box
 * passes, 1 to 6. */
gint         gowl_config_get_rain_frost (GowlConfig *self);
gint         gowl_config_get_rain_frost_passes (GowlConfig *self);

/* --- Carbonation (modules/fizz) ---
 *
 * `fizz-preset' names a whole tuned set --- "flat", "sparkling", "soda",
 * "seltzer", "champagne" --- and every getter below returns what that
 * preset says unless the config named an override for it.  "seltzer" is
 * the shipped default, which is NOT the middle of that scale: a cola's
 * worth of bubbles reads as a slightly grubby pane until you know what
 * you are looking at.
 *
 * `fizz-site-width' is the ruler, not the cell.  What the eye counts in
 * a fizzy drink is TRAINS: files of bubbles streaming up from one point
 * on the glass.  So the number of nucleation sites across the window is
 * what "how carbonated" means, and the bubble size is a fraction of the
 * column rather than a length of its own.
 *
 * Lengths are LOGICAL pixels, scaled by the output's scale at render
 * time. */

const gchar *gowl_config_get_fizz_preset (GowlConfig *self);
void         gowl_config_set_fizz_preset (GowlConfig *self,
                                          const gchar *name);
gboolean     gowl_config_fizz_preset_valid (const gchar *name);
/* (array zero-terminated=1) (transfer none): every preset name, for a
 * completion list.  Static; do not free. */
const gchar * const *gowl_config_fizz_preset_names (void);

/* One knob over the whole preset, 0 to 3.  Scales how many sites there
 * are, how closely they emit, how many strays there are and how fast
 * they rise --- what together means "how carbonated is this".  It
 * deliberately leaves the BUBBLE SIZE alone: scaling that as well would
 * not be a fizzier drink, it would be the same drink in a smaller
 * glass.  1.0 is the preset as tuned. */
gdouble      gowl_config_get_fizz_intensity (GowlConfig *self);
void         gowl_config_set_fizz_intensity (GowlConfig *self,
                                             gdouble intensity);

/* Pixels per cell of the clinging-bubble lattice. */
gdouble      gowl_config_get_fizz_cell (GowlConfig *self);
/* A bubble's radius at release, as a fraction of its column.  Capped
 * against `fizz-growth' at render time: a bubble ends its rise
 * (1 + growth) times the size it started, and the column lookup has a
 * grown bubble of at most a third of a column in it. */
gdouble      gowl_config_get_fizz_bubble (GowlConfig *self);
/* How much bigger a bubble is at the top of the pane than at the
 * bottom.  0 is a bubble that does not grow; 1 doubles it.  It is also
 * what makes a train SPREAD as it rises, because rise speed goes as the
 * square of the radius. */
gdouble      gowl_config_get_fizz_growth (GowlConfig *self);
/* How many columns hold a nucleation site, 0 to 1, and how wide a
 * column is in pixels. */
gdouble      gowl_config_get_fizz_sites (GowlConfig *self);
gdouble      gowl_config_get_fizz_site_width (GowlConfig *self);
/* How closely a site emits, 0 to 1.  Quantised to a whole number of
 * bubbles per cycle inside the shader, which is what keeps a train
 * continuous when the clock wraps. */
gdouble      gowl_config_get_fizz_spacing (GowlConfig *self);
/* How many columns carry a loose bubble that came from no site. */
gdouble      gowl_config_get_fizz_stray (GowlConfig *self);
/* How many cells hold a bubble stuck to the glass, growing until it is
 * buoyant enough to let go. */
gdouble      gowl_config_get_fizz_cling (GowlConfig *self);
/* How far a bubble wanders sideways as it rises, in pixels.  Applied
 * only above the size at which a real bubble's straight path goes
 * unstable, so the small ones go up straight and the big ones zigzag. */
gdouble      gowl_config_get_fizz_wobble (GowlConfig *self);
/* The head at the top of the pane, 0 to 1, and how far down it reaches
 * in pixels. */
gdouble      gowl_config_get_fizz_foam (GowlConfig *self);
gdouble      gowl_config_get_fizz_foam_depth (GowlConfig *self);
/* How far the wallpaper is behind the pane, in multiples of a bubble's
 * OWN RADIUS.  A gas bubble in liquid is a DIVERGING lens, so unlike a
 * raindrop this never inverts however large it is --- it minifies,
 * which is what a bubble in a glass actually does. */
gdouble      gowl_config_get_fizz_depth (GowlConfig *self);
/* The silvered ring, 0 to 1.  Light inside the liquid meeting the
 * bubble past the critical angle is totally reflected, and for water
 * against air that is the outer QUARTER of the disc --- which is why
 * bubbles read as rings rather than as dots. */
gdouble      gowl_config_get_fizz_mirror (GowlConfig *self);
/* How cloudy the drink is, 0 to 1.  The bubbles lift it. */
gdouble      gowl_config_get_fizz_fog (GowlConfig *self);
/* The glint on each bubble, and how tight it is (the latter preset
 * only). */
gdouble      gowl_config_get_fizz_specular (GowlConfig *self);
gdouble      gowl_config_get_fizz_shine (GowlConfig *self);
/* How much darker the very edge of a bubble is.  Preset only. */
gdouble      gowl_config_get_fizz_rim (GowlConfig *self);
/* How fast the bubbles rise; 1.0 is the preset's own rate. */
gdouble      gowl_config_get_fizz_speed (GowlConfig *self);
/* How much of the tint the drink takes out of the light, and how long a
 * clinging bubble holds on in seconds.  Both preset only. */
gdouble      gowl_config_get_fizz_absorption (GowlConfig *self);
gdouble      gowl_config_get_fizz_cling_life (GowlConfig *self);

/* How often the pane is redrawn, 0 to 144; 0 means every frame the
 * output offers. */
gint         gowl_config_get_fizz_fps (GowlConfig *self);
void         gowl_config_set_fizz_fps (GowlConfig *self, gint fps);
/* How much smaller than the window the fizz is rendered, 1 to 4. */
gint         gowl_config_get_fizz_scale (GowlConfig *self);
const gchar *gowl_config_get_fizz_tint (GowlConfig *self);
/* How much of the cloudiness a bubble lifts, 0 to 1. */
gdouble      gowl_config_get_fizz_clarity (GowlConfig *self);
gdouble      gowl_config_get_fizz_opacity (GowlConfig *self);
gdouble      gowl_config_get_fizz_brightness (GowlConfig *self);
/* Light direction in degrees: 0 straight above, positive clockwise. */
gdouble      gowl_config_get_fizz_light (GowlConfig *self);
/* How much smaller the cloudiness is computed, 1 to 8, and how many box
 * passes, 1 to 6. */
gint         gowl_config_get_fizz_frost (GowlConfig *self);
gint         gowl_config_get_fizz_frost_passes (GowlConfig *self);

/* --- Falling leaves (modules/leaves) ---
 *
 * `leaves-preset' names a whole tuned set --- "turning", "autumn",
 * "peak", "blustery", "gale" --- and every getter below returns what
 * that preset says unless the config named an override for it.
 *
 * `leaves-leaf' is the ruler, and it is CAPPED against both
 * `leaves-column' and `leaves-cell' at render time: a blade wider than
 * about a third of its own column would be sliced off at the column
 * edge.  So asking for bigger leaves without widening the spacing
 * quietly gets smaller ones, which is exactly why the three move
 * together in a preset.
 *
 * Lengths are LOGICAL pixels, scaled by the output's scale at render
 * time. */

const gchar *gowl_config_get_leaves_preset (GowlConfig *self);
void         gowl_config_set_leaves_preset (GowlConfig *self,
                                            const gchar *name);
gboolean     gowl_config_leaves_preset_valid (const gchar *name);
/* (array zero-terminated=1) (transfer none): every preset name, for a
 * completion list.  Static; do not free. */
const gchar * const *gowl_config_leaves_preset_names (void);

/* One knob over the whole preset, 0 to 3.  Scales how many leaves are
 * falling, how many are stuck, how fast they come down and how hard it
 * blows.  It leaves the LEAF SIZE alone, for the reason the rain's
 * intensity leaves the drop size alone.  1.0 is the preset as tuned. */
gdouble      gowl_config_get_leaves_intensity (GowlConfig *self);
void         gowl_config_set_leaves_intensity (GowlConfig *self,
                                               gdouble intensity);

/* A leaf's radius in pixels, from the middle of the blade to the tip. */
gdouble      gowl_config_get_leaves_leaf (GowlConfig *self);
/* Pixels per cell of the stuck-leaf lattice, and how many of those
 * cells hold a leaf resting on the glass. */
gdouble      gowl_config_get_leaves_cell (GowlConfig *self);
gdouble      gowl_config_get_leaves_stuck (GowlConfig *self);
/* Pixels per column of the falling layer, and how many columns have a
 * leaf coming down them. */
gdouble      gowl_config_get_leaves_column (GowlConfig *self);
gdouble      gowl_config_get_leaves_falling (GowlConfig *self);
/* How far a falling leaf swings sideways, as a fraction of a column,
 * capped at 0.45 because the three-column lookup is worked out with
 * that number in it. */
gdouble      gowl_config_get_leaves_flutter (GowlConfig *self);
/* How fast a falling leaf turns over, in turns per fall.  A leaf
 * edge-on is a LINE, and that periodic collapse to nothing is the
 * clearest single sign that a thing on screen is a leaf. */
gdouble      gowl_config_get_leaves_tumble (GowlConfig *self);
/* The steady sideways drift in pixels per fall, and how far a gust
 * throws things on top of it. */
gdouble      gowl_config_get_leaves_wind (GowlConfig *self);
gdouble      gowl_config_get_leaves_gust (GowlConfig *self);
/* How hard and how often the wind gets up, 0 to 2.  Every leaf on
 * screen reads the same gust, which is what makes one look like one
 * gust rather than like each leaf deciding for itself. */
gdouble      gowl_config_get_leaves_gustiness (GowlConfig *self);
/* How much a leaf has dried and curled, 0 to 1.  A curled leaf touches
 * the glass only in the middle, which is what its shadow says. */
gdouble      gowl_config_get_leaves_curl (GowlConfig *self);
/* Strength of the venation, 0 to 1.  Drawn as ABSORPTION: a vein is
 * thicker tissue, so backlit it is darker than the blade. */
gdouble      gowl_config_get_leaves_veins (GowlConfig *self);
/* How much of the wallpaper comes through a leaf, 0 to 1.  A leaf on a
 * window is BACKLIT, which is why it glows rather than sitting there as
 * a brown shape. */
gdouble      gowl_config_get_leaves_translucency (GowlConfig *self);
/* How wet the leaves are; scales the specular, whose exponent is preset
 * only. */
gdouble      gowl_config_get_leaves_gloss (GowlConfig *self);
gdouble      gowl_config_get_leaves_shine (GowlConfig *self);
/* How dark the contact shadow under a stuck leaf is, 0 to 1. */
gdouble      gowl_config_get_leaves_shadow (GowlConfig *self);
/* How hazy the pane itself is, 0 to 1.  Low by default: the leaves are
 * the effect here, not the glass. */
gdouble      gowl_config_get_leaves_fog (GowlConfig *self);
/* How fast the leaves fall; 1.0 is the preset's own rate.  And how long
 * a leaf holds the glass in still air, in seconds. */
gdouble      gowl_config_get_leaves_speed (GowlConfig *self);
gdouble      gowl_config_get_leaves_tenure (GowlConfig *self);

/* How often the pane is redrawn, 0 to 144; 0 means every frame the
 * output offers. */
gint         gowl_config_get_leaves_fps (GowlConfig *self);
void         gowl_config_set_leaves_fps (GowlConfig *self, gint fps);
/* How much smaller than the window the leaves are rendered, 1 to 4. */
gint         gowl_config_get_leaves_scale (GowlConfig *self);
/* The three points of the autumn ramp: a leaf that has just turned, one
 * at its peak, and one that has been down a while.  Every leaf takes a
 * blend of them, so the fall is a family rather than confetti. */
const gchar *gowl_config_get_leaves_warm (GowlConfig *self);
const gchar *gowl_config_get_leaves_gold (GowlConfig *self);
const gchar *gowl_config_get_leaves_dry (GowlConfig *self);
gdouble      gowl_config_get_leaves_opacity (GowlConfig *self);
gdouble      gowl_config_get_leaves_brightness (GowlConfig *self);
/* Light direction in degrees: 0 straight above, positive clockwise. */
gdouble      gowl_config_get_leaves_light (GowlConfig *self);
/* How much smaller the haze is computed, 1 to 8, and how many box
 * passes, 1 to 6. */
gint         gowl_config_get_leaves_frost (GowlConfig *self);
gint         gowl_config_get_leaves_frost_passes (GowlConfig *self);

/* --- Snow (modules/snow) ---
 *
 * `snow-preset' names a whole tuned set --- "flurry", "light",
 * "steady", "heavy", "blizzard" --- and every getter below returns what
 * that preset says unless the config named an override for it.
 *
 * The presets are TWO scales at once: left to right it snows harder,
 * and left to right the pane gets colder.  `snow-melt' moves later,
 * `snow-ice' goes up and `snow-runs' goes down, because a flurry is a
 * warm window that turns what lands on it into water within seconds and
 * a blizzard is a cold one that keeps its crystals.
 *
 * `snow-flake' is the ruler, and it is capped against `snow-column' and
 * `snow-cell' at render time for the reason `leaves-leaf' is.
 *
 * Lengths are LOGICAL pixels, scaled by the output's scale at render
 * time. */

const gchar *gowl_config_get_snow_preset (GowlConfig *self);
void         gowl_config_set_snow_preset (GowlConfig *self,
                                          const gchar *name);
gboolean     gowl_config_snow_preset_valid (const gchar *name);
/* (array zero-terminated=1) (transfer none): every preset name, for a
 * completion list.  Static; do not free. */
const gchar * const *gowl_config_snow_preset_names (void);

/* One knob over the whole preset, 0 to 3.  Scales how many flakes are
 * falling, how many have settled and how fast they come down --- what
 * together means "how hard is it snowing".  It leaves the FLAKE SIZE
 * alone, for the reason the rain's intensity leaves the drop size
 * alone.  1.0 is the preset as tuned. */
gdouble      gowl_config_get_snow_intensity (GowlConfig *self);
void         gowl_config_set_snow_intensity (GowlConfig *self,
                                             gdouble intensity);

/* A falling flake's radius in pixels: the one number that means "how
 * big is the snow". */
gdouble      gowl_config_get_snow_flake (GowlConfig *self);
/* Pixels per cell of the settled lattice, and how many of those cells
 * hold a flake resting on the glass. */
gdouble      gowl_config_get_snow_cell (GowlConfig *self);
gdouble      gowl_config_get_snow_settled (GowlConfig *self);
/* Pixels per column of the falling layer, and how many columns have a
 * flake coming down them. */
gdouble      gowl_config_get_snow_column (GowlConfig *self);
gdouble      gowl_config_get_snow_falling (GowlConfig *self);
/* How dendritic a flake is, 0 to 1.  0 is a plain hexagonal plate, 1 a
 * stellar dendrite with side branches on every arm. */
gdouble      gowl_config_get_snow_arms (GowlConfig *self);
/* The steady sideways wind in pixels per fall, how far a flake wanders
 * on top of it as a fraction of a column (capped at 0.40, which the
 * three-column lookup is worked out with), and how fast it turns. */
gdouble      gowl_config_get_snow_drift (GowlConfig *self);
gdouble      gowl_config_get_snow_flutter (GowlConfig *self);
gdouble      gowl_config_get_snow_spin (GowlConfig *self);
/* Where in a settled flake's life the melt begins, 0 to 0.8.  0.45 is a
 * flake that sits for a while first; 0 is a warm pane. */
gdouble      gowl_config_get_snow_melt (GowlConfig *self);
/* How much smaller the water bead is than the flake it came from.  A
 * snowflake is mostly AIR, so this is severe on purpose: 0.35 is about
 * right and 1.0 is a flake that turns into a puddle its own size. */
gdouble      gowl_config_get_snow_shrink (GowlConfig *self);
/* How far the wallpaper is behind the pane, in bead radii --- the
 * rain's meaning exactly, because a melted flake IS a rain drop. */
gdouble      gowl_config_get_snow_depth (GowlConfig *self);
/* How many columns have melt-water running down them, how wide a column
 * is, and how long the trail behind a running bead is.  All smaller
 * than the rain's: this water came from one flake. */
gdouble      gowl_config_get_snow_runs (GowlConfig *self);
gdouble      gowl_config_get_snow_run_width (GowlConfig *self);
gdouble      gowl_config_get_snow_run_length (GowlConfig *self);
/* How much of a trail is left behind as residual drops, 0 to 1. */
gdouble      gowl_config_get_snow_beads (GowlConfig *self);
/* How much frost grows in from the edges of the pane, how fast it
 * creeps (0 never frosts) and how many pixels a feather is. */
gdouble      gowl_config_get_snow_ice (GowlConfig *self);
gdouble      gowl_config_get_snow_ice_rate (GowlConfig *self);
gdouble      gowl_config_get_snow_ice_scale (GowlConfig *self);
/* How much a crystal glitters, 0 to 2. */
gdouble      gowl_config_get_snow_sparkle (GowlConfig *self);
/* How frosted the bare pane is, 0 to 1.  Water beads lift it. */
gdouble      gowl_config_get_snow_fog (GowlConfig *self);
/* How much brighter a dry crystal is than the pane.  Snow does not
 * refract, it SCATTERS: a crystal is a bright diffusing patch, and
 * drawing it as a lens is the commonest way to get snow wrong. */
gdouble      gowl_config_get_snow_glow (GowlConfig *self);
/* The glint on a water bead, and how tight it is (the latter preset
 * only). */
gdouble      gowl_config_get_snow_specular (GowlConfig *self);
gdouble      gowl_config_get_snow_shine (GowlConfig *self);
/* How much darker the edge of a bead is than its middle.  Preset
 * only. */
gdouble      gowl_config_get_snow_rim (GowlConfig *self);
/* How fast the flakes fall; 1.0 is the preset's own rate. */
gdouble      gowl_config_get_snow_speed (GowlConfig *self);
/* How much of the tint the melt-water takes out of the light, and how
 * long a settled flake takes to land, sit, melt and run away, in
 * seconds.  Both preset only. */
gdouble      gowl_config_get_snow_absorption (GowlConfig *self);
gdouble      gowl_config_get_snow_life (GowlConfig *self);

/* How often the pane is redrawn, 0 to 144; 0 means every frame the
 * output offers. */
gint         gowl_config_get_snow_fps (GowlConfig *self);
void         gowl_config_set_snow_fps (GowlConfig *self, gint fps);
/* How much smaller than the window the snow is rendered, 1 to 4. */
gint         gowl_config_get_snow_scale (GowlConfig *self);
const gchar *gowl_config_get_snow_tint (GowlConfig *self);
/* How much of the frost a water bead lifts, 0 to 1. */
gdouble      gowl_config_get_snow_clarity (GowlConfig *self);
gdouble      gowl_config_get_snow_opacity (GowlConfig *self);
gdouble      gowl_config_get_snow_brightness (GowlConfig *self);
/* Light direction in degrees: 0 straight above, positive clockwise. */
gdouble      gowl_config_get_snow_light (GowlConfig *self);
/* How much smaller the frost is computed, 1 to 8, and how many box
 * passes, 1 to 6. */
gint         gowl_config_get_snow_frost (GowlConfig *self);
gint         gowl_config_get_snow_frost_passes (GowlConfig *self);


/* --- The soap film, the embers, the submerged view and the dew ---
 *
 * Four animated backdrops, and the same arrangement as the rain, the
 * fizz, the leaves and the snow before them: `<fx>-preset' names a whole
 * tuned set, `<fx>-intensity' scales how much of it is happening, and
 * every other key OVERRIDES one number of the preset.  A key left out is
 * not a key set to a default -- it is a key the preset still owns.
 *
 * `soap'       thin-film interference.  `soap-thickness' is in
 *              NANOMETRES and is the whole effect: the colour of a pixel
 *              is 4 R0 sin^2(2 pi n d / lambda) for the local d, so the
 *              thickness decides how many bands are stacked up the pane.
 *              `soap-gain' amplifies a real nine percent into something
 *              visible behind a window.
 *
 * `embers'     `embers-temperature' is in KELVIN and is the palette: the
 *              colour is the Planckian locus and the brightness is its
 *              FOURTH power, so this is a far stronger knob than it
 *              looks.  `embers-haze' is the shimmer of hot air, which is
 *              a domain warp and not a refraction.
 *
 * `submerged'  `submerged-depth' is in METRES and everything about the
 *              colour follows from it through the three
 *              `submerged-extinction-*' coefficients.  There is no blue
 *              tint anywhere in the effect: red is absorbed about twenty
 *              times faster than blue and that is where it comes from.
 *
 * `dew'        an orb web.  `dew-spacing' is the Rayleigh-Plateau
 *              wavelength -- a coated fibre does not stay coated, it
 *              breaks into a regular string of drops -- and `dew-depth'
 *              is in a drop's own radii, past 2 of which a bead turns
 *              what is behind it upside down.
 */

gboolean     gowl_config_soap_preset_valid (const gchar *name);
const gchar * const *gowl_config_soap_preset_names (void);
const gchar *gowl_config_get_soap_preset (GowlConfig *self);
void         gowl_config_set_soap_preset (GowlConfig *self,
                                        const gchar *name);
gdouble      gowl_config_get_soap_intensity (GowlConfig *self);
const gchar *gowl_config_get_soap_tint (GowlConfig *self);
gdouble      gowl_config_get_soap_clarity (GowlConfig *self);
gdouble      gowl_config_get_soap_opacity (GowlConfig *self);
gdouble      gowl_config_get_soap_brightness (GowlConfig *self);
gdouble      gowl_config_get_soap_light (GowlConfig *self);
gint         gowl_config_get_soap_fps (GowlConfig *self);
gint         gowl_config_get_soap_scale (GowlConfig *self);
gint         gowl_config_get_soap_frost (GowlConfig *self);
gint         gowl_config_get_soap_frost_passes (GowlConfig *self);
gdouble      gowl_config_get_soap_thickness (GowlConfig *self);
gdouble      gowl_config_get_soap_thin (GowlConfig *self);
gdouble      gowl_config_get_soap_drain (GowlConfig *self);
gdouble      gowl_config_get_soap_turbulence (GowlConfig *self);
gdouble      gowl_config_get_soap_swirl (GowlConfig *self);
gdouble      gowl_config_get_soap_index (GowlConfig *self);
gdouble      gowl_config_get_soap_gain (GowlConfig *self);
gdouble      gowl_config_get_soap_sheen (GowlConfig *self);
gdouble      gowl_config_get_soap_wedge (GowlConfig *self);
gdouble      gowl_config_get_soap_pop (GowlConfig *self);
gdouble      gowl_config_get_soap_meniscus (GowlConfig *self);
gdouble      gowl_config_get_soap_fog (GowlConfig *self);
gdouble      gowl_config_get_soap_speed (GowlConfig *self);
gdouble      gowl_config_get_soap_life (GowlConfig *self);

gboolean     gowl_config_embers_preset_valid (const gchar *name);
const gchar * const *gowl_config_embers_preset_names (void);
const gchar *gowl_config_get_embers_preset (GowlConfig *self);
void         gowl_config_set_embers_preset (GowlConfig *self,
                                        const gchar *name);
gdouble      gowl_config_get_embers_intensity (GowlConfig *self);
const gchar *gowl_config_get_embers_tint (GowlConfig *self);
gdouble      gowl_config_get_embers_clarity (GowlConfig *self);
gdouble      gowl_config_get_embers_opacity (GowlConfig *self);
gdouble      gowl_config_get_embers_brightness (GowlConfig *self);
gint         gowl_config_get_embers_fps (GowlConfig *self);
gint         gowl_config_get_embers_scale (GowlConfig *self);
gint         gowl_config_get_embers_frost (GowlConfig *self);
gint         gowl_config_get_embers_frost_passes (GowlConfig *self);
gdouble      gowl_config_get_embers_column (GowlConfig *self);
gdouble      gowl_config_get_embers_density (GowlConfig *self);
gdouble      gowl_config_get_embers_ember (GowlConfig *self);
gdouble      gowl_config_get_embers_spacing (GowlConfig *self);
gdouble      gowl_config_get_embers_sway (GowlConfig *self);
gdouble      gowl_config_get_embers_drag (GowlConfig *self);
gdouble      gowl_config_get_embers_temperature (GowlConfig *self);
gdouble      gowl_config_get_embers_cool (GowlConfig *self);
gdouble      gowl_config_get_embers_flicker (GowlConfig *self);
gdouble      gowl_config_get_embers_ash (GowlConfig *self);
gdouble      gowl_config_get_embers_glow (GowlConfig *self);
gdouble      gowl_config_get_embers_hearth (GowlConfig *self);
gdouble      gowl_config_get_embers_haze (GowlConfig *self);
gdouble      gowl_config_get_embers_haze_scale (GowlConfig *self);
gdouble      gowl_config_get_embers_fog (GowlConfig *self);
gdouble      gowl_config_get_embers_speed (GowlConfig *self);

gboolean     gowl_config_submerged_preset_valid (const gchar *name);
const gchar * const *gowl_config_submerged_preset_names (void);
const gchar *gowl_config_get_submerged_preset (GowlConfig *self);
void         gowl_config_set_submerged_preset (GowlConfig *self,
                                        const gchar *name);
gdouble      gowl_config_get_submerged_intensity (GowlConfig *self);
const gchar *gowl_config_get_submerged_water (GowlConfig *self);
gdouble      gowl_config_get_submerged_clarity (GowlConfig *self);
gdouble      gowl_config_get_submerged_opacity (GowlConfig *self);
gdouble      gowl_config_get_submerged_brightness (GowlConfig *self);
gint         gowl_config_get_submerged_fps (GowlConfig *self);
gint         gowl_config_get_submerged_scale (GowlConfig *self);
gint         gowl_config_get_submerged_frost (GowlConfig *self);
gint         gowl_config_get_submerged_frost_passes (GowlConfig *self);
gdouble      gowl_config_get_submerged_depth (GowlConfig *self);
gdouble      gowl_config_get_submerged_extinction_r (GowlConfig *self);
gdouble      gowl_config_get_submerged_extinction_g (GowlConfig *self);
gdouble      gowl_config_get_submerged_extinction_b (GowlConfig *self);
gdouble      gowl_config_get_submerged_murk (GowlConfig *self);
gdouble      gowl_config_get_submerged_caustics (GowlConfig *self);
gdouble      gowl_config_get_submerged_caustic_scale (GowlConfig *self);
gdouble      gowl_config_get_submerged_shafts (GowlConfig *self);
gdouble      gowl_config_get_submerged_shaft_lean (GowlConfig *self);
gdouble      gowl_config_get_submerged_motes (GowlConfig *self);
gdouble      gowl_config_get_submerged_mote_size (GowlConfig *self);
gdouble      gowl_config_get_submerged_surface (GowlConfig *self);
gdouble      gowl_config_get_submerged_sway (GowlConfig *self);
gdouble      gowl_config_get_submerged_fog (GowlConfig *self);
gdouble      gowl_config_get_submerged_speed (GowlConfig *self);
gdouble      gowl_config_get_submerged_drift (GowlConfig *self);

gboolean     gowl_config_dew_preset_valid (const gchar *name);
const gchar * const *gowl_config_dew_preset_names (void);
const gchar *gowl_config_get_dew_preset (GowlConfig *self);
void         gowl_config_set_dew_preset (GowlConfig *self,
                                        const gchar *name);
gdouble      gowl_config_get_dew_intensity (GowlConfig *self);
const gchar *gowl_config_get_dew_tint (GowlConfig *self);
gdouble      gowl_config_get_dew_clarity (GowlConfig *self);
gdouble      gowl_config_get_dew_opacity (GowlConfig *self);
gdouble      gowl_config_get_dew_brightness (GowlConfig *self);
gdouble      gowl_config_get_dew_light (GowlConfig *self);
gint         gowl_config_get_dew_fps (GowlConfig *self);
gint         gowl_config_get_dew_scale (GowlConfig *self);
gint         gowl_config_get_dew_frost (GowlConfig *self);
gint         gowl_config_get_dew_frost_passes (GowlConfig *self);
gdouble      gowl_config_get_dew_radials (GowlConfig *self);
gdouble      gowl_config_get_dew_pitch (GowlConfig *self);
gdouble      gowl_config_get_dew_thread (GowlConfig *self);
gdouble      gowl_config_get_dew_drop (GowlConfig *self);
gdouble      gowl_config_get_dew_spacing (GowlConfig *self);
gdouble      gowl_config_get_dew_sag (GowlConfig *self);
gdouble      gowl_config_get_dew_depth (GowlConfig *self);
gdouble      gowl_config_get_dew_bulge (GowlConfig *self);
gdouble      gowl_config_get_dew_silk (GowlConfig *self);
gdouble      gowl_config_get_dew_glint (GowlConfig *self);
gdouble      gowl_config_get_dew_shine (GowlConfig *self);
gdouble      gowl_config_get_dew_rim (GowlConfig *self);
gdouble      gowl_config_get_dew_sway (GowlConfig *self);
gdouble      gowl_config_get_dew_fog (GowlConfig *self);
gdouble      gowl_config_get_dew_speed (GowlConfig *self);


void         gowl_config_set_soap_intensity (GowlConfig *self,
                                             gdouble intensity);
void         gowl_config_set_soap_fps (GowlConfig *self, gint fps);
void         gowl_config_set_soap_scale (GowlConfig *self, gint scale);
void         gowl_config_set_embers_intensity (GowlConfig *self,
                                             gdouble intensity);
void         gowl_config_set_embers_fps (GowlConfig *self, gint fps);
void         gowl_config_set_embers_scale (GowlConfig *self, gint scale);
void         gowl_config_set_submerged_intensity (GowlConfig *self,
                                             gdouble intensity);
void         gowl_config_set_submerged_fps (GowlConfig *self, gint fps);
void         gowl_config_set_submerged_scale (GowlConfig *self, gint scale);
void         gowl_config_set_dew_intensity (GowlConfig *self,
                                             gdouble intensity);
void         gowl_config_set_dew_fps (GowlConfig *self, gint fps);
void         gowl_config_set_dew_scale (GowlConfig *self, gint scale);

/* --- Window hints (modules/hints) ---
 *
 * The overlay that puts a letter on every visible window, tmux's
 * `C-b q' for a compositor.  Lengths are LOGICAL pixels.
 *
 * `hints-keys' does double duty: it is the alphabet, and its LENGTH is
 * what decides whether labels are one character or two.  The overlay
 * uses single keys while the alphabet is long enough for the windows on
 * screen and pairs once it is not, so a longer alphabet is how somebody
 * with a great many windows keeps one-key hints. */

/* The alphabet, home row first.  Matched case-insensitively and stored
 * lowercase. */
const gchar *gowl_config_get_hints_keys (GowlConfig *self);
void         gowl_config_set_hints_keys (GowlConfig *self,
                                         const gchar *keys);
/* Whether @keys can label windows at all: at least two characters, all
 * printable ASCII, none repeated.  A repeat would give two windows the
 * same label and leave one of them unreachable. */
gboolean     gowl_config_hints_keys_valid (const gchar *keys);

/* The badge colours, as a comma-separated list of PALETTE NAMES rather
 * than hex, so the overlay follows whatever flavour is configured.
 * Cycled when there are more windows than colours. */
const gchar *gowl_config_get_hints_colors (GowlConfig *self);
void         gowl_config_set_hints_colors (GowlConfig *self,
                                           const gchar *colors);

/* How long the overlay stays up with no keystroke, in milliseconds; 0
 * waits.  0 rather than tmux's 1000 on purpose: every key is swallowed
 * while it is up, so waiting costs nothing and labels that vanish while
 * somebody is still reading them do. */
gint         gowl_config_get_hints_timeout (GowlConfig *self);
void         gowl_config_set_hints_timeout (GowlConfig *self, gint ms);

/* The badge diameter in logical pixels, 16 to 512.  Capped against the
 * window at render time, so a small window still shows a legible
 * letter. */
gint         gowl_config_get_hints_size (GowlConfig *self);
/* The coloured border around a labelled window, 0 to 32. */
gint         gowl_config_get_hints_border_width (GowlConfig *self);
/* How far the window's own content is dimmed under the overlay, 0 to
 * 1. */
gdouble      gowl_config_get_hints_scrim (GowlConfig *self);

/* Whether choosing a window also moves the pointer into it.  On by
 * default because `sloppyfocus' is: focusing a window across the desk
 * and leaving the cursor behind means the next nudge of the mouse hands
 * focus straight back to whatever it was sitting over. */
gboolean     gowl_config_get_hints_warp_pointer (GowlConfig *self);
void         gowl_config_set_hints_warp_pointer (GowlConfig *self,
                                                 gboolean warp);

/* Whether to label only the focused output's windows.  Off by default:
 * reaching a window on ANOTHER screen in one keystroke is most of what
 * the overlay is for. */
gboolean     gowl_config_get_hints_current_output (GowlConfig *self);

/* --- Windows that get no effects ---
 *
 * A comma-separated list of app_ids and process names, matched
 * case-insensitively against the window's app_id and against the
 * command name of its process AND EVERY ANCESTOR -- so naming a
 * launcher covers everything it launches.
 *
 * It ADDS to a built-in list (`steam', `steamwebhelper',
 * `mutter-devkit') which cannot be configured away, and it is not the
 * only way in: `GOWL_NO_FX=1' in a process's environment does the same
 * thing for that process and its children with no config at all.  See
 * src/util/gowl-fx-optout.c.  Empty by default. */
const gchar *gowl_config_get_no_fx_apps (GowlConfig *self);
void         gowl_config_set_no_fx_apps (GowlConfig *self,
                                         const gchar *apps);

/* --- HDR ---
 *
 * Two decisions, and they are not the same one.
 *
 * A PQ signal carries ABSOLUTE luminance, so SDR content has to be
 * re-encoded into it -- wlroots does that in the renderer, and only its
 * Vulkan renderer implements it.  Under the GLES2 renderer gowl needs
 * for its effects, sRGB code values reach the panel unconverted inside a
 * PQ signal: every white pixel becomes a request for ten thousand
 * candelas, and the panel runs at its peak.
 *
 * `hdr-unmanaged' is whether HDR may be switched ON anyway.  TRUE by
 * default: the KMS half really does work, the panel really does go into
 * PQ, and what is missing is worth being told about rather than being
 * prevented from having.  Set it false to have gowl refuse instead. */
gboolean     gowl_config_get_hdr_unmanaged (GowlConfig *self);

/* `hdr-advertise-pq' is whether to also tell CLIENTS that PQ and BT.2020
 * content is accepted.  FALSE by default, and this is the one that has
 * to stay off: a client that believes it encodes itself correctly for
 * the output -- Chromium does -- is then the only correctly scaled thing
 * on a screen where everything else is passed through at the panel's
 * peak, which reads as that client having gone dark.
 *
 * Turn it on for a player that encodes PQ itself, and expect it to look
 * darker than the desktop around it. */
gboolean     gowl_config_get_hdr_advertise_pq (GowlConfig *self);

/* Where SDR diffuse white lands in the HDR signal, in cd/m2 (40 to 600,
 * default 203 -- ITU-R BT.2408's reference white).
 *
 * This is the number that decides whether an HDR desktop idles or runs
 * the panel at its peak, and on an HDR output it is also the only honest
 * brightness control there is: the backlight does nothing in PQ, so this
 * is what "make the desktop dimmer" means. */
/* Whether gowl encodes the desktop for PQ itself where the renderer
 * cannot (default true), and what bit depth to drive HDR at -- 0 asks
 * for ten and settles for eight, 8 never asks (default 0).
 *
 * Both exist to be turned off.  An HDR output that comes out wrong has
 * two causes that look identical on the glass -- the encode getting it
 * wrong, and the panel making a mess of a 10-bit link it nominally
 * accepted -- and taking each out of the picture is the only way to find
 * out which. */
gboolean     gowl_config_get_hdr_encode (GowlConfig *self);
void         gowl_config_set_hdr_encode (GowlConfig *self, gboolean encode);
gint         gowl_config_get_hdr_bpc (GowlConfig *self);

gdouble      gowl_config_get_hdr_sdr_white (GowlConfig *self);
void         gowl_config_set_hdr_sdr_white (GowlConfig *self, gdouble nits);

/* Drop shadows under windows. */
gboolean     gowl_config_get_shadow (GowlConfig *self);
/* Shadow softness in pixels, 0 to 128. */
gint         gowl_config_get_shadow_radius (GowlConfig *self);
/* Shadow opacity, 0.0 to 1.0. */
gdouble      gowl_config_get_shadow_opacity (GowlConfig *self);
/* How far the shadow is pushed down and right, in pixels. */
gint         gowl_config_get_shadow_offset_x (GowlConfig *self);
gint         gowl_config_get_shadow_offset_y (GowlConfig *self);
const gchar *gowl_config_get_shadow_color (GowlConfig *self);

/* Per-tag settings (per-tag wallpaper, expo) are kept for the first
 * nine tags, and anything keyed by tag that way is sized by this rather
 * than by a literal.  The tags themselves follow `tag-count' (up to
 * GOWL_MAX_TAGS; gowl_compositor_get_tag_mask()). */
#define GOWL_CONFIG_MAX_TAGS 9

/* --- Per-tag wallpaper (modules/wallpaper) ---
 *
 * `wallpaper' remains the one every tag uses; these override it for
 * individual tags, so an existing config keeps working untouched. */

/* (transfer none) (nullable): path configured for @tag (1-based), or
 * %NULL to use the default wallpaper. */
const gchar *gowl_config_get_wallpaper_for_tag (GowlConfig *self, gint tag);
/* Whether any per-tag wallpaper is configured at all. */
gboolean     gowl_config_has_tag_wallpapers (GowlConfig *self);
/* Milliseconds to cross-fade between wallpapers; 0 cuts. */
gint         gowl_config_get_wallpaper_fade (GowlConfig *self);

/* --- Locking ---
 *
 * `lock-command' is the program that draws the lock screen and takes
 * the password.  It is a separate program on purpose, exactly as i3lock
 * and swaylock are: it holds the password and it dlopens PAM modules,
 * neither of which belongs inside a compositor -- and under
 * `cmacs --gowl' the compositor is the editor, with an Elisp evaluator,
 * an MCP server and a D-Bus interface in the same address space.
 *
 * It speaks ext-session-lock-v1, which is what makes the arrangement
 * safe rather than merely tidy: the session stays locked if the lock
 * program dies, and the compositor restarts it.  Setting it to the
 * empty string falls back to the in-process `screenlock' module.
 *
 * `lock-on-suspend' takes a logind delay inhibitor and locks the screen
 * before the machine sleeps, so the lid closing or `systemctl suspend'
 * never leaves an unlocked desktop to wake up to.
 *
 * YAML:
 *   lock-command: "gowl-lock"
 *   lock-on-suspend: true
 */
#define GOWL_CONFIG_DEFAULT_LOCK_COMMAND    "gowl-lock"
#define GOWL_CONFIG_DEFAULT_LOCK_ON_SUSPEND TRUE

const gchar *gowl_config_get_lock_command     (GowlConfig  *self);
void         gowl_config_set_lock_command     (GowlConfig  *self,
                                               const gchar *command);
gboolean     gowl_config_get_lock_on_suspend  (GowlConfig  *self);
void         gowl_config_set_lock_on_suspend  (GowlConfig  *self,
                                               gboolean     enable);

/* --- Per-output wallpaper (modules/wallpaper) ---
 *
 * A 21:9 desk monitor and a 16:9 laptop panel cannot honestly share one
 * picture: `fill' centre-crops a third off the 16:9 image to cover the
 * ultrawide, and `fit' letterboxes it the other way round.  An entry
 * here gives one output a picture of its own, and optionally a scaling
 * mode of its own, so each screen shows something drawn for its shape.
 *
 * Keys are the same output keys `monitors:` takes: a connector name
 * ("DP-1"), "Make Model", "Make Model Serial", or "*".  Precedence is
 * likewise the same -- connector name or serial beats make/model, which
 * beats the wildcard.
 *
 * YAML:
 *   wallpaper-outputs:
 *     "DP-1": "~/Pictures/ultrawide.png"
 *     "eDP-1": { path: "~/Pictures/laptop.png", mode: fit }
 *
 * Precedence in the module is output, then tag, then the global
 * `wallpaper'.  An output entry is about the SHAPE of a screen, which
 * does not change when the tag does. */

/**
 * GowlWallpaperOutput:
 * @path: the picture this output shows
 * @mode: (nullable): its scaling mode, or %NULL for the module's
 *
 * One `wallpaper-outputs:` entry.
 */
typedef struct {
	gchar *path;
	gchar *mode;
} GowlWallpaperOutput;

void         gowl_config_set_wallpaper_output    (GowlConfig  *self,
                                                  const gchar *key,
                                                  const gchar *path,
                                                  const gchar *mode);
const GowlWallpaperOutput *
             gowl_config_lookup_wallpaper_output (GowlConfig  *self,
                                                  const gchar *name,
                                                  const gchar *make,
                                                  const gchar *model,
                                                  const gchar *serial);
/* Whether any per-output wallpaper is configured at all. */
gboolean     gowl_config_has_output_wallpapers   (GowlConfig *self);

/* --- Palette --- */

GowlPalette * gowl_config_get_palette       (GowlConfig  *self);
const gchar * gowl_config_get_palette_name  (GowlConfig  *self);
void          gowl_config_set_palette_name  (GowlConfig  *self,
                                              const gchar *name);
void          gowl_config_set_palette_color (GowlConfig  *self,
                                              const gchar *name,
                                              const gchar *hex);
gchar *       gowl_config_resolve_color     (GowlConfig  *self,
                                              const gchar *spec);

G_END_DECLS

#endif /* GOWL_CONFIG_H */
