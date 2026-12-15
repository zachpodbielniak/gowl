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

#ifndef GOWL_ENUMS_H
#define GOWL_ENUMS_H

#include <glib-object.h>

G_BEGIN_DECLS

/* --- GowlHookPoint --- */

/**
 * GowlHookPoint:
 * @GOWL_HOOK_POINT_STARTUP: Fired once after compositor initialization.
 * @GOWL_HOOK_POINT_SHUTDOWN: Fired once before compositor teardown.
 * @GOWL_HOOK_POINT_CONFIG_RELOAD: Fired when the configuration is reloaded.
 * @GOWL_HOOK_POINT_KEY_PRESS: Fired on keyboard key press.
 * @GOWL_HOOK_POINT_KEY_RELEASE: Fired on keyboard key release.
 * @GOWL_HOOK_POINT_BUTTON_PRESS: Fired on pointer button press.
 * @GOWL_HOOK_POINT_BUTTON_RELEASE: Fired on pointer button release.
 * @GOWL_HOOK_POINT_POINTER_MOTION: Fired on pointer motion.
 * @GOWL_HOOK_POINT_POINTER_AXIS: Fired on pointer axis (scroll).
 * @GOWL_HOOK_POINT_CLIENT_NEW: Fired when a new client surface is created.
 * @GOWL_HOOK_POINT_CLIENT_MAP: Fired when a client surface is mapped.
 * @GOWL_HOOK_POINT_CLIENT_UNMAP: Fired when a client surface is unmapped.
 * @GOWL_HOOK_POINT_CLIENT_DESTROY: Fired when a client is destroyed.
 * @GOWL_HOOK_POINT_CLIENT_FOCUS: Fired when a client gains focus.
 * @GOWL_HOOK_POINT_CLIENT_UNFOCUS: Fired when a client loses focus.
 * @GOWL_HOOK_POINT_CLIENT_SET_TITLE: Fired when a client title changes.
 * @GOWL_HOOK_POINT_CLIENT_SET_APP_ID: Fired when a client app_id changes.
 * @GOWL_HOOK_POINT_CLIENT_REQUEST_FULLSCREEN: Fired on fullscreen request.
 * @GOWL_HOOK_POINT_LAYOUT_ARRANGE: Fired when layout arrangement occurs.
 * @GOWL_HOOK_POINT_LAYOUT_CHANGE: Fired when the active layout changes.
 * @GOWL_HOOK_POINT_TAG_VIEW: Fired when a tag view changes.
 * @GOWL_HOOK_POINT_TAG_CHANGE: Fired when tag assignment changes.
 * @GOWL_HOOK_POINT_MONITOR_NEW: Fired when a new monitor is connected.
 * @GOWL_HOOK_POINT_MONITOR_DESTROY: Fired when a monitor is disconnected.
 * @GOWL_HOOK_POINT_MONITOR_FRAME: Fired on each monitor frame render.
 * @GOWL_HOOK_POINT_FOCUS_STACK: Fired when focus stack order changes.
 * @GOWL_HOOK_POINT_FOCUS_MONITOR: Fired when focus moves between monitors.
 * @GOWL_HOOK_POINT_CLIENT_PLACE: Fired when a client is being placed.
 * @GOWL_HOOK_POINT_CLIENT_DECORATE: Fired when client decoration is applied.
 * @GOWL_HOOK_POINT_CLIENT_RULE_MATCH: Fired when a client matches a rule.
 * @GOWL_HOOK_POINT_IDLE: Fired when the idle timeout is reached.
 * @GOWL_HOOK_POINT_RESUME: Fired when activity resumes after idle.
 * @GOWL_HOOK_POINT_LOCK: Fired when the session is locked.
 * @GOWL_HOOK_POINT_UNLOCK: Fired when the session is unlocked.
 * @GOWL_HOOK_POINT_IPC_COMMAND: Fired when an IPC command is received.
 * @GOWL_HOOK_POINT_LAYER_NEW: Fired when a new layer surface is created.
 * @GOWL_HOOK_POINT_LAYER_MAP: Fired when a layer surface is mapped.
 * @GOWL_HOOK_POINT_LAYER_UNMAP: Fired when a layer surface is unmapped.
 * @GOWL_HOOK_POINT_LAYER_DESTROY: Fired when a layer surface is destroyed.
 * @GOWL_HOOK_POINT_BAR_RENDER: Fired when the bar is being rendered.
 * @GOWL_HOOK_POINT_LAST: Sentinel value; total number of hook points.
 *
 * Enumeration of compositor hook points that modules can subscribe to.
 */
