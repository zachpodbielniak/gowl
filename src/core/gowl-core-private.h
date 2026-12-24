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
 * gowl-core-private.h - Internal struct definitions for core types.
 *
 * This header is NOT installed.  It is included only by core .c files
 * that need access to each other's private fields (the GObject-based
 * equivalent of dwl's global state).
 */

#ifndef GOWL_CORE_PRIVATE_H
#define GOWL_CORE_PRIVATE_H

/* gowl public headers (forward decls + GObject type macros) */
#include "gowl-wlroots-compat.h"	/* GOWL_HAVE_* capability flags */
#include "gowl-types.h"
#include "gowl-enums.h"
#include "config/gowl-config.h"
#include "ipc/gowl-ipc.h"
#include "module/gowl-module-manager.h"
#include "core/gowl-compositor.h"
#include "core/gowl-monitor.h"
#include "core/gowl-client.h"

#include "core/gowl-seat.h"
#include "core/gowl-keyboard-group.h"
#include "core/gowl-cursor.h"
#include "core/gowl-idle-manager.h"
#include "core/gowl-logind.h"
#include "core/gowl-edid.h"
#include "core/gowl-input-capture.h"
#include "core/gowl-input-recorder.h"
#include "core/gowl-bar.h"
#include "core/gowl-layer-surface.h"
#include "core/gowl-focus-rules.h"
#include "boxed/gowl-process-info.h"
#include "interfaces/gowl-prefix-key-policy.h"
#include "interfaces/gowl-gesture-handler.h"
#include "protocols/gowl-ext-workspace.h"
#include "protocols/gowl-input-capture-protocol.h"

/* wayland */
#include <wayland-server-core.h>

/* wlroots - core */
#include <wlr/backend.h>
#include <wlr/backend/session.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>

#include "fx/gowl-fx.h"
#include <wlr/render/drm_format_set.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_color_management_v1.h>

/* wlroots - input */
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_switch.h>
#include <wlr/types/wlr_xcursor_manager.h>

/* wlroots - shell protocols */
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_layer_shell_v1.h>

#ifdef GOWL_HAVE_XWAYLAND
#include <wlr/xwayland/xwayland.h>
#endif

/* wlroots - misc protocols */
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/types/wlr_content_type_v1.h>
#include <wlr/types/wlr_xdg_foreign_registry.h>
#include <wlr/types/wlr_xdg_foreign_v1.h>
#include <wlr/types/wlr_xdg_foreign_v2.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_drm.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_buffer.h>

/* wlroots - utility */
#include <wlr/util/log.h>

/* wlroots - backend detection (for nested Wayland) */
#include <wlr/backend/wayland.h>

/* xkb */
#include <xkbcommon/xkbcommon.h>

/* -----------------------------------------------------------
 * Macros
 * ----------------------------------------------------------- */

/**
 * LISTEN:
 * @E: pointer to a struct wl_signal
 * @L: pointer to a struct wl_listener (must be embedded in a struct)
 * @H: the callback function (void (*)(struct wl_listener *, void *))
 *
 * Convenience macro that sets the notify callback on @L and adds it
 * to the signal @E in a single expression.  Ported from dwl.
 */
/*
 * GOWL_CLIENT_PINNED:
 * @C: a #GowlClient
 *
 * Whether @C shows on every tag of its monitor: sticky AND floating and
 * not an overlay.  A sticky tile is on its own tags only -- otherwise it
 * is a tile in every tag's layout (see gowl_client_set_sticky()).  Nor
 * a window hidden by being on no tag -- minimized or swallowed -- which
 * a pin would otherwise keep on screen and focusable; nor a fullscreen
 * one, which would cover every tag (its black background with it).
 * Every visibility test uses this, not ->issticky.  A macro, not the public
 * gowl_client_is_pinned(), because it runs on each client of each arrange
 * and layout tests hand it plain structs that are not type-checkable.
 */
#define GOWL_CLIENT_PINNED(C) \
	((C)->issticky && (C)->isfloating && !(C)->isoverlay \
	 && !(C)->isfullscreen && !(C)->isminimized && !(C)->isswallowed)

/*
 * GOWL_CLIENT_INSET_TOP:
 *
 * The decoration space at the top of @C's frame that its content starts
 * below: c->deco_top, except none at all while fullscreen -- a
 * fullscreen window has no frame to keep space in.  Every place that
 * turns a frame into a content box (configure size, surface position,
 * clip, the commit-time size check) has to subtract the SAME amount, or
 * the client is configured to one size, checked against another, and
 * reconfigured on every commit.
 */
#define GOWL_CLIENT_INSET_TOP(C) \
	((C)->isfullscreen ? 0 : MAX(0, (C)->deco_top))

#define LISTEN(E, L, H)  wl_signal_add((E), ((L)->notify = (H), (L)))

/**
 * LISTEN_STATIC:
 * @E: pointer to a struct wl_signal
 * @H: the callback function
 *
 * Heap-allocates a wl_listener and adds it to the signal.  The callback
 * is responsible for calling wl_list_remove(&listener->link) and
 * free(listener) when it no longer needs the listener.
 */
#define LISTEN_STATIC(E, H) \
	do { \
		struct wl_listener *_l = \
			(struct wl_listener *)g_malloc0(sizeof(*_l)); \
		_l->notify = (H); \
		wl_signal_add((E), _l); \
	} while (0)

/* -----------------------------------------------------------
 * Core struct definitions
 * ----------------------------------------------------------- */

#ifdef GOWL_HAVE_LIBDECOR
typedef struct _GowlDecor GowlDecor;
#endif

/* A lock client that dies without unlocking is respawned, because the
 * alternative is a sealed session with no password prompt on it.  At
 * most this many attempts inside GOWL_LOCK_RESPAWN_WINDOW_US, so a lock
 * binary that crashes on startup gives up instead of spinning. */
/*
 * Who holds the session lock.
 *
 * There are two kinds of lock screen -- a lock-handler module drawing in
 * this process, and a lock program speaking ext-session-lock-v1 -- and
 * until they shared this one field neither knew about the other: a
 * second lock could cover the first, take its keys, and its own unlock
 * opened the session the first was still guarding.  The holder is
 * whoever engaged first, and only the holder (or the administrative
 * gowl_compositor_unlock_session()) releases it.
 */
typedef enum {
	GOWL_LOCK_HOLDER_NONE,      /* not locked */
	GOWL_LOCK_HOLDER_MODULE,    /* a lock-handler module */
	GOWL_LOCK_HOLDER_CLIENT,    /* a lock client: cur_lock is set */
	GOWL_LOCK_HOLDER_ORPHANED   /* a lock client that died: sealed, and
	                             * the next lock client may take over */
} GowlLockHolder;

#define GOWL_LOCK_RESPAWN_MAX       (5)
#define GOWL_LOCK_RESPAWN_WINDOW_US (G_USEC_PER_SEC * 60)

/* The most keysyms one key press is kept for: the copy the key-repeat
 * timer reads (kb_keysyms), and the one compositor_handle_key() works
 * from.  xkb returns more than one only for keys bound to a sequence. */
#define GOWL_KB_REPEAT_MAX_SYMS     (8)

/**
 * GowlLockSurface:
 * @compositor: the compositor that owns the scene tree
 * @surface: the client's lock surface
 * @tree: where it was placed in the BLOCK layer
 *
 * One output's lock surface while a session-lock client holds the
 * session.  Tracked so the layout can move and re-configure them when a
 * display is plugged in, unplugged or rearranged mid-lock; the entry
 * removes itself when the surface goes.
 */
typedef struct {
	GowlCompositor                     *compositor;
	struct wlr_session_lock_surface_v1 *surface;
	struct wlr_scene_tree              *tree;
	struct wl_listener                  destroy;
	struct wl_list                      link;
} GowlLockSurface;

/**
 * struct _GowlCompositor:
 *
 * Main compositor singleton.  Mirrors dwl's global state as embedded
 * fields in a GObject so the entire lifecycle is ref-counted.
 */
struct _GowlCompositor {
	GObject parent_instance;

	/* wlroots core */
	struct wl_display            *wl_display;
	struct wl_event_loop         *event_loop;
	struct wlr_backend           *backend;
	struct wlr_session           *session;
	struct wlr_renderer          *renderer;
	/* The GL context the PQ encode borrows, made on first use and let go
	 * of with gowl_compositor_drop_pq_encode(). */
	GowlFxGl                     *pq_gl;
	gboolean                      pq_gl_tried;
	struct wlr_allocator         *allocator;
	struct wlr_scene             *scene;
	struct wlr_compositor        *wlr_compositor;
	struct wlr_output_layout     *output_layout;

	/* Links each scene_output to its output_layout_output so wlroots
	 * auto-positions scene_outputs at the layout's coords.  Without this
	 * every scene_output sits at (0,0) and any monitor the layout places
	 * off-origin renders offscreen (and migrated clients never get a
	 * frame_done -> freeze).  Created by wlr_scene_attach_output_layout()
	 * and auto-destroyed with the scene/layout. */
	struct wlr_scene_output_layout *scene_output_layout;

	/* scene graph layers (indexed by GowlSceneLayer) */
	struct wlr_scene_tree        *layers[GOWL_SCENE_LAYER_COUNT];
	struct wlr_scene_tree        *drag_icon;
	struct wlr_scene_rect        *root_bg;
	struct wlr_scene_rect        *locked_bg;

	/* Recording indicator: four thin rects forming a frame around the
	 * whole output layout, parented directly under the scene root (so
	 * xytonode, which only searches self->layers[], can never hit
	 * them).  Enabled for exactly as long as a recording runs -- a
	 * recorder somebody cannot see running is a keylogger. */
	struct wlr_scene_rect        *rec_indicator[4];

	/* protocol globals */
	struct wlr_xdg_shell                    *xdg_shell;
	struct wlr_layer_shell_v1               *layer_shell;
	struct wlr_idle_notifier_v1             *idle_notifier;
	struct wlr_idle_inhibit_manager_v1      *idle_inhibit_mgr;
	struct wlr_session_lock_manager_v1      *session_lock_mgr;
	struct wlr_xdg_decoration_manager_v1    *xdg_decoration_mgr;
	struct wlr_output_manager_v1            *output_mgr;

