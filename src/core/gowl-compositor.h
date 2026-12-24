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

#ifndef GOWL_COMPOSITOR_H
#define GOWL_COMPOSITOR_H

#include "gowl-types.h"
#include "../gowl-enums.h"
#include "../interfaces/gowl-prefix-key-policy.h"
#include "../interfaces/gowl-workspace-provider.h"
#include "../boxed/gowl-input-remap-rule.h"
#include <wayland-server-core.h>
#include <sys/types.h>

struct wlr_seat;
struct wlr_renderer;
struct wlr_output;
struct wlr_surface;
struct wlr_pointer_constraint_v1;

G_BEGIN_DECLS

#define GOWL_TYPE_COMPOSITOR (gowl_compositor_get_type())

G_DECLARE_FINAL_TYPE(GowlCompositor, gowl_compositor, GOWL, COMPOSITOR, GObject)

/**
 * gowl_compositor_new:
 *
 * Creates a new #GowlCompositor instance.  The compositor is the main
 * singleton that owns the Wayland display, wlroots backend, renderer,
 * allocator, and scene graph.
 *
 * Returns: (transfer full): a newly created #GowlCompositor
 */
GowlCompositor *gowl_compositor_new   (void);

/**
 * gowl_compositor_set_config:
 * @self: a #GowlCompositor
 * @config: (transfer none): the #GowlConfig to use
 *
 * Sets the configuration object.  Must be called before
 * gowl_compositor_start().  The compositor borrows the reference;
 * the caller retains ownership.
 */
void            gowl_compositor_set_config (GowlCompositor *self,
                                            GowlConfig     *config);

/**
 * gowl_compositor_get_config:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the current #GowlConfig
 */
GowlConfig     *gowl_compositor_get_config (GowlCompositor *self);

/**
 * gowl_compositor_apply_monitor_configs:
 * @self: a #GowlCompositor
 *
 * Re-applies the YAML `monitors:` overrides (transform / scale /
 * mode / position / enabled) to every currently-attached monitor.
 * Each field is applied conditionally on having been set in YAML;
 * outputs with no entry are left alone.
 *
 * Intended for the hot-reload path so that edits to the config
 * file take effect on live displays without restarting the
 * compositor.  Called automatically by the in-tree
 * `GOWL_ACTION_RELOAD_CONFIG` keybind handler; cmacs's reload
 * dispatch (`cmacs-gowl-reload-config`) also calls it after
 * reloading the YAML in place.
 */
void            gowl_compositor_apply_monitor_configs (
                                            GowlCompositor *self);

/**
 * gowl_compositor_set_module_manager:
 * @self: a #GowlCompositor
 * @mgr: (transfer none): the #GowlModuleManager to use
 *
 * Sets the module manager.  Must be called before
 * gowl_compositor_start().  The compositor borrows the reference.
 */
void            gowl_compositor_set_module_manager (GowlCompositor  *self,
                                                    GowlModuleManager *mgr);

/**
 * gowl_compositor_set_ipc:
 * @self: a #GowlCompositor
 * @ipc: (transfer none) (nullable): the #GowlIpc server to use
 *
 * Sets the IPC server.  The compositor borrows the reference and
 * will push state events (tags, layout, title, focus) to subscribed
 * clients whenever those change.  May be %NULL to disable IPC events.
 */
void            gowl_compositor_set_ipc (GowlCompositor *self,
                                         GowlIpc        *ipc);

/**
 * gowl_compositor_get_ipc:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the current #GowlIpc
 */
GowlIpc        *gowl_compositor_get_ipc (GowlCompositor *self);

/**
 * gowl_compositor_emit_module_event:
 * @self: a #GowlCompositor
 * @module: the module's name
 * @format: printf-style format for what happened
 * @...: arguments for @format
 *
 * Emits #GowlCompositor::module-event and, when there is an IPC socket,
 * pushes `EVENT MODULE TEXT' to its subscribers.
 */
void            gowl_compositor_emit_module_event (GowlCompositor *self,
                                                   const gchar    *module,
                                                   const gchar    *format,
                                                   ...) G_GNUC_PRINTF(3, 4);

/**
 * gowl_compositor_set_prefix_key_policy:
 * @self: a #GowlCompositor
 * @policy: (transfer none) (nullable): a #GowlPrefixKeyPolicy, or %NULL
 *
 * Installs a runtime-pluggable key policy consulted on every key
 * press.  When the policy returns %TRUE for a press, the key
 * intercept path (used by cmacs `--gowl`) redirects keyboard focus
 * to the Emacs client.  Passing %NULL uninstalls any previous
 * policy and restores standalone-compositor behavior (no redirect).
 *
 * The compositor takes a reference on @policy.  Emits
 * `notify::prefix-key-policy`.  Standalone gowl never calls this —
 * the default value is %NULL which makes the intercept a no-op.
 */
void
gowl_compositor_set_prefix_key_policy(GowlCompositor      *self,
                                       GowlPrefixKeyPolicy *policy);

/**
 * gowl_compositor_get_prefix_key_policy:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the currently installed
 *          policy, or %NULL if none is set.
 */
GowlPrefixKeyPolicy *
gowl_compositor_get_prefix_key_policy(GowlCompositor *self);

/**
 * gowl_compositor_set_workspace_provider:
 * @self: a #GowlCompositor
 * @provider: (transfer none) (nullable): a #GowlWorkspaceProvider,
 *   or %NULL to uninstall.
 *
 * Installs the workspace manager.  The compositor takes a
 * reference on @provider and becomes the authoritative emitter of
 * the three workspace signals: `workspace-created`,
 * `workspace-switched`, `workspace-destroyed`.
 *
 * Standalone gowl never calls this; workspaces are the
 * cmacs `--gowl` model (1:1 with Emacs frames).  Passing %NULL
 * returns the compositor to the no-workspace baseline.
 */
void
gowl_compositor_set_workspace_provider(GowlCompositor        *self,
                                        GowlWorkspaceProvider *provider);

/**
 * gowl_compositor_get_workspace_provider:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the installed workspace
 *          provider, or %NULL.
 */
GowlWorkspaceProvider *
gowl_compositor_get_workspace_provider(GowlCompositor *self);

/**
 * gowl_compositor_emit_workspace_created:
 * @self: a #GowlCompositor
 * @workspace: the new #GowlWorkspace
 *
 * Convenience for provider implementations that create a
 * workspace and want the compositor's signal to fire.  Purely a
 * wrapper around `g_signal_emit_by_name` so the signal is the
 * single observable point for listeners.
 */
void
gowl_compositor_emit_workspace_created(GowlCompositor *self,
                                        GowlWorkspace  *workspace);

/**
 * gowl_compositor_emit_workspace_switched:
 * @self: a #GowlCompositor
 * @from: (nullable): the previously-active workspace
 * @to: (nullable): the newly-active workspace
 */
void
gowl_compositor_emit_workspace_switched(GowlCompositor *self,
                                         GowlWorkspace  *from,
                                         GowlWorkspace  *to);

/**
 * gowl_compositor_emit_workspace_destroyed:
 * @self: a #GowlCompositor
 * @workspace: the workspace that was removed
 */
void
gowl_compositor_emit_workspace_destroyed(GowlCompositor *self,
                                          GowlWorkspace  *workspace);

/**
 * gowl_compositor_start:
 * @self: a #GowlCompositor
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Initialises the wlroots backend, renderer, allocator, scene graph,
 * Wayland protocols, input devices, and opens a Wayland socket.
 * On failure, @error is set and %FALSE is returned.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean        gowl_compositor_start (GowlCompositor  *self,
                                       GError          **error);

/**
 * gowl_compositor_run:
 * @self: a #GowlCompositor
 *
 * Enters the Wayland event loop.  This call blocks until
 * gowl_compositor_quit() is called.
 */
void            gowl_compositor_run   (GowlCompositor  *self);

/**
 * gowl_compositor_quit:
 * @self: a #GowlCompositor
 *
 * Requests the compositor to exit its event loop.
 */
void            gowl_compositor_quit  (GowlCompositor  *self);

/**
 * gowl_compositor_get_event_loop:
 * @self: a #GowlCompositor
 *
 * Returns the Wayland event loop used by the compositor.
 * Only valid after gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the event loop
 */
struct wl_event_loop *gowl_compositor_get_event_loop (GowlCompositor *self);

/**
 * gowl_compositor_get_wl_display:
 * @self: a #GowlCompositor
 *
 * Returns the wl_display owned by the compositor.
 * Only valid after gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the wl_display
 */
struct wl_display *gowl_compositor_get_wl_display (GowlCompositor *self);

/**
 * gowl_compositor_get_wlr_backend:
 * @self: a #GowlCompositor
 *
 * Returns the wlr_backend used by the compositor.
 * Only valid after gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the wlr_backend
 */
struct wlr_backend *gowl_compositor_get_wlr_backend (GowlCompositor *self);

/**
 * gowl_compositor_get_socket_name:
 * @self: a #GowlCompositor
 *
 * Returns the Wayland socket name (e.g. "wayland-0").
 * Only valid after gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the socket name string
 */
const gchar    *gowl_compositor_get_socket_name (GowlCompositor *self);

/**
 * gowl_compositor_get_xwayland_display:
 * @self: a #GowlCompositor
 *
 * Returns the X11 DISPLAY name (e.g. ":1") served by gowl's own
 * XWayland, for X11 clients launched into the session.  %NULL when gowl
 * has no XWayland.  Only valid after gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the DISPLAY name
 */
const gchar    *gowl_compositor_get_xwayland_display (GowlCompositor *self);

/**
 * gowl_compositor_get_wlr_seat:
 * @self: a #GowlCompositor
 *
 * Returns the wlr_seat owned by the compositor.  Only valid after
 * gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the wlr_seat, or %NULL
 */
struct wlr_seat *gowl_compositor_get_wlr_seat (GowlCompositor *self);

/**
 * gowl_compositor_get_wlr_renderer:
 * @self: a #GowlCompositor
 *
 * Returns the wlr_renderer used by the compositor for rendering
 * operations.  Only valid after gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the struct wlr_renderer, or %NULL
 */
struct wlr_renderer *gowl_compositor_get_wlr_renderer (GowlCompositor *self);

/**
 * gowl_compositor_get_scene_layer:
 * @self: a #GowlCompositor
 * @layer: the #GowlSceneLayer index (0 to GOWL_SCENE_LAYER_COUNT-1)
 *
 * Returns the scene tree for the given layer.  Only valid after
 * gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the wlr_scene_tree for
 *   the layer, or %NULL if the index is out of range
 */
struct wlr_scene_tree *gowl_compositor_get_scene_layer (GowlCompositor *self,
                                                         gint            layer);

/**
 * gowl_compositor_push_wallpaper_frame:
 * @self: a #GowlCompositor
 * @monitor: (nullable): the target monitor name, or %NULL for every enabled
 *   monitor (the same frame is placed on each)
 * @pixels: (array): raw ARGB8888 pixels (DRM_FORMAT_ARGB8888 byte order;
 *   equivalently the bytes glReadPixels(GL_BGRA) yields)
 * @width: frame width in pixels
 * @height: frame height in pixels
 * @stride: bytes per row (>= @width * 4)
 *
 * Displays an externally-produced frame as the wallpaper, on a per-monitor
 * scene buffer drawn ABOVE the static wallpaper image (so clearing it reveals
 * the original wallpaper).  Pixels are copied; the caller's buffer may be
 * reused immediately.  gowl does NOT render the frame and gains no rendering
 * dependency — only the pixels cross the boundary.  A no-op on invalid dims,
 * %NULL pixels, or an unknown monitor.
 */
void gowl_compositor_push_wallpaper_frame (GowlCompositor *self,
                                           const char     *monitor,
                                           const guint8   *pixels,
                                           gint            width,
                                           gint            height,
                                           gint            stride);

/**
 * gowl_compositor_clear_wallpaper_frame:
 * @self: a #GowlCompositor
 * @monitor: (nullable): the monitor name to clear, or %NULL for all
 *
 * Removes the animated wallpaper frame(s), revealing the static wallpaper.
 */
void gowl_compositor_clear_wallpaper_frame (GowlCompositor *self,
                                            const char     *monitor);

/**
 * gowl_compositor_push_lock_frame:
 * @self: a #GowlCompositor
 * @monitor: the target monitor name
 * @pixels: (array): raw ARGB8888 pixels (see push_wallpaper_frame)
 * @width: frame width in pixels
 * @height: frame height in pixels
 * @stride: bytes per row (>= @width * 4)
 *
 * Displays an externally-produced frame as the lock-screen background, on the
 * session-lock (BLOCK) layer, kept beneath the password UI.  While a lock
 * frame is present the compositor's solid lock backdrop is hidden so the frame
 * shows through.  A no-op on invalid dims, %NULL pixels, an unknown monitor, or
 * while the session is not locked.  Unlocking drops every frame.
 */
void gowl_compositor_push_lock_frame (GowlCompositor *self,
                                      const char     *monitor,
                                      const guint8   *pixels,
                                      gint            width,
                                      gint            height,
                                      gint            stride);

/**
 * gowl_compositor_clear_lock_frame:
 * @self: a #GowlCompositor
 * @monitor: (nullable): the monitor name to clear, or %NULL for all
 *
 * Removes the animated lock background frame(s) and restores the solid lock
 * backdrop when none remain.
 */
void gowl_compositor_clear_lock_frame (GowlCompositor *self,
                                       const char     *monitor);

/**
 * gowl_compositor_has_lock_frame:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE if an animated lock background frame is currently set on any
 *   monitor.  The screenlock module consults this to render its password
 *   surface transparently so the frame shows behind it.
 */
gboolean gowl_compositor_has_lock_frame (GowlCompositor *self);

/**
 * gowl_compositor_monitor_bg_covered:
 * @self: a #GowlCompositor
 * @monitor: the monitor name to test
 *
 * Returns: %TRUE if @monitor's wallpaper is fully occluded by a visible
 *   fullscreen client (so an animated wallpaper can pause rendering it).
 */
