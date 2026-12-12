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

#ifndef GOWL_CLIENT_H
#define GOWL_CLIENT_H

#include <glib-object.h>
#include <sys/types.h>

#include "gowl-mirror.h"

struct wlr_surface;

G_BEGIN_DECLS

#define GOWL_TYPE_CLIENT (gowl_client_get_type())

G_DECLARE_FINAL_TYPE(GowlClient, gowl_client, GOWL, CLIENT, GObject)

GowlClient    *gowl_client_new               (void);

/* Tag accessors */
guint32        gowl_client_get_tags           (GowlClient  *self);
void           gowl_client_set_tags           (GowlClient  *self,
                                               guint32      tags);

/* State accessors */
gboolean       gowl_client_get_floating       (GowlClient  *self);
void           gowl_client_set_floating       (GowlClient  *self,
                                               gboolean     floating);

gboolean       gowl_client_get_fullscreen     (GowlClient  *self);
void           gowl_client_set_fullscreen     (GowlClient  *self,
                                               gboolean     fullscreen);

gboolean       gowl_client_get_urgent         (GowlClient  *self);
void           gowl_client_set_urgent         (GowlClient  *self,
                                               gboolean     urgent);

/**
 * GowlClientRuleFlags:
 * @GOWL_CLIENT_RULE_NONE: nothing special
 * @GOWL_CLIENT_RULE_NO_BLUR: no frosted backdrop behind the window
 * @GOWL_CLIENT_RULE_NO_SHADOW: no drop shadow
 * @GOWL_CLIENT_RULE_NO_ANIM: no open, close or move animation
 * @GOWL_CLIENT_RULE_IDLE_INHIBIT: while visible, holds the idle and
 *   dpms timers off as an idle-inhibit-v1 inhibitor would
 * @GOWL_CLIENT_RULE_NO_FOCUS: did not take the keyboard when it mapped
 * @GOWL_CLIENT_RULE_FOCUS: takes the keyboard when it maps, even onto
 *   a tag that is not being viewed -- the rule's `focus' property
 * @GOWL_CLIENT_RULE_CONFINE_POINTER: the pointer is confined to the
 *   window whenever it has the keyboard -- the rule's `confine-pointer'
 *   property.  The compositor acts on it, not a module.
 * @GOWL_CLIENT_RULE_NO_SWALLOW: the window neither swallows the
 *   terminal it was started from nor is swallowed -- the rule's
 *   `no-swallow' property
 *
 * What a window rule asked of the modules.  A module that draws or
 * animates a window checks these; the rule sets them at map time.
 */
typedef enum {
	GOWL_CLIENT_RULE_NONE         = 0,
	GOWL_CLIENT_RULE_NO_BLUR      = 1 << 0,
	GOWL_CLIENT_RULE_NO_SHADOW    = 1 << 1,
	GOWL_CLIENT_RULE_NO_ANIM      = 1 << 2,
	GOWL_CLIENT_RULE_IDLE_INHIBIT = 1 << 3,
	GOWL_CLIENT_RULE_NO_FOCUS     = 1 << 4,
	GOWL_CLIENT_RULE_FOCUS        = 1 << 5,
	GOWL_CLIENT_RULE_CONFINE_POINTER = 1 << 6,
	GOWL_CLIENT_RULE_NO_SWALLOW   = 1 << 7
} GowlClientRuleFlags;

/**
 * gowl_client_get_rule_flags:
 * @self: a #GowlClient
 *
 * Returns: the #GowlClientRuleFlags a rule set on this window
 */
guint          gowl_client_get_rule_flags     (GowlClient  *self);

/**
 * gowl_client_set_rule_flags:
 * @self: a #GowlClient
 * @flags: #GowlClientRuleFlags, replacing the current set
 *
 * Emits #GowlClient::state-changed on a change.
 */
void           gowl_client_set_rule_flags     (GowlClient  *self,
                                               guint        flags);

/**
 * gowl_client_is_destroyed:
 * @self: a #GowlClient
 *
 * Whether the window behind this object has been destroyed: its
 * toplevel (or X11 window) is gone, and only references held elsewhere
 * -- a module, an embedder's wrapper -- keep the object alive.  Such an
 * object answers every query as an unmapped window; a holder should
 * refuse it rather than act on it.  Set by the compositor's destroy
 * handler, after #GowlClient::destroy has been emitted.
 *
 * Returns: %TRUE once the window is destroyed
 */
gboolean       gowl_client_is_destroyed       (GowlClient  *self);

/**
 * gowl_client_get_xwayland:
 * @self: a #GowlClient
 *
 * Returns: %TRUE if the window is an X11 client under XWayland
 */
gboolean       gowl_client_get_xwayland       (GowlClient  *self);