	/* wlr-output-power-management: wlopm, swayidle and the like turn
	 * outputs off and on through it; the idle manager's dpms-timeout
	 * uses the same path (see gowl-output-power.c). */
	struct wlr_output_power_manager_v1      *output_power_mgr;
	struct wl_listener                       output_power_set_mode;
	/* When the idle timer turned the outputs off, so that the next
	 * input turns them back on.  An explicit `output-power off' does
	 * not set it: the key release that follows must not undo it, so
	 * that one is left to a later input past @output_power_grace. */
	gboolean                                 outputs_off_by_idle;
	gint64                                   output_power_grace;

	/* keyboard-shortcuts-inhibit: a VM console, a VNC viewer or a game
	 * asks for every key, compositor chords included.  Honoured only
	 * for the focused surface (see gowl-shortcuts-inhibit.c). */
	struct wlr_keyboard_shortcuts_inhibit_manager_v1 *shortcuts_inhibit_mgr;
	struct wl_listener                       new_shortcuts_inhibitor;

	/* wlr-foreign-toplevel-management: the writable twin of the
	 * ext-foreign-toplevel-list gowl already served.  Taskbars, wlrctl
	 * and window pickers list, activate and close windows through it
	 * (see gowl-foreign-toplevel.c). */
	struct wlr_foreign_toplevel_manager_v1  *foreign_toplevel_mgr;

	/* tearing-control-v1 and content-type-v1.  The first is how a game
	 * asks to be page-flipped without vsync; the second is how it (or a
	 * video player) says what it is showing, which is what an
	 * `on-demand' adaptive-sync output keys off. */
	struct wlr_tearing_control_manager_v1   *tearing_control_mgr;
	struct wlr_content_type_manager_v1      *content_type_mgr;

	/* text-input-v3 / input-method-v2 relay, and the virtual keyboards
	 * an input method sends declined keys back through.  Opaque; see
	 * gowl-text-input.c. */
	gpointer                                 text_input_relay;

	/* gowl sub-objects (compositor-owned) */
	GowlConfig                   *config;       /* borrowed ref */
	GowlConfig                   *owned_config; /* the last one a reload made */
	GowlModuleManager            *module_mgr;   /* borrowed ref */
	GowlIpc                      *ipc;          /* borrowed ref (may be NULL) */

	/* wp-color-management-v1: how a client declares its surface's
	 * colour space and learns what its output prefers.  NULL when the
	 * compositor could not create the global. */
	struct wlr_color_manager_v1  *color_manager;

	/* The `profiles:` entry whose outputs are all connected, chosen
	 * again on every hotplug and reload; borrowed from the config. */
	const GowlOutputProfile      *active_profile;
	gchar                        *active_profile_name; /* owned copy */

	/* Runtime-pluggable key policy.  When non-NULL, the compositor
	 * consults it on each key press to decide whether to redirect
	 * keyboard focus to an alternate target (typically the Emacs
	 * client under cmacs `--gowl`).  Always NULL in standalone and
	 * nested gowl, so the intercept path short-circuits. */
	GowlPrefixKeyPolicy          *prefix_key_policy; /* owned, nullable */

	/* Runtime-pluggable workspace manager.  When non-NULL the
	 * compositor becomes authoritative for the workspace-* signals.
	 * Default for standalone and nested: NULL (no workspaces; the
	 * global-tag model reigns).  Cmacs `--gowl' installs a
	 * #GowlFrameWorkspaceManager at startup. */
	GowlWorkspaceProvider        *workspace_provider; /* owned, nullable */

	/* ext-workspace-v1 server.  Registered during
	 * gowl_compositor_start() so external bars (waybar / eww) see
	 * workspace state once a GowlWorkspaceProvider is installed.
	 * Opaque to the compositor — defined in protocols/gowl-ext-workspace.c. */
	gpointer                      ext_workspace_manager;
	gpointer                      input_capture_protocol;

	/* Input recording (compositor-owned, always present).  Refuses to
	 * start unless the `input-recording` config key consented, which is
	 * a different switch from anything gating injection. */
	GowlInputRecorder            *input_recorder;
	gulong                        rec_changed_id;
	struct wl_event_source       *rec_stop_source;

	/* input sub-objects (owned by compositor, created in start) */
	struct wlr_seat              *wlr_seat;
	struct wlr_cursor            *wlr_cursor;
	struct wlr_xcursor_manager   *xcursor_mgr;
	struct wlr_keyboard_group    *wlr_kb_group;

	/* GObject wrappers for input sub-objects (owned, created in start) */
	GowlSeat                    *seat;
	GowlCursor                  *cursor_obj;
	GowlKeyboardGroup           *kb_group_obj;
	GowlIdleManager             *idle_mgr;
	GowlBar                     *bar;           /* NULL unless bar module active */
	gpointer                     capture_provider; /* GowlCaptureProvider* (screencast) */

	/*
	 * The module that claimed the gesture in progress, if any.  Held for
	 * the whole gesture rather than re-asked per update, because a
	 * handler that stopped claiming halfway would drop the rest of the
	 * swipe into the focused client mid-motion.  Unowned: modules outlive
	 * gestures.
	 */
	GowlGestureHandler           *gesture_claimant;
	GowlGestureHandler           *pinch_claimant;

	/* keybind state for key-repeat.  The keysyms are a COPY: xkb hands
	 * out a pointer into the keymap, and a bind that replaces the
	 * keymap (reload_config) freed it under the armed timer.  A press
	 * with more keysyms than this is truncated, which no real keymap
	 * comes near. */
	gint                          kb_nsyms;
	xkb_keysym_t                  kb_keysyms[GOWL_KB_REPEAT_MAX_SYMS];
	guint32                       kb_mods;
	/* Bumped by every keymap change, so a press can tell that the
	 * bind it ran replaced the keymap and must not arm a repeat. */
	guint                         keymap_serial;
	struct wl_event_source       *key_repeat_source;
	/* Whether the bind that last matched may repeat while held
	 * (GOWL_KEYBIND_FLAG_NO_REPEAT unset). */
	gboolean                      kb_repeat_ok;

	/* The key mode in force, or NULL for the default.  A bind in a
	 * mode is only consulted while its mode is in force; a key not
	 * bound in the mode goes to the client as usual. */
	gchar                        *key_mode;
	/* Key modes declared by something other than a keybind's `mode:'
	 * (the hotkey module's `modes:'): owner -> GStrv.  See
	 * gowl_compositor_declare_key_modes(). */
	GHashTable                   *declared_modes;

	/* The keyboard layout group last seen, so a switch made by an xkb
	 * option (grp:alt_shift_toggle) is announced like one made by the
	 * `switch-layout' action. */
	guint                         last_kb_group;

	/* Every input device handed over by the backend (gowl-input-config.c),
	 * so a settings or keymap change on reload reaches devices already
	 * plugged in. */
	GList                        *input_devices;

	/* Per-device input remapping (gowl-input-remap-core.c).  Records
	 * exist only once a GowlInputRemapper module is active; with none
	 * the table stays NULL and every hook returns at once.
	 * remap_feeding is TRUE while a remapped key is inside
	 * compositor_handle_key(), which only stops key repeat being armed
	 * for it: a remap is one press, one output. */
	GHashTable                   *remap_devices;
	guint                         remap_next_id;
	gboolean                      remap_feeding;
	gpointer                      remap_identify;
	/* Game controllers (gowl-input-remap-pad.c): NULL until a remapper
	 * is active, so a session without one never looks at /dev/input. */
	gpointer                      remap_pads;

	/* A configured gesture in progress.  A finger count with any
	 * gesture bound is claimed for the whole gesture, like a module
	 * claimant; the travel is summed and read at the end. */
	gboolean                      gesture_bound;
	guint                         gesture_fingers;
	gdouble                       gesture_dx;
	gdouble                       gesture_dy;
	gboolean                      pinch_bound;
	guint                         pinch_fingers;
	gdouble                       pinch_scale;

	/* client / monitor lists */
	GList                        *monitors;   /* GList of GowlMonitor* */
	GList                        *clients;    /* GList of GowlClient* (tiling) */

	GList                        *fstack;     /* GList of GowlClient* (focus) */
	GowlMonitor                  *selmon;     /* selected monitor */

	/* X11 override-redirect surface that currently holds an exclusive
	 * keyboard grab (e.g. a Zoom/GIMP/Java popup menu).  While set, the
	 * compositor must not steal focus from it (sloppy focus, refocus on
	 * arrange), or the menu loses its grab and self-dismisses.  Ported
	 * from dwl's exclusive_focus.  Unowned; cleared on the surface's
	 * unmap.  See on_client_map / gowl_compositor_focus_client. */
	GowlClient                   *exclusive_focus;

	/* Keyboard-interactive layer surface (a launcher such as wofi, an
	 * on-screen keyboard) that currently holds the keyboard.  The
	 * layer-shell equivalent of @exclusive_focus above, and needed for
	 * the same reason: without it any later focus change -- an arrange,
	 * a pointer enter, or a host embedder (cmacs `--gowl') syncing its
	 * own idea of focus -- silently takes the keyboard back and leaves
	 * the launcher visible, on top, and deaf, with no way to type into
	 * it or dismiss it.  A separate field rather than a widened
	 * @exclusive_focus because that one is typed #GowlClient and a
	 * layer surface is not a client.  Unowned; set in
	 * gowl_compositor_arrangelayers(), cleared on unmap, destroy, and
	 * session lock.  See gowl_focus_decide(). */
	GowlLayerSurface             *exclusive_layer;

	/* state */
	gboolean   running;
	gboolean   locked;
	/* Set by gowl_effects_finish() as teardown begins.  From then on no
	 * scene-effect provider hears of anything: finalize still unmaps and
	 * destroys every client after it, and a provider woken for those
	 * would re-bind a compositor already being finalized, or take new
	 * buffers from a renderer about to go.  See gowl-effects.c. */
	gboolean   effects_finished;
	const char *socket_name;