typedef enum {
	GOWL_HOOK_POINT_STARTUP,
	GOWL_HOOK_POINT_SHUTDOWN,
	GOWL_HOOK_POINT_CONFIG_RELOAD,
	GOWL_HOOK_POINT_KEY_PRESS,
	GOWL_HOOK_POINT_KEY_RELEASE,
	GOWL_HOOK_POINT_BUTTON_PRESS,
	GOWL_HOOK_POINT_BUTTON_RELEASE,
	GOWL_HOOK_POINT_POINTER_MOTION,
	GOWL_HOOK_POINT_POINTER_AXIS,
	GOWL_HOOK_POINT_CLIENT_NEW,
	GOWL_HOOK_POINT_CLIENT_MAP,
	GOWL_HOOK_POINT_CLIENT_UNMAP,
	GOWL_HOOK_POINT_CLIENT_DESTROY,
	GOWL_HOOK_POINT_CLIENT_FOCUS,
	GOWL_HOOK_POINT_CLIENT_UNFOCUS,
	GOWL_HOOK_POINT_CLIENT_SET_TITLE,
	GOWL_HOOK_POINT_CLIENT_SET_APP_ID,
	GOWL_HOOK_POINT_CLIENT_REQUEST_FULLSCREEN,
	GOWL_HOOK_POINT_LAYOUT_ARRANGE,
	GOWL_HOOK_POINT_LAYOUT_CHANGE,
	GOWL_HOOK_POINT_TAG_VIEW,
	GOWL_HOOK_POINT_TAG_CHANGE,
	GOWL_HOOK_POINT_MONITOR_NEW,
	GOWL_HOOK_POINT_MONITOR_DESTROY,
	GOWL_HOOK_POINT_MONITOR_FRAME,
	GOWL_HOOK_POINT_FOCUS_STACK,
	GOWL_HOOK_POINT_FOCUS_MONITOR,
	GOWL_HOOK_POINT_CLIENT_PLACE,
	GOWL_HOOK_POINT_CLIENT_DECORATE,
	GOWL_HOOK_POINT_CLIENT_RULE_MATCH,
	GOWL_HOOK_POINT_IDLE,
	GOWL_HOOK_POINT_RESUME,
	GOWL_HOOK_POINT_LOCK,
	GOWL_HOOK_POINT_UNLOCK,
	GOWL_HOOK_POINT_IPC_COMMAND,
	GOWL_HOOK_POINT_LAYER_NEW,
	GOWL_HOOK_POINT_LAYER_MAP,
	GOWL_HOOK_POINT_LAYER_UNMAP,
	GOWL_HOOK_POINT_LAYER_DESTROY,
	GOWL_HOOK_POINT_BAR_RENDER,
	GOWL_HOOK_POINT_LAST
} GowlHookPoint;

#define GOWL_TYPE_HOOK_POINT (gowl_hook_point_get_type())
GType gowl_hook_point_get_type(void) G_GNUC_CONST;

/* --- GowlCursorMode --- */

/**
 * GowlCursorMode:
 * @GOWL_CURSOR_MODE_NORMAL: Normal cursor operation; no grab active.
 * @GOWL_CURSOR_MODE_PRESSED: Button pressed but no move/resize started yet.
 * @GOWL_CURSOR_MODE_MOVE: Cursor is in window-move grab mode.
 * @GOWL_CURSOR_MODE_RESIZE: Cursor is in window-resize grab mode.
 *
 * The current interactive cursor grab mode.
 */
typedef enum {
	GOWL_CURSOR_MODE_NORMAL,
	GOWL_CURSOR_MODE_PRESSED,
	GOWL_CURSOR_MODE_MOVE,
	GOWL_CURSOR_MODE_RESIZE
} GowlCursorMode;

#define GOWL_TYPE_CURSOR_MODE (gowl_cursor_mode_get_type())
GType gowl_cursor_mode_get_type(void) G_GNUC_CONST;

/* --- GowlDirection --- */

/**
 * GowlDirection:
 * @GOWL_DIRECTION_UP: Upward direction.
 * @GOWL_DIRECTION_DOWN: Downward direction.
 * @GOWL_DIRECTION_LEFT: Leftward direction.
 * @GOWL_DIRECTION_RIGHT: Rightward direction.
 *
 * Cardinal direction for navigation and movement operations.
 */
typedef enum {
	GOWL_DIRECTION_UP,
	GOWL_DIRECTION_DOWN,
	GOWL_DIRECTION_LEFT,
	GOWL_DIRECTION_RIGHT
} GowlDirection;

#define GOWL_TYPE_DIRECTION (gowl_direction_get_type())
GType gowl_direction_get_type(void) G_GNUC_CONST;

/* --- GowlLayerShellLayer --- */

/**
 * GowlLayerShellLayer:
 * @GOWL_LAYER_SHELL_LAYER_BACKGROUND: Background layer (below all windows).
 * @GOWL_LAYER_SHELL_LAYER_BOTTOM: Bottom layer (below tiled windows).
 * @GOWL_LAYER_SHELL_LAYER_TOP: Top layer (above tiled windows).
 * @GOWL_LAYER_SHELL_LAYER_OVERLAY: Overlay layer (above everything).
 *
 * Layer shell surface stacking layers, matching the wlr-layer-shell protocol.
 */
typedef enum {
	GOWL_LAYER_SHELL_LAYER_BACKGROUND,
	GOWL_LAYER_SHELL_LAYER_BOTTOM,
	GOWL_LAYER_SHELL_LAYER_TOP,
	GOWL_LAYER_SHELL_LAYER_OVERLAY
} GowlLayerShellLayer;

#define GOWL_TYPE_LAYER_SHELL_LAYER (gowl_layer_shell_layer_get_type())
GType gowl_layer_shell_layer_get_type(void) G_GNUC_CONST;

/* --- GowlKeyMod (flags) --- */

/**
 * GowlKeyMod:
 * @GOWL_KEY_MOD_NONE: No modifier active.
 * @GOWL_KEY_MOD_SHIFT: Shift modifier (1 << 0).
 * @GOWL_KEY_MOD_CAPS: Caps Lock modifier (1 << 1).
 * @GOWL_KEY_MOD_CTRL: Control modifier (1 << 2).
 * @GOWL_KEY_MOD_ALT: Alt / Mod1 modifier (1 << 3).
 * @GOWL_KEY_MOD_MOD2: Mod2 modifier, typically Num Lock (1 << 4).
 * @GOWL_KEY_MOD_MOD3: Mod3 modifier (1 << 5).
 * @GOWL_KEY_MOD_LOGO: Super / Logo modifier (1 << 6).
 * @GOWL_KEY_MOD_MOD5: Mod5 modifier (1 << 7).
 *
 * Bitmask flags for keyboard modifier keys.
 */
