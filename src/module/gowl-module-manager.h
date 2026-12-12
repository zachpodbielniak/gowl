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

#ifndef GOWL_MODULE_MANAGER_H
#define GOWL_MODULE_MANAGER_H

#include <glib-object.h>
#include <gmodule.h>

#include "gowl-module.h"
#include "gowl-module-info.h"

G_BEGIN_DECLS

#define GOWL_TYPE_MODULE_MANAGER (gowl_module_manager_get_type())

G_DECLARE_FINAL_TYPE(GowlModuleManager, gowl_module_manager, GOWL, MODULE_MANAGER, GObject)

/**
 * GowlModuleManager:
 *
 * Manages the lifecycle of compositor modules.  It handles loading
 * shared-object plugins, registering in-process module types,
 * activating/deactivating modules, and dispatching events to the
 * appropriate interface-based handler arrays sorted by priority.
 */

GowlModuleManager *gowl_module_manager_new              (void);

gboolean            gowl_module_manager_load_module      (GowlModuleManager *self,
                                                           const gchar       *path,
                                                           GError           **error);

gboolean            gowl_module_manager_register         (GowlModuleManager *self,
                                                           GType              module_type,
                                                           GError           **error);

void                gowl_module_manager_activate_all     (GowlModuleManager *self);

void                gowl_module_manager_deactivate_all   (GowlModuleManager *self);

GList              *gowl_module_manager_get_modules      (GowlModuleManager *self);

/**
 * gowl_module_manager_find_module:
 * @self: a #GowlModuleManager
 * @name: the module name to search for
 *
 * Finds a loaded module by name.
 *
 * Returns: (transfer none) (nullable): the #GowlModule, or %NULL
 */
GowlModule         *gowl_module_manager_find_module      (GowlModuleManager *self,
                                                           const gchar       *name);

void                gowl_module_manager_load_from_directory(GowlModuleManager *self,
                                                             const gchar       *dir_path);

gboolean            gowl_module_manager_dispatch_key     (GowlModuleManager *self,
                                                           guint              modifiers,
                                                           guint              keysym,
                                                           gboolean           pressed);

/**
 * gowl_module_manager_dispatch_motion:
 * @self: a #GowlModuleManager
 * @lx: pointer X in layout coordinates
 * @ly: pointer Y in layout coordinates
 *
 * Offers pointer motion to every active #GowlMouseHandler, in priority
 * order, stopping at the first that claims it.
 *
 * Returns: %TRUE when a module took the motion, so the compositor must
 *   not also resolve pointer focus for it
 */
gboolean            gowl_module_manager_dispatch_motion  (GowlModuleManager *self,
                                                          gdouble            lx,
                                                          gdouble            ly);

gboolean            gowl_module_manager_dispatch_button  (GowlModuleManager *self,
                                                           guint              button,
                                                           guint              state,
                                                           guint              modifiers);

void                gowl_module_manager_dispatch_startup (GowlModuleManager *self,
                                                           gpointer           compositor);

void                gowl_module_manager_dispatch_shutdown(GowlModuleManager *self,
                                                           gpointer           compositor);

gboolean            gowl_module_manager_get_gaps         (GowlModuleManager *self,
                                                           gpointer           monitor,
                                                           gint              *inner_h,
                                                           gint              *inner_v,
                                                           gint              *outer_h,
                                                           gint              *outer_v);

void                gowl_module_manager_configure_all    (GowlModuleManager *self,
                                                           GHashTable        *module_configs);

void                gowl_module_manager_dispatch_wallpaper_output
                                                          (GowlModuleManager *self,
                                                           gpointer           compositor,
                                                           gpointer           monitor);

void                gowl_module_manager_dispatch_wallpaper_output_destroy
                                                          (GowlModuleManager *self,
                                                           gpointer           monitor);

void                gowl_module_manager_dispatch_lock     (GowlModuleManager *self,
                                                           gpointer           compositor);

void                gowl_module_manager_dispatch_unlock   (GowlModuleManager *self,
                                                           gpointer           compositor);