	/* laptop-lid output management (see gowl-lid-policy.h) */
	gboolean            lid_closed;          /* TRUE = lid shut */
	/* Every switch device is listened to (each a GowlSwitchDevice,
	 * freed with its device), and the lid is whichever one reports
	 * WLR_SWITCH_TYPE_LID: tracking only the first switch took a
	 * convertible's tablet-mode switch for the lid when it enumerated
	 * first, and the real lid was never heard. */

	/* Externally-pushed raw-frame sinks (see gowl-frame-sink.h).  gowl does
	 * NOT render these — an outside producer (e.g. cmacs rendering libregnum
	 * screensavers) hands in finished ARGB8888 frames, so gowl gains no
	 * libregnum/GL dependency.  Owned, created lazily, nullable. */
	GowlFrameSink      *wallpaper_sink;      /* BG layer, above static wallpaper */
	GowlFrameSink      *lock_sink;           /* BLOCK layer, kept at bottom */

	/* border colours parsed from config (RGBA floats) */
	float focus_color[4];
	float unfocus_color[4];
	float urgent_color[4];
	float fullscreen_bg_color[4];
	float root_color[4];

	/* embedded wl_listeners (compositor-level events) */
	struct wl_listener new_output;
	struct wl_listener new_input;
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;
	struct wl_listener new_layer_surface;
	struct wl_listener new_xdg_decoration;
	struct wl_listener layout_change;
	struct wl_listener gpu_reset;
	/* The renderer swap a lost renderer schedules; see on_gpu_reset(). */
	struct wl_event_source *gpu_reset_idle;
	/* Re-places every window once the background changed; see
	 * gowl_compositor_backdrop_changed(). */
	struct wl_event_source *backdrop_idle;
	struct wl_listener new_idle_inhibitor;
	struct wl_listener new_session_lock;
	struct wl_listener request_activate;

	/* wp_security_context_v1: tells a sandboxed client (Flatpak) from
	 * the desktop's own, for the global filter in
	 * gowl-security-context.c.  Owned by the display. */
	struct wlr_security_context_manager_v1 *security_context_mgr;

#ifdef GOWL_HAVE_XWAYLAND
	struct wlr_xwayland *xwayland;
	struct wl_listener   new_xwayland_surface;
	struct wl_listener   xwayland_ready;
	/* Our own X connection, for confirming that Xwayland has moved
	 * focus / processed a key before input moves on (see
	 * gowl-xwayland-sync.c).  Made on the first X11 delivery, dropped
	 * when its connection dies. */
	struct _GowlXwaylandSync *xsync;
	struct wl_event_source   *xsync_source;
#endif

	/*
	 * Targeted delivery (gowl-client-input.c).  A batch defers putting
	 * focus back until its outermost end, so input for several windows
	 * costs one restore instead of one per window.
	 *
	 * batch_x_moved: X input focus was moved off batch_x_origin, which
	 * is the X11 window to give it back to (NULL: nothing had it).
	 * batch_wl_moved: the seat's keyboard was moved off batch_wl_origin
	 * onto an Xwayland surface for X11 delivery.  Both pointers are
	 * unowned and only live for the length of one batch, which never
	 * outlives the call stack that opened it.
	 */
	guint                       batch_depth;
	gboolean                    batch_x_moved;
	GowlClient                 *batch_x_origin;
	gboolean                    batch_wl_moved;
	struct wlr_surface         *batch_wl_origin;
	/* Keycodes sent to X11 windows in this batch, with the X server's
	 * state for each before the batch touched it: the end puts that
	 * state back, so the window focus returns to finds the server as
	 * it left it (see gowl_xwayland_sync_key_is_down()).  element-type
	 * GowlBatchKey, NULL until a batch first needs it. */
	GArray                     *batch_x_keys;
	guint                       delivery_timeout_ms;

	/* session lock state */
	struct wlr_session_lock_v1 *cur_lock;
	/* Who may open the session again (see GowlLockHolder).  Changed
	 * together with `locked', and only where `locked' is. */
	GowlLockHolder     lock_holder;
	struct wl_listener lock_new_surface;
	struct wl_listener lock_destroy;
	struct wl_listener lock_unlock;
	/* Every surface the lock client has put up, so the layout can move
	 * and re-configure them when a display is plugged in, unplugged or
	 * rearranged while the screen is locked.  Element type
	 * #GowlLockSurface; each removes itself on destroy. */
	struct wl_list     lock_surfaces;
	/* How the lock is respawned when its client dies without
	 * unlocking, and a monotonic clock of the last few attempts so a
	 * lock that crashes on startup is not restarted forever. */
	gint64             lock_respawns[GOWL_LOCK_RESPAWN_MAX];
	gint               lock_respawn_next;
	/* Set while gowl_compositor_unlock_session() is taking a lock
	 * client down on purpose, so its ::destroy is read as "asked to go"
	 * rather than "died, put it back". */
	gboolean           lock_override;
	/* logind: lock before suspend, honour loginctl lock-session,
	 * report the locked hint.  NULL when the session integration is
	 * switched off or could not start. */
	GowlLogind        *logind;
	struct wl_listener output_mgr_apply;
	struct wl_listener output_mgr_test;
	struct wl_listener xdg_activation_request;
	/* The xdg-activation global, for the tokens gowl mints for its own
	 * launches (gowl_compositor_launch_environ()).  Owned by the
	 * display; NULL when it could not be created. */
	struct wlr_xdg_activation_v1 *xdg_activation;

	/* seat listeners */
	struct wl_listener request_cursor;
	struct wl_listener request_set_shape;
	struct wl_listener request_set_sel;
	struct wl_listener request_set_psel;
	struct wl_listener seat_set_sel;     /* clears: see on_seat_set_sel() */
	struct wl_listener seat_set_psel;
	struct wl_listener request_start_drag;
	struct wl_listener start_drag;
	/* The drag in progress ending.  Enter is not sent during a drag,
	 * so the surface under the pointer when it ends has to be entered
	 * again; until something moved the pointer, the drag's source kept
	 * the pointer focus.  Added at start_drag, removed when it fires. */
	struct wl_listener drag_destroy;
	struct wl_listener request_set_cursor_shape;

	/* cursor listeners */
	struct wl_listener cursor_motion;
	struct wl_listener cursor_motion_absolute;
	struct wl_listener cursor_button;
	struct wl_listener cursor_axis;
	struct wl_listener cursor_frame;

	/* touchpad gestures (swipe/pinch/hold), relayed to clients via the
	 * pointer-gestures protocol */
	struct wlr_pointer_gestures_v1 *pointer_gestures;
	struct wl_listener cursor_swipe_begin;
	struct wl_listener cursor_swipe_update;
	struct wl_listener cursor_swipe_end;
	struct wl_listener cursor_pinch_begin;
	struct wl_listener cursor_pinch_update;
	struct wl_listener cursor_pinch_end;
	struct wl_listener cursor_hold_begin;
	struct wl_listener cursor_hold_end;

	/* keyboard listeners */
	struct wl_listener kb_key;
	struct wl_listener kb_modifiers;

	/* cursor grab state (for interactive move/resize) */
	gint      cursor_mode;    /* GowlCursorMode */
	GowlClient *grabbed_client;
	/*
	 * Set (atomically, from any thread) by gowl_cursor_set_mode(NORMAL)
	 * and acted on by the compositor's own thread at the next pointer
	 * event, before that event could move the window further.  The
	 * setter cannot end the drag itself: it is reachable through GI
	 * from a thread that does not hold the embedder's lock, and the
	 * drag's state is the dispatch thread's.
	 */
	gint        cursor_abandon_request;
	/*
	 * Depth of gowl_compositor_inject_*() calls in progress.  Input a
	 * program injected through that API (an agent's desktop tools,
	 * broadcast, macros, a hotkey's Send) is not the person at the
	 * machine: while this is non-zero the input funnels do not reset
	 * idle or the auto-lock, and GowlCursor's signals stay quiet.  The
	 * RemoteDesktop/KVM ingress is the person at another keyboard and
	 * says so itself (gowl_compositor_note_remote_presence()).
	 */
	guint       inject_depth;
	/* The physical key compositor_handle_key() is deciding, as evdev
	 * keycode + 1 (0: none): gowl_compositor_get_current_keycode(). */
	guint32     current_keycode;
	/* The pen (a GowlTabletTool) whose stroke started the running move
	 * or resize, or NULL for a pointer's.  Its tip coming up ends the
	 * grab (gowl_compositor_end_tool_grab()); its motion drives it. */
	gpointer    grab_tool;
	gdouble   grab_x, grab_y;
	struct wlr_box grab_geobox;
	guint32   resize_edges;
	/*
	 * Buttons held down, as the compositor saw them (pressed after the
	 * InputCapture diversion, which sends a click to another machine
	 * and never here; released before it, wherever the release goes).  Not the seat's count: the seat only counts the
	 * presses a client was given, and a Super+drag or a click on the
	 * bar never reaches one.  A grab -- implicit (PRESSED) or a move or
	 * resize -- ends when the LAST of these comes up, so a second
	 * button pressed in the middle of a drag neither ends nor abandons
	 * it.
	 */
	guint32   held_buttons[16];
	guint     held_count;
	/*
	 * The implicit grab: where the surface that took the press was, in
	 * layout coordinates, when it was pressed.  While a button holds a
	 * press a client was given, motion keeps going to that surface at
	 * cursor - press_origin, wherever the cursor is, the way every X
	 * server and every other compositor does it; see
	 * pointer_implicit_grab().
	 */
	gdouble   press_origin_x, press_origin_y;
	/*
	 * Interactive resize pacing.  The pointer reports up to a thousand
	 * times a second and a client can lay itself out perhaps sixty, so
	 * sending a configure per motion event buries it: it falls further
	 * behind with every event, and the resize looks laggy however fast
	 * the compositor is.  The newest size the pointer asks for waits
	 * here and goes out only when the client has committed the last one
	 * (grabbed_client->resize back to 0) and at most once per output
	 * frame -- see resize_flush().  @resize_sent_us is when the last one
	 * went, for both limits and for giving up on a client that never
	 * answers.
	 */
	struct wlr_box resize_pending;
	gboolean       resize_has_pending;
	gint64         resize_sent_us;