typedef enum {
	GOWL_KEY_MOD_NONE  = 0,
	GOWL_KEY_MOD_SHIFT = (1 << 0),
	GOWL_KEY_MOD_CAPS  = (1 << 1),
	GOWL_KEY_MOD_CTRL  = (1 << 2),
	GOWL_KEY_MOD_ALT   = (1 << 3),
	GOWL_KEY_MOD_MOD2  = (1 << 4),
	GOWL_KEY_MOD_MOD3  = (1 << 5),
	GOWL_KEY_MOD_LOGO  = (1 << 6),
	GOWL_KEY_MOD_MOD5  = (1 << 7)
} GowlKeyMod;

#define GOWL_TYPE_KEY_MOD (gowl_key_mod_get_type())
GType gowl_key_mod_get_type(void) G_GNUC_CONST;

/* --- GowlClientState --- */

/**
 * GowlClientState:
 * @GOWL_CLIENT_STATE_TILED: Client is tiled by the layout engine.
 * @GOWL_CLIENT_STATE_FLOATING: Client is floating above tiled windows.
 * @GOWL_CLIENT_STATE_FULLSCREEN: Client occupies the entire monitor.
 *
 * The display state of a compositor client (toplevel surface).
 */
typedef enum {
	GOWL_CLIENT_STATE_TILED,
	GOWL_CLIENT_STATE_FLOATING,
	GOWL_CLIENT_STATE_FULLSCREEN
} GowlClientState;

#define GOWL_TYPE_CLIENT_STATE (gowl_client_state_get_type())
GType gowl_client_state_get_type(void) G_GNUC_CONST;

/* --- GowlAction --- */

/**
 * GowlAction:
 * @GOWL_ACTION_NONE: No-op action.
 * @GOWL_ACTION_SPAWN: Spawn an external process.
 * @GOWL_ACTION_KILL_CLIENT: Close the focused client.
 * @GOWL_ACTION_TOGGLE_FLOAT: Toggle float state on the focused client.
 * @GOWL_ACTION_TOGGLE_FULLSCREEN: Toggle fullscreen on the focused client.
 * @GOWL_ACTION_FOCUS_STACK: Move focus through the client stack.
 * @GOWL_ACTION_FOCUS_MONITOR: Move focus to another monitor.
 * @GOWL_ACTION_TAG_VIEW: View a specific tag.
 * @GOWL_ACTION_TAG_SET: Assign a tag to the focused client.
 * @GOWL_ACTION_TAG_TOGGLE_VIEW: Toggle visibility of a tag.
 * @GOWL_ACTION_TAG_TOGGLE: Toggle a tag on the focused client.
 * @GOWL_ACTION_MOVE_TO_MONITOR: Move the focused client to another monitor.
 * @GOWL_ACTION_SET_MFACT: Set the master area factor.
 * @GOWL_ACTION_INC_NMASTER: Increment the number of master windows.
 * @GOWL_ACTION_SET_LAYOUT: Set a specific layout.
 * @GOWL_ACTION_CYCLE_LAYOUT: Cycle through available layouts.
 * @GOWL_ACTION_SET_SPLIT: Set the tile split orientation (arg "vsplit" or "normal").
 * @GOWL_ACTION_ZOOM: Promote the focused client to master.
 * @GOWL_ACTION_QUIT: Quit the compositor.
 * @GOWL_ACTION_RELOAD_CONFIG: Reload the configuration.
 * @GOWL_ACTION_IPC_COMMAND: Execute an IPC command.
 * @GOWL_ACTION_LOCK: Lock the session via the lock handler module.
 * @GOWL_ACTION_MOVE_STACK: Reorder the focused tiled client.
 * @GOWL_ACTION_CUSTOM: Custom action handled by a module callback.
 * @GOWL_ACTION_CYCLE_TAG_TRANSITION: Step to the next tag transition
 *   (cube, slide, fade, ... and last "random"); arg "prev" steps back,
 *   and an arg naming a transition, "random" or "none" selects it.
 * @GOWL_ACTION_CYCLE_BACKDROP: Cycle what shows through translucent
 *   windows --- rain, snow, leaves, fizz, water, glass, blur, nothing,
 *   and last of all `crt', which is not a backdrop but the whole screen
 *   on a tube --- or set it outright when @arg names one of them.
 * @GOWL_ACTION_TOGGLE_HDR: Switch the focused output between HDR and SDR
 * @GOWL_ACTION_OUTPUT_POWER: Power every output on, off or toggle
 *   (arg "on", "off", anything else toggles).
 * @GOWL_ACTION_MODE: Enter a key mode (arg: the mode's name; "default",
 *   empty or none leaves it).
 * @GOWL_ACTION_SWITCH_LAYOUT: Switch the keyboard layout (arg "next",
 *   "prev" or a layout index).
 * @GOWL_ACTION_MOVE_WINDOW: Start dragging the window under the pointer
 *   (a mouse bind), or the focused one from a key.
 * @GOWL_ACTION_RESIZE_WINDOW: Start resizing the window under the pointer
 *   from its nearest corner.
 * @GOWL_ACTION_TOGGLE_STICKY: Pin the focused window to every tag of its
 *   monitor, or unpin it.
 * @GOWL_ACTION_FOCUS_DIR: Focus the nearest window in a direction (arg
 *   "left", "right", "up" or "down"), crossing to the next monitor when
 *   there is none.
 * @GOWL_ACTION_FOCUS_URGENT: Focus the window most recently marked
 *   urgent, viewing its tags if need be.
 * @GOWL_ACTION_TOGGLE_BELOW: Push the focused floating window behind
 *   the tiling, or bring it back on top.  A per-window toggle; the
 *   argument may be "on", "off" or nothing
 * @GOWL_ACTION_TOGGLE_BELOW_ALL: The same for every floating window
 *   visible on the focused output at once
 * @GOWL_ACTION_FOCUS_LAST: Focus the window that had focus before this
 *   one, viewing its tags if need be.
 * @GOWL_ACTION_TOGGLE_CRT: Put the whole output through a cathode ray
 *   tube, or take it back off.  The argument may be "on", "off" or
 *   nothing, which toggles.
 * @GOWL_ACTION_FOCUS_CLIENT: Find a window and jump to it: view its
 *   tags on its monitor, select that monitor and give it focus.  The
 *   argument is "app-id:GLOB" or "title:GLOB"; a bare GLOB is an
 *   app-id.  The first match in the client list wins.  "id:N" names one
 *   window by its id, and is refused (the action reports it did not
 *   run) for a staged, embedded, swallowed or hidden overlay window.
 * @GOWL_ACTION_TOGGLE_POINTER_CONFINE: Confine the pointer to the
 *   focused window, or let it go.  The argument may be "on", "off" or
 *   nothing, which toggles.  Compositor-initiated, so it works for a
 *   program that never asks for a pointer constraint itself.
 *
 * Compositor actions that can be bound to keys or IPC commands.
 */