gboolean            gowl_module_manager_dispatch_lock_key (GowlModuleManager *self,
                                                           guint              keysym,
                                                           guint32            codepoint,
                                                           gboolean           pressed);

void                gowl_module_manager_dispatch_lock_output
                                                          (GowlModuleManager *self,
                                                           gpointer           compositor,
                                                           gpointer           monitor);

void                gowl_module_manager_dispatch_lock_output_destroy
                                                          (GowlModuleManager *self,
                                                           gpointer           monitor);

void                gowl_module_manager_notify_lock_activity
                                                          (GowlModuleManager *self);

gint                gowl_module_manager_get_bar_height    (GowlModuleManager *self,
                                                           gpointer           monitor);

void                gowl_module_manager_get_bar_insets    (GowlModuleManager *self,
                                                           gpointer           monitor,
                                                           gint              *top,
                                                           gint              *bottom);

void                gowl_module_manager_dispatch_bar_render
                                                          (GowlModuleManager *self,
                                                           gpointer           compositor,
                                                           gpointer           monitor);

/* Hit-test monitor-local (@x, @y) to a 0-based tag index across the
   active bar providers, or -1 if not over a tag.  Powers clickable
   tags. */
gint                gowl_module_manager_bar_tag_at        (GowlModuleManager *self,
                                                           gpointer           monitor,
                                                           gint               x,
                                                           gint               y);

/* Offer pointer input to the active bar providers.  Coordinates are
   monitor-local.  The first provider to claim an event stops the walk
   and the event never reaches a client -- that is how a click on a bar
   widget, or anywhere over an open bar dropdown, stays out of the
   application underneath. */
gboolean            gowl_module_manager_bar_button        (GowlModuleManager *self,
                                                           gpointer           monitor,
                                                           gint               x,
                                                           gint               y,
                                                           guint              button,
                                                           gboolean           pressed,
                                                           guint              modifiers);
gboolean            gowl_module_manager_bar_motion        (GowlModuleManager *self,
                                                           gpointer           monitor,
                                                           gint               x,
                                                           gint               y);
gboolean            gowl_module_manager_bar_axis          (GowlModuleManager *self,
                                                           gpointer           monitor,
                                                           gint               x,
                                                           gint               y,
                                                           gdouble            delta,
                                                           gint               discrete,
                                                           guint              modifiers);

/**
 * gowl_module_manager_get_decorator:
 * @self: a #GowlModuleManager
 *
 * Returns the first active #GowlClientDecorator module, or %NULL
 * if no decorator is loaded and active.
 *
 * Returns: (transfer none) (nullable): the active decorator
 */
gpointer            gowl_module_manager_get_decorator (GowlModuleManager *self);

/**
 * gowl_module_manager_get_recording_provider:
 * @self: a #GowlModuleManager
 *
 * Returns the first active #GowlRecordingProvider module, or %NULL if
 * none is loaded.
 *
 * The recording module implements every capture mode --- a monitor, a
 * client, a region, all outputs stitched --- and until this existed
 * there was no way to reach it: the interface had no callers anywhere
 * in the tree, so the compositor's own recorder could only be used by
 * something outside it.
 *
 * Returns: (transfer none) (nullable): the active recording provider
 */
gpointer            gowl_module_manager_get_recording_provider (GowlModuleManager *self);
gpointer            gowl_module_manager_get_swallow_handler    (GowlModuleManager *self);

/**
 * gowl_module_manager_get_input_remapper:
 * @self: a #GowlModuleManager
 *
 * Returns the first ACTIVE #GowlInputRemapper module, or %NULL when
 * none is loaded or enabled.  %NULL is the common case and the core's
 * fast path: every per-device remap hook returns at once on it, which
 * is what keeps a session without the module byte-for-byte unchanged.
 *
 * Returns: (transfer none) (nullable): the active input remapper
 */
gpointer            gowl_module_manager_get_input_remapper (GowlModuleManager *self);

/**
 * gowl_module_manager_has_input_observers:
 * @self: a #GowlModuleManager
 *
 * %FALSE is the common case and the core's fast path: no observer hook
 * builds an event or calls anything without one.
 *
 * Returns: %TRUE when an active module implements #GowlInputObserver
 */