	/* PIDs that should be floated + hidden on map (for embedding) */
	GArray  *prefloat_pids;
	/* New-style prefloat: GArray of GowlPrefloatHintEntry for
	 * dropdown-style pid→client capture with explicit geometry
	 * and a caller-owned on_mapped callback.  Orthogonal to the
	 * legacy prefloat_pids embedder path. */
	GArray  *prefloat_hints;
	/* PIDs whose client should adopt a specific tag bitmask on map
	 * (for "launch into tag N").  GArray of GowlPretagEntry,
	 * consumed on first match.  Orthogonal to prefloat. */
	GArray  *pretag_pids;

	/* Staged windows (gowl-stage.c): a headless backend of our own,
	 * added to the multi-backend, whose outputs are never in the
	 * layout.  Each staged window gets one output sized to it, so it
	 * keeps painting, can be captured and clicked, and is on no
	 * screen anybody is looking at.  stage_pids is a GArray of
	 * GowlStagePidEntry, consumed on the pid's first map. */
	struct wlr_backend *stage_backend;
	GList   *stages;
	GArray  *stage_pids;
	guint    stage_max;
	gint     stage_refresh_mhz;

	/* Key intercept callback (embedder hook) */
	GowlKeyInterceptFunc key_intercept_func;
	gpointer             key_intercept_data;

	/* GOWL_ACTION_CUSTOM handler (embedder hook).  Lets a keybind
	 * run embedder code -- for cmacs, an Elisp form -- instead of
	 * being limited to the built-in actions and spawn. */
	GowlCustomActionFunc custom_action_func;
	gpointer             custom_action_data;

	/* InputCapture: the D-Bus-free capture state machine driven by the
	 * xdg-desktop-portal-gowl backend over the gowl-input-capture
	 * protocol.  NULL when no capture session exists.  prev_cursor_x/y
	 * hold the last cursor position so motionnotify can test the motion
	 * segment against installed barriers.  cap_motion_dx/dy hold the RAW
	 * (pre-clamp) motion delta of the in-flight event: wlr_cursor_move
	 * clamps the cursor to the layout, so the cursor position alone never
	 * crosses an edge barrier (it pins at the edge); barrier-crossing must
	 * test prev + raw-delta (the DESIRED, unclamped target) instead. */
	GowlInputCapture *input_capture;
	gulong            input_capture_active_handler;
	/* The surface that had the keyboard when capture activated.  Its
	 * focus is cleared for the duration -- a wl_keyboard.leave is how a
	 * client learns that every key it saw pressed is now released, and
	 * the releases themselves are on their way to the other machine --
	 * and handed back on deactivation, with whatever is still held. */
	struct wlr_surface *capture_kb_focus;
	struct wl_listener  capture_kb_focus_destroy;
	gdouble           prev_cursor_x;
	gdouble           prev_cursor_y;
	gdouble           cap_motion_dx;
	gdouble           cap_motion_dy;

	/* Absolute motion, tracked as the DEVICE's own position.  A tablet,
	 * a VM's mouse or a software-KVM sender says where the pointer
	 * should be, and the delta a locked client reads is the change in
	 * that, not the distance from a cursor the lock is holding still:
	 * measured against a cursor that is not moving, positions five
	 * pixels apart report five, ten, fifteen -- the accumulated distance
	 * from the lock point -- and a mouselook accelerates.  abs_track_x/y
	 * is the last position asked for; abs_track_cursor_x/y is where the
	 * cursor stood once that position had been dealt with, so a cursor
	 * moved by anything else since resets the baseline to wherever it
	 * now is.  See absolute_motion_delta(). */
	gboolean          abs_track_valid;
	gdouble           abs_track_x;
	gdouble           abs_track_y;
	gdouble           abs_track_cursor_x;
	gdouble           abs_track_cursor_y;

	/* Graphics tablets (tablet-v2).  Kept as lists rather than a single
	 * device because a tablet, its pad, and each tool the user picks up
	 * are separate libinput devices with separate lifetimes. */
	struct wlr_tablet_manager_v2 *tablet_manager;
	struct wl_list tablets;       /* GowlTablet.link */
	struct wl_list tablet_tools;  /* GowlTabletTool.link */
	struct wl_list tablet_pads;   /* GowlTabletPad.link */

	/* Pointer lock and confinement (pointer-constraints-v1) plus the
	 * relative motion stream (relative-pointer-v1) that a locked client
	 * reads instead of absolute position.  The two are one feature in
	 * practice: locking the pointer without a relative stream leaves a
	 * client with no motion input at all.
	 *
	 * active_constraint is the constraint whose surface currently has
	 * pointer focus, or NULL.  At most one can be active at a time --
	 * the protocol says so, and it is also the only thing that makes
	 * sense for a cursor. */
	/* Every layout the compositor can arrange with, built-in and
	 * module-provided as peers.  See gowl-layout-registry.c. */
	GPtrArray *layouts;    /* element-type GowlLayoutEntry* */

	/* Gamma / colour temperature (wlr-gamma-control-v1).  This is what
	 * gammastep, wlsunset and every other night-light program drives;
	 * without it they exit with "compositor does not support gamma
	 * control" and the screen stays blue at midnight. */
	struct wlr_gamma_control_manager_v1 *gamma_control_mgr;
	struct wl_listener gamma_set;

	struct wlr_relative_pointer_manager_v1 *relative_pointer_mgr;
	struct wlr_pointer_constraints_v1      *pointer_constraints;
	struct wlr_pointer_constraint_v1       *active_constraint;
	/* Pending focus resync after a cursor-hint warp; see
	 * on_active_constraint_destroy(). */
	struct wl_event_source                 *constraint_resync_idle;
	struct wl_listener new_pointer_constraint;
	struct wl_listener active_constraint_destroy;

	/*
	 * Compositor-initiated confinement: the pointer kept inside the
	 * focused window because the USER asked (a keybind, a
	 * `confine-pointer' rule, IPC), not the client.  See "Compositor
	 * pointer confinement" in gowl-compositor.c.
	 *
	 * confine_client is unowned.  It is cleared on that client's unmap
	 * and destroy, before anything of it is torn down, and every use
	 * re-checks that it still has a scene -- a client that is gone
	 * between the two is released rather than read.
	 *
	 * A client's own constraint outranks this one: while
	 * active_constraint is set the motion path consults it alone, and
	 * this resumes by itself the moment the client lets go.
	 */
	GowlClient *confine_client;
	/* The confinement came from a `confine-pointer' rule, not a key. */
	gboolean    confine_by_rule;
	/* Keyboard focus is pinned while confined (pointer-confine-focus-pin
	 * at the moment it began). */
	gboolean    confine_pin;
	/* What its output was viewing when it began; a change releases.
	 * confine_mon is that output, compared by identity only -- never
	 * dereferenced -- so a window that changes output is followed. */
	GowlMonitor *confine_mon;
	guint32     confine_tagset;
	/* The id of a ruled client the user let go of by hand.  Its rule
	 * does not take it again until focus has been elsewhere; 0 for
	 * none.  An id, not a pointer, so it can never dangle. */
	guint       confine_suppressed_id;

	/* Client map callback (embedder hook) */
	GowlClientMapFunc client_map_func;
	gpointer          client_map_data;

#ifdef GOWL_HAVE_LIBDECOR
	/* Nested Wayland decoration (libdecor) */
	GowlDecor           *decor;             /* NULL when not nested */
	struct wlr_backend  *nested_wl_backend; /* Wayland sub-backend */
	struct wlr_output   *default_wl_output; /* default output to destroy */
	gchar               *parent_wl_display; /* parent $WAYLAND_DISPLAY */

	/*
	 * Whether gowl found itself inside somebody else's graphical
	 * session: a parent WAYLAND_DISPLAY or DISPLAY at the moment it
	 * started, before it overwrote either with its own.
	 *
	 * This decides whether gowl manages the systemd user session, and
	 * getting it wrong is not subtle --- stopping graphical-session.target
	 * on the way out of a NESTED session tears down the host's entire
	 * desktop, every application in it included.
	 */
	gboolean             inside_foreign_session;
#endif

	/*
	 * The window on_client_map() is in the middle of mapping, else
	 * NULL.  Its rules, hints and embedder may embed it before the map
	 * path lists it; gowl_foreign_toplevel_client_relist() leaves such
	 * a window to the map path, or it would announce `client-removed'
	 * for a window never announced.  Kept last: modules read this
	 * struct.
	 */
	GowlClient          *mapping_client;
};

/**
 * struct _GowlMonitor:
 *
 * Represents a physical output.  Holds per-output tag state, layout
 * config, and the wlroots output/scene objects.
 */
struct _GowlMonitor {
	GObject parent_instance;

	struct wlr_output       *wlr_output;
	struct wlr_scene_output *scene_output;

	/* A client set a gamma ramp for this output and it has not been
	 * committed yet.  Gamma cannot be applied on its own: it goes into
	 * the same wlr_output_state as the frame, so the flag is what
	 * carries the request from the protocol handler to the next
	 * commit. */
	gboolean gamma_dirty;

	/*
	 * Whether a client on this output was still animating as of the
	 * last frame.  Per-monitor so that an animation on one screen does
	 * not hold every other screen at full refresh for its duration.
	 */
	gboolean effect_live;
	struct wlr_scene_rect   *fullscreen_bg;

	/* Powered off through wlr-output-power-management or the idle
	 * timer, as opposed to disabled by the lid policy: the output
	 * stays in the layout with its clients, and comes straight back. */
	gboolean powered_off;
	/* The mode it ran at when it was powered off, so powering on
	 * restores it rather than the preferred mode: a 1080p mode set
	 * on a 4K panel (wlr-randr, kanshi) must survive a DPMS wake.
	 * @power_mode is one of the output's own modes (they live as
	 * long as it does), NULL for a custom mode, which is kept in
	 * @power_width/@power_height/@power_refresh. */
	struct wlr_output_mode *power_mode;
	gint     power_width;
	gint     power_height;
	gint     power_refresh;
	/* Adaptive sync as configured (`vrr' in monitors:), -1 unset, 0
	 * off, 1 on, 2 on demand; and whether the last commit enabled it,
	 * so on-demand only touches the output state on a change. */
	gint     vrr_mode;
	gboolean vrr_enabled;