typedef enum {
	GOWL_ACTION_NONE,
	GOWL_ACTION_SPAWN,
	GOWL_ACTION_KILL_CLIENT,
	GOWL_ACTION_TOGGLE_FLOAT,
	GOWL_ACTION_TOGGLE_FULLSCREEN,
	GOWL_ACTION_FOCUS_STACK,
	GOWL_ACTION_FOCUS_MONITOR,
	GOWL_ACTION_TAG_VIEW,
	GOWL_ACTION_TAG_SET,
	GOWL_ACTION_TAG_TOGGLE_VIEW,
	GOWL_ACTION_TAG_TOGGLE,
	GOWL_ACTION_MOVE_TO_MONITOR,
	GOWL_ACTION_SET_MFACT,
	GOWL_ACTION_INC_NMASTER,
	GOWL_ACTION_SET_LAYOUT,
	GOWL_ACTION_CYCLE_LAYOUT,
	GOWL_ACTION_SET_SPLIT,
	GOWL_ACTION_ZOOM,
	GOWL_ACTION_QUIT,
	GOWL_ACTION_RELOAD_CONFIG,
	GOWL_ACTION_IPC_COMMAND,
	GOWL_ACTION_LOCK,
	GOWL_ACTION_CUSTOM,
	GOWL_ACTION_MOVE_STACK,
	GOWL_ACTION_OUTPUT_POWER,
	GOWL_ACTION_MODE,
	GOWL_ACTION_SWITCH_LAYOUT,
	GOWL_ACTION_MOVE_WINDOW,
	GOWL_ACTION_RESIZE_WINDOW,
	GOWL_ACTION_TOGGLE_STICKY,
	GOWL_ACTION_FOCUS_DIR,
	GOWL_ACTION_FOCUS_URGENT,
	GOWL_ACTION_FOCUS_LAST,
	GOWL_ACTION_TOGGLE_HDR,
	GOWL_ACTION_CYCLE_BACKDROP,
	GOWL_ACTION_TOGGLE_BELOW,
	GOWL_ACTION_TOGGLE_BELOW_ALL,
	GOWL_ACTION_TOGGLE_CRT,
	GOWL_ACTION_FOCUS_CLIENT,
	GOWL_ACTION_TOGGLE_POINTER_CONFINE,
	GOWL_ACTION_CYCLE_TAG_TRANSITION
} GowlAction;

#define GOWL_TYPE_ACTION (gowl_action_get_type())
GType gowl_action_get_type(void) G_GNUC_CONST;

/* --- GowlBackdropStyle --- */