gboolean gowl_compositor_monitor_bg_covered (GowlCompositor *self,
                                             const char     *monitor);

/**
 * gowl_compositor_get_clients:
 * @self: a #GowlCompositor
 *
 * Returns the list of managed client windows.  The list and its
 * elements are owned by the compositor; the caller must not free
 * or modify the list.
 *
 * Returns: (transfer none) (element-type GowlClient) (nullable):
 *   the client list, or %NULL if empty
 */
GList *gowl_compositor_get_clients (GowlCompositor *self);

/**
 * gowl_compositor_get_monitors:
 * @self: a #GowlCompositor
 *
 * Returns the list of active monitors.  The list and its elements
 * are owned by the compositor; the caller must not free or modify
 * the list.
 *
 * Returns: (transfer none) (element-type GowlMonitor) (nullable):
 *   the monitor list, or %NULL if empty
 */
GList *gowl_compositor_get_monitors (GowlCompositor *self);

/**
 * gowl_compositor_get_focused_client:
 * @self: a #GowlCompositor
 *
 * Returns the client that currently has keyboard focus.
 *
 * Returns: (transfer none) (nullable): the focused #GowlClient, or %NULL
 */
GowlClient *gowl_compositor_get_focused_client (GowlCompositor *self);

/**
 * gowl_compositor_release_swallowed:
 * @self: a #GowlCompositor
 *
 * Brings back every terminal a window swallowed, beside that window --
 * what switching the swallow module off does.
 */
void        gowl_compositor_release_swallowed (GowlCompositor *self);

/**
 * gowl_compositor_get_swallowed_by:
 * @self: a #GowlCompositor
 * @terminal: a window
 *
 * Returns: (transfer full) (nullable): the window in @terminal's place
 *   while @terminal is swallowed, or %NULL
 */
GowlClient *gowl_compositor_get_swallowed_by  (GowlCompositor *self,
                                               GowlClient     *terminal);

/**
 * gowl_compositor_get_client_count:
 * @self: a #GowlCompositor
 *
 * Returns the number of managed clients.
 *
 * Returns: the client count
 */
guint gowl_compositor_get_client_count (GowlCompositor *self);

/**
 * gowl_compositor_get_monitor_count:
 * @self: a #GowlCompositor
 *
 * Returns the number of active monitors.
 *
 * Returns: the monitor count
 */
guint gowl_compositor_get_monitor_count (GowlCompositor *self);

/**
 * gowl_compositor_get_module_manager:
 * @self: a #GowlCompositor
 *
 * Returns the module manager used by the compositor.
 *
 * Returns: (transfer none) (nullable): the #GowlModuleManager, or %NULL
 */
GowlModuleManager *gowl_compositor_get_module_manager (GowlCompositor *self);

/**
 * gowl_compositor_get_seat:
 * @self: a #GowlCompositor
 *
 * Returns the #GowlSeat GObject wrapping the compositor's input seat.
 * The seat provides the "focus-changed" signal and holds references
 * to the cursor and keyboard group sub-objects.
 * Only valid after gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the #GowlSeat, or %NULL
 */
GowlSeat *gowl_compositor_get_seat (GowlCompositor *self);

/**
 * gowl_compositor_has_exclusive_keyboard_layer:
 * @self: a #GowlCompositor
 *
 * Returns whether a keyboard-interactive layer-shell surface -- a
 * launcher such as wofi, an on-screen keyboard -- currently holds an
 * exclusive keyboard grab.  While it does, the compositor refuses
 * every other keyboard-focus change until that surface unmaps or
 * stops asking for the keyboard.
 *
 * Embedders that move seat focus themselves rather than through
 * gowl_compositor_focus_client() (cmacs `--gowl' does, to hand keys
 * to Emacs on a prefix key) MUST consult this first and do nothing
 * when it returns %TRUE.  Calling wlr_seat_keyboard_notify_enter()
 * behind the compositor's back while a launcher holds the grab leaves
 * that launcher on screen and deaf: the user cannot type into it,
 * cannot dismiss it, and cannot see what else is responding.
 *
 * This answers for the layer grab only.  An embedder wants
 * gowl_compositor_keyboard_is_grabbed(), which also covers the X11
 * popup grab; this stays for callers that mean the layer.
 *
 * Returns: %TRUE if a layer surface holds the keyboard.
 */
gboolean gowl_compositor_has_exclusive_keyboard_layer (GowlCompositor *self);

/**
 * gowl_compositor_keyboard_is_grabbed:
 * @self: a #GowlCompositor
 *
 * Whether anything holds the keyboard that gowl_compositor_focus_client()
 * would refuse to take it from: a keyboard-interactive layer surface (a
 * launcher, an on-screen keyboard), or an X11 override-redirect popup
 * that asked for the keyboard (Zoom's "Leave meeting" panel, a wine
 * dialog).  Both release by themselves when the surface unmaps.
 *
 * An embedder that moves seat focus itself -- cmacs `--gowl' does, to
 * hand keys to Emacs on a prefix key and to give them back -- MUST ask
 * this first and do nothing when it returns %TRUE.  Asking only about
 * the layer, which is what gowl_compositor_has_exclusive_keyboard_layer()
 * answers, left the popup grab unprotected: the panel lost the keyboard
 * to the next command Emacs ran, and Qt read that as a dismissal.
 *
 * Returns: %TRUE while a grab holds the keyboard.
 */
gboolean gowl_compositor_keyboard_is_grabbed (GowlCompositor *self);

/**
 * gowl_compositor_get_cursor:
 * @self: a #GowlCompositor
 *
 * Returns the #GowlCursor GObject wrapping the compositor's pointer.
 * Provides "motion", "button", and "axis" signals.
 * Only valid after gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the #GowlCursor, or %NULL
 */
GowlCursor *gowl_compositor_get_cursor (GowlCompositor *self);

/**
 * gowl_compositor_get_cursor_position:
 * @self: a #GowlCompositor
 * @x: (out) (optional): layout x, in pixels
 * @y: (out) (optional): layout y, in pixels
 *
 * Where the pointer is, in output-layout coordinates (the space
 * gowl_compositor_inject_pointer_warp() takes).
 *
 * Returns: %FALSE (and 0, 0) before the compositor has a cursor
 */
gboolean gowl_compositor_get_cursor_position (GowlCompositor *self,
                                              gdouble        *x,
                                              gdouble        *y);

/**
 * gowl_compositor_get_keyboard_group:
 * @self: a #GowlCompositor
 *
 * Returns the #GowlKeyboardGroup GObject wrapping the compositor's
 * keyboard group.  Provides "key" and "modifiers" signals and
 * repeat rate/delay properties.
 * Only valid after gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the #GowlKeyboardGroup, or %NULL
 */
GowlKeyboardGroup *gowl_compositor_get_keyboard_group (GowlCompositor *self);

/**
 * gowl_compositor_get_idle_manager:
 * @self: a #GowlCompositor
 *
 * Returns the #GowlIdleManager GObject.  Provides "idle" and "resume"
 * signals for detecting user inactivity.
 * Only valid after gowl_compositor_start() succeeds.
 *
 * Returns: (transfer none) (nullable): the #GowlIdleManager, or %NULL
 */
GowlIdleManager *gowl_compositor_get_idle_manager (GowlCompositor *self);

/**
 * gowl_compositor_set_outputs_powered:
 * @self: a #GowlCompositor
 * @on: %TRUE to power every output on, %FALSE to power every one off
 *
 * What the `output-power' keybind action does.  A powered-off output
 * keeps its place in the layout and its windows; the next input after
 * a short grace period, or a wlr-output-power-management client,
 * powers it back on.  Emits #GowlCompositor::output-power-changed per
 * output that changed.
 */
void gowl_compositor_set_outputs_powered (GowlCompositor *self, gboolean on);

/**
 * gowl_compositor_any_output_powered_off:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE if at least one output is powered off through the
 *   output-power path (the lid policy's disabled panel does not count)
 */
gboolean gowl_compositor_any_output_powered_off (GowlCompositor *self);

/**
 * gowl_compositor_monitor_wake_at:
 * @self: a #GowlCompositor
 * @monitor: the #GowlMonitor the effect draws on
 * @at_us: g_get_monotonic_time() of the next frame the effect needs
 *
 * Ask for a frame on @monitor at @at_us rather than at the next vblank.
 * For an effect throttled below the refresh rate: called from a
 * scene-effect `frame' hook that then returns %FALSE, it keeps the
 * output idle between the effect's own redraws instead of committing
 * the unchanged scene every vblank.  The earliest request of a frame
 * wins.  The frame arrives on the first vblank no earlier than half a
 * refresh period before @at_us; see gowl_compositor_frame_slack_us().
 */
void gowl_compositor_monitor_wake_at (GowlCompositor *self,
                                      GowlMonitor    *monitor,
                                      gint64          at_us);

/**
 * gowl_compositor_frame_slack_us:
 * @monitor: (nullable): a #GowlMonitor
 *
 * Returns: half of @monitor's refresh period in microseconds (half of
 *   60 Hz when the mode does not say).  A throttle that treats a frame
 *   this close to its deadline as due draws on the vblank nearest the
 *   deadline, which is the one gowl_compositor_monitor_wake_at() wakes.
 */
gint64 gowl_compositor_frame_slack_us (GowlMonitor *monitor);

/**
 * gowl_compositor_get_backdrop_style:
 * @self: a #GowlCompositor
 *
 * Returns: what currently shows through translucent windows.
 */
GowlBackdropStyle gowl_compositor_get_backdrop_style (GowlCompositor *self);

/**
 * gowl_compositor_set_backdrop_style:
 * @self: a #GowlCompositor
 * @style: the style to show
 *
 * Chooses what shows through translucent windows and tells the modules.
 *
 * The setting lives in the config, which is where both modules read it;
 * this also re-places every window, because a module only adds or drops
 * its node when it hears about the window.  Without that the change
 * would not appear until each window was next moved.
 */
void gowl_compositor_set_backdrop_style (GowlCompositor    *self,
                                         GowlBackdropStyle  style);

/**
 * gowl_compositor_backdrop_changed:
 * @self: a #GowlCompositor
 * @monitor: (nullable): the output whose background changed, or %NULL
 *   for all of them
 *
 * Tells the backdrop effects that what is behind the windows on
 * @monitor is no longer what they captured.
 *
 * For a wallpaper provider to call when it shows a different picture.
 * The effects cannot notice on their own: they keep one capture of the
 * background per output, because capturing is a full scene render, and
 * nothing about the windows or the output changed.  Without this a new
 * wallpaper showed everywhere except through the glass, which kept the
 * old one until a restart.
 *
 * Bumps the monitor's backdrop serial at once and re-places every window
 * from an idle, which is what makes each effect look at its cache again.
 * Cheap to call more than once: the re-place is coalesced.
 */
void gowl_compositor_backdrop_changed (GowlCompositor *self,
                                       GowlMonitor    *monitor);

/* ── Tag transitions (src/core/gowl-tag-transition.c) ──────────────
 *
 * Every transition module registers its name; `tag-transition' selects
 * one (or "random" or "none"); each module asks
 * gowl_compositor_tag_transition_is() before animating a switch, and
 * only the one named runs.  Super+: steps the selection. */

void         gowl_compositor_register_tag_transition   (GowlCompositor *self,
                                                        const gchar    *name,
                                                        const gchar    *label);
void         gowl_compositor_unregister_tag_transition (GowlCompositor *self,
                                                        const gchar    *name);
gchar      **gowl_compositor_list_tag_transitions      (GowlCompositor *self);
const gchar *gowl_compositor_tag_transition_label      (GowlCompositor *self,
                                                        const gchar    *name);
const gchar *gowl_compositor_get_tag_transition        (GowlCompositor *self);
gboolean     gowl_compositor_set_tag_transition        (GowlCompositor *self,
                                                        const gchar    *name);
void         gowl_compositor_cycle_tag_transition      (GowlCompositor *self,
                                                        gint            direction);
const gchar *gowl_compositor_tag_transition_pick       (GowlCompositor *self,
                                                        GowlMonitor    *monitor);
gboolean     gowl_compositor_tag_transition_is         (GowlCompositor *self,
                                                        GowlMonitor    *monitor,
                                                        const gchar    *name);
void         gowl_compositor_tag_transition_claim      (GowlCompositor *self,
                                                        GowlMonitor    *monitor,
                                                        guint32         tagset);

/**
 * gowl_compositor_cycle_backdrop_style:
 * @self: a #GowlCompositor
 * @direction: 1 forwards, -1 backwards
 *
 * Steps to the next style: rain, snow, leaves, fizz, water, glass, blur,
 * nothing, the tube, round again.
 *
 * That is not the enum's order.  Everything that draws something comes
 * first, grouped by what it is --- the three weathers, then the two that
 * are liquid in a pane, then the two that settle --- so one press from
 * either shipped default lands on another look rather than on nothing,
 * and turning the backdrop off takes the full way round.
 *
 * %GOWL_BACKDROP_CRT is last and is not a backdrop: it draws nothing
 * behind a window and puts the whole SCREEN through a tube.  Landing on
 * it switches the tube on and leaving it switches the tube off; moving
 * between any two backdrops leaves the tube exactly as it was, so one
 * switched on by hand with gowl_compositor_set_crt() survives a change
 * of backdrop.
 */
void gowl_compositor_cycle_backdrop_style (GowlCompositor *self,
                                           gint            direction);

/**
 * gowl_compositor_get_tray:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE while this process owns the tray register.  %FALSE
 *   when the tray is off AND when another tray on the machine already
 *   had the name --- from a caller's point of view those are the same
 *   thing: the items are somebody else's.
 */
gboolean gowl_compositor_get_tray (GowlCompositor *self);