	/* HDR: whether the output is currently driven in BT.2020 + PQ at
	 * 10 bits, and what its render format was before, so turning it
	 * off restores the format rather than guessing at 8-bit. */
	gboolean hdr_enabled;
	/* Said once per output, because "the display can do HDR but this
	 * compositor cannot colour-manage it" is the only actionable form
	 * of that refusal and repeating it per poll is noise. */
	gboolean hdr_renderer_warned;
	/* The `hdr-bpc' policy the current HDR commit was made under, so a
	 * change to it can be noticed.  The depth is chosen inside
	 * gowl_monitor_set_hdr() and nowhere else, so without this a
	 * property change is a setting that silently does nothing until
	 * somebody happens to toggle HDR. */
	gint     hdr_bpc_committed;
	/* Frames that did not reach the screen, in a row, and the timer
	 * that asks for the next one once there have been a few.
	 * wlr_output_schedule_frame() falls back to an IDLE source when no
	 * page flip is in flight, so an output whose commits are failing
	 * must never be asked for its next frame immediately: it would spin
	 * at the speed of the event loop, rendering the whole scene each
	 * time, with nothing in any log. */
	guint    commit_failures;
	/* The backoff timer: a wl_event_loop timer, never a GLib one.
	 * GLib's default context is not the compositor's: standalone
	 * nothing iterates it, so the retry never fired and a backed-off
	 * output stopped asking for frames; under cmacs --gowl Emacs's
	 * thread iterates it, so the retry ran beside the dispatch thread
	 * with no lock, against a monitor it could be destroying. */
	struct wl_event_source *frame_retry;
	gboolean frame_retry_armed;
	/*
	 * The next frame a throttled effect wants, and the timer that asks
	 * for it.  An animated backdrop drawing at 30 fps used to answer
	 * "live" on every vblank, which made this output render and commit
	 * the whole, unchanged scene at full refresh between its redraws --
	 * 120 commits a second for 30 new pictures, and a panel that could
	 * never drop into self-refresh.  Instead the effect names WHEN it
	 * next draws (gowl_compositor_monitor_wake_at()) and this timer,
	 * on the compositor's own event loop like frame_retry, asks for
	 * that frame and no other.  0 means nobody asked this tick.
	 */
	gint64 effect_wake_us;
	struct wl_event_source *effect_wake;
	/*
	 * The PQ encode: the scene is rendered into `pq_scene' and then
	 * encoded into `pq_out', which is what gets committed.  Two
	 * swapchains rather than one because a shader cannot read and write
	 * the same buffer, and both are made with
	 * wlr_output_configure_primary_swapchain() so they carry whatever
	 * format and modifiers this output is actually scanning out.
	 *
	 * Only ever allocated on an output in HDR under a renderer that
	 * cannot colour-manage, which is the only case the encode is for.
	 */
	struct wlr_swapchain *pq_scene;
	struct wlr_swapchain *pq_out;
	gboolean              pq_warned;
	gboolean              pq_logged;
	guint32  hdr_prev_render_format;
	/* The DRM fourcc HDR is actually being driven at, 0 for "whatever
	 * the output was already using" -- which means 8 bits per channel,
	 * because every 10-bit format was refused. */
	guint32  hdr_format;
	/* What the display said about its own brightness range, read out
	 * of its EDID the first time HDR is asked for.  Declaring a
	 * mastering luminance the panel cannot reach makes it tone-map
	 * content that already fitted, so these are read rather than
	 * guessed; `edid_read' distinguishes "nothing there" from "not
	 * looked at yet" so a display without one is not re-read on every
	 * toggle. */
	gboolean    edid_read;
	GowlEdidHdr edid_hdr;

	struct wlr_box m;   /* monitor area, layout-relative */
	struct wlr_box w;   /* window area (minus bar / layer-shell) */

	/*
	 * Whether the output currently has a box in the output layout.
	 *
	 * FALSE while it is disabled by the lid policy or on its way out.
	 * `m' then still holds the geometry it had before it left, which is
	 * useful (it is what it will probably come back as) and dangerous:
	 * anything that DRAWS from `m' -- the wallpaper, the bar -- must
	 * skip an output that is not in the layout, or it renders a
	 * screen-sized picture at coordinates that describe nothing.
	 */
	gboolean in_layout;

	/*
	 * A position asked for while the output is out of the layout
	 * (switched off, or lid-closed): kept, and used when it joins the
	 * layout again (monitor_join_layout()).  Adding it to the layout
	 * there and then -- which gowl_monitor_set_position() used to do --
	 * put a dark output back in the layout behind the compositor's
	 * back, where the cursor and new windows could land on it.
	 */
	gboolean has_pending_pos;
	gint     pending_x;
	gint     pending_y;

	/*
	 * Bumped whenever what is BEHIND the windows on this output changes
	 * in a way the scene cannot tell an effect about: a new wallpaper,
	 * a fade between two finishing.  Every backdrop effect keeps one
	 * capture of the background per output (a capture is a full scene
	 * render), and compares this to the serial it was taken under ---
	 * see GowlFxCaptureKey and gowl_compositor_backdrop_changed().
	 */
	guint64  backdrop_serial;

	guint32  tagset[2];
	guint    seltags;    /* index into tagset[] (0 or 1) */
	guint    sellt;      /* legacy layout index; superseded by layout_name */
	/* The monitor's layout, by NAME rather than by index into an array
	 * that a module can grow or shrink under it.  NULL means "the first
	 * registered layout", so a freshly created monitor needs no
	 * initialisation to start in tile. */
	gchar   *layout_name;
	/* Scrolling layout: how far the column strip is scrolled, in
	 * pixels, and which client the viewport last followed. */
	gint     scroll_x;
	gint     nmaster;
	gdouble  mfact;
	gboolean vsplit;     /* TRUE: master row on top, stack row below (vsplit) */
	gchar   *layout_symbol;

	GowlCompositor *compositor;  /* back-reference (unowned) */

	/*
	 * The output's name, copied when the output goes.  on_monitor_destroy()
	 * clears `wlr_output' (wlroots frees it as soon as that listener
	 * returns), but a monitor-removed handler running later -- under
	 * cmacs every Lisp handler is deferred to Emacs's thread, holding
	 * only a ref on this object -- still needs to know WHICH output went.
	 * gowl_monitor_get_name() answers from here once `wlr_output' is
	 * NULL.  NULL while the output is alive.
	 */
	gchar   *gone_name;

	/* per-monitor layer surfaces (GList of GowlLayerSurface*) */
	GList   *layer_surfaces;

	/* embedded wl_listeners */
	struct wl_listener frame;
	struct wl_listener destroy;
	struct wl_listener request_state;
};

/**
 * struct _GowlClient:
 *
 * Represents an XDG toplevel client window.  Holds geometry, tags,
 * display state, and wlroots scene/surface objects.
 */
struct _GowlClient {
	GObject parent_instance;

	guint   id;             /* unique monotonic client ID */
	gboolean destroyed;     /* the window is gone; see gowl_client_is_destroyed() */
	/* Window swallowing (gowl-compositor.c, "Swallowing").  A swallowed
	 * terminal is on no tag (isswallowed, its tags kept in
	 * swallow_tags) and points weakly at the window that took its
	 * place; that window points weakly back.  Weak both ways: either
	 * may go first. */
	gboolean isswallowed;
	guint32  swallow_tags;
	GWeakRef swallowed_by;  /* on the terminal: the window in its place */
	GWeakRef swallowing;    /* on that window: the terminal it hides */
	struct wlr_xdg_toplevel *xdg_toplevel;
#ifdef GOWL_HAVE_XWAYLAND
	struct wlr_xwayland_surface *xwayland_surface; /* non-NULL => X11 client */
#endif
	struct wlr_scene_tree   *scene;          /* client container node */
	struct wlr_scene_tree   *scene_surface;  /* xdg_surface node */
	/* xdg popups of this window, a sibling of @scene_surface kept at
	 * its position (the window geometry origin), so popups land where
	 * the client placed them and escape @scene_surface's clip.  NULL
	 * for X11 and unmapped windows. */
	struct wlr_scene_tree   *popups;
	struct wlr_scene_rect   *border[4];      /* top, bottom, left, right */

	struct wlr_box geom;    /* layout position including border */
	struct wlr_box prev;    /* saved geometry for fullscreen restore */
	/*
	 * The frame as it is actually DRAWN, in layout coordinates: where
	 * @scene sits and how big the decoration was made.  Not the same as
	 * @geom, and that difference is load-bearing.
	 *
	 * A layout that allows overflow (scrolling) keeps @geom unclipped on
	 * purpose -- it is the window's logical place in a strip wider than
	 * the screen -- while gowl_compositor_clip_client_geometry() puts the
	 * scene node at the on-screen intersection instead.  Anything that
	 * reads @geom to decide where the window is on the OUTPUT is then
	 * wrong by however far the window hangs off, and the blur module
	 * reading it handed wlroots a source box past the end of its
	 * backdrop texture, tripping an assert that took the whole session
	 * down.  Effects want this; @geom is for layout.
	 */
	struct wlr_box frame;

	gfloat border_color[4];  /* unfaded, premultiplied decoration color */

	guint32  tags;
	guint    bw;             /* border width in pixels */
	gboolean isfloating;
	gboolean isurgent;
	gboolean isfullscreen;
	/* Pinned: shown on every tag of its monitor, whatever is viewed --
	 * but only while floating; test it with GOWL_CLIENT_PINNED().
	 * Its own tags are kept, so unpinning puts it back where it was. */
	gboolean issticky;

	/*
	 * A FLOATING window the user pushed BEHIND the tiling.
	 *
	 * Floating means "on top" -- that is what the FLOAT scene layer is
	 * -- and there is no way to keep a floating window around while
	 * working on the tiles underneath it.  This says the window is
	 * drawn in the TILE layer at the bottom of it instead, so it is
	 * still floating (out of the layout, its own geometry, focusable)
	 * but behind everything tiled.
	 *
	 * Only meaningful while @isfloating is set and @isfullscreen is
	 * not; taking the window out of floating, or into fullscreen,
	 * clears it, because "behind" has no meaning for either and a flag
	 * that survived would surprise whoever came back to the window.
	 */
	gboolean isbelow;