/**
 * GowlBackdropStyle:
 * @GOWL_BACKDROP_NONE: nothing behind a translucent window but the
 *   desktop itself, seen straight through
 * @GOWL_BACKDROP_BLUR: the wallpaper, blurred (modules/blur)
 * @GOWL_BACKDROP_GLASS: the wallpaper refracted through a bevelled slab
 *   of glass (modules/liquidglass)
 * @GOWL_BACKDROP_WATER: the wallpaper refracted through a moving water
 *   surface (modules/liquidwater)
 * @GOWL_BACKDROP_RAIN: the wallpaper through a rainy window --- drops
 *   that collect, run and streak (modules/liquidrain)
 * @GOWL_BACKDROP_SNOW: snow falling past the window, settling on it,
 *   melting into beads and running off (modules/snow)
 * @GOWL_BACKDROP_LEAVES: autumn leaves falling past the window and
 *   collecting on it until the wind takes them (modules/leaves)
 * @GOWL_BACKDROP_FIZZ: the wallpaper through a glass of something
 *   carbonated --- trains of bubbles rising from the glass
 *   (modules/fizz)
 * @GOWL_BACKDROP_STORM: the rain, with lightning.  Drawn by
 *   modules/liquidrain, which is the same effect with `rain-lightning'
 *   forced on --- a style of its own rather than only a setting,
 *   because the cycle key is how anybody finds it
 * @GOWL_BACKDROP_SOAP: the wallpaper through a soap film, coloured by
 *   thin-film interference and draining under gravity until it pops
 *   (modules/soapfilm)
 * @GOWL_BACKDROP_SUBMERGED: the wallpaper seen from under water ---
 *   absorption with depth, caustics from the surface above, shafts and
 *   drifting particulate (modules/submerged)
 * @GOWL_BACKDROP_EMBERS: sparks rising from a fire below the window,
 *   cooling along a blackbody curve, seen through the heat haze
 *   (modules/embers)
 * @GOWL_BACKDROP_DEW: a spider's web strung with dew, each drop a lens
 *   (modules/dew)
 * @GOWL_BACKDROP_CRT: not a backdrop at all --- the WHOLE SCREEN on a
 *   cathode ray tube (modules/crt), with nothing behind translucent
 *   windows.  It is in this enum so that the one key that tours the
 *   looks can reach it; the tube itself is the `crt' setting, which can
 *   also be switched on beside any backdrop
 * @GOWL_BACKDROP_BOKEH: the wallpaper thrown out of focus by a real
 *   aperture --- discs rather than a smear.  Drawn by modules/blur,
 *   which already owns one output-sized picture of the wallpaper
 *
 * What shows through a translucent window.
 *
 * The compositor owns this rather than any of the modules because they
 * are alternatives: each draws a node into the same place in the same
 * window's scene tree, and two being switched on means one is simply
 * hidden behind the other while both still pay for it.  One setting they
 * all read is what makes `cycle-backdrop' a single key rather than a set
 * of module loads.
 */
typedef enum {
	GOWL_BACKDROP_NONE,
	GOWL_BACKDROP_BLUR,
	GOWL_BACKDROP_GLASS,
	GOWL_BACKDROP_WATER,
	GOWL_BACKDROP_RAIN,
	GOWL_BACKDROP_SNOW,
	GOWL_BACKDROP_LEAVES,
	GOWL_BACKDROP_FIZZ,
	/* Appended, never inserted: these are stored by NAME everywhere a
	 * user can see them, but a module comparing against a number it was
	 * compiled with would silently start drawing for a different
	 * style. */
	GOWL_BACKDROP_STORM,
	GOWL_BACKDROP_SOAP,
	GOWL_BACKDROP_SUBMERGED,
	GOWL_BACKDROP_EMBERS,
	GOWL_BACKDROP_DEW,
	GOWL_BACKDROP_BOKEH,
	GOWL_BACKDROP_CRT
} GowlBackdropStyle;

/* --- GowlCrtMask --- */

/**
 * GowlCrtMask:
 * @GOWL_CRT_MASK_NONE: no phosphor structure; a white pixel is white
 * @GOWL_CRT_MASK_GRILLE: an aperture grille --- vertical RGB stripes
 *   running the whole height of the tube, as a Trinitron has
 * @GOWL_CRT_MASK_SHADOW: a shadow mask --- RGB dots in a hexagonal
 *   array, every other row of holes offset by half a pitch
 * @GOWL_CRT_MASK_SLOT: a slot mask --- the grille's stripes broken into
 *   staggered slots, which is what most tubes ever built used
 *
 * What sits between the electron guns and the phosphor, which is what
 * decides the very fine colour texture of everything on the screen.
 * Used by `crt-mask-kind' (modules/crt).
 */
typedef enum {
	GOWL_CRT_MASK_NONE,
	GOWL_CRT_MASK_GRILLE,
	GOWL_CRT_MASK_SHADOW,
	GOWL_CRT_MASK_SLOT
} GowlCrtMask;

#define GOWL_TYPE_CRT_MASK (gowl_crt_mask_get_type())
GType gowl_crt_mask_get_type(void) G_GNUC_CONST;

#define GOWL_TYPE_BACKDROP_STYLE (gowl_backdrop_style_get_type())
GType gowl_backdrop_style_get_type(void) G_GNUC_CONST;

/* --- GowlConfigSource --- */

/**
 * GowlConfigSource:
 * @GOWL_CONFIG_SOURCE_BUILTIN: Built-in default configuration.
 * @GOWL_CONFIG_SOURCE_YAML: Configuration loaded from a YAML file.
 * @GOWL_CONFIG_SOURCE_C_MODULE: Configuration provided by a C module.
 * @GOWL_CONFIG_SOURCE_MERGED: Merged configuration from multiple sources.
 *
 * Identifies where a configuration value originated.
 */
typedef enum {
	GOWL_CONFIG_SOURCE_BUILTIN,
	GOWL_CONFIG_SOURCE_YAML,
	GOWL_CONFIG_SOURCE_C_MODULE,
	GOWL_CONFIG_SOURCE_MERGED
} GowlConfigSource;

#define GOWL_TYPE_CONFIG_SOURCE (gowl_config_source_get_type())
GType gowl_config_source_get_type(void) G_GNUC_CONST;

/* --- GowlIdleState --- */

/**
 * GowlIdleState:
 * @GOWL_IDLE_STATE_ACTIVE: User is actively interacting.
 * @GOWL_IDLE_STATE_IDLE: Idle timeout has elapsed; no user activity.
 * @GOWL_IDLE_STATE_LOCKED: Session is locked.
 *
 * The current idle / lock state of the compositor session.
 */
typedef enum {
	GOWL_IDLE_STATE_ACTIVE,
	GOWL_IDLE_STATE_IDLE,
	GOWL_IDLE_STATE_LOCKED
} GowlIdleState;