/**
 * gowl_client_get_sticky:
 * @self: a #GowlClient
 *
 * Returns: %TRUE if the window is pinned to every tag of its monitor
 */
gboolean       gowl_client_get_sticky         (GowlClient  *self);

/**
 * gowl_client_set_sticky:
 * @self: a #GowlClient
 * @sticky: %TRUE to pin the window to every tag of its monitor, %FALSE
 *   to put it back on its own tags
 *
 * Emits #GowlClient::state-changed on a change.  The compositor
 * re-arranges its monitor; the `toggle-sticky' action and the `sticky'
 * rule property call this.  Only a floating window is pinned, so
 * pinning a tiled one floats it in place; tiling it again unpins it.
 */
void           gowl_client_set_sticky         (GowlClient  *self,
                                               gboolean     sticky);

/**
 * gowl_client_is_pinned:
 * @self: a #GowlClient
 *
 * Returns: %TRUE if the window shows on every tag of its monitor:
 *   sticky, floating, and not an overlay
 */
gboolean       gowl_client_is_pinned          (GowlClient  *self);

/**
 * gowl_client_get_mode_floated:
 * @self: a #GowlClient
 *
 * Returns: %TRUE if a workspace mode (the floating desktop) floated the
 *   window, rather than it floating for a reason of its own
 */
gboolean       gowl_client_get_mode_floated   (GowlClient  *self);

/**
 * gowl_client_set_mode_floated:
 * @self: a #GowlClient
 * @mode_floated: %TRUE when a workspace mode floated @self
 *
 * Marks @self as floated by a workspace mode, or clears the mark.  Only
 * the flag changes; it follows the window across tags, outputs and
 * config reloads.
 */
void           gowl_client_set_mode_floated   (GowlClient  *self,
                                               gboolean     mode_floated);

/**
 * gowl_client_get_decoration_top:
 * @self: a #GowlClient
 *
 * Returns: pixels kept at the top of the frame for a decoration
 */
gint           gowl_client_get_decoration_top (GowlClient  *self);

/**
 * gowl_client_set_decoration_top:
 * @self: a #GowlClient
 * @pixels: space to keep at the top of the frame, 0 for none
 *
 * Stores the space only; re-place the window for the content to move.
 */
void           gowl_client_set_decoration_top (GowlClient  *self,
                                               gint         pixels);

/**
 * gowl_client_get_minimized:
 * @self: a #GowlClient
 *
 * Returns: %TRUE if the window is minimized
 */
gboolean       gowl_client_get_minimized      (GowlClient  *self);

/**
 * gowl_client_get_minimized_tags:
 * @self: a #GowlClient
 *
 * Returns: the tags a minimized window came from, 0 if not minimized
 */
guint32        gowl_client_get_minimized_tags (GowlClient  *self);

/* String accessors */
const gchar   *gowl_client_get_title          (GowlClient  *self);
void           gowl_client_set_title          (GowlClient  *self,
                                               const gchar *title);

const gchar   *gowl_client_get_app_id         (GowlClient  *self);
void           gowl_client_set_app_id         (GowlClient  *self,
                                               const gchar *app_id);

/* Geometry accessors */
void           gowl_client_get_geometry       (GowlClient  *self,
                                               gint        *x,
                                               gint        *y,
                                               gint        *width,
                                               gint        *height);
void           gowl_client_set_geometry       (GowlClient  *self,
                                               gint         x,
                                               gint         y,
                                               gint         width,
                                               gint         height);

/**
 * gowl_client_get_compositor:
 * @self: a #GowlClient
 *
 * Returns: (transfer none) (nullable): the compositor managing @self
 */
GowlCompositor *gowl_client_get_compositor    (GowlClient  *self);

/* Monitor accessor */
gpointer       gowl_client_get_monitor        (GowlClient  *self);
void           gowl_client_set_monitor        (GowlClient  *self,
                                               gpointer     monitor);

/**
 * gowl_client_get_id:
 * @self: a #GowlClient
 *
 * Returns a unique identifier for this client.  The ID is stable
 * for the lifetime of the client object and is never reused.
 *
 * Returns: the unique client ID
 */
guint          gowl_client_get_id             (GowlClient  *self);

/**
 * gowl_client_close:
 * @self: a #GowlClient
 *
 * Sends a close request to the client's XDG toplevel.  The client
 * may choose to ignore the request (e.g. to show an "unsaved" dialog).
 */
void           gowl_client_close              (GowlClient  *self);

/**
 * gowl_client_get_pid:
 * @self: a #GowlClient
 *
 * Returns the PID of the process that owns this client's Wayland
 * connection, obtained via wl_client_get_credentials().
 *
 * Returns: the process ID, or -1 if unavailable
 */