/**
 * gowl_compositor_set_tray:
 * @self: a #GowlCompositor
 * @on: %TRUE to be the machine's StatusNotifierItem watcher and host
 *
 * Starting is not the same as succeeding: gowl never takes the watcher
 * name from another tray and never queues for it, so this may leave
 * gowl_compositor_get_tray() %FALSE.  That is the correct outcome and
 * is logged, not raised: two watchers on one bus is how applications
 * end up registered with the one nobody is displaying.
 */
void gowl_compositor_set_tray (GowlCompositor *self, gboolean on);

/**
 * gowl_compositor_get_force_seat_keyboard:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE when the seat advertises a keyboard whether or not one
 *   exists: the config's `force-seat-keyboard', unless GOWL_SEAT_KEYBOARD
 *   in the environment says otherwise
 */
gboolean gowl_compositor_get_force_seat_keyboard (GowlCompositor *self);

/**
 * gowl_compositor_set_force_seat_keyboard:
 * @self: a #GowlCompositor
 * @on: %TRUE to advertise wl_keyboard always; %FALSE to advertise it
 *   while a keyboard -- physical, claimed or virtual -- exists
 *
 * Changes the config's `force-seat-keyboard' and re-announces the seat
 * at once, so clients already connected bind (or release) wl_keyboard.
 * GOWL_SEAT_KEYBOARD in the environment still overrides the value set
 * here.  For a session with no keyboard that hosts toolkit clients; see
 * docs/configuration.org.
 */
void gowl_compositor_set_force_seat_keyboard (GowlCompositor *self,
                                              gboolean        on);

/**
 * gowl_compositor_seat_has_keyboard:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE when the seat should advertise wl_keyboard now: a
 *   keyboard is plugged in, an input remapper holds one, a client has
 *   created a virtual keyboard, or the capability is forced on
 */
gboolean gowl_compositor_seat_has_keyboard (GowlCompositor *self);

/**
 * gowl_compositor_get_crt:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE while the whole screen is being put through a tube.
 */
gboolean gowl_compositor_get_crt (GowlCompositor *self);

/**
 * gowl_compositor_set_crt:
 * @self: a #GowlCompositor
 * @on: %TRUE to put the screen on a cathode ray tube
 *
 * The setting lives in the config, which is where modules/crt reads it.
 *
 * This also asks every output for a frame, which is load bearing rather
 * than tidy: the module draws from its frame hook only, and an output
 * with nothing moving on it has stopped asking for frames.  Without the
 * push, switching the tube on from a still desktop would do nothing
 * until something else happened to repaint.
 */
void gowl_compositor_set_crt (GowlCompositor *self, gboolean on);

/**
 * gowl_compositor_get_bar:
 * @self: a #GowlCompositor
 *
 * Returns the #GowlBar GObject for the status bar, or %NULL if no bar
 * module is active.  Provides "render" and "click" signals.
 *
 * Returns: (transfer none) (nullable): the #GowlBar, or %NULL
 */
GowlBar *gowl_compositor_get_bar (GowlCompositor *self);

/**
 * gowl_compositor_set_bar:
 * @self: a #GowlCompositor
 * @bar: (transfer none) (nullable): the #GowlBar to register
 *
 * Registers a bar object with the compositor.  Called by bar provider
 * modules during initialization.  The compositor borrows the reference.
 */
void gowl_compositor_set_bar (GowlCompositor *self,
                               GowlBar        *bar);

/**
 * gowl_compositor_move_stack:
 * @self: the compositor
 * @direction: positive for next, negative for previous
 *
 * Swap the focused tiled client with its visible neighbour, wrapping at
 * the ends. Floating, fullscreen, embedded and overlay clients are skipped.
 */
void gowl_compositor_move_stack (GowlCompositor *self, gint direction);

/**
 * gowl_compositor_swap_clients:
 * @self: a #GowlCompositor
 * @c1: the first #GowlClient
 * @c2: the second #GowlClient
 *
 * Swaps the positions of @c1 and @c2 in the tiling stack and
 * re-arranges the layout.
 */
void gowl_compositor_swap_clients (GowlCompositor *self,
                                    GowlClient     *c1,
                                    GowlClient     *c2);

/**
 * gowl_compositor_zoom_client:
 * @self: a #GowlCompositor
 * @client: (nullable): the #GowlClient to promote, or %NULL for focused
 *
 * Promotes @client to the master position in the tiling stack.
 * If @client is already master, promotes the second visible client.
 * If @client is %NULL, operates on the currently focused client.
 */
void gowl_compositor_zoom_client (GowlCompositor *self,
                                   GowlClient     *client);

/**
 * gowl_compositor_is_locked:
 * @self: a #GowlCompositor
 *
 * Returns whether the session is currently locked.
 *
 * Returns: %TRUE if the session is locked
 */
gboolean gowl_compositor_is_locked    (GowlCompositor *self);

/**
 * gowl_compositor_set_locked:
 * @self: a #GowlCompositor
 * @locked: %TRUE to lock, %FALSE to unlock
 *
 * Sets the compositor lock state.  Used by built-in lock handler
 * modules.  External lock clients use the ext-session-lock-v1
 * protocol instead.
 *
 * One lock holds the session at a time.  Locking an already locked
 * session does nothing, so a module checks gowl_compositor_is_locked()
 * before it draws anything; unlocking is refused, with a warning,
 * unless a module took the lock.
 */
void     gowl_compositor_set_locked   (GowlCompositor *self,
                                        gboolean        locked);

/**
 * gowl_compositor_lock_session:
 * @self: a #GowlCompositor
 *
 * Locks the screen, by whichever route is configured.
 *
 * With a `lock-command' set (the default, `gowl-lock') this starts that
 * program, which draws the lock screen and takes the password in its own
 * process and holds the session through ext-session-lock-v1.  That is
 * the same arrangement i3lock and swaylock have, and for the same
 * reasons: PAM modules are arbitrary code, the password should not be in
 * the compositor's heap -- which under `cmacs --gowl' is the editor's --
 * and a lock program that crashes leaves the session locked rather than
 * open.
 *
 * With no `lock-command', or when the program will not start, this falls
 * back to a lock-handler module, because a lock that quietly does
 * nothing is the one failure a lock must not have.
 *
 * This is what the `lock' keybind action, the IPC `lock' command and
 * logind's suspend and lock-session signals all call, so the screen
 * locks the same way whatever asked -- and, being a compositor
 * keybind, regardless of which tag is in view or which window has the
 * keyboard.
 *
 * Idempotent: locking a locked session does nothing.
 */
void     gowl_compositor_lock_session (GowlCompositor *self);

/**
 * gowl_compositor_unlock_session:
 * @self: a #GowlCompositor
 *
 * Unlocks the screen administratively, without a password: the override
 * behind `gowl-msg unlock' and `M-x gowl-unlock'.  A lock client is
 * taken down and the session opened behind it.
 *
 * Reachable only from inside the already-running session -- a keybind, a
 * socket that lives in the user's runtime directory, Emacs -- and never
 * from the lock screen itself.
 */
void     gowl_compositor_unlock_session (GowlCompositor *self);

/**
 * gowl_compositor_apply_lock_config:
 * @self: a #GowlCompositor
 *
 * Re-reads `lock-on-suspend' from the config and reconfigures the
 * logind client accordingly.  Call after changing that key at runtime;
 * the compositor does it itself at startup.
 */
void     gowl_compositor_apply_lock_config (GowlCompositor *self);

/**
 * gowl_compositor_notify_lock_state:
 * @self: a #GowlCompositor
 * @locked: the state the session is in now
 *
 * Announces a lock-state change on every channel at once: the
 * ::lock-changed signal, the IPC event stream, and logind's locked
 * hint.  Called by the lock paths themselves; callers outside the
 * compositor want gowl_compositor_lock_session() instead.
 */
void     gowl_compositor_notify_lock_state (GowlCompositor *self,
                                            gboolean        locked);

/**
 * gowl_compositor_find_client_by_app_id:
 * @self: a #GowlCompositor
 * @pattern: a glob pattern to match against client app_id values
 *
 * Searches for the first client whose app_id matches @pattern
 * using g_pattern_match_simple().
 *
 * Returns: (transfer none) (nullable): the matching #GowlClient, or %NULL
 */
GowlClient *gowl_compositor_find_client_by_app_id (GowlCompositor *self,
                                                     const gchar    *pattern);

/**
 * gowl_compositor_find_client_by_title:
 * @self: a #GowlCompositor
 * @pattern: a glob pattern to match against client title values
 *
 * Searches for the first client whose title matches @pattern
 * using g_pattern_match_simple().
 *
 * Returns: (transfer none) (nullable): the matching #GowlClient, or %NULL
 */
GowlClient *gowl_compositor_find_client_by_title (GowlCompositor *self,
                                                    const gchar    *pattern);

/**
 * gowl_compositor_arrange:
 * @self: a #GowlCompositor
 * @m: the #GowlMonitor to arrange
 *
 * Recalculates the tiling layout for @m: enables/disables scene
 * nodes for tag visibility, reparents floaters to the float layer,
 * and calls the layout function.
 */
void gowl_compositor_arrange (GowlCompositor *self,
                               GowlMonitor    *m);

/**
 * gowl_compositor_prefloat_pid:
 * @self: a #GowlCompositor
 * @pid: the process ID to pre-float
 *
 * Registers @pid so that when a client owned by that process maps,
 * it is immediately made floating and hidden instead of being tiled.
 * The entry is consumed (removed) on first match.  Used by embedders
 * that need to position the client before it becomes visible.
 */
void gowl_compositor_prefloat_pid (GowlCompositor *self,
                                    pid_t           pid);

/**
 * gowl_compositor_pretag_pid:
 * @self: a #GowlCompositor
 * @pid: the process ID whose first mapped client to retag
 * @tags: the tag bitmask the client should adopt on map
 * @monitor: target monitor index, or -1 to leave on the focused monitor
 *
 * Registers @pid so that when a client owned by that process maps it
 * is placed on @tags (and, when @monitor >= 0, on that monitor)
 * instead of the currently-viewed tag set / focused monitor.  The
 * entry is consumed (removed) on first match.  Used to launch an
 * application directly into a tag (workspace) on its monitor without
 * it flashing on the active tag/monitor first.
 */
void gowl_compositor_pretag_pid (GowlCompositor *self,
                                  pid_t           pid,
                                  guint32         tags,
                                  gint            monitor);

/**
 * gowl_compositor_run_command:
 * @self: a #GowlCompositor
 * @line: a command word, optionally followed by arguments
 *
 * Runs a compositor command, offering it to the loaded modules first and
 * then announcing it on the IPC socket.
 *
 * This is the one entry point that a keybind (`ipc_command'), the IPC
 * socket and an embedder all share, and it exists because a module .so
 * cannot export a function for the compositor to call: it exports a NAME.
 * So "expo" opens the overview, "switcher next" advances the window
 * switcher, and nothing in the core has to know either module exists.
 *
 * Returns: (transfer full) (nullable): whatever a module answered, or
 *   %NULL when no module claimed the command.
 */
/**
 * gowl_compositor_inject_pointer_warp:
 * @self: a #GowlCompositor
 * @x: layout x, in pixels
 * @y: layout y, in pixels
 *
 * Moves the injected pointer to a point in OUTPUT-LAYOUT coordinates --
 * the same space the input-capture zones and barriers use.
 *
 * The normalized variant that came first cannot do this job: a
 * fixed-point number between 0 and 1 has eight fractional bits, so on a
 * 3840-pixel layout its smallest step is fifteen pixels.  In layout
 * coordinates the same representation resolves to 1/256th of a pixel.
 * A point outside the layout is clamped to the nearest one on it.
 *
 * This is motion, not a warp, and it is the request a software KVM
 * sends for every pointer move: it obeys the active pointer constraint
 * exactly as a physical device does.  A locked pointer stays where it
 * is and the client is told how far the sender's position moved on the
 * relative-pointer stream, measured from the sender's previous position
 * rather than from the held cursor; a confined pointer slides along its
 * region's edge.
 */
void gowl_compositor_inject_pointer_warp (GowlCompositor *self,
                                          gdouble         x,
                                          gdouble         y);

gchar *gowl_compositor_run_command (GowlCompositor *self,
                                    const gchar    *line);

/**
 * gowl_compositor_get_tag_mask:
 * @self: a #GowlCompositor
 *
 * The bitmask of every tag that exists: the configured `tag-count'
 * (1 to 31, nine without a config) as low bits.  Every path that takes
 * a tag mask from outside -- keybinds, the IPC socket, Lisp, MCP --
 * keeps only these bits, because a window or a view on a tag past the
 * count is drawn by no bar and reachable by no keybind.
 *
 * Returns: the tag mask
 */
guint32 gowl_compositor_get_tag_mask (GowlCompositor *self);

/**
 * gowl_compositor_view_tags:
 * @self: a #GowlCompositor
 * @monitor: the monitor whose view to switch
 * @tags: the tag bitmask to view
 *
 * Canonical dwm view(): shows @tags on @monitor, selects it, focuses
 * its top client, and re-tiles — the full effect of the TAG_VIEW
 * keybind, for use by non-keyboard callers.
 */
void gowl_compositor_view_tags  (GowlCompositor *self,
                                  GowlMonitor    *monitor,
                                  guint32         tags);

/**
 * gowl_compositor_show_client:
 * @self: a #GowlCompositor
 * @client: the client to reveal and focus
 *
 * Reveals @client's tag on its monitor, selects that monitor, focuses
 * the client, and re-tiles — jumps to a window wherever it lives.
 */
void gowl_compositor_show_client (GowlCompositor *self,
                                  GowlClient     *client);

/**
 * gowl_compositor_minimize_client:
 * @self: a #GowlCompositor
 * @client: the window to minimize
 *
 * Takes @client off every tag -- a hidden workspace no view shows and
 * no layout counts -- remembering the tags it was on, then focuses
 * what is left on the output it was on, so the next window opens
 * there.  Reported to taskbars (foreign-toplevel) and as
 * #GowlCompositor::client-minimized.  An overlay, an embedded or
 * unmanaged window, or one already minimized is refused.
 *
 * Returns: %TRUE if @client was minimized
 */