#define GOWL_TYPE_IDLE_STATE (gowl_idle_state_get_type())
GType gowl_idle_state_get_type(void) G_GNUC_CONST;

/* --- GowlSceneLayer --- */

/**
 * GowlSceneLayer:
 * @GOWL_SCENE_LAYER_BG: Background layer (root background color).
 * @GOWL_SCENE_LAYER_BOTTOM: Bottom layer shell surfaces.
 * @GOWL_SCENE_LAYER_TILE: Tiled client windows.
 * @GOWL_SCENE_LAYER_FLOAT: Floating client windows.
 * @GOWL_SCENE_LAYER_ABOVE: Floating windows kept above the others
 *   (gowl_compositor_set_client_above()): focusing or raising another
 *   floating window cannot cover them, and they stay under the top
 *   layer-shell layer, fullscreen windows and the lock.
 * @GOWL_SCENE_LAYER_TOP: Top layer shell surfaces.
 * @GOWL_SCENE_LAYER_FS: Fullscreen client windows.
 * @GOWL_SCENE_LAYER_UNMANAGED: X11 override-redirect surfaces -- menus,
 *   tooltips, dropdowns, drag icons.  Above FS so a fullscreen program's
 *   own menus can be seen; below OVERLAY so a lock or a notification
 *   still covers them.  dwl's LyrUnmanaged.
 * @GOWL_SCENE_LAYER_OVERLAY: Overlay layer shell surfaces.
 * @GOWL_SCENE_LAYER_BLOCK: Session lock background.
 * @GOWL_SCENE_LAYER_COUNT: Sentinel; total number of scene layers.
 *
 * Ordering of scene graph layers in the compositor.  Lower values
 * render below higher values.  Matches dwl's layer ordering.
 */
typedef enum {
	GOWL_SCENE_LAYER_BG,
	GOWL_SCENE_LAYER_BOTTOM,
	GOWL_SCENE_LAYER_TILE,
	GOWL_SCENE_LAYER_FLOAT,
	GOWL_SCENE_LAYER_ABOVE,
	GOWL_SCENE_LAYER_TOP,
	GOWL_SCENE_LAYER_FS,
	GOWL_SCENE_LAYER_UNMANAGED,
	GOWL_SCENE_LAYER_OVERLAY,
	GOWL_SCENE_LAYER_BLOCK,
	GOWL_SCENE_LAYER_COUNT
} GowlSceneLayer;

#define GOWL_TYPE_SCENE_LAYER (gowl_scene_layer_get_type())
GType gowl_scene_layer_get_type(void) G_GNUC_CONST;

/* --- GowlCaptureMode --- */

/**
 * GowlCaptureMode:
 * @GOWL_CAPTURE_MODE_DESKTOP: Capture the current monitor output.
 * @GOWL_CAPTURE_MODE_WINDOW:  Capture a specific client surface.
 * @GOWL_CAPTURE_MODE_AREA:    Interactive rubber-band region selection.
 * @GOWL_CAPTURE_MODE_ALL:     Capture all monitors stitched together.
 *
 * Selection mode for screenshot and recording operations.  Used by
 * #GowlScreenshotProvider and #GowlRecordingProvider interfaces.
 */
typedef enum {
	GOWL_CAPTURE_MODE_DESKTOP,
	GOWL_CAPTURE_MODE_WINDOW,
	GOWL_CAPTURE_MODE_AREA,
	GOWL_CAPTURE_MODE_ALL
} GowlCaptureMode;

#define GOWL_TYPE_CAPTURE_MODE (gowl_capture_mode_get_type())
GType gowl_capture_mode_get_type(void) G_GNUC_CONST;

/* --- GowlFocusReason --- */

/**
 * GowlFocusReason:
 * @GOWL_FOCUS_REASON_EXPLICIT: Focus changed by an explicit API call
 *   (e.g. `gowl-focus-client` from Elisp, or a client requesting
 *   activation via xdg_activation).
 * @GOWL_FOCUS_REASON_PREFIX_KEY: A prefix key press matched the
 *   compositor's #GowlPrefixKeyPolicy and focus was redirected to
 *   the Emacs client.  Used by cmacs `--gowl`.
 * @GOWL_FOCUS_REASON_CLIENT_DESTROYED: Focus was moved because the
 *   previously focused client was destroyed / unmapped.
 * @GOWL_FOCUS_REASON_WORKSPACE_SWITCHED: Focus changed because the
 *   active workspace changed.
 * @GOWL_FOCUS_REASON_SEAT_RESET: Internal compositor reset (e.g.
 *   session lock, output hotplug) cleared focus.
 *
 * Why did the seat's keyboard focus change?  Carried on the
 * #GowlSeat `focus-redirected` and `focus-restored` signals so
 * listeners can distinguish user-driven from system-driven focus
 * transitions.
 */
typedef enum {
	GOWL_FOCUS_REASON_EXPLICIT,
	GOWL_FOCUS_REASON_PREFIX_KEY,
	GOWL_FOCUS_REASON_CLIENT_DESTROYED,
	GOWL_FOCUS_REASON_WORKSPACE_SWITCHED,
	GOWL_FOCUS_REASON_SEAT_RESET
} GowlFocusReason;

#define GOWL_TYPE_FOCUS_REASON (gowl_focus_reason_get_type())
GType gowl_focus_reason_get_type(void) G_GNUC_CONST;

/* --- GowlSelectionOwnerKind --- */