pid_t          gowl_client_get_pid            (GowlClient  *self);

/**
 * gowl_client_get_process_info:
 * @self: a #GowlClient
 *
 * Returns process information (pid, comm, cmdline, cwd) for the
 * process that owns this client's Wayland connection.
 *
 * Returns: (transfer full) (nullable): a #GowlProcessInfo, or %NULL
 *          if the PID is unavailable.  Free with gowl_process_info_free().
 */
GowlProcessInfo *gowl_client_get_process_info  (GowlClient  *self);

/**
 * gowl_client_get_wlr_surface:
 * @self: a #GowlClient
 *
 * Returns the underlying wlr_surface for this client.  Useful for
 * screenshot and surface inspection operations.
 *
 * Returns: (transfer none) (nullable): the struct wlr_surface, or %NULL
 */
struct wlr_surface *gowl_client_get_wlr_surface (GowlClient *self);

/**
 * gowl_client_get_scene:
 * @self: a #GowlClient
 *
 * Returns the client's top-level scene tree container node.
 * Border decorations and the surface tree are children of this node.
 *
 * Returns: (transfer none) (nullable): the wlr_scene_tree
 */
struct wlr_scene_tree *gowl_client_get_scene    (GowlClient *self);

/**
 * gowl_client_get_border_width:
 * @self: a #GowlClient
 *
 * Returns: the border width in pixels
 */
guint              gowl_client_get_border_width  (GowlClient  *self);

/**
 * gowl_client_set_border_width:
 * @self: a #GowlClient
 * @width: new border width in pixels
 *
 * Sets the border width and updates the border scene rects.
 */
void               gowl_client_set_border_width  (GowlClient  *self,
                                                   guint        width);

/**
 * gowl_client_set_visible:
 * @self: a #GowlClient
 * @visible: %TRUE to show, %FALSE to hide
 *
 * Shows or hides the client without destroying it.
 */
void               gowl_client_set_visible       (GowlClient  *self,
                                                   gboolean     visible);

/**
 * gowl_client_get_embedded:
 * @self: a #GowlClient
 *
 * Returns whether this client is externally managed (embedded).
 * Embedded clients are skipped by the tiling arrange pass — the
 * embedder controls their position, visibility, and scene layer.
 *
 * Returns: %TRUE if the client is embedded
 */
gboolean           gowl_client_get_embedded      (GowlClient  *self);

/**
 * gowl_client_set_embedded:
 * @self: a #GowlClient
 * @embedded: %TRUE to mark as embedded
 *
 * Marks the client as externally managed.  When embedded, the
 * compositor's arrange() will not reparent, show/hide, or
 * tile the client.
 */
void               gowl_client_set_embedded      (GowlClient  *self,
                                                   gboolean     embedded);

/**
 * gowl_client_get_alpha:
 * @self: a #GowlClient
 *
 * Returns the opacity of this client.  The value ranges from
 * 0.0 (fully transparent) to 1.0 (fully opaque).
 *
 * Returns: the alpha value
 */
gfloat             gowl_client_get_alpha         (GowlClient  *self);

/**
 * gowl_client_set_alpha:
 * @self: a #GowlClient
 * @alpha: opacity value between 0.0 and 1.0
 *
 * Sets the opacity of this client by walking its scene tree and
 * calling wlr_scene_buffer_set_opacity() on each buffer node.
 * Values are clamped to the [0.0, 1.0] range.
 */
void               gowl_client_set_alpha         (GowlClient  *self,
                                                   gfloat       alpha);

/**
 * gowl_client_get_pinned_alpha:
 * @self: a #GowlClient
 *
 * Returns: the opacity pinned on this window, or 0.0 when none is
 */
gfloat             gowl_client_get_pinned_alpha  (GowlClient  *self);

/**
 * gowl_client_set_pinned_alpha:
 * @self: a #GowlClient
 * @alpha: the opacity to keep, 0.0 < @alpha <= 1.0; 0.0 or less unpins
 *
 * Pins this window's opacity: focus dimming (the `alpha' module) leaves
 * it at @alpha instead of switching it between its focused and
 * unfocused values.  Pinning also applies @alpha at once.  Unpinning
 * leaves the current opacity as it is; the next focus change sets it.
 *
 * This is what a per-window opacity request means -- a window rule's
 * `opacity', the IPC's window.set_opacity -- as opposed to
 * gowl_client_set_alpha(), which only sets the current value.
 */
void               gowl_client_set_pinned_alpha  (GowlClient  *self,
                                                   gfloat       alpha);