gboolean gowl_compositor_minimize_client (GowlCompositor *self,
                                          GowlClient     *client);

/**
 * gowl_compositor_unminimize_client:
 * @self: a #GowlCompositor
 * @client: a minimized window
 * @monitor: (nullable): the output to restore it on, %NULL for the
 *   selected output
 * @tags: the tags to restore it on, 0 for what @monitor is viewing
 *
 * Puts a minimized window back -- where the user is looking unless
 * told otherwise -- focuses and raises it.  No animation is asked for:
 * the window simply reappears.  Emits #GowlCompositor::client-minimized.
 *
 * Returns: %TRUE if @client was restored
 */
gboolean gowl_compositor_unminimize_client (GowlCompositor *self,
                                            GowlClient     *client,
                                            GowlMonitor    *monitor,
                                            guint32         tags);

/**
 * gowl_compositor_begin_move:
 * @self: a #GowlCompositor
 * @client: the window to drag
 *
 * Starts an interactive move of @client under the pointer, exactly as
 * the Super+Button1 bind does: the window follows the pointer until the
 * button comes up.  A tiled window is floated first.  For a module that
 * draws its own grab handle -- a title bar.
 *
 * Returns: %TRUE if the grab started
 */
gboolean gowl_compositor_begin_move (GowlCompositor *self,
                                     GowlClient     *client);

/**
 * gowl_compositor_begin_resize:
 * @self: a #GowlCompositor
 * @client: the window to resize
 * @edges: the `WLR_EDGE_*` bits of the edges being dragged
 *
 * Starts an interactive resize of @client from @edges, the opposite
 * edges staying put.
 *
 * Returns: %TRUE if the grab started
 */
gboolean gowl_compositor_begin_resize (GowlCompositor *self,
                                       GowlClient     *client,
                                       guint32         edges);

/**
 * gowl_compositor_float_in_place:
 * @self: a #GowlCompositor
 * @client: the window
 * @floating: %TRUE to float it, %FALSE to put it back in the layout
 *
 * Changes @client's floating state and moves it to the scene layer that
 * state belongs in, WITHOUT re-arranging -- for a module that is itself
 * running inside an arrange (a #GowlCompositor::pre-arrange handler or a
 * layout), where gowl_compositor_set_floating() would recurse.  Leaving
 * floating clears below and pinned, as gowl_compositor_set_floating()
 * does.  The geometry is not touched.
 */
void gowl_compositor_float_in_place (GowlCompositor *self,
                                     GowlClient     *client,
                                     gboolean        floating);

/**
 * GowlPrefloatMappedFunc:
 * @compositor: the #GowlCompositor
 * @client: the newly mapped #GowlClient that matched the hint
 * @user_data: caller-supplied payload
 *
 * Callback fired from on_client_map() when a client owned by a
 * pid registered via gowl_compositor_prefloat_pid_with_hint()
 * first appears.  The hint has already been consumed and the
 * client has been reparented and sized per the hint; the
 * callback's job is to capture the client pointer and wire any
 * destroy listeners it needs.
 */
typedef void (*GowlPrefloatMappedFunc) (GowlCompositor *compositor,
                                         GowlClient     *client,
                                         gpointer        user_data);

/**
 * gowl_compositor_prefloat_pid_with_hint:
 * @self: a #GowlCompositor
 * @pid: the process ID to pre-float
 * @x: explicit x position for the mapped client
 * @y: explicit y position
 * @width: explicit width in pixels (including borders)
 * @height: explicit height in pixels (including borders)
 * @layer: #GowlSceneLayer to reparent the client to, typically
 *         %GOWL_SCENE_LAYER_OVERLAY for dropdown-style windows
 * @on_mapped: (scope async) (nullable): callback fired after the
 *             client is sized and reparented; receives the captured
 *             #GowlClient pointer for the module to store
 * @user_data: (closure on_mapped): payload passed to @on_mapped
 *
 * Registers a pid hint that, on first client map, reparents the
 * client to @layer at the specified geometry and marks it as
 * floating.  Unlike gowl_compositor_prefloat_pid(), this path
 * does not hide the client or mark it embedded — the client is
 * visible and fully under the compositor's normal lifecycle
 * management.  Used by the dropdown module to capture a spawned
 * terminal at a fixed location on first appearance.
 *
 * The hint is consumed on first match.
 */
void gowl_compositor_prefloat_pid_with_hint (GowlCompositor         *self,
                                               pid_t                  pid,
                                               gint                   x,
                                               gint                   y,
                                               gint                   width,
                                               gint                   height,
                                               gint                   layer,
                                               GowlPrefloatMappedFunc on_mapped,
                                               gpointer               user_data);

/**
 * gowl_compositor_reparent_client:
 * @self: a #GowlCompositor
 * @client: a #GowlClient
 * @layer: the target #GowlSceneLayer
 *
 * Moves @client's scene node to the specified scene @layer.
 * Used by embedders to place a client on a layer that renders
 * above the Emacs frame (e.g. OVERLAY).
 */
void gowl_compositor_reparent_client (GowlCompositor *self,
                                       GowlClient     *client,
                                       gint            layer);

/**
 * gowl_compositor_apply_fx_optout:
 * @self: a #GowlCompositor
 * @client: a client, normally one being mapped
 *
 * Switches the window effects off for @client when its process asked
 * for that -- `GOWL_NO_FX=1' anywhere in its environment, a Steam
 * environment, or a name in the built-in or configured list matching
 * its app_id or the command name of it or any of its ancestors.
 *
 * Sets the same rule flags a `no-blur' / `no-shadow' / `no-anim' window
 * rule sets, and only ever adds to them.  Called from the map path; a
 * test or an embedder may call it again, which is a no-op once the
 * flags are set.
 */
void gowl_compositor_apply_fx_optout (GowlCompositor *self,
                                      GowlClient     *client);

/**
 * gowl_compositor_get_client_below:
 * @self: a #GowlCompositor
 * @client: (nullable): a client
 *
 * Whether @client is a floating window currently drawn BEHIND the
 * tiling rather than over it.
 *
 * Returns: %TRUE when it is
 */
gboolean gowl_compositor_get_client_below (GowlCompositor *self,
                                           GowlClient     *client);

/**
 * gowl_compositor_set_client_below:
 * @self: a #GowlCompositor
 * @client: (nullable): the window to move
 * @below: %TRUE to draw it behind the tiling, %FALSE to draw it above
 *
 * Floating means "on top", and this is the way out of that: the window
 * stays floating -- out of the layout, at its own size, focusable --
 * but is drawn underneath every tiled window, so the tiling can be
 * worked on without moving it or closing it.
 *
 * Silently refused for a window whose stacking is not the user's to
 * decide: a tiled one, a fullscreen one, a module-owned overlay or an
 * embedded one.  Focus is not touched, which is what lets the same
 * key bring the window back.
 */
void gowl_compositor_set_client_below (GowlCompositor *self,
                                       GowlClient     *client,
                                       gboolean        below);

/**
 * gowl_compositor_get_client_above:
 * @self: a #GowlCompositor
 * @client: (nullable): a window
 *
 * Returns: %TRUE when @client is kept above every other floating window
 */
gboolean gowl_compositor_get_client_above (GowlCompositor *self,
                                           GowlClient     *client);

/**
 * gowl_compositor_set_client_above:
 * @self: a #GowlCompositor
 * @client: (nullable): the window to keep on top, or to let go
 * @above: %TRUE to keep it above every other floating window
 *
 * "Always on top" for one floating window: it moves to the ABOVE scene
 * layer, where raising an ordinary floating window cannot cover it.
 * Still under the top layer-shell layer, fullscreen windows and the
 * lock.  Refused for tiled, fullscreen, overlay and embedded windows;
 * setting it clears "below".
 */
void gowl_compositor_set_client_above (GowlCompositor *self,
                                       GowlClient     *client,
                                       gboolean        above);

/**
 * gowl_compositor_toggle_below_all:
 * @self: a #GowlCompositor
 * @monitor: (nullable): the output to act on; %NULL for the selected one
 *
 * Pushes every floating window visible on @monitor behind the tiling,
 * or brings them all back.  If any of them is still on top they all go
 * down; only when every one is down does this bring them back up.
 */
void gowl_compositor_toggle_below_all (GowlCompositor *self,
                                       GowlMonitor    *monitor);

/**
 * gowl_compositor_set_all_below:
 * @self: a #GowlCompositor
 * @monitor: (nullable): the output to act on; %NULL for the selected one
 * @below: which way to move them
 *
 * gowl_compositor_toggle_below_all() with the direction given rather
 * than worked out.
 */
void gowl_compositor_set_all_below (GowlCompositor *self,
                                    GowlMonitor    *monitor,
                                    gboolean        below);

/**
 * gowl_compositor_resize_client:
 * @self: a #GowlCompositor
 * @client: a #GowlClient
 * @x: horizontal position in compositor coordinates
 * @y: vertical position in compositor coordinates
 * @width: width in pixels (including borders)
 * @height: height in pixels (including borders)
 *
 * Positions and sizes @client in the scene graph: moves the scene
 * node, updates borders, and sends an XDG configure to the client.
 * This is the public equivalent of the internal resize_client().
 */
void gowl_compositor_resize_client (GowlCompositor *self,
                                     GowlClient     *client,
                                     gint            x,
                                     gint            y,
                                     gint            width,
                                     gint            height);

/**
 * gowl_compositor_set_floating:
 * @self: a #GowlCompositor
 * @client: a #GowlClient
 * @floating: %TRUE to float, %FALSE to tile
 *
 * Sets @client's floating state and re-arranges the layout.
 * Reparents the scene node to the appropriate layer (FLOAT,
 * TILE, or FS) and re-runs arrange() so neighbouring tiled
 * clients reclaim or yield space.  This is the public
 * equivalent of the internal setfloating() helper; callers
 * outside the compositor should use this instead of
 * gowl_client_set_floating(), which only flips the flag.
 *
 * No-op on embedded clients, since arrange() skips them.
 */
void gowl_compositor_set_floating (GowlCompositor *self,
                                    GowlClient     *client,
                                    gboolean        floating);

/**
 * gowl_compositor_client_is_grabbed:
 * @self: a #GowlCompositor
 * @client: (nullable): a #GowlClient
 *
 * Whether the pointer is currently DRAGGING @client --- an interactive
 * move or resize --- as opposed to a layout or an animation placing it.
 *
 * This exists for the per-window backdrops, and the reason is a rate
 * mismatch rather than a rendering cost.  Every one of them redraws from
 * client_placed, which runs once per POINTER MOTION EVENT during a drag;
 * a mouse reports at up to a thousand hertz and a screen shows sixty, so
 * fifteen out of every sixteen of those renders are thrown away before
 * anyone sees them.  During a MOVE `settled' cannot be used to notice:
 * nothing is animating the window, so it is TRUE throughout.  During a
 * RESIZE it is FALSE (see gowl_compositor_client_is_resizing()), and the
 * end of the grab places the frame once more, settled.
 *
 * The render is also not the expensive half.  An interactive RESIZE
 * changes the buffer size on every one of those events, and a changed
 * size throws the render swapchain away and allocates a new one ---
 * several buffers the size of the window, a thousand times a second.
 *
 * A provider that draws per window should therefore do nothing on a
 * client_placed for a grabbed client if it has a frame hook that will
 * redraw it anyway (the animated backdrops all do, at their own frame
 * rate), and otherwise throttle itself to something near the output's
 * rate.
 *
 * Returns: %TRUE while @client is the window being dragged.
 */
gboolean gowl_compositor_client_is_grabbed (GowlCompositor *self,
                                            GowlClient     *client);

/**
 * gowl_compositor_client_is_resizing:
 * @self: (nullable): a #GowlCompositor
 * @client: (nullable): a #GowlClient
 *
 * Whether the pointer is resizing @client right now.  Every frame of an
 * interactive resize is a new size and the next motion event brings
 * another, so a decoration drawn for the frame's size should stretch
 * what it has until the grab ends: client_placed reports these frames
 * unsettled, and the end of the grab places the frame once more,
 * settled, for the real redraw.  For a #GowlClientDecorator, which has
 * no `settled' to read.
 *
 * Returns: %TRUE while @client is being resized by the pointer
 */
gboolean gowl_compositor_client_is_resizing (GowlCompositor *self,
                                             GowlClient     *client);

/**
 * gowl_compositor_reparent_client_to_client:
 * @self: a #GowlCompositor
 * @child: the client to embed
 * @parent: the client whose scene tree will own @child
 *
 * Reparents @child's scene node into @parent's scene tree so
 * that @child renders as part of @parent.  Positions are then
 * relative to @parent's top-left corner.
 */
void gowl_compositor_reparent_client_to_client (GowlCompositor *self,
                                                 GowlClient     *child,
                                                 GowlClient     *parent);

/**
 * gowl_compositor_position_embedded:
 * @self: a #GowlCompositor
 * @client: an embedded client
 * @x: x position relative to parent scene tree
 * @y: y position relative to parent scene tree
 * @width: width in pixels
 * @height: height in pixels
 *
 * Positions and sizes an embedded client within its parent's
 * scene tree.  Directly sets the scene node position and sends
 * an XDG configure — no bounds checking is applied.
 */
void gowl_compositor_position_embedded (GowlCompositor *self,
                                         GowlClient     *client,
                                         gint            x,
                                         gint            y,
                                         gint            width,
                                         gint            height);