	/*
	 * Kept above every other floating window: in the ABOVE scene layer,
	 * which nothing a click or a raise does to an ordinary floating
	 * window can cover.  The opposite of @isbelow and exclusive with it,
	 * and, like it, only meaningful while @isfloating is set and
	 * @isfullscreen is not: leaving floating clears it, for the same
	 * reason -- a flag that outlived the window's floating would lift
	 * it out of nowhere the next time it floated.
	 */
	gboolean isabove;

	/*
	 * Floated BY A WORKSPACE MODE rather than for a reason of its own.
	 *
	 * The floating-desktop module floats every window on a workspace
	 * put in that mode, and on leaving it has to tile those windows --
	 * and only those.  A dialog, a window a rule floated, one the user
	 * floated by hand and a pinned one are all floating too, for
	 * reasons that outlive the mode, and re-tiling them would be the
	 * mode undoing decisions it never made.  So the module marks what
	 * it floated, here.
	 *
	 * On the client and not in a table the module keeps, because the
	 * flag has to follow the window everywhere a window goes: to another
	 * tag, to another output, across a config reload and a monitor
	 * unplug -- and die with it, which a side table keyed by pointer
	 * gets wrong the first time an address is reused.  The compositor
	 * never reads it; it only carries it.
	 */
	gboolean mode_floated;

	/*
	 * Pixels at the top of the frame, inside the border, kept for a
	 * decoration a module draws there -- the floating desktop's title
	 * bar.  The window's content starts below it, and the size the
	 * client is configured to is the frame less the border AND this.
	 *
	 * Part of the frame (c->geom) rather than drawn above it, so that
	 * everything that reads the frame -- the blur behind a window, its
	 * shadow, rounded corners, an animation, a capture of the window --
	 * includes the title bar without having to know it exists.  Ignored
	 * while fullscreen; read it through GOWL_CLIENT_INSET_TOP().
	 */
	gint     deco_top;

	/*
	 * Minimized: put on no tag (tags == 0) so no view shows it and no
	 * layout counts it, the way a hidden overlay is, with the tags it
	 * came from kept in @minimized_tags for the restore.  An overlay is
	 * never minimized.  See gowl_compositor_minimize_client().
	 */
	gboolean isminimized;
	guint32  minimized_tags;

	/* The user took this window out of fullscreen by hand.  A client
	 * that asks to go fullscreen again is refused until the user says
	 * otherwise -- without this a game re-asserts fullscreen the
	 * instant it loses it, and the key appears not to work. */
	gboolean fullscreen_denied;
	/* #GowlClientRuleFlags set by a window rule: what the effect
	 * modules and the idle manager leave alone or take up. */
	guint    rule_flags;
	gboolean isembedded;     /* externally managed (skip arrange) */
	/* On a stage (gowl-stage.c): also isembedded, on no tag, and
	 * positioned where only its own headless output looks.  `stage'
	 * is the GowlStage that owns that output, NULL otherwise. */
	gboolean isstaged;
	gpointer stage;
	/* Asked to map staged, but no stage could be had (every one taken,
	 * or its output could not be made): it maps minimized instead,
	 * never shown and never focused, and gowl_stage_announce_refused()
	 * says so.  Only meaningful during on_client_map(). */
	gboolean stage_refused;
	/* Mapped down the X11 override-redirect (unmanaged) path.  Decided
	 * once in on_client_map from the surface's override_redirect bit
	 * and held until unmap: an X client may change that bit at any
	 * time, mapped or not, and teardown has to undo the path the map
	 * actually took, not the one the bit names now.  Read through
	 * client_is_unmanaged(). */
	gboolean isunmanaged;
	gfloat   alpha;          /* opacity: 0.0 (transparent) to 1.0 (opaque) */
	/* Opacity this window keeps whatever has focus, or 0.0 for none.
	 * Set by an explicit per-window request -- a rule's `opacity', the
	 * IPC's window.set_opacity, the effects opt-out -- and honoured by
	 * the alpha module's focus dimming.  Without it the module rewrote
	 * a window's opacity on every focus change, and anything putting it
	 * back afterwards showed as a flash.  See gowl_client_focus_alpha(). */
	gfloat   pinned_alpha;

	/*
	 * A second opacity, multiplied with the one above rather than
	 * replacing it.  The fade-in on open and the `alpha' module's
	 * focus dimming both want to set a client's opacity, and a single
	 * field means whichever writes last wins: a window that fades in
	 * while unfocused would snap to full opacity, and the module's
	 * next focus event would cut a fade short.  Two factors compose,
	 * so neither has to know about the other.
	 */
	gfloat   effect_alpha;
	guint32  resize;         /* pending configure serial */

	gchar *title;
	gchar *app_id;

	/* Transient rule-override fields populated by handlers of
	 * GowlCompositor::client-pre-map.  on_client_map() reads them
	 * once after the signal returns, before calling setmon(), and
	 * never touches them again.  Zero means "no override".
	 *
	 * pending_rule_tags:     non-zero tag bitmask to assign instead
	 *                        of the selected monitor's current tags
	 * pending_rule_monitor:  target monitor index (-1 = unset)
	 * pending_rule_geom_set: TRUE if a handler set geom manually
	 *                        and resize_client should respect it
	 */
	guint32  pending_rule_tags;
	gint     pending_rule_monitor;
	gboolean pending_rule_geom_set;

	/* XDG decoration (may be NULL if client doesn't negotiate) */
	struct wlr_xdg_toplevel_decoration_v1 *decoration;

	/* The window as a taskbar sees it (wlr-foreign-toplevel-management).
	 * NULL for embedded and unmanaged clients, which no taskbar should
	 * list.  See gowl-foreign-toplevel.c. */
	struct wlr_foreign_toplevel_handle_v1 *foreign_toplevel;
	struct wl_listener ft_request_activate;
	struct wl_listener ft_request_close;
	struct wl_listener ft_request_fullscreen;
	struct wl_listener ft_request_minimize;

	GowlMonitor    *mon;         /* assigned monitor (unowned) */
	GowlCompositor *compositor;  /* back-reference (unowned) */

	/* embedded wl_listeners */
	struct wl_listener commit;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener destroy_surface;
	struct wl_listener set_title;
	struct wl_listener fullscreen;
	struct wl_listener maximize;
	struct wl_listener request_move;    /* client-initiated move drag */
	struct wl_listener request_resize;  /* client-initiated edge resize */
	struct wl_listener set_decoration_mode;
	struct wl_listener destroy_decoration;
#ifdef GOWL_HAVE_XWAYLAND
	/* X11-only listeners (registered when xwayland_surface != NULL) */
	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener activate;
	struct wl_listener configure;
	struct wl_listener set_geometry;  /* X11: the server moved/resized it */
	struct wl_listener set_hints;     /* X11: WM_HINTS changed (urgency) */
#endif

	/* Mirror views: additional scene nodes that duplicate this
	 * client's root surface buffer.  Populated by
	 * gowl_client_add_mirror(); each entry is a strong GowlMirror
	 * ref that stays alive until gowl_client_remove_mirror() or
	 * client destruction.  next_mirror_id is a monotonic
	 * per-client allocator.  Both fields stay zero-initialised in
	 * standalone and nested modes until the cmacs integration
	 * layer calls the mirror API. */
	GList   *mirrors;        /* GList of GowlMirror* (owned) */
	guint64  next_mirror_id;

	/* Module-owned overlay: excluded from tiling, with explicit visibility
	 * and geometry. User move/resize/fullscreen operations cannot alter it. */
	gboolean isoverlay;
	gboolean overlay_visible;
	gint overlay_anchor; /* top, bottom, left, right */
	/* Overlay group: focus-stack steps stay within a non-zero group, so a
	 * shown scratchpad's windows cycle among themselves.  0 for ordinary
	 * windows and ungrouped overlays such as the dropdown. */
	guint overlay_group;
	/* What gowl_compositor_adopt_overlay() took over, for
	 * gowl_compositor_release_overlay() to give back: whether the window
	 * floated, and where, relative to its output's window area. */
	gboolean overlay_was_floating;
	struct wlr_box overlay_float_box;

};

/**
 * struct _GowlSeat:
 *
 * Thin GObject wrapper around the wlr_seat.  The actual seat,
 * keyboard group, and cursor are owned by the compositor; this
 * object exists to preserve the public GObject API.
 */
struct _GowlSeat {
	GObject parent_instance;

	gpointer wlr_seat;           /* struct wlr_seat* (alias) */
	gpointer focused_client;     /* GowlClient* */
	gpointer keyboard_group;     /* GowlKeyboardGroup* */
	gpointer cursor;             /* GowlCursor* */
};

/* For tests: shortens the clipboard writer's overall limit
   (GOWL_SEAT_CLIPBOARD_WRITE_TIMEOUT_MS).  Returns the old one. */
guint gowl_seat_set_clipboard_write_timeout_ms (guint ms);

/**
 * struct _GowlKeyboardGroup:
 *
 * Thin GObject wrapper around wlr_keyboard_group.  The actual
 * keyboard group is owned by the compositor.
 */
struct _GowlKeyboardGroup {
	GObject parent_instance;

	gpointer wlr_group;      /* struct wlr_keyboard_group* (alias) */
	gpointer xkb_context;    /* struct xkb_context* (alias) */
	gint     repeat_rate;
	gint     repeat_delay;
};

/**
 * struct _GowlCursor:
 *
 * Thin GObject wrapper around wlr_cursor.  The actual cursor and
 * xcursor manager are owned by the compositor.
 */
struct _GowlCursor {
	GObject parent_instance;