gboolean            gowl_module_manager_has_input_observers (GowlModuleManager *self);

/**
 * gowl_module_manager_focus_on_hover:
 * @self: a #GowlModuleManager
 * @client: the window the pointer entered
 *
 * Asks every active #GowlFocusPolicy whether sloppy focus may focus
 * @client; any one of them may refuse.
 *
 * Returns: %TRUE if hovering @client may focus it
 */
gboolean            gowl_module_manager_focus_on_hover      (GowlModuleManager *self,
                                                             gpointer           client);
gboolean            gowl_module_manager_filter_key          (GowlModuleManager *self,
                                                             gconstpointer      key);
void                gowl_module_manager_key_forwarded       (GowlModuleManager *self,
                                                             gconstpointer      key);
void                gowl_module_manager_button_forwarded    (GowlModuleManager *self,
                                                             gconstpointer      button);

/**
 * gowl_module_manager_get_screenshot_provider:
 * @self: a #GowlModuleManager
 *
 * Returns the first active #GowlScreenshotProvider module, or %NULL if
 * none is loaded.
 *
 * Sibling of gowl_module_manager_get_recording_provider(), and added
 * for the same reason: the screenshot module knows how to capture an
 * output, a client and an interactively-selected area, and save the
 * result --- but nothing inside the tree could reach it.
 *
 * Returns: (transfer none) (nullable): the active screenshot provider
 */
gpointer            gowl_module_manager_get_screenshot_provider (GowlModuleManager *self);

/**
 * gowl_module_manager_get_layout_providers:
 * @self: a #GowlModuleManager
 *
 * Every module implementing #GowlLayoutProvider, priority-sorted.
 *
 * Unlike the decorator, layouts are not "first active wins": the user
 * picks one by name, so the caller needs the whole list rather than a
 * winner.  The array was already being built and had no reader at all
 * until the layout registry became one.
 *
 * Returns: (transfer none) (element-type GowlLayoutProvider): the array.
 */
GPtrArray          *gowl_module_manager_get_layout_providers (
                                                 GowlModuleManager *self);

/* Returns the first active scene-effect provider, borrowed, or NULL. */
gpointer gowl_module_manager_get_scene_effect(GowlModuleManager *self);

/* Returns the next active scene-effect provider after @module in priority
 * order, borrowed, or NULL.  Rarely needed now that gowl_effects_* walks
 * the whole set itself; kept for a provider that wants to ask what is
 * below it without receiving the call. */
gpointer gowl_module_manager_get_scene_effect_after(GowlModuleManager *self,
                                                    gpointer           module);

/**
 * gowl_module_manager_get_scene_effects:
 * @self: a #GowlModuleManager
 *
 * Every ACTIVE scene-effect provider, in priority order.
 *
 * This is what `gowl-effects.c' dispatches over.  Ownership of a given
 * event is decided per event --- geometry and input stop at the first
 * provider that claims them, while per-frame and teardown calls reach all
 * of them --- rather than by one module winning the whole interface.  Six
 * effect modules can then be loaded at once without any of them having to
 * know the others exist.
 *
 * The array is rebuilt on each call and is only valid until the module
 * set changes.
 *
 * Returns: (transfer container) (element-type GowlSceneEffect): the
 *   providers; free with g_ptr_array_unref().
 */
GPtrArray *gowl_module_manager_get_scene_effects(GowlModuleManager *self);

gchar              *gowl_module_manager_dispatch_command  (GowlModuleManager *self,
                                                           const gchar       *command,
                                                           const gchar       *args);

gboolean            gowl_module_manager_dispatch_axis     (GowlModuleManager *self,
                                                           guint              axis,
                                                           gdouble            delta,
                                                           gint               discrete,
                                                           guint              modifiers);

/* Every active gesture handler, in priority order; free the container. */
GPtrArray *gowl_module_manager_gesture_handlers(GowlModuleManager *self);

G_END_DECLS

#endif /* GOWL_MODULE_MANAGER_H */