/**
 * gowl_compositor_refresh_client_decoration:
 * @self: a #GowlCompositor
 * @client: a #GowlClient
 *
 * Re-dispatches the active client decorator for @client at its
 * current geom/bw.  If a decorator module is active and
 * @client has bw > 0, renders the decoration at the current
 * dimensions; if bw == 0, destroys any existing decoration.  If
 * no decorator is active, no-op.  Safe to call after changing
 * @client->bw or @client->geom outside the normal resize_client()
 * path (e.g. embed/unembed).
 */
void gowl_compositor_refresh_client_decoration (GowlCompositor *self,
                                                 GowlClient     *client);

/**
 * GowlKeyInterceptFunc:
 * @compositor: the compositor
 * @modifiers: active modifier bitmask
 * @keysym: XKB keysym
 * @keycode: raw evdev keycode
 * @pressed: %TRUE on press, %FALSE on release
 * @user_data: caller-supplied data
 *
 * Called before forwarding unhandled key events to clients.
 * The callback may change keyboard focus via the seat.
 * Return %TRUE to consume the key (not forwarded).
 * Return %FALSE to let normal forwarding proceed.
 */
typedef gboolean (*GowlKeyInterceptFunc)(GowlCompositor *compositor,
                                         guint           modifiers,
                                         guint           keysym,
                                         guint           keycode,
                                         gboolean        pressed,
                                         gpointer        user_data);

/**
 * gowl_compositor_set_key_intercept:
 * @self: a #GowlCompositor
 * @func: (nullable): the intercept callback, or %NULL to clear
 * @user_data: data passed to @func
 *
 * Registers a callback invoked before unhandled key events are
 * forwarded to the focused client.  Used by embedders to redirect
 * keyboard input away from embedded clients.
 */
void gowl_compositor_set_key_intercept (GowlCompositor      *self,
                                        GowlKeyInterceptFunc  func,
                                        gpointer              user_data);

/**
 * gowl_compositor_keysym_to_keycode:
 * @self: a #GowlCompositor
 * @keysym: an XKB keysym
 * @out_shift: (out) (optional): whether Shift is needed for it
 *
 * Returns: the evdev keycode producing @keysym in the current keymap,
 *   or 0 when none does
 */
guint32    gowl_compositor_keysym_to_keycode  (GowlCompositor *self,
                                               guint32         keysym,
                                               gboolean       *out_shift);

/**
 * gowl_compositor_send_key_to_client:
 * @self: a #GowlCompositor
 * @client: the window to type into, focused or not
 * @keycode: an evdev keycode
 * @modifiers: #GowlKeyMod bits held for the key
 *
 * Taps one key into @client and gives keyboard focus back.  Refused
 * while locked or while a launcher or popup holds the keyboard.
 *
 * Returns: %TRUE when delivered
 */
gboolean   gowl_compositor_send_key_to_client (GowlCompositor *self,
                                               GowlClient     *client,
                                               guint32         keycode,
                                               guint32         modifiers);

/**
 * gowl_compositor_send_text_to_client:
 * @self: a #GowlCompositor
 * @client: the window to type into
 * @text: UTF-8 text
 *
 * Returns: characters typed, -1 when refused
 */
gint       gowl_compositor_send_text_to_client (GowlCompositor *self,
                                                GowlClient     *client,
                                                const gchar    *text);

/**
 * GOWL_TEXT_COMMIT_WAIT_MS:
 *
 * How long a borrowed text input is given to be enabled.
 */
#define GOWL_TEXT_COMMIT_WAIT_MS (250)

/**
 * GowlTextCommitFunc:
 * @delivered: %TRUE when the edit reached the text field
 * @user_data: the data given with it
 *
 * The outcome of a %GOWL_TEXT_COMMIT_PENDING edit, on the compositor
 * thread.
 */
typedef void (*GowlTextCommitFunc) (gboolean delivered,
                                    gpointer user_data);

/**
 * gowl_compositor_client_has_text_input:
 * @self: a #GowlCompositor
 * @client: a window
 *
 * Returns: %TRUE when gowl_compositor_commit_text() may reach @client
 */
gboolean   gowl_compositor_client_has_text_input (GowlCompositor *self,
                                                GowlClient     *client);

/**
 * gowl_compositor_commit_text:
 * @self: a #GowlCompositor
 * @client: the focused window
 * @delete_before: bytes before the cursor to remove first
 * @text: (nullable): UTF-8 text to insert
 * @func: (scope async) (nullable): the outcome of a pending edit
 * @user_data: (closure func): data for @func
 *
 * Edits @client's focused text field through text-input-v3, as an
 * input method would: no keys, no keymap, no clipboard.  With no input
 * method running, gowl enters the window's text input for the edit.
 *
 * Returns: sent, pending (@func is called later), or unavailable
 */
GowlTextCommitResult gowl_compositor_commit_text (GowlCompositor     *self,
                                                GowlClient         *client,
                                                guint               delete_before,
                                                const gchar        *text,
                                                GowlTextCommitFunc  func,
                                                gpointer            user_data);

/**
 * GowlTextFieldStatus:
 * @GOWL_TEXT_FIELD_OK: the field was read
 * @GOWL_TEXT_FIELD_NO_FIELD: the client never enabled a text input:
 *   nothing that takes text has its focus
 * @GOWL_TEXT_FIELD_NO_SURROUNDING: a text field is there, but the
 *   client did not say what is in it (or said it in something that is
 *   not UTF-8)
 *
 * How gowl_compositor_read_text_field() went.
 */
typedef enum {
	GOWL_TEXT_FIELD_OK = 0,
	GOWL_TEXT_FIELD_NO_FIELD,
	GOWL_TEXT_FIELD_NO_SURROUNDING
} GowlTextFieldStatus;

/**
 * GowlTextFieldInfo:
 * @status: whether the rest means anything
 * @text: (nullable): the surrounding text, UTF-8; %NULL unless @status
 *   is %GOWL_TEXT_FIELD_OK.  Valid only during the callback
 * @cursor: the cursor, in bytes from the start of @text, on a
 *   character boundary
 * @anchor: the other end of the selection, the same way; equal to
 *   @cursor when nothing is selected
 * @complete: %FALSE when @text is long enough to be a window cut at
 *   the protocol's 4000-byte limit rather than all the client had;
 *   %TRUE is "not known to be cut", never a promise of the whole field
 * @content_hint: the field's zwp_text_input_v3 content hint bits, 0
 *   when the client gave none
 * @content_purpose: its content purpose, 0 (normal) when the client
 *   gave none; 8 is a password, 9 a PIN
 *
 * A text field as its application describes it, for
 * gowl_compositor_read_text_field().
 */
typedef struct {
	GowlTextFieldStatus  status;
	const gchar         *text;
	guint                cursor;
	guint                anchor;
	gboolean             complete;
	guint                content_hint;
	guint                content_purpose;
} GowlTextFieldInfo;

/**
 * GowlTextFieldReadFunc:
 * @info: the field; valid only during the call
 * @user_data: the data given with the function
 *
 * The answer to gowl_compositor_read_text_field(), on the compositor
 * thread.
 */
typedef void (*GowlTextFieldReadFunc) (const GowlTextFieldInfo *info,
                                       gpointer                 user_data);

/**
 * gowl_compositor_replace_text:
 * @self: a #GowlCompositor
 * @client: the focused window
 * @delete_before: bytes before the cursor to remove first
 * @delete_after: bytes after the cursor to remove first
 * @text: (nullable): UTF-8 text to insert
 * @func: (scope async) (nullable): the outcome of a pending edit
 * @user_data: (closure func): data for @func
 *
 * gowl_compositor_commit_text() deleting on both sides of the cursor,
 * so that the text gowl_compositor_read_text_field() reported can be
 * replaced as one edit.  Long text goes in several messages.
 *
 * Returns: sent, pending (@func is called later), or unavailable
 */
GowlTextCommitResult gowl_compositor_replace_text (GowlCompositor     *self,
                                                GowlClient         *client,
                                                guint               delete_before,
                                                guint               delete_after,
                                                const gchar        *text,
                                                GowlTextCommitFunc  func,
                                                gpointer            user_data);

/**
 * gowl_compositor_read_text_field:
 * @self: a #GowlCompositor
 * @client: the focused window
 * @func: (scope async): given the field's text, cursor and selection
 * @user_data: (closure func): data for @func
 *
 * Reads @client's focused text field through text-input-v3
 * surrounding text, entering its text input for the read when no
 * input method is running.
 *
 * Returns: sent (@func has run), pending (@func is called later), or
 *   unavailable (@func is not called)
 */
GowlTextCommitResult gowl_compositor_read_text_field (GowlCompositor        *self,
                                                GowlClient            *client,
                                                GowlTextFieldReadFunc  func,
                                                gpointer               user_data);

/**
 * gowl_compositor_deliver_key:
 * @self: a #GowlCompositor
 * @client: the window; it keeps no focus afterwards
 * @keycode: an evdev keycode
 * @pressed: %TRUE for the press, %FALSE for the release
 * @modifiers: #GowlKeyMod bits to hold for the key, or -1 for the real
 *   keyboard's modifiers as they are
 * @delivery: how to reach the window
 *
 * Returns: %TRUE when delivered (and, for an X11 window, processed)
 */
gboolean   gowl_compositor_deliver_key         (GowlCompositor  *self,
                                                GowlClient      *client,
                                                guint32          keycode,
                                                gboolean         pressed,
                                                gint             modifiers,
                                                GowlKeyDelivery  delivery);

/**
 * gowl_compositor_deliver_button:
 * @self: a #GowlCompositor
 * @client: the window under which the click lands
 * @button: a linux/input-event-codes.h button, e.g. BTN_LEFT
 * @pressed: %TRUE for the press, %FALSE for the release
 * @x: surface-local x of the click
 * @y: surface-local y of the click
 *
 * Returns: %TRUE when delivered
 */
gboolean   gowl_compositor_deliver_button      (GowlCompositor  *self,
                                                GowlClient      *client,
                                                guint32          button,
                                                gboolean         pressed,
                                                gdouble          x,
                                                gdouble          y);

/**
 * GowlStagePointerKind:
 * @GOWL_STAGE_POINTER_MOTION: move to (x, y)
 * @GOWL_STAGE_POINTER_BUTTON: press or release @button where the pointer is
 * @GOWL_STAGE_POINTER_AXIS: turn the wheel where the pointer is
 *
 * One step of gowl_compositor_stage_pointer().
 */
typedef enum {
	GOWL_STAGE_POINTER_MOTION,
	GOWL_STAGE_POINTER_BUTTON,
	GOWL_STAGE_POINTER_AXIS
} GowlStagePointerKind;

/**
 * GowlStagePointerEvent:
 * @kind: what happens
 * @x: window-local x (motion; and the first event of a call)
 * @y: window-local y
 * @button: a linux/input-event-codes.h button (button)
 * @pressed: press or release (button)
 * @horizontal: the horizontal wheel (axis)
 * @value: scroll distance in surface pixels, positive down/right (axis)
 * @value120: the same in wheel notches times 120, 0 for smooth (axis)
 *
 * A pointer event for a staged window.
 */
typedef struct {
	GowlStagePointerKind kind;
	gdouble              x;
	gdouble              y;
	guint32              button;
	gboolean             pressed;
	gboolean             horizontal;
	gdouble              value;
	gint32               value120;
} GowlStagePointerEvent;

/* Staged windows: gowl-stage.c (see docs/stage.org) */
void       gowl_compositor_set_stage_limits   (GowlCompositor *self,
                                               guint           max_windows,
                                               gint            refresh_mhz);
gboolean   gowl_compositor_stage_available    (GowlCompositor *self);
void       gowl_compositor_stage_pid          (GowlCompositor *self,
                                               pid_t           pid,
                                               gint            width,
                                               gint            height);
void       gowl_compositor_stage_pid_full     (GowlCompositor *self,
                                               pid_t           pid,
                                               gint            width,
                                               gint            height,
                                               gboolean        every);
gboolean   gowl_compositor_forget_stage_pid   (GowlCompositor *self,
                                               pid_t           pid);
gboolean   gowl_compositor_stage_client       (GowlCompositor *self,
                                               GowlClient     *client,
                                               gint            width,
                                               gint            height,
                                               GError        **error);
gboolean   gowl_compositor_present_client     (GowlCompositor *self,
                                               GowlClient     *client,
                                               GowlMonitor    *monitor);
gboolean   gowl_compositor_client_is_staged   (GowlCompositor *self,
                                               GowlClient     *client);
GList     *gowl_compositor_get_staged_clients (GowlCompositor *self);
gboolean   gowl_compositor_get_stage_info     (GowlCompositor *self,
                                               GowlClient     *client,
                                               gint           *width,
                                               gint           *height,
                                               gboolean       *ready,
                                               const gchar   **note);
gboolean   gowl_compositor_resize_staged      (GowlCompositor *self,
                                               GowlClient     *client,
                                               gint            width,
                                               gint            height);
gboolean   gowl_compositor_stage_ready        (GowlCompositor *self,
                                               GowlClient     *client,
                                               const gchar    *note);
GBytes    *gowl_compositor_screenshot_staged  (GowlCompositor  *self,
                                               GowlClient      *client,
                                               gint            *width,
                                               gint            *height,
                                               GError         **error);
gboolean   gowl_compositor_stage_pointer      (GowlCompositor              *self,
                                               GowlClient                  *client,
                                               const GowlStagePointerEvent *events,
                                               guint                        n_events);

/**
 * gowl_compositor_await_x11_key:
 * @self: a #GowlCompositor
 * @keycode: an evdev keycode just sent to an X11 window through the seat
 * @pressed: whether it was the press or the release
 *
 * Returns: %TRUE once Xwayland has processed it
 */
gboolean   gowl_compositor_await_x11_key       (GowlCompositor  *self,
                                                guint32          keycode,
                                                gboolean         pressed);

void       gowl_compositor_input_batch_begin   (GowlCompositor  *self);
void       gowl_compositor_input_batch_end     (GowlCompositor  *self);

void       gowl_compositor_set_delivery_timeout (GowlCompositor *self,
                                                 guint           timeout_ms);