/**
 * GowlSelectionOwnerKind:
 * @GOWL_SELECTION_OWNER_NONE: there is no selection
 * @GOWL_SELECTION_OWNER_CLIENT: a Wayland client's own source
 *   (wl_data_source / zwp_primary_selection_source_v1); its pid is known
 * @GOWL_SELECTION_OWNER_COMPOSITOR: gowl itself set it
 *   (gowl_seat_set_clipboard() and the like)
 * @GOWL_SELECTION_OWNER_DATA_CONTROL: a data-control client -- a
 *   clipboard manager -- set it through zwlr_data_control_v1 or
 *   ext_data_control_v1.  wlroots keeps the link from such a source to
 *   its client in private structures only, so its pid is not known
 *   (-1).  Decided as: not a client's own source, not gowl's, and some
 *   client holds a data-control source.
 * @GOWL_SELECTION_OWNER_OTHER: a source that is none of the above --
 *   the X11 selection bridge, or a module's own source
 *
 * Who owns a seat's clipboard or primary selection
 * (gowl_seat_get_clipboard_owner()).
 */
typedef enum {
	GOWL_SELECTION_OWNER_NONE,
	GOWL_SELECTION_OWNER_CLIENT,
	GOWL_SELECTION_OWNER_COMPOSITOR,
	GOWL_SELECTION_OWNER_DATA_CONTROL,
	GOWL_SELECTION_OWNER_OTHER
} GowlSelectionOwnerKind;

#define GOWL_TYPE_SELECTION_OWNER_KIND (gowl_selection_owner_kind_get_type())
GType gowl_selection_owner_kind_get_type(void) G_GNUC_CONST;

/* --- GowlInputRemapDeviceType --- */

/**
 * GowlInputRemapDeviceType:
 * @GOWL_INPUT_REMAP_DEVICE_ANY: Match any kind of device.
 * @GOWL_INPUT_REMAP_DEVICE_KEYBOARD: A keyboard (anything that emits
 *   key events; a HID foot pedal is usually one).
 * @GOWL_INPUT_REMAP_DEVICE_POINTER: A pointer (mouse, trackball,
 *   touchpad, or a pedal that reports mouse buttons).
 * @GOWL_INPUT_REMAP_DEVICE_GAMEPAD: A game controller: an evdev node
 *   with the gamepad buttons (BTN_SOUTH and friends).  libinput never
 *   opens these; the remap core reads them itself, and only when a
 *   rule matches one.
 * @GOWL_INPUT_REMAP_DEVICE_JOYSTICK: Any other joystick-like evdev node
 *   (flight sticks, a keyboard's joystick interface): analog axes or
 *   joystick buttons without the gamepad layout.
 *
 * The kind of physical device an input-remap rule matches, and the
 * kind reported for a connected device by #GowlInputDeviceInfo.
 */
typedef enum {
	GOWL_INPUT_REMAP_DEVICE_ANY,
	GOWL_INPUT_REMAP_DEVICE_KEYBOARD,
	GOWL_INPUT_REMAP_DEVICE_POINTER,
	GOWL_INPUT_REMAP_DEVICE_GAMEPAD,
	GOWL_INPUT_REMAP_DEVICE_JOYSTICK
} GowlInputRemapDeviceType;

#define GOWL_TYPE_INPUT_REMAP_DEVICE_TYPE (gowl_input_remap_device_type_get_type())
GType gowl_input_remap_device_type_get_type(void) G_GNUC_CONST;

/* --- GowlInputRemapTargetKind --- */

/**
 * GowlInputRemapTargetKind:
 * @GOWL_INPUT_REMAP_TARGET_PASS: Deliver the input unchanged.
 * @GOWL_INPUT_REMAP_TARGET_DROP: Swallow the input.
 * @GOWL_INPUT_REMAP_TARGET_KEY: Deliver one different key (with
 *   optional modifiers) to the focused client, through the normal key
 *   pipeline.
 * @GOWL_INPUT_REMAP_TARGET_BUTTON: Press/release one pointer button at
 *   the current cursor position, through the normal button pipeline.
 * @GOWL_INPUT_REMAP_TARGET_ACTION: Run one compositor #GowlAction on
 *   press.
 * @GOWL_INPUT_REMAP_TARGET_COMMAND: Run one command line through
 *   gowl_compositor_run_command() on press (module IPC words).
 * @GOWL_INPUT_REMAP_TARGET_CALLBACK: Call a C function on press and on
 *   release.  Arbitrary code; the one-to-one guarantee does not cover
 *   what it does.
 * @GOWL_INPUT_REMAP_TARGET_MACRO: Run a macro (the opt-in macro module)
 *   on press.  A macro may do many things, so this is outside the
 *   one-to-one guarantee, like a callback.
 * @GOWL_INPUT_REMAP_TARGET_POINTER: Move the pointer along one axis for
 *   as long as an analog stick axis is deflected.  CONTINUOUS: a held
 *   stick produces many motion events, so this is a declared exception
 *   to the one-to-one rule, like a macro.
 * @GOWL_INPUT_REMAP_TARGET_SCROLL: Scroll (value120 notches at a rate)
 *   for as long as an analog axis is deflected.  Continuous, like
 *   @GOWL_INPUT_REMAP_TARGET_POINTER.
 * @GOWL_INPUT_REMAP_TARGET_STICK: Deflect one component of a virtual
 *   gamepad's stick.  From a key or button: deflected while held, back
 *   to centre on release (one press, one held state).  From pointer
 *   motion (REL_X/REL_Y): the stick follows the mouse -- continuous, a
 *   declared exception.
 * @GOWL_INPUT_REMAP_TARGET_TRIGGER: Pull a virtual gamepad's trigger
 *   while the input is held.
 * @GOWL_INPUT_REMAP_TARGET_PAD_BUTTON: Hold a virtual gamepad's button
 *   while the input is held.
 *
 * What a remapped input turns into.  Every kind produces at most one
 * output per physical press, and the release mirrors the press.  There
 * is deliberately no sequence, macro, delay or repeat kind.
 */