	gpointer wlr_cursor;         /* struct wlr_cursor* (alias) */
	gpointer xcursor_manager;    /* struct wlr_xcursor_manager* (alias) */
	gint     mode;               /* GowlCursorMode, before a compositor */
	gpointer grabbed_client;     /* GowlClient* */
	gdouble  grab_x;
	gdouble  grab_y;
	gint     grab_width;
	gint     grab_height;
	/* The compositor whose cursor_mode is THE mode (unowned; it owns
	 * this object), and the last position ::motion reported. */
	gpointer compositor;         /* GowlCompositor* */
	gboolean have_last;
	gdouble  last_x;
	gdouble  last_y;
};

/* The GowlCursor signal emitters, for the compositor's input funnels:
 * gowl-cursor.c. */
void gowl_cursor_emit_motion (GowlCursor *self, gdouble x, gdouble y);
void gowl_cursor_emit_button (GowlCursor *self, guint button, guint state);
void gowl_cursor_emit_axis   (GowlCursor *self, guint orientation,
                              gdouble delta);

/**
 * struct _GowlIdleManager:
 *
 * Wraps the wlroots idle notification system.  Tracks idle timeout
 * and current state (active / idle).
 */
struct _GowlIdleManager {
	GObject   parent_instance;

	gpointer  wlr_idle_notifier;          /* struct wlr_idle_notifier_v1* */
	gpointer  wlr_idle_inhibit_manager;   /* struct wlr_idle_inhibit_manager_v1* */
	gint      timeout_secs;
	gint      state;                       /* 0 = ACTIVE, 1 = IDLE */

	/* Set by gowl_idle_manager_attach().  The compositor is unowned:
	 * it owns the manager. */
	gpointer  compositor;                  /* GowlCompositor* */
	struct wl_event_source *idle_timer;    /* fires "idle" */
	struct wl_event_source *dpms_timer;    /* powers the outputs off */
	gint      dpms_timeout_secs;           /* 0 = never */

	/* idle-inhibit-v1: one entry per live inhibitor, and whether any
	 * of them is on a visible surface right now.  While inhibited
	 * neither timer runs and ext-idle-notify clients are told so. */
	struct wl_listener new_inhibitor;
	GList    *inhibitors;                  /* GowlIdleInhibitor* */
	gboolean  inhibited;
};

/**
 * struct _GowlBar:
 *
 * Wraps a status bar rendered via a wlr_scene_buffer.  Tracks bar
 * height, visibility, and the associated monitor.
 */
struct _GowlBar {
	GObject   parent_instance;

	gpointer  scene_buffer;   /* struct wlr_scene_buffer* */
	gint      height;
	gboolean  visible;
	gpointer  monitor;        /* GowlMonitor* */
};

/**
 * struct _GowlLayerSurface:
 *
 * Represents a wlr-layer-shell surface (panel, wallpaper, overlay).
 */
struct _GowlLayerSurface {
	GObject parent_instance;

	struct wlr_layer_surface_v1          *wlr_layer_surface;
	struct wlr_scene_layer_surface_v1    *scene_layer_surface;
	struct wlr_scene_tree                *scene;
	/* Where this surface's xdg popups are built (the surface's data
	 * points here, for on_popup_commit()): above the windows even for
	 * a background or bottom surface, and kept at the surface's
	 * position by arrangelayers. */
	struct wlr_scene_tree                *popups;
	gint      layer;
	gboolean  mapped;

	GowlMonitor    *mon;         /* assigned monitor (unowned) */
	GowlCompositor *compositor;  /* back-reference (unowned) */

	/* embedded wl_listeners */
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener destroy_surface;
	struct wl_listener commit;
};

/* -----------------------------------------------------------
 * Internal function declarations (used across core .c files)
 * ----------------------------------------------------------- */

/* compositor internal helpers */
void gowl_compositor_arrange      (GowlCompositor *self, GowlMonitor *m);
void gowl_compositor_focus_client (GowlCompositor *self,
                                   GowlClient     *c,
                                   gboolean        lift);
void gowl_compositor_arrangelayers(GowlCompositor *self, GowlMonitor *m);
void gowl_compositor_motionnotify (GowlCompositor *self,
                                   guint32         time_msec);

/* Compositor pointer confinement, for the other core files: a rule
 * that matched late (gowl-client.c) asks for the focused window to be
 * looked at again; the tablet (gowl-tablet.c) moves the cursor only
 * where a lock or a confinement allows. */
void gowl_compositor_pointer_confine_reevaluate (GowlCompositor *self);
void gowl_compositor_warp_absolute_constrained  (GowlCompositor          *self,
                                                 struct wlr_input_device *device,
                                                 gdouble                  nx,
                                                 gdouble                  ny);

/* A pen tip or barrel button emulating a mouse button (gowl-tablet.c):
 * the whole button decision a real pointer gets -- focus on click, the
 * bar, modules, the end of a grab -- not just the seat.  A real device,
 * so the recorder and the InputCapture diversion apply. */
void gowl_compositor_handle_pointer_button      (GowlCompositor *self,
                                                 guint32         button,
                                                 guint32         state,
                                                 guint32         time_msec);

/* colour parsing: "#rrggbb" or "#rrggbbaa" -> float[4] */
void gowl_color_parse_to_floats   (const gchar *hex, float out[4]);

/* Apply an output viewport to live content and decorations. */
gboolean gowl_compositor_clip_client_geometry(GowlCompositor *self, GowlClient *client,
                                               const struct wlr_box *box);

/* The static setfullscreen()/setfloating() in gowl-compositor.c, for the
 * other core files (foreign-toplevel requests) that need them. */
void gowl_compositor_set_client_fullscreen (GowlCompositor *self, GowlClient *c,
                                            gboolean fullscreen);
void gowl_compositor_set_client_floating   (GowlCompositor *self, GowlClient *c,
                                            gboolean floating);

/* A window asked to be activated (xdg-activation, an X11 client, a
 * taskbar through foreign-toplevel).  Applies the `focus-on-activate'
 * policy: focus it, mark it urgent, or nothing.  Where it lives:
 * gowl-compositor.c. */
void gowl_compositor_activate_client (GowlCompositor *self, GowlClient *c);

/* The socket's commands (gowl-ipc-core.c) and two entry points it
 * needs from gowl-compositor.c. */
gchar   *gowl_compositor_ipc_command       (GowlCompositor *self, const gchar *line);
gchar   *gowl_compositor_ipc_command_external(GowlCompositor *self,
                                              const gchar    *line);
/* The wire protocol's JSON-RPC methods (src/ipc/gowl-ipc-methods.c). */
void     gowl_compositor_ipc_install_methods  (GowlCompositor *self, GowlIpc *ipc);
void     gowl_compositor_ipc_uninstall_methods(GowlCompositor *self, GowlIpc *ipc);
gboolean gowl_compositor_run_keybind_entry (GowlCompositor *self,
                                            const GowlKeybindEntry *kb);
GowlClient *focustop_public                (GowlCompositor *self, GowlMonitor *m);

/* idle-inhibit and the idle/dpms timers: gowl-idle-manager.c */
void     gowl_idle_manager_attach          (GowlIdleManager *self, GowlCompositor *comp);
void     gowl_idle_manager_detach          (GowlIdleManager *self);
void     gowl_idle_manager_check_inhibitors(GowlIdleManager *self);

/* wp_security_context_v1 and the global filter that keeps sandboxed
 * clients off the privileged globals: gowl-security-context.c */
void     gowl_security_context_init                   (GowlCompositor         *self);
gboolean gowl_security_context_interface_is_privileged (const gchar           *interface_name);
gboolean gowl_security_context_client_is_sandboxed     (GowlCompositor         *self,
                                                        const struct wl_client *client);

/* wlr-output-power-management and the dpms path: gowl-output-power.c */
void     gowl_output_power_init            (GowlCompositor *self);
void     gowl_output_power_finish          (GowlCompositor *self);
void     gowl_compositor_set_monitor_powered(GowlCompositor *self, GowlMonitor *m,
                                             gboolean on);
gboolean gowl_compositor_wake_outputs      (GowlCompositor *self);

/*
 * Every input event that means "a person is here": the idle notifier
 * (ext-idle-notify clients, the idle/dpms timers, waking powered-off
 * outputs) and, while unlocked, the lock modules' auto-lock timers.
 * Keys, buttons, wheel, motion, gestures and tablet tools all call it.
 * A no-op inside gowl_compositor_inject_*() (inject_depth): a program's
 * input is not presence; see gowl_compositor_note_remote_presence() for
 * the injected input that is.  gowl-compositor.c.
 */
void     gowl_compositor_note_input_activity (GowlCompositor *self);

/**
 * gowl_renderer_can_color_manage:
 * @renderer: (nullable): the renderer the compositor draws with
 *
 * Whether the renderer can convert a surface between colour spaces and
 * encode the result for the output.
 *
 * wlroots gates every colour conversion on two renderer feature flags,
 * and its GLES2 and pixman renderers set neither: their scene render
 * path silently drops the transfer function, the primaries and the
 * luminance multiplier.  Only the Vulkan renderer implements them.
 *
 * This is the difference between HDR and a picture that merely says it
 * is HDR.  Without it SDR content reaches the panel as raw code values
 * inside a PQ signal, so ordinary white is emitted as a request for
 * 10,000 cd/m2 while any client that honestly encodes PQ lands at its
 * 203 cd/m2 reference white and looks dim beside everything else.
 *
 * Returns: %TRUE when both the input and output colour transforms work
 */
gboolean gowl_renderer_can_color_manage   (struct wlr_renderer *renderer);

/**
 * gowl_compositor_drop_pq_encode:
 * @self: a #GowlCompositor
 *
 * Lets go of everything the PQ encode holds on the current renderer: the
 * GL context it borrowed and every output's pair of swapchains.
 *
 * Called on a GPU reset, alongside gowl_effects_release(), and at
 * shutdown.  Buffers outliving the renderer they came from is the one
 * way this can take the session down rather than merely the picture.
 */
void gowl_compositor_drop_pq_encode       (GowlCompositor *self);

/**
 * gowl_fx_sheet_claim_visibility:
 * @c: a client whose scene node is about to be shown or hidden
 * @visible: the visibility being asked for
 *
 * An effect sheet (src/fx/gowl-fx-sheet.c) takes fullscreen and pinned
 * clients down by hand while it owns an output, and puts them back when
 * it goes.  A visibility change made in the meantime must not turn the
 * node on over the running effect, and must not be lost either: when a
 * live sheet holds @c, this records @visible as what the sheet restores
 * and returns %TRUE, and the caller leaves the node alone.  %FALSE: no
 * sheet holds @c, set the node as usual.  Compositor thread only.
 *
 * Returns: %TRUE when a sheet took the change over
 */