guint      gowl_compositor_get_delivery_timeout (GowlCompositor *self);

/**
 * gowl_compositor_move_client:
 * @self: a #GowlCompositor
 * @client: the window
 * @monitor: (nullable): destination output, %NULL to stay
 * @tags: destination tags, 0 for the destination's view (or to keep)
 *
 * Moves a window between outputs and tags and re-tiles.
 */
void       gowl_compositor_move_client        (GowlCompositor *self,
                                               GowlClient     *client,
                                               GowlMonitor    *monitor,
                                               guint32         tags);

/**
 * gowl_compositor_set_output_enabled:
 * @self: a #GowlCompositor
 * @m: an output
 * @enabled: on or off
 *
 * Switches an output on or off together with the layout bookkeeping:
 * off leaves the output layout and hands the output's windows and the
 * selection to one still usable, on joins the layout again and takes
 * in windows that are on no output.  gowl_monitor_set_enabled() alone
 * only commits, which leaves a dark output holding windows and focus,
 * or a lit one outside the layout -- use this one.
 *
 * Returns: %TRUE when the output took the change
 */
gboolean   gowl_compositor_set_output_enabled (GowlCompositor *self,
                                               GowlMonitor    *m,
                                               gboolean        enabled);

/**
 * gowl_monitor_is_usable:
 * @m: (nullable): a #GowlMonitor
 *
 * Whether windows, focus and the selection may be sent to @m: still
 * plugged in, in the output layout, and lit or only blanked (DPMS).  A
 * lid-closed panel or an output switched off is not.
 *
 * Returns: %TRUE if @m can take windows and focus
 */
gboolean   gowl_monitor_is_usable             (GowlMonitor    *m);

/**
 * gowl_compositor_reorder_clients:
 * @self: a #GowlCompositor
 * @order: (element-type GowlClient): clients in the wanted order
 *
 * Reorders those clients within the slots they occupy in the tiling
 * order, and re-arranges the monitors that changed.
 */
void       gowl_compositor_reorder_clients    (GowlCompositor *self,
                                               GList          *order);

/**
 * GowlInputRemapIdentifyFunc:
 * @compositor: the compositor
 * @info: the device the input came from
 * @event: the press
 * @user_data: caller-supplied data
 *
 * Told about every key or button press on any keyboard or pointer while
 * gowl_compositor_input_remap_identify_start() is in force.
 */
typedef void (*GowlInputRemapIdentifyFunc)(GowlCompositor            *compositor,
                                           const GowlInputDeviceInfo *info,
                                           const GowlInputRemapEvent *event,
                                           gpointer                   user_data);

/**
 * gowl_compositor_input_remap_reevaluate:
 * @self: a #GowlCompositor
 *
 * Re-decides which connected devices the active #GowlInputRemapper
 * claims, moving keyboards out of and back into the shared keyboard
 * group.  Call after changing remap rules at runtime.
 */
void       gowl_compositor_input_remap_reevaluate     (GowlCompositor *self);

/**
 * gowl_compositor_list_input_devices:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer full) (element-type GowlInputDeviceInfo): every
 *   connected keyboard, pointer and game controller, with its remap
 *   identity
 */
GPtrArray *gowl_compositor_list_input_devices         (GowlCompositor *self);

/**
 * gowl_compositor_input_remap_describe_device:
 * @self: a #GowlCompositor
 * @id: a device id from gowl_compositor_list_input_devices()
 *
 * Returns: (transfer full) (nullable): for a game controller, a JSON
 *   object with its axes (name, min, max, flat, fuzz, and the current
 *   normalised value when it is open), its buttons, whether it is
 *   open and grabbed; %NULL for any other device
 */
gchar     *gowl_compositor_input_remap_describe_device (GowlCompositor *self,
                                                        guint           id);

/**
 * gowl_compositor_input_remap_identify_start:
 * @self: a #GowlCompositor
 * @func: (scope forever): called for each press on any device
 * @user_data: (closure): passed to @func
 *
 * Observes every keyboard and pointer without consuming anything.
 *
 * Returns: %TRUE when observation started
 */
gboolean   gowl_compositor_input_remap_identify_start (GowlCompositor             *self,
                                                       GowlInputRemapIdentifyFunc  func,
                                                       gpointer                    user_data);

/**
 * gowl_compositor_input_remap_identify_stop:
 * @self: a #GowlCompositor
 */
void       gowl_compositor_input_remap_identify_stop  (GowlCompositor *self);

/**
 * GowlCustomActionFunc:
 * @compositor: the compositor
 * @arg: (nullable): the keybind's argument string
 * @user_data: caller-supplied data
 *
 * Called when a keybind whose action is %GOWL_ACTION_CUSTOM fires.
 * @arg is whatever the config carried for that bind, uninterpreted by
 * the compositor: an embedder decides what it means.  cmacs treats it
 * as an Elisp form, which is what lets a compositor key run editor
 * code rather than only one of the built-in actions or a subprocess.
 *
 * Return %TRUE if the action was handled.  Returning %FALSE still
 * consumes the key (a bind that matched is not forwarded to the
 * client), but logs that nothing acted on it.
 */
typedef gboolean (*GowlCustomActionFunc)(GowlCompositor *compositor,
                                         const gchar    *arg,
                                         gpointer        user_data);

/**
 * gowl_compositor_set_custom_action_handler:
 * @self: a #GowlCompositor
 * @func: (nullable): the handler, or %NULL to clear
 * @user_data: data passed to @func
 *
 * Registers the handler for %GOWL_ACTION_CUSTOM keybinds.  With no
 * handler installed such a bind is a no-op that still swallows the
 * key, which is the behaviour every gowl before this had.
 */
void gowl_compositor_set_custom_action_handler (GowlCompositor       *self,
                                                 GowlCustomActionFunc  func,
                                                 gpointer              user_data);

/**
 * gowl_compositor_place_client:
 * @self: a #GowlCompositor
 * @client: the client to place
 * @x: layout-space X
 * @y: layout-space Y
 * @width: width in pixels
 * @height: height in pixels
 *
 * Move and size a client for real: updates its geometry, configures the
 * surface and moves its scene node.
 *
 * This is what a module layout needs and could not reach.
 * gowl_client_set_geometry() only writes the struct --- a layout that
 * called it would compute a perfect arrangement that never reached a
 * single client.
 */
void gowl_compositor_place_client (GowlCompositor *self,
                                    GowlClient     *client,
                                    gint            x,
                                    gint            y,
                                    gint            width,
                                    gint            height);

/**
 * gowl_compositor_set_client_fullscreen:
 * @self: a #GowlCompositor
 * @client: the window
 * @fullscreen: %TRUE to fill the output, %FALSE to restore it
 *
 * Puts a window into fullscreen or takes it out, the way the
 * `toggle_fullscreen' keybind does: the client is told, the window is
 * re-parented between the fullscreen and tile/float layers, its
 * geometry is restored and the output is re-arranged.
 *
 * Taking a window OUT also refuses the client's own later requests to
 * go back in, until something puts it in again.  Without that a game
 * re-asserts fullscreen the instant it loses it -- some engines every
 * frame -- and the window cannot be recovered.
 */
void gowl_compositor_set_client_fullscreen (GowlCompositor *self,
                                            GowlClient     *client,
                                            gboolean        fullscreen);

/**
 * gowl_compositor_tiling_clients:
 * @self: a #GowlCompositor
 * @monitor: the monitor
 *
 * Returns: (transfer container) (element-type GowlClient): the visible,
 *   tiled, non-fullscreen clients on @monitor, in stack order.  Free
 *   the list, not the clients.  Every layout starts here.
 */
GList *gowl_compositor_tiling_clients (GowlCompositor *self,
                                        GowlMonitor    *monitor);

/**
 * gowl_compositor_scroll_to_client:
 * @self: a #GowlCompositor
 * @client: the client to reveal
 *
 * In the scrolling layout, move the strip by the smallest amount that
 * brings @client fully into view.  A no-op in every other layout, and
 * a no-op when the client is already visible --- otherwise every focus
 * change would scroll.
 */
void gowl_compositor_scroll_to_client (GowlCompositor *self,
                                        GowlClient     *client);

/**
 * gowl_compositor_scroll_by:
 * @self: a #GowlCompositor
 * @monitor: (nullable): the monitor, or %NULL for the selected one
 * @dx: pixels to move the strip by
 *
 * Scrolls the column strip.  Clamping happens in the layout, so a
 * caller may push past either end without knowing the strip's length.
 */
void gowl_compositor_scroll_by (GowlCompositor *self,
                                 GowlMonitor    *monitor,
                                 gint            dx);

/**
 * gowl_compositor_surface_at:
 * @self: a #GowlCompositor
 * @lx: layout-space X
 * @ly: layout-space Y
 * @surface: (out) (nullable): the surface found, or %NULL
 * @sx: (out): surface-local X of the point
 * @sy: (out): surface-local Y of the point
 *
 * Finds the surface at a layout position, the same way pointer motion
 * does.  Public because input paths that do NOT go through the cursor
 * need it too --- a tablet tool has to know whether what it is over
 * speaks tablet-v2 before deciding to emulate a pointer instead.
 *
 * Returns: %TRUE when a surface was found.
 */
/**
 * gowl_compositor_client_at:
 * @self: a #GowlCompositor
 * @lx: layout X
 * @ly: layout Y
 *
 * The client under a layout position, resolved through the scene graph
 * exactly as pointer focus is --- so it is the window you would click,
 * not merely one whose geometry contains the point.  A module running
 * a window picker needs precisely this, and hit-testing client
 * geometry itself would get overlapping windows wrong.
 *
 * Returns: (transfer none) (nullable): the client there, or %NULL
 */
GowlClient *gowl_compositor_client_at (GowlCompositor *self,
                                        gdouble         lx,
                                        gdouble         ly);

gboolean gowl_compositor_surface_at (GowlCompositor      *self,
                                      gdouble              lx,
                                      gdouble              ly,
                                      struct wlr_surface **surface,
                                      gdouble             *sx,
                                      gdouble             *sy);

/**
 * gowl_compositor_pointer_is_locked:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE when a client holds a LOCKED pointer constraint, so
 *   the cursor is deliberately not moving and the client is reading
 *   relative motion instead.  This is the state a game or a VM console
 *   puts the pointer in; it is also the state that looks like a frozen
 *   cursor to anyone who does not know a constraint exists, which is
 *   why it is introspectable.
 */
gboolean gowl_compositor_pointer_is_locked (GowlCompositor *self);

/**
 * gowl_compositor_get_active_pointer_constraint:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the active
 *   #wlr_pointer_constraint_v1, or %NULL when the pointer is
 *   unconstrained.  At most one is ever active.
 */
struct wlr_pointer_constraint_v1 *
gowl_compositor_get_active_pointer_constraint (GowlCompositor *self);

/**
 * gowl_compositor_confine_pointer:
 * @self: a #GowlCompositor
 * @client: (nullable): the window to confine to, or %NULL for the
 *   focused one
 *
 * Keeps the cursor inside @client's surface until released --
 * compositor-initiated, so it works for a program that never asks for
 * pointer-constraints-v1 (a game under Proton).  The box follows the
 * window as it moves, resizes, goes fullscreen or changes output.
 *
 * A client's own lock or confinement takes precedence while it holds
 * one; this resumes when it lets go.  With `pointer-confine-focus-pin'
 * on (the default), sloppy focus, newly mapped windows and activation
 * requests from other programs cannot take the keyboard away either.
 *
 * Released by gowl_compositor_release_pointer_confine(), by the escape
 * key (`pointer-confine-escape', Super+Ctrl+Escape by default), and on
 * its own when the window unmaps, focus moves elsewhere, the output
 * changes tags, the session locks or the menu opens.
 *
 * Emits #GowlCompositor::pointer-confine-changed and the IPC event
 * `EVENT pointer-confine on ID REASON'.
 *
 * Returns: %TRUE if the pointer is now confined to @client; %FALSE if
 *   there is no such window, it is not mapped, or the session is locked
 */
gboolean gowl_compositor_confine_pointer (GowlCompositor *self,
                                          GowlClient     *client);

/**
 * gowl_compositor_release_pointer_confine:
 * @self: a #GowlCompositor
 * @reason: (nullable): why, for the event and the log -- "manual",
 *   "escape", "focus", "unmap", "lock", "workspace", "menu" ...
 *
 * Lets go of a compositor confinement.  A no-op when there is none.
 * A client's own pointer constraint is not touched.
 *
 * Emits #GowlCompositor::pointer-confine-changed and
 * `EVENT pointer-confine off REASON'.
 */
void gowl_compositor_release_pointer_confine (GowlCompositor *self,
                                              const gchar    *reason);

/**
 * gowl_compositor_toggle_pointer_confine:
 * @self: a #GowlCompositor
 *
 * Confines to the focused window, or releases if a confinement is
 * active.  What the `toggle_pointer_confine' action does with no
 * argument.
 *
 * Returns: %TRUE if the pointer is confined afterwards
 */
gboolean gowl_compositor_toggle_pointer_confine (GowlCompositor *self);

/**
 * gowl_compositor_get_pointer_confine_client:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the window the pointer is
 *   confined to by the compositor, or %NULL
 */
GowlClient *gowl_compositor_get_pointer_confine_client (GowlCompositor *self);

/**
 * gowl_compositor_pointer_confine_is_active:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE while a compositor confinement is in force, whether
 *   or not a client's own constraint is overriding it at this moment
 */
gboolean gowl_compositor_pointer_confine_is_active (GowlCompositor *self);

/**
 * gowl_compositor_get_pointer_confine_box:
 * @self: a #GowlCompositor
 * @x: (out) (optional): layout X of the box
 * @y: (out) (optional): layout Y of the box
 * @width: (out) (optional): width of the box
 * @height: (out) (optional): height of the box
 *
 * The region the cursor is held in right now: the confined window's
 * surface, cut to what is drawn and to its output.  Recomputed on every
 * call, so it is wherever the window is now.
 *
 * Returns: %TRUE if a confinement is active and has a box
 */