typedef enum {
	GOWL_INPUT_REMAP_TARGET_PASS,
	GOWL_INPUT_REMAP_TARGET_DROP,
	GOWL_INPUT_REMAP_TARGET_KEY,
	GOWL_INPUT_REMAP_TARGET_BUTTON,
	GOWL_INPUT_REMAP_TARGET_ACTION,
	GOWL_INPUT_REMAP_TARGET_COMMAND,
	GOWL_INPUT_REMAP_TARGET_CALLBACK,
	GOWL_INPUT_REMAP_TARGET_MACRO,
	GOWL_INPUT_REMAP_TARGET_POINTER,
	GOWL_INPUT_REMAP_TARGET_SCROLL,
	GOWL_INPUT_REMAP_TARGET_STICK,
	GOWL_INPUT_REMAP_TARGET_TRIGGER,
	GOWL_INPUT_REMAP_TARGET_PAD_BUTTON
} GowlInputRemapTargetKind;

#define GOWL_TYPE_INPUT_REMAP_TARGET_KIND (gowl_input_remap_target_kind_get_type())
GType gowl_input_remap_target_kind_get_type(void) G_GNUC_CONST;

/* --- GowlInputRemapEventKind --- */

/**
 * GowlInputRemapEventKind:
 * @GOWL_INPUT_REMAP_EVENT_KEY: A key on a keyboard device.
 * @GOWL_INPUT_REMAP_EVENT_BUTTON: A button on a pointer device.
 * @GOWL_INPUT_REMAP_EVENT_AXIS: One wheel notch on a pointer device;
 *   delivered as a press immediately followed by its release.
 * @GOWL_INPUT_REMAP_EVENT_PAD: A button, or an analog axis direction
 *   crossing its press threshold, on a game controller (a
 *   %GOWL_INPUT_REMAP_DEVICE_GAMEPAD or _JOYSTICK device).
 * @GOWL_INPUT_REMAP_EVENT_MOTION: Relative pointer motion on a claimed
 *   pointer, offered to a stick-follow target (`REL_X'/`REL_Y').
 *
 * The kind of physical input a #GowlInputRemapEvent describes.
 */
typedef enum {
	GOWL_INPUT_REMAP_EVENT_KEY,
	GOWL_INPUT_REMAP_EVENT_BUTTON,
	GOWL_INPUT_REMAP_EVENT_AXIS,
	GOWL_INPUT_REMAP_EVENT_PAD,
	GOWL_INPUT_REMAP_EVENT_MOTION
} GowlInputRemapEventKind;

#define GOWL_TYPE_INPUT_REMAP_EVENT_KIND (gowl_input_remap_event_kind_get_type())
GType gowl_input_remap_event_kind_get_type(void) G_GNUC_CONST;

/* --- GowlKeyDelivery --- */

/**
 * GowlKeyDelivery:
 * @GOWL_KEY_DELIVERY_AUTO: %GOWL_KEY_DELIVERY_ACTIVATE for an X11
 *   (XWayland) window, %GOWL_KEY_DELIVERY_SEAT for everything else.
 * @GOWL_KEY_DELIVERY_SEAT: Move the seat's keyboard focus to the window
 *   for the length of the input and back.  Right for Wayland clients;
 *   an X11 window never sees it, because Xwayland hands every key to the
 *   window holding X input focus.
 * @GOWL_KEY_DELIVERY_ACTIVATE: Also move X input focus to the window,
 *   wait until the X server agrees, deliver, wait until the X server has
 *   processed the input, and move focus back.  Only meaningful for X11
 *   windows; a Wayland window gets %GOWL_KEY_DELIVERY_SEAT.
 *
 * How input is put into a window that does not have keyboard focus.
 * See gowl_compositor_deliver_key().
 */
typedef enum {
	GOWL_KEY_DELIVERY_AUTO,
	GOWL_KEY_DELIVERY_SEAT,
	GOWL_KEY_DELIVERY_ACTIVATE
} GowlKeyDelivery;

#define GOWL_TYPE_KEY_DELIVERY (gowl_key_delivery_get_type())
GType gowl_key_delivery_get_type(void) G_GNUC_CONST;

/* --- GowlTextCommitResult --- */

/**
 * GowlTextCommitResult:
 * @GOWL_TEXT_COMMIT_UNAVAILABLE: no text input reaches the window;
 *   nothing was sent
 * @GOWL_TEXT_COMMIT_SENT: the edit was sent
 * @GOWL_TEXT_COMMIT_PENDING: the edit waits for the client to enable a
 *   text input gowl entered for it; the callback says how it went
 *
 * What gowl_compositor_commit_text() did.
 */
typedef enum {
	GOWL_TEXT_COMMIT_UNAVAILABLE = 0,
	GOWL_TEXT_COMMIT_SENT,
	GOWL_TEXT_COMMIT_PENDING
} GowlTextCommitResult;

#define GOWL_TYPE_TEXT_COMMIT_RESULT (gowl_text_commit_result_get_type())
GType gowl_text_commit_result_get_type(void) G_GNUC_CONST;

G_END_DECLS

#endif /* GOWL_ENUMS_H */