gboolean gowl_fx_sheet_claim_visibility   (GowlClient *c, gboolean visible);

/* keyboard-shortcuts-inhibit: gowl-shortcuts-inhibit.c */
void     gowl_shortcuts_inhibit_init       (GowlCompositor *self);
void     gowl_shortcuts_inhibit_finish     (GowlCompositor *self);
void     gowl_shortcuts_inhibit_sync       (GowlCompositor *self);
gboolean gowl_shortcuts_inhibited          (GowlCompositor *self);

/* text-input / input-method / virtual keyboards: gowl-text-input.c */
void     gowl_text_input_init              (GowlCompositor *self);
void     gowl_text_input_finish            (GowlCompositor *self);
gboolean gowl_text_input_grab_key          (GowlCompositor *self, struct wlr_keyboard *kb,
                                            guint32 time_msec, guint32 keycode,
                                            guint32 state);
gboolean gowl_text_input_grab_modifiers    (GowlCompositor *self, struct wlr_keyboard *kb);
void     gowl_text_input_forget_presses    (GowlCompositor *self);
gboolean gowl_text_input_has_virtual_keyboard(GowlCompositor *self);
struct wlr_virtual_keyboard_manager_v1 *
         gowl_text_input_virtual_keyboard_manager(GowlCompositor *self);
struct wlr_input_method_manager_v2 *
         gowl_text_input_input_method_manager(GowlCompositor *self);
/* A key from a virtual keyboard other than the input method's own: the
 * key decision, synthetic, read in @kb's own keymap and state and
 * forwarded with @kb (gowl-compositor.c). */
void     gowl_compositor_handle_virtual_key(GowlCompositor *self,
                                            struct wlr_keyboard *kb,
                                            guint32 keycode, guint32 state,
                                            guint32 time_msec);

/* The one place the seat's capabilities are decided: gowl-compositor.c.
 * Called whenever something they depend on changes -- a device arrives,
 * a remapper claims or releases one, a virtual keyboard comes or goes,
 * the config is replaced. */
void     gowl_compositor_update_seat_capabilities(GowlCompositor *self);

/* per-device input settings: gowl-input-config.c */
struct libinput_device;
void     gowl_input_config_touchpad_defaults(struct libinput_device *li);
void     gowl_input_config_track_device    (GowlCompositor *self, struct wlr_input_device *dev);
void     gowl_input_config_apply_device    (GowlCompositor *self, struct wlr_input_device *dev);
void     gowl_input_config_apply_all       (GowlCompositor *self);
void     gowl_input_config_finish          (GowlCompositor *self);
void     gowl_input_config_note_button     (GowlCompositor *self, struct wlr_input_device *dev,
                                            guint32 button, gboolean pressed);
void     gowl_input_config_foreach_keyboard(GowlCompositor *self,
                                            void (*func)(struct wlr_keyboard *kb, gpointer user_data),
                                            gpointer user_data);
void     gowl_input_config_foreach_device  (GowlCompositor *self,
                                            void (*func)(struct wlr_input_device *dev, gpointer user_data),
                                            gpointer user_data);

/* per-device input remapping: gowl-input-remap-core.c.  Every hook
 * returns at once when no GowlInputRemapper module is active, which is
 * what keeps the input path unchanged without one. */
gboolean gowl_input_remap_core_try_claim   (GowlCompositor *self, struct wlr_input_device *dev);
gboolean gowl_input_remap_core_button      (GowlCompositor *self, struct wlr_input_device *dev,
                                            guint32 button, guint32 state, guint32 time_msec);
gboolean gowl_input_remap_core_axis        (GowlCompositor *self, struct wlr_pointer_axis_event *event);
gboolean gowl_input_remap_core_has_claimed_keyboard(GowlCompositor *self);
void     gowl_input_remap_core_finish      (GowlCompositor *self);
gboolean gowl_input_remap_core_motion      (GowlCompositor *self, struct wlr_input_device *dev,
                                            gdouble dx, gdouble dy, guint32 time_msec);

/* Device-less remap sources: game controllers, which wlroots never
 * sees (libinput ignores joysticks).  gowl-input-remap-pad.c reads them
 * and feeds their edges through the same decision a pedal's take. */
typedef struct _GowlRemapDevice GowlRemapDevice;
GowlRemapDevice     *gowl_input_remap_core_source_new     (GowlCompositor *self,
                                                           GowlInputDeviceInfo *info);
void                 gowl_input_remap_core_source_edge    (GowlRemapDevice *rd,
                                                           const GowlInputRemapEvent *ev);
gboolean             gowl_input_remap_core_source_has_held(GowlRemapDevice *rd, guint32 code);
GowlInputDeviceInfo *gowl_input_remap_core_source_info    (GowlRemapDevice *rd);
void                 gowl_input_remap_core_source_free    (GowlRemapDevice *rd);
void                 gowl_input_remap_core_identify_pad   (GowlCompositor *self,
                                                           const GowlInputDeviceInfo *info,
                                                           const GowlInputRemapEvent *ev);

/* gowl-input-remap-pad.c.  Every entry returns at once when no remapper
 * is active and no controller was ever looked for; on a build without
 * the evdev/uinput headers they are empty. */
void     gowl_input_remap_pads_reevaluate  (GowlCompositor *self);
void     gowl_input_remap_pads_list        (GowlCompositor *self, GPtrArray *out);
void     gowl_input_remap_pads_identify    (GowlCompositor *self, gboolean on);
void     gowl_input_remap_pads_finish      (GowlCompositor *self);
gchar   *gowl_input_remap_pads_describe    (GowlCompositor *self, guint id);

/* The two compositor decisions the remap core feeds, exported from
 * gowl-compositor.c (where they are static) for it alone. */
void     gowl_compositor_remap_handle_key   (GowlCompositor *self, guint32 keycode,
                                             guint32 state, guint32 time_msec);
void     gowl_compositor_remap_handle_button(GowlCompositor *self, guint32 button,
                                             guint32 state, guint32 time_msec);
/* ...and the motion and scroll decisions, for a stick driving the
 * pointer: the same path wlr_cursor's motion and axis events take. */
void     gowl_compositor_remap_handle_motion(GowlCompositor *self, gdouble dx,
                                             gdouble dy, guint32 time_msec);
void     gowl_compositor_remap_handle_axis  (GowlCompositor *self, gboolean horizontal,
                                             gdouble delta, gint32 value120,
                                             guint32 time_msec);

/* The move/resize a pen started ends with its stroke */
void     gowl_compositor_end_tool_grab     (GowlCompositor *self,
                                            gpointer        tool,
                                            guint32         time_msec);

/* A move/resize of @c dropped, not ended (see the definition) */
void     gowl_compositor_service_cursor_request (GowlCompositor *self);
void     gowl_compositor_abandon_interactive(GowlCompositor *self,
                                             GowlClient     *c);

/* Output on/off with the layout bookkeeping the lid does:
 * gowl_compositor_set_output_enabled() is public (gowl-compositor.h). */
GowlMonitor *gowl_compositor_monitor_in_direction(GowlCompositor *self,
                                                  GowlMonitor    *from,
                                                  gint            dir);

/* gowl-client.c: mirrors off a surface that is being destroyed */
void     gowl_client_detach_mirrors        (GowlClient *self);

/* wlr-foreign-toplevel-management: gowl-foreign-toplevel.c */
void     gowl_foreign_toplevel_init        (GowlCompositor *self);
void     gowl_foreign_toplevel_client_map  (GowlCompositor *self, GowlClient *c);
void     gowl_foreign_toplevel_client_unmap(GowlClient *c);
void     gowl_foreign_toplevel_client_relist(GowlCompositor *self, GowlClient *c,
                                             gboolean embed_changed);
void     gowl_foreign_toplevel_client_title(GowlClient *c);
void     gowl_foreign_toplevel_client_activated (GowlClient *c, gboolean activated);
void     gowl_foreign_toplevel_client_fullscreen(GowlClient *c, gboolean fullscreen);
void     gowl_foreign_toplevel_client_monitor   (GowlClient *c, GowlMonitor *old_mon,
                                                 GowlMonitor *new_mon);
/* Staged windows: gowl-stage.c */
void     gowl_stage_init                   (GowlCompositor *self);
void     gowl_stage_fini                   (GowlCompositor *self);
gboolean gowl_stage_owns_output            (GowlCompositor *self,
                                            struct wlr_output *output);
gboolean gowl_stage_claim_on_map           (GowlCompositor *self, GowlClient *c,
                                            GowlClient *parent);
void     gowl_stage_place_claimed          (GowlCompositor *self, GowlClient *c);
void     gowl_stage_announce_refused       (GowlCompositor *self, GowlClient *c);
void     gowl_stage_client_unmapped        (GowlCompositor *self, GowlClient *c);
void     gowl_compositor_emit_stage_changed(GowlCompositor *self, GowlClient *c,
                                            const gchar *what, const gchar *note);
/* Commits a built frame, without tearing if the backend refuses it with:
 * gowl-compositor.c. */
gboolean gowl_monitor_commit_frame         (GowlMonitor *m,
                                            struct wlr_output_state *state);
/* Render a scene output once and read its pixels back (shared by the
 * output screenshot and the stage capture): gowl-compositor.c. */
GBytes  *gowl_compositor_read_scene_output (GowlCompositor *self,
                                            struct wlr_scene_output *so,
                                            gint *width, gint *height,
                                            GError **error);
/* logind's bus thread -> compositor thread requests: gowl-logind.c.
 * Only the newest of two opposite requests is kept. */
#define GOWL_LOGIND_REQ_LOCK   (1u << 0)
#define GOWL_LOGIND_REQ_UNLOCK (1u << 1)
guint    gowl_logind_merge_request         (guint pending, guint request);
#endif /* GOWL_CORE_PRIVATE_H */