gboolean gowl_compositor_get_pointer_confine_box (GowlCompositor *self,
                                                  gint           *x,
                                                  gint           *y,
                                                  gint           *width,
                                                  gint           *height);

/**
 * gowl_compositor_pointer_confine_pins_focus:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE while keyboard focus is pinned to the confined window
 */
gboolean gowl_compositor_pointer_confine_pins_focus (GowlCompositor *self);

/**
 * gowl_compositor_dispatch_keybind:
 * @self: a #GowlCompositor
 * @mods: modifier bitmask (#GowlKeyMod flags), cleaned internally
 * @keysym: XKB keysym value
 *
 * Runs the action bound to @mods + @keysym, if one is bound.  The same
 * path a real key press takes.
 *
 * Note this is NOT what the input-injection calls do: gowl_seat_send_key()
 * and the send_key tool hand a key to the focused client and never
 * consult the keybind table.  This runs the bind itself.
 *
 * Returns: %TRUE if a bind matched and its action ran.
 */
GowlClient *gowl_compositor_direction_neighbour (GowlCompositor *self,
                                                 GowlClient *from,
                                                 GowlDirection direction);
gboolean    gowl_compositor_focus_direction (GowlCompositor *self,
                                             GowlDirection direction);
GowlClient *gowl_compositor_urgent_client   (GowlCompositor *self);
gboolean    gowl_compositor_focus_urgent    (GowlCompositor *self);
GowlClient *gowl_compositor_last_focused    (GowlCompositor *self);
gboolean    gowl_compositor_focus_last      (GowlCompositor *self);
gboolean gowl_compositor_dispatch_key (GowlCompositor *self, guint mods,
                                       guint keysym, gboolean pressed,
                                       gboolean while_locked);
void         gowl_compositor_set_key_mode (GowlCompositor *self, const gchar *mode);
const gchar *gowl_compositor_get_key_mode (GowlCompositor *self);
void         gowl_compositor_declare_key_modes (GowlCompositor      *self,
                                                const gchar         *owner,
                                                const gchar * const *modes);
gboolean     gowl_compositor_key_mode_is_declared (GowlCompositor *self,
                                                   const gchar    *mode);
void         gowl_compositor_apply_keymap (GowlCompositor *self);
/**
 * gowl_compositor_apply_input_config:
 * @self: a #GowlCompositor
 *
 * Re-applies the config's `input:' settings to every input device
 * known -- what a reload does, for an embedder that changed the
 * settings itself.
 */
void         gowl_compositor_apply_input_config (GowlCompositor *self);
gboolean     gowl_compositor_switch_keyboard_layout (GowlCompositor *self,
                                                     const gchar *which);
/**
 * gowl_compositor_get_output_profile:
 * @self: a #GowlCompositor
 *
 * The name of the output profile in force -- the first `profiles:`
 * entry all of whose outputs are connected -- or %NULL.
 *
 * Returns: (transfer none) (nullable): the profile name
 */
const gchar *gowl_compositor_get_output_profile (GowlCompositor *self);

/**
 * gowl_compositor_select_output_profile:
 * @self: a #GowlCompositor
 *
 * Picks the output profile again from the connected outputs and, if
 * it changed, applies it to every monitor and emits
 * #GowlCompositor::output-profile-changed.  Called on hotplug and
 * reload; callers that changed the profiles from Lisp call it too.
 *
 * Returns: %TRUE if the profile in force changed
 */
gboolean     gowl_compositor_select_output_profile (GowlCompositor *self);

const gchar *gowl_compositor_get_keyboard_layout (GowlCompositor *self,
                                                  guint *index);
gboolean gowl_compositor_dispatch_keybind (GowlCompositor *self,
                                            guint           mods,
                                            guint           keysym);

/**
 * gowl_compositor_set_input_capture:
 * @self: a #GowlCompositor
 * @capture: (nullable) (transfer none): the #GowlInputCapture to attach,
 *   or %NULL to detach
 *
 * Attaches a #GowlInputCapture so the compositor's input hooks consult it
 * for barrier crossing and divert input to it while capture is active.
 * The compositor does not take a reference; the caller (the portal glue)
 * owns @capture and must detach it before destroying it.
 */
void gowl_compositor_set_input_capture (GowlCompositor   *self,
                                        GowlInputCapture *capture);

/**
 * gowl_compositor_get_input_capture:
 * @self: a #GowlCompositor
 *
 * Returns the attached #GowlInputCapture, or %NULL.
 *
 * Returns: (transfer none) (nullable): the input-capture machine.
 */
GowlInputCapture *gowl_compositor_get_input_capture (GowlCompositor *self);

/**
 * gowl_compositor_get_input_recorder:
 * @self: a #GowlCompositor
 *
 * Returns the compositor-owned #GowlInputRecorder.  Unlike the
 * input-capture machine this is always present -- it is created with
 * the compositor -- but it refuses to start a recording until the
 * `input-recording` config key has consented.  That key is separate
 * from everything gating input *injection*, on purpose: an agent
 * allowed to click must not thereby be allowed to watch somebody type.
 *
 * Include core/gowl-input-recorder.h for the recorder's own API.
 *
 * Returns: (transfer none) (nullable): the input recorder.
 */
GowlInputRecorder *gowl_compositor_get_input_recorder (GowlCompositor *self);

/**
 * gowl_compositor_apply_input_recording_config:
 * @self: a #GowlCompositor
 *
 * Pushes the `input-recording` and `input-recording-deny-apps` config
 * values into the recorder.  Called automatically whenever either key
 * changes, so a reload that withdraws consent stops a running
 * recording; exposed for an embedder that sets the config by other
 * means.
 */
void gowl_compositor_apply_input_recording_config (GowlCompositor *self);

/**
 * gowl_compositor_inject_pointer_motion:
 * @self: a #GowlCompositor
 * @dx: relative x delta in layout pixels
 * @dy: relative y delta in layout pixels
 *
 * Injects relative pointer motion as if from a real device.  Used by the
 * RemoteDesktop portal backend to drive the cursor from a remote client.
 */
void gowl_compositor_inject_pointer_motion (GowlCompositor *self,
                                            gdouble         dx,
                                            gdouble         dy);

/**
 * gowl_compositor_inject_pointer_motion_absolute:
 * @self: a #GowlCompositor
 * @nx: normalized x in [0, 1] across the layout extents
 * @ny: normalized y in [0, 1] across the layout extents
 *
 * Injects absolute pointer motion to a normalized layout position.
 */
void gowl_compositor_inject_pointer_motion_absolute (GowlCompositor *self,
                                                     gdouble         nx,
                                                     gdouble         ny);

/**
 * gowl_compositor_warp_cursor:
 * @self: a #GowlCompositor
 * @x: target x in layout coordinates
 * @y: target y in layout coordinates
 *
 * Warps the cursor to an absolute layout position without generating a
 * captured-motion event.  Used by InputCapture Release to reposition the
 * cursor at the point the remote left off.
 */
void gowl_compositor_warp_cursor (GowlCompositor *self,
                                  gdouble         x,
                                  gdouble         y);

/**
 * gowl_compositor_inject_button:
 * @self: a #GowlCompositor
 * @button: evdev button code (e.g. BTN_LEFT)
 * @pressed: %TRUE for press, %FALSE for release
 *
 * Injects a pointer button event to the focused surface.
 */
void gowl_compositor_inject_button (GowlCompositor *self,
                                    guint32         button,
                                    gboolean        pressed);

/**
 * gowl_compositor_inject_frame:
 * @self: a #GowlCompositor
 *
 * Closes the current pointer event group.
 *
 * wl_pointer has required this since version 5: motion, button and axis
 * are a batch, and a client is entitled to buffer all of them until the
 * frame arrives.  Real input is framed by wlr_cursor; injected input
 * never reaches that path, so every injector closes its own group and
 * this is also exposed for a sender that batches explicitly.
 */
void gowl_compositor_inject_frame (GowlCompositor *self);

/**
 * gowl_compositor_inject_axis:
 * @self: a #GowlCompositor
 * @horizontal: %TRUE for horizontal scroll, %FALSE for vertical
 * @value: scroll delta in surface units
 * @discrete: the wheel amount in 120ths of a notch, or 0 for a device
 *   with no notches
 *
 * Injects a scroll event to the focused surface.
 *
 * The scroll is reported as coming from a wheel ONLY when @discrete is
 * non-zero.  Claiming a wheel while sending no discrete amount tells a
 * client that the authoritative value is zero, and a client that
 * believes the source scrolls by nothing at all.
 */
void gowl_compositor_inject_axis (GowlCompositor *self,
                                   gboolean        horizontal,
                                   gdouble         value,
                                   gint            discrete);

/**
 * gowl_compositor_inject_key:
 * @self: a #GowlCompositor
 * @keycode: evdev keycode (NOT offset by 8)
 * @pressed: %TRUE for press, %FALSE for release
 *
 * Injects a keyboard key event to the focused surface.
 */
void gowl_compositor_inject_key (GowlCompositor *self,
                                 guint32         keycode,
                                 gboolean        pressed);

/**
 * gowl_compositor_note_remote_presence:
 * @self: a #GowlCompositor
 *
 * Says a person is at the machine: resets idle (ext-idle-notify, the
 * dpms timer, powered-off outputs) and, while unlocked, the lock
 * modules' auto-lock.  The gowl_compositor_inject_*() calls do NOT do
 * this on their own -- input a program injects (an agent's desktop
 * tools, broadcast, a macro, a hotkey's Send) is not presence, and must
 * not keep an unattended session from locking.  A source whose
 * injected input is a person at another keyboard (the RemoteDesktop
 * portal, a software KVM) calls this before each event.
 */
void gowl_compositor_note_remote_presence (GowlCompositor *self);

/**
 * gowl_compositor_launch_environ:
 * @self: a #GowlCompositor
 * @envp: (transfer full) (array zero-terminated=1): an environment
 *
 * Adds a fresh xdg-activation token gowl minted (XDG_ACTIVATION_TOKEN,
 * DESKTOP_STARTUP_ID) to @envp for a program started on the person's
 * behalf, so starting an already-running single-instance program
 * brings its window up rather than only marking it urgent.  Compositor
 * thread, or the embedder's lock held.
 *
 * Returns: (transfer full) (array zero-terminated=1): the environment
 */
gchar **gowl_compositor_launch_environ (GowlCompositor *self,
                                        gchar         **envp);

/**
 * gowl_compositor_spawn_command_line:
 * @self: a #GowlCompositor
 * @command: a command line, split as by the shell
 * @error: (nullable): return location for a #GError
 *
 * g_spawn_command_line_async() with an activation token from
 * gowl_compositor_launch_environ().
 *
 * Returns: %TRUE if the program was started
 */
gboolean gowl_compositor_spawn_command_line (GowlCompositor *self,
                                             const gchar    *command,
                                             GError        **error);

/**
 * gowl_compositor_get_current_keycode:
 * @self: a #GowlCompositor
 * @keycode: (out) (optional): the evdev keycode (not offset by 8)
 *
 * The physical key being decided right now, for a module key handler
 * (which is given only the keysym) that must match a release to its
 * press: see gowl-key-claims.h.
 *
 * Returns: %TRUE inside a key's decision
 */
gboolean gowl_compositor_get_current_keycode (GowlCompositor *self,
                                              guint          *keycode);

/**
 * GowlInjectHeld:
 *
 * What one injecting source -- an inject object of the input-capture
 * protocol, a portal session -- holds down right now: keys and pointer
 * buttons it pressed through the injection API and has not released.
 * Opaque.  When the source goes away its holdings are released with
 * gowl_compositor_inject_release_held(), so a sender that disconnects
 * mid-chord leaves no Ctrl depressed in the keyboard group's state and
 * no button in the compositor's held set (which would keep the pointer
 * in an implicit grab until that same button was clicked again).
 */
typedef struct _GowlInjectHeld GowlInjectHeld;

/**
 * gowl_inject_held_new: (skip)
 *
 * Returns: (transfer full): an empty #GowlInjectHeld
 */
GowlInjectHeld *gowl_inject_held_new  (void);

/**
 * gowl_inject_held_free: (skip)
 * @held: (nullable): a #GowlInjectHeld; releases nothing
 */
void gowl_inject_held_free             (GowlInjectHeld *held);

/**
 * gowl_inject_held_count: (skip)
 * @held: a #GowlInjectHeld
 *
 * Returns: how many keys and buttons @held has down
 */
guint gowl_inject_held_count           (GowlInjectHeld *held);

/**
 * gowl_compositor_inject_key_held: (skip)
 * @self: a #GowlCompositor
 * @held: the source's #GowlInjectHeld
 * @keycode: evdev keycode
 * @pressed: %TRUE for press, %FALSE for release
 *
 * gowl_compositor_inject_key(), remembering the key in @held while it
 * is down.
 */
void gowl_compositor_inject_key_held    (GowlCompositor *self,
                                         GowlInjectHeld *held,
                                         guint32         keycode,
                                         gboolean        pressed);

/**
 * gowl_compositor_inject_button_held: (skip)
 * @self: a #GowlCompositor
 * @held: the source's #GowlInjectHeld
 * @button: evdev button code
 * @pressed: %TRUE for press, %FALSE for release
 *
 * gowl_compositor_inject_button(), remembering the button in @held
 * while it is down.
 */
void gowl_compositor_inject_button_held (GowlCompositor *self,
                                         GowlInjectHeld *held,
                                         guint32         button,
                                         gboolean        pressed);

/**
 * gowl_compositor_inject_release_held: (skip)
 * @self: a #GowlCompositor
 * @held: the source's #GowlInjectHeld
 *
 * Releases everything @held still has down, through the same injection
 * path the presses took, and empties it.
 */