/**
 * gowl_client_focus_alpha:
 * @self: a #GowlClient
 * @focused: whether @self is the focused window
 * @focused_alpha: the opacity a focused window gets
 * @unfocused_alpha: the opacity an unfocused window gets
 *
 * The opacity focus dimming should give @self: its pinned opacity when
 * it has one, otherwise @focused_alpha or @unfocused_alpha.  The one
 * place that decision is made, so a module cannot forget the pin.
 *
 * Returns: the opacity to set
 */
gfloat             gowl_client_focus_alpha       (GowlClient  *self,
                                                   gboolean     focused,
                                                   gfloat       focused_alpha,
                                                   gfloat       unfocused_alpha);

/**
 * gowl_client_set_effect_alpha:
 * @self: a #GowlClient
 * @alpha: an opacity multiplier, 0.0 to 1.0
 *
 * Sets a scene effect's opacity factor.  Multiplied with the client's
 * own opacity rather than replacing it, so the open fade and the
 * `alpha' module's focus dimming cannot cut each other short.
 */
void               gowl_client_set_effect_alpha    (GowlClient  *self,
                                                   gfloat       alpha);

/**
 * gowl_client_set_anim_alpha:
 * @self: a #GowlClient
 * @alpha: an opacity multiplier, 0.0 to 1.0
 *
 * Compatibility alias for gowl_client_set_effect_alpha().
 */
void               gowl_client_set_anim_alpha    (GowlClient  *self,
                                                   gfloat       alpha);

/* -----------------------------------------------------------
 * Mirror views.  A mirror is an additional scene node that
 * displays this client's root surface buffer at a separate
 * position / size.  Used under cmacs `--gowl` to show one
 * embedded client in multiple Emacs windows.  Standalone and
 * nested consumers are welcome to ignore the API — GowlClient's
 * internal mirror list stays empty until add_mirror is called.
 * ----------------------------------------------------------- */

/**
 * gowl_client_add_mirror:
 * @self: a #GowlClient
 * @x: initial x position in compositor coordinates
 * @y: initial y position
 * @w: initial width (>0 to scale to dest size)
 * @h: initial height
 *
 * Creates a new #GowlMirror attached to the compositor's
 * overlay scene layer and registers it on @self.  The mirror
 * displays @self's root surface buffer and updates on every
 * client commit.  Emits `mirror-added`.
 *
 * Returns: (transfer none) (nullable): the new mirror, owned by
 *          @self.  Remove via #gowl_client_remove_mirror.
 */
GowlMirror *
gowl_client_add_mirror(GowlClient *self,
                        gint        x,
                        gint        y,
                        gint        w,
                        gint        h);

/**
 * gowl_client_update_mirror:
 * @self: a #GowlClient
 * @mirror: a mirror previously returned by
 *   #gowl_client_add_mirror
 * @x: new x
 * @y: new y
 * @w: new width
 * @h: new height
 *
 * Reposition / resize the mirror.  Cheaper than remove+add
 * because no scene graph reallocation happens.
 */
void
gowl_client_update_mirror(GowlClient *self,
                           GowlMirror *mirror,
                           gint        x,
                           gint        y,
                           gint        w,
                           gint        h);

/**
 * gowl_client_remove_mirror:
 * @self: a #GowlClient
 * @mirror: the mirror to remove
 *
 * Destroys the mirror's scene node, drops the commit listener,
 * and releases the client's reference.  Emits `mirror-removed`.
 * Safe with mirrors not belonging to @self (no-op).
 */
void
gowl_client_remove_mirror(GowlClient *self,
                           GowlMirror *mirror);

/**
 * gowl_client_list_mirrors:
 * @self: a #GowlClient
 *
 * Returns: (transfer container) (element-type GowlMirror) (nullable):
 *          a newly-allocated list of the client's current mirrors.
 *          Caller frees the list with `g_list_free`; the contained
 *          mirrors remain owned by @self.
 */
GList *
gowl_client_list_mirrors(GowlClient *self);

/**
 * gowl_client_set_rule_overrides:
 * @self: a #GowlClient
 * @tags: tag bitmask to stash (0 = no override)
 * @monitor: monitor index to stash (-1 = no override)
 * @geom_set: %TRUE if the caller also set geometry via
 *            gowl_client_set_geometry() and wants the compositor
 *            to honour it instead of centering
 *
 * Stashes initial-placement overrides for consumption by the
 * compositor's on_client_map() path, which reads them after the
 * @client-pre-map signal returns and before calling setmon().
 *
 * Intended as the only public entry point for modules that
 * implement placement policy (e.g. the windowrules module) —
 * writing the fields directly would require access to the
 * private client struct.
 */
void gowl_client_set_rule_overrides (GowlClient *self,
                                      guint32     tags,
                                      gint        monitor,
                                      gboolean    geom_set);

G_END_DECLS

#endif /* GOWL_CLIENT_H */