void gowl_compositor_inject_release_held (GowlCompositor *self,
                                          GowlInjectHeld *held);

/**
 * gowl_compositor_get_lock_state:
 * @self: a #GowlCompositor
 * @caps: (out) (optional): whether Caps Lock is on
 * @num: (out) (optional): whether Num Lock is on
 *
 * The locks of the keyboard group's state -- what windows are told.
 *
 * Returns: %FALSE (and both off) before there is a keyboard
 */
gboolean gowl_compositor_get_lock_state (GowlCompositor *self,
                                         gboolean       *caps,
                                         gboolean       *num);

/**
 * gowl_compositor_set_lock_state:
 * @self: a #GowlCompositor
 * @caps: 1 to lock Caps Lock, 0 to turn it off, -1 to leave it
 * @num: the same for Num Lock
 *
 * Off is off in every part of the state -- locked, and the depressed and
 * latched masks too -- so a Caps Lock key held down (a swallowed one, a
 * `CapsLock & j' prefix) stops capitalising what is typed meanwhile.
 *
 * Sets the locks on every keyboard -- each device in the group and the
 * group itself, so that the next key on any device does not carry its
 * own state back -- and windows are told the new modifiers.  The hotkey
 * module uses it to undo the toggle of a Caps Lock it swallowed (a
 * `CapsLock & j' layer) and for AutoHotkey's SetCapsLockState.
 */
void     gowl_compositor_set_lock_state (GowlCompositor *self,
                                         gint            caps,
                                         gint            num);

/**
 * GowlClientMapFunc:
 * @compositor: the compositor
 * @client: the newly mapped client
 * @user_data: caller-supplied data
 *
 * Called when a new client surface is mapped (becomes visible).
 * The callback runs after the compositor's own setup (scene tree,
 * monitor assignment, prefloat PID check) has completed.
 * Embedders can use this to catch clients whose PID did not match
 * the prefloat list (e.g. flatpak/sandbox launchers).
 */
typedef void (*GowlClientMapFunc)(GowlCompositor *compositor,
                                  GowlClient     *client,
                                  gpointer        user_data);

/**
 * gowl_compositor_set_client_map_callback:
 * @self: a #GowlCompositor
 * @func: (nullable): the callback, or %NULL to clear
 * @user_data: data passed to @func
 *
 * Registers a callback invoked after a new client surface maps.
 */
void gowl_compositor_set_client_map_callback (GowlCompositor  *self,
                                              GowlClientMapFunc func,
                                              gpointer          user_data);

/**
 * gowl_compositor_screenshot_output:
 * @self: a #GowlCompositor
 * @output_name: (nullable): output name, or %NULL for focused monitor
 * @width: (out): receives the screenshot width
 * @height: (out): receives the screenshot height
 * @error: (nullable): return location for a #GError
 *
 * Captures a screenshot of the specified output.
 *
 * Returns: (transfer full) (nullable): a #GBytes containing RGBA
 *   pixel data, or %NULL on error
 */
GBytes *gowl_compositor_screenshot_output (GowlCompositor  *self,
                                           const gchar     *output_name,
                                           gint            *width,
                                           gint            *height,
                                           GError         **error);

/**
 * gowl_compositor_screenshot_client:
 * @self: a #GowlCompositor
 * @client: the #GowlClient to capture
 * @width: (out): receives the screenshot width
 * @height: (out): receives the screenshot height
 * @error: (nullable): return location for a #GError
 *
 * Captures a screenshot of a specific client surface.
 *
 * Returns: (transfer full) (nullable): a #GBytes containing RGBA
 *   pixel data, or %NULL on error
 */
GBytes *gowl_compositor_screenshot_client (GowlCompositor  *self,
                                            GowlClient      *client,
                                            gint            *width,
                                            gint            *height,
                                            GError         **error);

/**
 * gowl_compositor_screenshot_content:
 * @self: a #GowlCompositor
 * @client: the #GowlClient a screenshot was taken of
 * @width: that screenshot's width, as gowl_compositor_screenshot_client()
 *   reported it
 * @height: its height
 * @out_x: (out): the left edge of the window's own frame in the picture
 * @out_y: (out): its top edge
 * @out_width: (out): its width, in the picture's pixels
 * @out_height: (out): its height
 *
 * Where the window itself is inside its screenshot.  A client that
 * draws its own decorations (every GTK window) puts a shadow around its
 * frame in the same buffer and says, as its xdg window geometry, which
 * part is the window; the screenshot is the whole buffer, so a point
 * taken from the window's geometry lands that far off in the picture,
 * and scaled by the shadow too.  The box is the xdg geometry scaled to
 * the picture's pixels and clipped to it.  A window with no xdg
 * geometry (an X11 window, or one that set none) and a staged window
 * (whose picture is a render of its own stage) are the whole picture.
 */
void gowl_compositor_screenshot_content (GowlCompositor  *self,
                                         GowlClient      *client,
                                         gint             width,
                                         gint             height,
                                         gint            *out_x,
                                         gint            *out_y,
                                         gint            *out_width,
                                         gint            *out_height);

/**
 * gowl_compositor_screenshot_region:
 * @self: a #GowlCompositor
 * @output_name: (nullable): output name, or %NULL to pick the monitor
 *   the region starts on
 * @rx: the region's X in LAYOUT coordinates
 * @ry: the region's Y in LAYOUT coordinates
 * @rw: the region's width in layout coordinates
 * @rh: the region's height in layout coordinates
 * @out_width: (out): receives the cropped width, in device pixels
 * @out_height: (out): receives the cropped height, in device pixels
 * @error: (nullable): return location for a #GError
 *
 * Captures a rectangular region of the desktop.  The region is in
 * layout coordinates; the image is in the monitor's device pixels, so
 * on a scaled output it is bigger than the region asked for.  Read the
 * size back rather than assuming it is @rw by @rh.
 *
 * Returns: (transfer full) (nullable): cropped RGBA pixel data
 */
GBytes *gowl_compositor_screenshot_region (GowlCompositor  *self,
                                            const gchar     *output_name,
                                            gint             rx,
                                            gint             ry,
                                            gint             rw,
                                            gint             rh,
                                            gint            *out_width,
                                            gint            *out_height,
                                            GError         **error);

/**
 * gowl_compositor_screenshot_all:
 * @self: a #GowlCompositor
 * @width: (out): receives the stitched image width, in device pixels
 * @height: (out): receives the stitched image height, in device pixels
 * @error: (nullable): return location for a #GError
 *
 * Captures all monitors and stitches them into a single image, in
 * device pixels at the highest scale any monitor runs.
 *
 * Returns: (transfer full) (nullable): stitched RGBA pixel data
 */
GBytes *gowl_compositor_screenshot_all (GowlCompositor  *self,
                                         gint            *width,
                                         gint            *height,
                                         GError         **error);

/**
 * gowl_compositor_save_png:
 * @rgba_data: (transfer none): raw RGBA pixel data
 * @width: image width in pixels
 * @height: image height in pixels
 * @path: output file path
 * @error: (nullable): return location for a #GError
 *
 * Saves RGBA pixel data to a PNG file using cairo.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean gowl_compositor_save_png (GBytes       *rgba_data,
                                    gint          width,
                                    gint          height,
                                    const gchar  *path,
                                    GError      **error);

/**
 * gowl_compositor_arrangelayers:
 * @self: a #GowlCompositor
 * @m: the #GowlMonitor to arrange
 *
 * Recalculates the usable window area for @m by processing
 * layer-shell exclusive zones and bar height, then re-tiles
 * all clients if the usable area changed.
 */
void gowl_compositor_arrangelayers (GowlCompositor *self,
                                     GowlMonitor    *m);

/**
 * gowl_compositor_notify_output_resized:
 * @self: a #GowlCompositor
 * @output: the #wlr_output whose effective size just changed
 *
 * Re-reads @output's committed width/height into its #GowlMonitor and,
 * when the geometry changed, resizes the root background, re-dispatches
 * wallpaper and bar, and re-arranges layer-shell surfaces so external
 * clients (e.g. the gowlbar status bar) are reconfigured to the new
 * width.  Used by the output @request_state handler and by the nested
 * libdecor resize path, which both change the output size outside the
 * output-layout's own change notification.
 */
void gowl_compositor_notify_output_resized (GowlCompositor    *self,
                                            struct wlr_output *output);

/**
 * gowl_compositor_apply_frame_geometry:
 * @self: a #GowlCompositor
 * @client: the client
 * @width: the frame width to draw
 * @height: the frame height
 *
 * Lays out @client's borders at the given size, records it as the frame
 * drawn, and tells every scene-effect provider where @client is drawn now
 * (the client_placed hook).  Called by the layout with the final geometry
 * and by the animation with an interpolated one; they must agree, which
 * is why there is only one of it -- and why it is where a provider that
 * decorates a window learns that the window moved.
 */
void gowl_compositor_apply_frame_geometry (GowlCompositor *self,
                                            GowlClient     *client,
                                            gint            width,
                                            gint            height);

/**
 * gowl_compositor_set_keyboard_modal:
 * @self: a #GowlCompositor
 * @owner: the overlay, as an identity (a module instance)
 * @modal: %TRUE while @owner is up and takes the keyboard
 *
 * Declares a modal overlay open or closed.  While any owner is modal a
 * focused window's keyboard-shortcuts inhibitor is set aside, so the
 * keys reach the overlay's key handler instead of the window behind it.
 * Idempotent per owner.
 */
void gowl_compositor_set_keyboard_modal (GowlCompositor *self,
                                         gpointer        owner,
                                         gboolean        modal);

/**
 * gowl_compositor_get_keyboard_modal:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE while a modal overlay holds the keyboard
 */
gboolean gowl_compositor_get_keyboard_modal (GowlCompositor *self);

void gowl_compositor_cancel_prefloat_hint(GowlCompositor *self, pid_t pid);
GowlMonitor *gowl_compositor_get_selected_monitor(GowlCompositor *self);
void gowl_compositor_present_overlay(GowlCompositor *self, GowlClient *client,
                                     GowlMonitor *monitor, gint x, gint y,
                                     gint width, gint height, gint anchor, gboolean visible);

/**
 * gowl_compositor_adopt_overlay:
 * @self: a #GowlCompositor
 * @client: a mapped, managed client
 * @group: overlay group, non-zero.  Focus-stack steps stay within a group
 *   (see gowl_focus_stack_accepts()); group 0 is for ordinary windows and
 *   ungrouped overlays such as the dropdown.
 *
 * Takes @client out of tiling and floating management and keeps it as a
 * hidden module-owned overlay -- the state gowl_compositor_present_overlay()
 * shows and hides.  It leaves every tag, since a hidden overlay is on no
 * tag and nothing should count it as occupying one; its monitor is
 * re-arranged without it; and if it held keyboard focus, the focus moves
 * to the next visible client.  Fullscreen is dropped first, and whether
 * the window floated, and where, is recorded for
 * gowl_compositor_release_overlay() to give back.
 *
 * An adopted overlay that unmaps is handed back by the compositor itself,
 * so a toplevel that maps again returns as an ordinary window rather than
 * as a hidden overlay nothing shows.  Its adopter hears of the unmap from
 * #GowlCompositor::client-removed and should forget the window then.
 *
 * Refuses clients that are already overlays, embedded clients, unmanaged
 * (override-redirect) surfaces, and clients that are not mapped.
 *
 * Returns: %TRUE if @client was adopted
 */
gboolean gowl_compositor_adopt_overlay (GowlCompositor *self,
                                        GowlClient     *client,
                                        guint           group);

/**
 * gowl_compositor_release_overlay:
 * @self: a #GowlCompositor
 * @client: an overlay client
 * @monitor: (nullable): where it goes; %NULL for the selected output
 *
 * The inverse of gowl_compositor_adopt_overlay(): hands @client back to
 * ordinary management on the tags @monitor is showing -- tiled, or
 * floating where it floated before, relative to @monitor's window area --
 * and arranges that monitor.  It does not move keyboard focus; a caller
 * that wants the window focused focuses it.  A client that is no longer
 * mapped only loses its overlay state.
 *
 * Returns: %TRUE if @client was an overlay and has been released
 */
gboolean gowl_compositor_release_overlay (GowlCompositor *self,
                                          GowlClient     *client,
                                          GowlMonitor    *monitor);

/**
 * gowl_compositor_stack_neighbour:
 * @self: a #GowlCompositor
 * @from: the client a focus-stack step starts from
 * @direction: > 0 steps forward, otherwise back
 *
 * The client a focus-stack step (Super+j / Super+k) from @from lands on,
 * without focusing it: the next client visible on the selected output in
 * the same overlay group as @from, wrapping at the ends.  @from itself
 * when nothing else qualifies.  Tiles step through the client list; a
 * window in a panel (a non-zero overlay group, such as a shown
 * scratchpad) steps to the next column along, left to right by where the
 * columns are drawn.
 *
 * Returns: (transfer none) (nullable): the target, or %NULL if @from is
 *   not in the client list
 */
GowlClient *gowl_compositor_stack_neighbour (GowlCompositor *self,
                                             GowlClient     *from,
                                             gint            direction);

/**
 * gowl_compositor_panel_neighbour:
 * @self: a #GowlCompositor
 * @from: a client in a panel
 * @direction: > 0 to the right, otherwise to the left
 *
 * The column beside @from in its panel (Super+l / Super+h while a
 * scratchpad is up), without focusing it: the members of @from's overlay
 * group shown on the selected output, left to right by where they are
 * drawn.  Unlike a focus-stack step it stops at either end, giving back
 * @from.
 *
 * Returns: (transfer none) (nullable): the target, or %NULL when @from
 *   is not in a panel
 */
GowlClient *gowl_compositor_panel_neighbour (GowlCompositor *self,
                                             GowlClient     *from,
                                             gint            direction);

G_END_DECLS

#endif /* GOWL_COMPOSITOR_H */
