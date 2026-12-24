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

#include "gowl-module-manager.h"
#include <gio/gio.h>

#include "core/gowl-compositor.h"
#include "interfaces/gowl-layout-provider.h"
#include "interfaces/gowl-keybind-handler.h"
#include "interfaces/gowl-mouse-handler.h"
#include "interfaces/gowl-focus-policy.h"
#include "interfaces/gowl-gesture-handler.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-shutdown-handler.h"
#include "interfaces/gowl-ipc-handler.h"
#include "interfaces/gowl-gap-provider.h"
#include "interfaces/gowl-wallpaper-provider.h"
#include "interfaces/gowl-lock-handler.h"
#include "interfaces/gowl-bar-provider.h"
#include "interfaces/gowl-client-decorator.h"
#include "interfaces/gowl-screenshot-provider.h"
#include "interfaces/gowl-recording-provider.h"
#include "interfaces/gowl-swallow-handler.h"
#include "interfaces/gowl-input-remapper.h"
#include "interfaces/gowl-input-observer.h"
#include "interfaces/gowl-scene-effect.h"

/**
 * GowlModuleManager:
 *
 * Central registry that owns every loaded #GowlModule.  It keeps
 * separate dispatch arrays for each hookable interface so that event
 * dispatch is a simple priority-ordered iteration rather than a
 * type-check on every module.
 */
struct _GowlModuleManager {
	GObject parent_instance;

	GPtrArray *modules;            /* element-type GowlModule* */
	GPtrArray *gmodules;           /* element-type GModule*     */

	/* Interface dispatch arrays -- one per hookable interface */
	GPtrArray *layout_providers;   /* element-type GowlLayoutProvider* */
	GPtrArray *keybind_handlers;   /* element-type GowlKeybindHandler* */
	GPtrArray *mouse_handlers;     /* element-type GowlMouseHandler*   */
	GPtrArray *gesture_handlers;   /* element-type GowlGestureHandler* */
	GPtrArray *startup_handlers;   /* element-type GowlStartupHandler* */
	GPtrArray *shutdown_handlers;  /* element-type GowlShutdownHandler* */
	GPtrArray *ipc_handlers;       /* element-type GowlIpcHandler*     */
	GPtrArray *gap_providers;      /* element-type GowlGapProvider*    */
	GPtrArray *wallpaper_providers; /* element-type GowlWallpaperProvider* */
	GPtrArray *lock_handlers;      /* element-type GowlLockHandler*       */
	GPtrArray *bar_providers;      /* element-type GowlBarProvider*       */
	GPtrArray *decorator_providers;   /* element-type GowlClientDecorator*    */
	GPtrArray *screenshot_providers; /* element-type GowlScreenshotProvider* */
	GPtrArray *scene_effects;
	GPtrArray *recording_providers;  /* element-type GowlRecordingProvider*  */
	GPtrArray *input_remappers;      /* element-type GowlInputRemapper*      */
	GPtrArray *input_observers;      /* element-type GowlInputObserver*      */
	GPtrArray *focus_policies;       /* element-type GowlFocusPolicy*        */
};

G_DEFINE_FINAL_TYPE(GowlModuleManager, gowl_module_manager, G_TYPE_OBJECT)

/* --- Signal identifiers --- */
enum {
	SIGNAL_MODULE_LOADED,
	SIGNAL_MODULE_ACTIVATED,
	SIGNAL_MODULE_DEACTIVATED,
	SIGNAL_MODULE_ERROR,
	N_SIGNALS
};

static guint signals[N_SIGNALS] = { 0, };

/* --- Entry point symbol that every .so module must export --- */

/**
 * GowlModuleRegisterFunc:
 *
 * Signature for the "gowl_module_register" symbol that every shared
 * object module must export.  It returns the GType of the module's
 * #GowlModule subclass.
 */
typedef GType (*GowlModuleRegisterFunc)(void);

/* --- Priority comparison helper --- */

/* Registration order, stamped on each module as it is classified and
   used to break priority ties deterministically. */
#define GOWL_MODULE_SEQ_KEY "gowl-dispatch-seq"


/**
 * compare_modules_by_priority:
 *
 * qsort-style comparator for GPtrArray: sorts modules in ascending
 * priority order (lower numerical value = higher dispatch priority).
 */
static gint
compare_modules_by_priority(
	gconstpointer a,
	gconstpointer b
){
	GowlModule *mod_a;
	GowlModule *mod_b;
	gint        d;

	mod_a = *(GowlModule **)a;
	mod_b = *(GowlModule **)b;

	d = gowl_module_get_priority(mod_a) - gowl_module_get_priority(mod_b);
	if (d != 0)
		return d;

	/*
	 * Ties break by registration order, because g_ptr_array_sort is
	 * NOT stable and every shipped effect module carries the same
	 * default priority.  Which one landed at index 0 was therefore
	 * unspecified and moved when the set of loaded modules changed --
	 * and the animation module switched itself off whenever it was
	 * not the one there.  Load order is what everybody assumes this
	 * is; now it actually is.
	 */
	return GPOINTER_TO_INT(g_object_get_data(G_OBJECT(mod_a),
	                                         GOWL_MODULE_SEQ_KEY))
	     - GPOINTER_TO_INT(g_object_get_data(G_OBJECT(mod_b),
	                                         GOWL_MODULE_SEQ_KEY));
}

/* Registration order, stamped on each module as it is classified and
   used to break priority ties deterministically. */
#define GOWL_MODULE_SEQ_KEY "gowl-dispatch-seq"

/* --- Internal: sort a dispatch array by module priority --- */

static void
sort_dispatch_array(GPtrArray *array)
{
	if (array == NULL || array->len < 2)
		return;

	g_ptr_array_sort(array, compare_modules_by_priority);
}

/* --- GObject lifecycle --- */

static void
gowl_module_manager_dispose(GObject *object)
{
	GowlModuleManager *self;
	guint i;

	self = GOWL_MODULE_MANAGER(object);

	/* Deactivate all modules before tearing down */
	if (self->modules != NULL) {
		for (i = 0; i < self->modules->len; i++) {
			GowlModule *mod;

			mod = (GowlModule *)g_ptr_array_index(self->modules, i);
			if (gowl_module_get_is_active(mod))
				gowl_module_deactivate(mod);
		}
	}

	G_OBJECT_CLASS(gowl_module_manager_parent_class)->dispose(object);
}

static void
gowl_module_manager_finalize(GObject *object)
{
	GowlModuleManager *self;
	guint i;

	self = GOWL_MODULE_MANAGER(object);

	/* Free dispatch arrays (elements are borrowed refs from modules) */
	g_clear_pointer(&self->layout_providers, g_ptr_array_unref);
	g_clear_pointer(&self->keybind_handlers, g_ptr_array_unref);
	g_clear_pointer(&self->mouse_handlers, g_ptr_array_unref);
	g_clear_pointer(&self->gesture_handlers, g_ptr_array_unref);
	g_clear_pointer(&self->startup_handlers, g_ptr_array_unref);
	g_clear_pointer(&self->shutdown_handlers, g_ptr_array_unref);
	g_clear_pointer(&self->ipc_handlers, g_ptr_array_unref);
	g_clear_pointer(&self->gap_providers, g_ptr_array_unref);
	g_clear_pointer(&self->wallpaper_providers, g_ptr_array_unref);
	g_clear_pointer(&self->lock_handlers, g_ptr_array_unref);
	g_clear_pointer(&self->bar_providers, g_ptr_array_unref);
	g_clear_pointer(&self->decorator_providers, g_ptr_array_unref);
	g_clear_pointer(&self->screenshot_providers, g_ptr_array_unref);
	g_clear_pointer(&self->recording_providers, g_ptr_array_unref);
	g_clear_pointer(&self->input_remappers, g_ptr_array_unref);
	g_clear_pointer(&self->input_observers, g_ptr_array_unref);
	g_clear_pointer(&self->focus_policies, g_ptr_array_unref);
	g_clear_pointer(&self->scene_effects, g_ptr_array_unref);

	/* Unref all module instances */
	g_clear_pointer(&self->modules, g_ptr_array_unref);

	/* Close all loaded shared objects */
	if (self->gmodules != NULL) {
		for (i = 0; i < self->gmodules->len; i++) {
			GModule *gmod;

			gmod = (GModule *)g_ptr_array_index(self->gmodules, i);
			if (gmod != NULL)
				g_module_close(gmod);
		}
		g_clear_pointer(&self->gmodules, g_ptr_array_unref);
	}

	G_OBJECT_CLASS(gowl_module_manager_parent_class)->finalize(object);
}

static void
gowl_module_manager_class_init(GowlModuleManagerClass *klass)
{
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = gowl_module_manager_dispose;
	object_class->finalize = gowl_module_manager_finalize;

	/**
	 * GowlModuleManager::module-loaded:
	 * @self: the #GowlModuleManager
	 * @module: the #GowlModule that was loaded
	 *
	 * Emitted after a module has been successfully loaded and registered.
	 */
	signals[SIGNAL_MODULE_LOADED] =
		g_signal_new("module-loaded",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, GOWL_TYPE_MODULE);

	/**
	 * GowlModuleManager::module-activated:
	 * @self: the #GowlModuleManager
	 * @module: the #GowlModule that was activated
	 *
	 * Emitted after a module has been successfully activated.
	 */
	signals[SIGNAL_MODULE_ACTIVATED] =
		g_signal_new("module-activated",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, GOWL_TYPE_MODULE);

	/**
	 * GowlModuleManager::module-deactivated:
	 * @self: the #GowlModuleManager
	 * @module: the #GowlModule that was deactivated
	 *
	 * Emitted after a module has been deactivated.
	 */
	signals[SIGNAL_MODULE_DEACTIVATED] =
		g_signal_new("module-deactivated",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, GOWL_TYPE_MODULE);

	/**
	 * GowlModuleManager::module-error:
	 * @self: the #GowlModuleManager
	 * @error_message: a human-readable description of the error
	 *
	 * Emitted when a module operation fails (load, activate, etc.).
	 */
	signals[SIGNAL_MODULE_ERROR] =
		g_signal_new("module-error",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
gowl_module_manager_init(GowlModuleManager *self)
{
	self->modules = g_ptr_array_new_with_free_func(g_object_unref);
	self->gmodules = g_ptr_array_new();

	self->layout_providers  = g_ptr_array_new();
	self->keybind_handlers  = g_ptr_array_new();
	self->mouse_handlers    = g_ptr_array_new();
	self->gesture_handlers  = g_ptr_array_new();
	self->startup_handlers  = g_ptr_array_new();
	self->shutdown_handlers = g_ptr_array_new();
	self->ipc_handlers      = g_ptr_array_new();
	self->gap_providers     = g_ptr_array_new();
	self->wallpaper_providers = g_ptr_array_new();
	self->lock_handlers         = g_ptr_array_new();
	self->bar_providers         = g_ptr_array_new();
	self->decorator_providers   = g_ptr_array_new();
	self->screenshot_providers  = g_ptr_array_new();
	self->recording_providers   = g_ptr_array_new();
	self->input_remappers       = g_ptr_array_new();
	self->input_observers       = g_ptr_array_new();
	self->focus_policies        = g_ptr_array_new();
	self->scene_effects = g_ptr_array_new();
}

/* --- Internal: classify a module into dispatch arrays --- */

/**
 * classify_module:
 * @self: the module manager
 * @mod: the module to classify
 *
 * Checks which hookable interfaces @mod implements and adds it to the
 * corresponding dispatch arrays.  After insertion the arrays are
 * re-sorted by priority.
 */
static void
classify_module(
	GowlModuleManager *self,
	GowlModule        *mod
){
	/* Stamp the registration order once, before any array sorts on it.
	   Counted from 1 so an unstamped module cannot tie with a real
	   one. */
	static gint seq = 0;

	if (g_object_get_data(G_OBJECT(mod), GOWL_MODULE_SEQ_KEY) == NULL)
		g_object_set_data(G_OBJECT(mod), GOWL_MODULE_SEQ_KEY,
		                  GINT_TO_POINTER(++seq));

	if (GOWL_IS_SCENE_EFFECT(mod)) {
		g_ptr_array_add(self->scene_effects, mod);
		sort_dispatch_array(self->scene_effects);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_LAYOUT_PROVIDER)) {
		g_ptr_array_add(self->layout_providers, (gpointer)mod);
		sort_dispatch_array(self->layout_providers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_KEYBIND_HANDLER)) {
		g_ptr_array_add(self->keybind_handlers, (gpointer)mod);
		sort_dispatch_array(self->keybind_handlers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_GESTURE_HANDLER)) {
		g_ptr_array_add(self->gesture_handlers, (gpointer)mod);
		sort_dispatch_array(self->gesture_handlers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_MOUSE_HANDLER)) {
		g_ptr_array_add(self->mouse_handlers, (gpointer)mod);
		sort_dispatch_array(self->mouse_handlers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_STARTUP_HANDLER)) {
		g_ptr_array_add(self->startup_handlers, (gpointer)mod);
		sort_dispatch_array(self->startup_handlers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_SHUTDOWN_HANDLER)) {
		g_ptr_array_add(self->shutdown_handlers, (gpointer)mod);
		sort_dispatch_array(self->shutdown_handlers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_IPC_HANDLER)) {
		g_ptr_array_add(self->ipc_handlers, (gpointer)mod);
		sort_dispatch_array(self->ipc_handlers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_GAP_PROVIDER)) {
		g_ptr_array_add(self->gap_providers, (gpointer)mod);
		sort_dispatch_array(self->gap_providers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_WALLPAPER_PROVIDER)) {
		g_ptr_array_add(self->wallpaper_providers, (gpointer)mod);
		sort_dispatch_array(self->wallpaper_providers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_LOCK_HANDLER)) {
		g_ptr_array_add(self->lock_handlers, (gpointer)mod);
		sort_dispatch_array(self->lock_handlers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_BAR_PROVIDER)) {
		g_ptr_array_add(self->bar_providers, (gpointer)mod);
		sort_dispatch_array(self->bar_providers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_CLIENT_DECORATOR)) {
		g_ptr_array_add(self->decorator_providers, (gpointer)mod);
		sort_dispatch_array(self->decorator_providers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_SCREENSHOT_PROVIDER)) {
		g_ptr_array_add(self->screenshot_providers, (gpointer)mod);
		sort_dispatch_array(self->screenshot_providers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_RECORDING_PROVIDER)) {
		g_ptr_array_add(self->recording_providers, (gpointer)mod);
		sort_dispatch_array(self->recording_providers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_INPUT_REMAPPER)) {
		g_ptr_array_add(self->input_remappers, (gpointer)mod);
		sort_dispatch_array(self->input_remappers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_INPUT_OBSERVER)) {
		g_ptr_array_add(self->input_observers, (gpointer)mod);
		sort_dispatch_array(self->input_observers);
	}

	if (G_TYPE_CHECK_INSTANCE_TYPE(mod, GOWL_TYPE_FOCUS_POLICY)) {
		g_ptr_array_add(self->focus_policies, (gpointer)mod);
		sort_dispatch_array(self->focus_policies);
	}
}

/* --- Public API --- */

/**
 * gowl_module_manager_new:
 *
 * Creates a new, empty module manager.
 *
 * Returns: (transfer full): a new #GowlModuleManager
 */
GowlModuleManager *
gowl_module_manager_new(void)
{
	return (GowlModuleManager *)g_object_new(GOWL_TYPE_MODULE_MANAGER, NULL);
}

/**
 * gowl_module_manager_load_module:
 * @self: a #GowlModuleManager
 * @path: filesystem path to a shared object (.so) module
 * @error: (nullable): return location for a #GError
 *
 * Opens the shared object at @path, looks up the exported
 * "gowl_module_register" symbol, calls it to obtain the module's
 * #GType, then creates an instance and registers it.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
gowl_module_manager_load_module(
	GowlModuleManager *self,
	const gchar       *path,
	GError           **error
){
	GModule *gmod;
	GowlModuleRegisterFunc register_func;
	GType module_type;
	gboolean result;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	/* Open the shared object with lazy binding */
	gmod = g_module_open(path, G_MODULE_BIND_LAZY);
	if (gmod == NULL) {
		g_set_error(error,
		            G_IO_ERROR, G_IO_ERROR_FAILED,
		            "Failed to load module '%s': %s",
		            path, g_module_error());
		g_signal_emit(self, signals[SIGNAL_MODULE_ERROR], 0,
		              g_module_error());
		return FALSE;
	}

	/* Look up the mandatory registration symbol */
	if (!g_module_symbol(gmod, "gowl_module_register",
	                     (gpointer *)&register_func)) {
		g_set_error(error,
		            G_IO_ERROR, G_IO_ERROR_FAILED,
		            "Module '%s' missing 'gowl_module_register' symbol: %s",
		            path, g_module_error());
		g_signal_emit(self, signals[SIGNAL_MODULE_ERROR], 0,
		              "Missing gowl_module_register symbol");
		g_module_close(gmod);
		return FALSE;
	}

	/* Modules register static GTypes whose vtables live for the process.
	 * Keep their code mapped even when a compositor manager is restarted. */
	g_module_make_resident(gmod);

	/* Call the registration function to get the GType */
	module_type = register_func();
	if (!g_type_is_a(module_type, GOWL_TYPE_MODULE)) {
		g_set_error(error,
		            G_IO_ERROR, G_IO_ERROR_FAILED,
		            "Module '%s': registered type is not a GowlModule subclass",
		            path);
		g_signal_emit(self, signals[SIGNAL_MODULE_ERROR], 0,
		              "Registered type is not a GowlModule subclass");
		g_module_close(gmod);
		return FALSE;
	}

	/* Keep the GModule handle alive for the lifetime of the manager */
	g_ptr_array_add(self->gmodules, (gpointer)gmod);

	/* Register the module type (creates instance, classifies, emits) */
	result = gowl_module_manager_register(self, module_type, error);

	return result;
}

/**
 * gowl_module_manager_register:
 * @self: a #GowlModuleManager
 * @module_type: the #GType of a #GowlModule subclass to instantiate
 * @error: (nullable): return location for a #GError
 *
 * Creates a new instance of @module_type, adds it to the internal
 * modules array, classifies it into the appropriate dispatch arrays
 * based on which interfaces it implements, and emits "module-loaded".
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
gowl_module_manager_register(
	GowlModuleManager *self,
	GType              module_type,
	GError           **error
){
	GowlModule *mod;
	const gchar *name;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	/* Validate the type is a concrete subclass of GowlModule */
	if (!g_type_is_a(module_type, GOWL_TYPE_MODULE)) {
		g_set_error(error,
		            G_IO_ERROR, G_IO_ERROR_FAILED,
		            "Type '%s' is not a GowlModule subclass",
		            g_type_name(module_type));
		return FALSE;
	}

	if (G_TYPE_IS_ABSTRACT(module_type)) {
		g_set_error(error,
		            G_IO_ERROR, G_IO_ERROR_FAILED,
		            "Cannot instantiate abstract type '%s'",
		            g_type_name(module_type));
		return FALSE;
	}

	/* Instantiate the module */
	mod = (GowlModule *)g_object_new(module_type, NULL);
	if (mod == NULL) {
		g_set_error(error,
		            G_IO_ERROR, G_IO_ERROR_FAILED,
		            "Failed to instantiate module type '%s'",
		            g_type_name(module_type));
		return FALSE;
	}

	/* Add to the master list (takes ownership of the ref) */
	g_ptr_array_add(self->modules, (gpointer)mod);

	/* Classify into interface-specific dispatch arrays */
	classify_module(self, mod);

	name = gowl_module_get_name(mod);
	g_debug("Module registered: %s", name != NULL ? name : "(unnamed)");

	g_signal_emit(self, signals[SIGNAL_MODULE_LOADED], 0, mod);

	return TRUE;
}

/**
 * gowl_module_manager_activate_all:
 * @self: a #GowlModuleManager
 *
 * Iterates over all registered modules and activates each one that is
 * not already active.  Emits "module-activated" for each successful
 * activation and "module-error" for each failure.
 */
void
gowl_module_manager_activate_all(GowlModuleManager *self)
{
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->modules->len; i++) {
		GowlModule *mod;
		const gchar *name;

		mod = (GowlModule *)g_ptr_array_index(self->modules, i);
		name = gowl_module_get_name(mod);

		if (gowl_module_get_is_active(mod))
			continue;

		if (gowl_module_activate(mod)) {
			g_debug("Module activated: %s",
			        name != NULL ? name : "(unnamed)");
			g_signal_emit(self, signals[SIGNAL_MODULE_ACTIVATED],
			              0, mod);
		} else {
			g_autofree gchar *msg = NULL;

			msg = g_strdup_printf("Failed to activate module: %s",
			                      name != NULL ? name : "(unnamed)");
			g_warning("%s", msg);
			g_signal_emit(self, signals[SIGNAL_MODULE_ERROR], 0, msg);
		}
	}
}

/**
 * gowl_module_manager_deactivate_all:
 * @self: a #GowlModuleManager
 *
 * Deactivates all currently active modules in reverse registration
 * order and emits "module-deactivated" for each.
 */
void
gowl_module_manager_deactivate_all(GowlModuleManager *self)
{
	gint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	/* Deactivate in reverse order for clean shutdown */
	for (i = (gint)self->modules->len - 1; i >= 0; i--) {
		GowlModule *mod;

		mod = (GowlModule *)g_ptr_array_index(self->modules, (guint)i);

		if (!gowl_module_get_is_active(mod))
			continue;

		gowl_module_deactivate(mod);
		g_signal_emit(self, signals[SIGNAL_MODULE_DEACTIVATED], 0, mod);
	}
}

/**
 * gowl_module_manager_get_modules:
 * @self: a #GowlModuleManager
 *
 * Returns a list of #GowlModuleInfo structures describing all
 * registered modules.  The caller owns the list and its elements and
 * must free them with g_list_free_full(list, (GDestroyNotify)gowl_module_info_free).
 *
 * Returns: (transfer full) (element-type GowlModuleInfo): list of module info
 */
GList *
gowl_module_manager_get_modules(GowlModuleManager *self)
{
	GList *list;
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);

	list = NULL;

	for (i = 0; i < self->modules->len; i++) {
		GowlModule *mod;
		GowlModuleInfo *info;

		mod = (GowlModule *)g_ptr_array_index(self->modules, i);
		info = gowl_module_info_new(gowl_module_get_name(mod),
		                            gowl_module_get_description(mod),
		                            gowl_module_get_version(mod));
		list = g_list_prepend(list, (gpointer)info);
	}

	return g_list_reverse(list);
}

/**
 * gowl_module_manager_find_module:
 * @self: a #GowlModuleManager
 * @name: the module name to search for
 *
 * Finds a loaded module by name.
 *
 * Returns: (transfer none) (nullable): the #GowlModule, or %NULL
 */
GowlModule *
gowl_module_manager_find_module(GowlModuleManager *self,
                                const gchar       *name)
{
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);
	g_return_val_if_fail(name != NULL, NULL);

	for (i = 0; i < self->modules->len; i++) {
		GowlModule *mod;
		const gchar *mod_name;

		mod = (GowlModule *)g_ptr_array_index(self->modules, i);
		mod_name = gowl_module_get_name(mod);
		if (mod_name != NULL && strcmp(mod_name, name) == 0)
			return mod;
	}

	return NULL;
}

/**
 * gowl_module_manager_load_from_directory:
 * @self: a #GowlModuleManager
 * @dir_path: path to a directory containing .so module files
 *
 * Scans @dir_path for files ending in ".so" and attempts to load each
 * one via gowl_module_manager_load_module().  Errors for individual
 * modules are logged but do not prevent loading of the remaining
 * modules.
 */
void
gowl_module_manager_load_from_directory(
	GowlModuleManager *self,
	const gchar       *dir_path
){
	GDir *dir;
	GError *error;
	const gchar *filename;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));
	g_return_if_fail(dir_path != NULL);

	error = NULL;
	dir = g_dir_open(dir_path, 0, &error);
	if (dir == NULL) {
		g_warning("Cannot open module directory '%s': %s",
		          dir_path, error->message);
		g_error_free(error);
		return;
	}

	while ((filename = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *full_path = NULL;

		if (!g_str_has_suffix(filename, ".so"))
			continue;

		full_path = g_build_filename(dir_path, filename, NULL);

		error = NULL;
		if (!gowl_module_manager_load_module(self, full_path, &error)) {
			g_warning("Failed to load module '%s': %s",
			          full_path, error->message);
			g_error_free(error);
		}
	}

	g_dir_close(dir);
}

/**
 * gowl_module_manager_dispatch_key:
 * @self: a #GowlModuleManager
 * @modifiers: bitmask of active modifier keys
 * @keysym: the keysym for the key event
 * @pressed: %TRUE for key press, %FALSE for release
 *
 * Dispatches a keyboard event to all registered keybind handlers in
 * priority order.  If any handler returns %TRUE the event is considered
 * consumed and no further handlers are called.
 *
 * Returns: %TRUE if a handler consumed the event
 */
gboolean
gowl_module_manager_dispatch_key(
	GowlModuleManager *self,
	guint              modifiers,
	guint              keysym,
	gboolean           pressed
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	for (i = 0; i < self->keybind_handlers->len; i++) {
		GowlKeybindHandler *handler;

		handler = (GowlKeybindHandler *)g_ptr_array_index(
			self->keybind_handlers, i);

		/* Only dispatch to active modules */
		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		if (gowl_keybind_handler_handle_key(handler, modifiers,
		                                    keysym, pressed))
			return TRUE;
	}

	return FALSE;
}

/**
 * gowl_module_manager_dispatch_button:
 * @self: a #GowlModuleManager
 * @button: the mouse button
 * @state: the button state
 * @modifiers: bitmask of active modifier keys
 *
 * Dispatches a mouse button event to all registered mouse handlers in
 * priority order.  Stops at the first handler that returns %TRUE.
 *
 * Returns: %TRUE if a handler consumed the event
 */
/**
 * gowl_module_manager_gesture_handlers:
 * @self: a #GowlModuleManager
 *
 * Every ACTIVE gesture handler, in priority order.
 *
 * The compositor walks this itself rather than calling a dispatch helper,
 * because a gesture is a three-part conversation: whichever handler
 * claims the `begin' must be the one that receives the updates and the
 * end, and only the caller can remember which that was.
 *
 * Returns: (transfer container) (element-type GowlGestureHandler): the
 *   handlers; free with g_ptr_array_unref().
 */
GPtrArray *
gowl_module_manager_gesture_handlers(GowlModuleManager *self)
{
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);

	out = g_ptr_array_new();
	for (i = 0; i < self->gesture_handlers->len; i++) {
		GowlModule *mod = g_ptr_array_index(self->gesture_handlers, i);

		if (gowl_module_get_is_active(mod))
			g_ptr_array_add(out, mod);
	}
	return out;
}

/**
 * gowl_module_manager_dispatch_axis:
 * @self: a #GowlModuleManager
 * @axis: 0 for vertical, 1 for horizontal
 * @delta: scroll distance in surface units
 * @discrete: scroll distance in v120 (120 per wheel click), 0 for a
 *   smooth device
 * @modifiers: the modifier mask held at the time
 *
 * Offers a scroll to the mouse handlers before the focused client.
 *
 * Returns: %TRUE when a handler claimed it, in which case the client
 *   must not be told about it.
 */
/**
 * gowl_module_manager_dispatch_command:
 * @self: a #GowlModuleManager
 * @command: the command word
 * @args: (nullable): the rest of the line
 *
 * Offers a command to the #GowlIpcHandler modules, first answer wins.
 *
 * This is how a module gets an entry point that a keybind, the IPC
 * socket and an embedder can all reach without any of them linking
 * against it.  A module .so cannot export a function the compositor
 * calls directly -- so it exports a NAME instead, and everything that
 * wants to open the overview or the switcher says "expo" or "switcher"
 * rather than holding a pointer.
 *
 * Returns: (transfer full) (nullable): the handler's reply, or %NULL when
 *   nothing claimed the command.
 */
gchar *
gowl_module_manager_dispatch_command(
	GowlModuleManager *self,
	const gchar       *command,
	const gchar       *args
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);
	g_return_val_if_fail(command != NULL, NULL);

	for (i = 0; i < self->ipc_handlers->len; i++) {
		GowlIpcHandler *handler;
		gchar *reply;

		handler = (GowlIpcHandler *)g_ptr_array_index(self->ipc_handlers, i);
		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		reply = gowl_ipc_handler_handle_command(handler, command, args);
		if (reply != NULL)
			return reply;
	}
	return NULL;
}

gboolean
gowl_module_manager_dispatch_axis(
	GowlModuleManager *self,
	guint              axis,
	gdouble            delta,
	gint               discrete,
	guint              modifiers
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	for (i = 0; i < self->mouse_handlers->len; i++) {
		GowlMouseHandler *handler;

		handler = (GowlMouseHandler *)g_ptr_array_index(
			self->mouse_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		if (gowl_mouse_handler_handle_axis(handler, axis, delta,
		                                    discrete, modifiers))
			return TRUE;
	}

	return FALSE;
}

gboolean
gowl_module_manager_dispatch_motion(
	GowlModuleManager *self,
	gdouble            lx,
	gdouble            ly
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	for (i = 0; i < self->mouse_handlers->len; i++) {
		GowlMouseHandler *handler;

		handler = (GowlMouseHandler *)g_ptr_array_index(
			self->mouse_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		if (gowl_mouse_handler_handle_motion(handler, lx, ly))
			return TRUE;
	}

	return FALSE;
}

gboolean
gowl_module_manager_dispatch_button(
	GowlModuleManager *self,
	guint              button,
	guint              state,
	guint              modifiers
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	for (i = 0; i < self->mouse_handlers->len; i++) {
		GowlMouseHandler *handler;

		handler = (GowlMouseHandler *)g_ptr_array_index(
			self->mouse_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		if (gowl_mouse_handler_handle_button(handler, button,
		                                     state, modifiers))
			return TRUE;
	}

	return FALSE;
}

/**
 * gowl_module_manager_dispatch_startup:
 * @self: a #GowlModuleManager
 * @compositor: (nullable): the compositor instance passed to each handler
 *
 * Broadcasts the startup event to all registered startup handlers.
 * Every handler is called regardless of return value (broadcast
 * semantics, not consumable).
 */
void
gowl_module_manager_dispatch_startup(
	GowlModuleManager *self,
	gpointer           compositor
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->startup_handlers->len; i++) {
		GowlStartupHandler *handler;

		handler = (GowlStartupHandler *)g_ptr_array_index(
			self->startup_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		gowl_startup_handler_on_startup(handler, compositor);
	}
}

/**
 * gowl_module_manager_dispatch_shutdown:
 * @self: a #GowlModuleManager
 * @compositor: (nullable): the compositor instance passed to each handler
 *
 * Broadcasts the shutdown event to all registered shutdown handlers.
 * Every handler is called regardless of return value (broadcast
 * semantics).
 */
void
gowl_module_manager_dispatch_shutdown(
	GowlModuleManager *self,
	gpointer           compositor
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->shutdown_handlers->len; i++) {
		GowlShutdownHandler *handler;

		handler = (GowlShutdownHandler *)g_ptr_array_index(
			self->shutdown_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		gowl_shutdown_handler_on_shutdown(handler, compositor);
	}
}

/**
 * gowl_module_manager_get_gaps:
 * @self: a #GowlModuleManager
 * @monitor: the monitor being laid out
 * @inner_h: (out): horizontal gap between clients
 * @inner_v: (out): vertical gap between clients
 * @outer_h: (out): horizontal gap at screen edges
 * @outer_v: (out): vertical gap at screen edges
 *
 * Queries the first active gap provider for gap values.
 * If no gap provider is registered, all outputs are set to 0.
 *
 * Returns: %TRUE if a gap provider was found
 */
gboolean
gowl_module_manager_get_gaps(
	GowlModuleManager *self,
	gpointer           monitor,
	gint              *inner_h,
	gint              *inner_v,
	gint              *outer_h,
	gint              *outer_v
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	/* Default to zero gaps */
	if (inner_h != NULL) *inner_h = 0;
	if (inner_v != NULL) *inner_v = 0;
	if (outer_h != NULL) *outer_h = 0;
	if (outer_v != NULL) *outer_v = 0;

	/* Query the first active gap provider */
	for (i = 0; i < self->gap_providers->len; i++) {
		GowlGapProvider *provider;

		provider = (GowlGapProvider *)g_ptr_array_index(
			self->gap_providers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(provider)))
			continue;

		gowl_gap_provider_get_gaps(provider, monitor,
		                           inner_h, inner_v,
		                           outer_h, outer_v);
		return TRUE;
	}

	return FALSE;
}

/**
 * gowl_module_manager_configure_all:
 * @self: a #GowlModuleManager
 * @module_configs: a #GHashTable mapping module names (gchar*) to
 *   per-module #GHashTable<gchar*,gchar*> settings.  Typically
 *   obtained from gowl_config_get_all_module_configs().
 *
 * Iterates all registered modules and calls gowl_module_configure()
 * on each one that has a matching entry in @module_configs.
 */
void
gowl_module_manager_configure_all(
	GowlModuleManager *self,
	GHashTable        *module_configs
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	if (module_configs == NULL)
		return;

	for (i = 0; i < self->modules->len; i++) {
		GowlModule *mod;
		const gchar *mod_name;
		GHashTable *mod_cfg;

		mod = (GowlModule *)g_ptr_array_index(self->modules, i);
		mod_name = gowl_module_get_name(mod);
		if (mod_name == NULL)
			continue;

		mod_cfg = (GHashTable *)g_hash_table_lookup(
			module_configs, mod_name);
		if (mod_cfg != NULL) {
			g_message("Configuring module '%s' with %u settings",
			          mod_name, g_hash_table_size(mod_cfg));
			gowl_module_configure(mod, (gpointer)mod_cfg);
		}
	}
}

/**
 * gowl_module_manager_dispatch_wallpaper_output:
 * @self: a #GowlModuleManager
 * @compositor: (nullable): the compositor instance
 * @monitor: (nullable): the monitor being configured
 *
 * Broadcasts an output event to all registered wallpaper providers.
 * Called when a monitor is added or its geometry changes so that
 * providers can create or update their wallpaper scene nodes.
 */
void
gowl_module_manager_dispatch_wallpaper_output(
	GowlModuleManager *self,
	gpointer           compositor,
	gpointer           monitor
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->wallpaper_providers->len; i++) {
		GowlWallpaperProvider *provider;

		provider = (GowlWallpaperProvider *)g_ptr_array_index(
			self->wallpaper_providers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(provider)))
			continue;

		gowl_wallpaper_provider_on_output(provider, compositor, monitor);
	}
}

/**
 * gowl_module_manager_dispatch_wallpaper_output_destroy:
 * @self: a #GowlModuleManager
 * @monitor: (nullable): the monitor being destroyed
 *
 * Broadcasts an output-destroy event to all registered wallpaper
 * providers.  Called before the monitor's scene output is torn down
 * so that providers can clean up their scene nodes.
 */
void
gowl_module_manager_dispatch_wallpaper_output_destroy(
	GowlModuleManager *self,
	gpointer           monitor
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->wallpaper_providers->len; i++) {
		GowlWallpaperProvider *provider;

		provider = (GowlWallpaperProvider *)g_ptr_array_index(
			self->wallpaper_providers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(provider)))
			continue;

		gowl_wallpaper_provider_on_output_destroy(provider, monitor);
	}
}

/**
 * gowl_module_manager_dispatch_lock:
 * @self: a #GowlModuleManager
 * @compositor: (nullable): the compositor instance
 *
 * Asks the registered lock handlers, in order, to lock the session,
 * and stops at the first that did: one lock holds the session at a
 * time, and a second handler's prompt would cover the first one's.
 * Nothing is asked when the session is already locked.  Prefer
 * gowl_compositor_lock_session(), which runs `lock-command' first.
 */
void
gowl_module_manager_dispatch_lock(
	GowlModuleManager *self,
	gpointer           compositor
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->lock_handlers->len; i++) {
		GowlLockHandler *handler;

		handler = (GowlLockHandler *)g_ptr_array_index(
			self->lock_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;
		if (compositor != NULL
		    && gowl_compositor_is_locked((GowlCompositor *)compositor))
			return;

		gowl_lock_handler_on_lock(handler, compositor);
	}
}

/**
 * gowl_module_manager_dispatch_unlock:
 * @self: a #GowlModuleManager
 * @compositor: (nullable): the compositor instance
 *
 * Broadcasts an unlock event to all registered lock handlers.
 * Called after successful authentication.
 */
void
gowl_module_manager_dispatch_unlock(
	GowlModuleManager *self,
	gpointer           compositor
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->lock_handlers->len; i++) {
		GowlLockHandler *handler;

		handler = (GowlLockHandler *)g_ptr_array_index(
			self->lock_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		gowl_lock_handler_on_unlock(handler, compositor);
	}
}

/**
 * gowl_module_manager_dispatch_lock_key:
 * @self: a #GowlModuleManager
 * @keysym: the XKB keysym value
 * @codepoint: the Unicode codepoint (0 if not printable)
 * @pressed: %TRUE if key was pressed
 *
 * Dispatches a key event to registered lock handlers during locked
 * state.  Uses consumable semantics: stops at the first handler
 * that returns %TRUE.
 *
 * Returns: %TRUE if a handler consumed the event
 */
gboolean
gowl_module_manager_dispatch_lock_key(
	GowlModuleManager *self,
	guint              keysym,
	guint32            codepoint,
	gboolean           pressed
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	for (i = 0; i < self->lock_handlers->len; i++) {
		GowlLockHandler *handler;

		handler = (GowlLockHandler *)g_ptr_array_index(
			self->lock_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		if (gowl_lock_handler_on_key_input(handler, keysym,
		                                   codepoint, pressed))
			return TRUE;
	}

	return FALSE;
}

/**
 * gowl_module_manager_dispatch_lock_output:
 * @self: a #GowlModuleManager
 * @compositor: (nullable): the compositor instance
 * @monitor: (nullable): the monitor being added or changed
 *
 * Broadcasts an output event to all registered lock handlers.
 * Called when a monitor is added or changes geometry during lock.
 */
void
gowl_module_manager_dispatch_lock_output(
	GowlModuleManager *self,
	gpointer           compositor,
	gpointer           monitor
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->lock_handlers->len; i++) {
		GowlLockHandler *handler;

		handler = (GowlLockHandler *)g_ptr_array_index(
			self->lock_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		gowl_lock_handler_on_output(handler, compositor, monitor);
	}
}

/**
 * gowl_module_manager_dispatch_lock_output_destroy:
 * @self: a #GowlModuleManager
 * @monitor: (nullable): the monitor being destroyed
 *
 * Broadcasts an output-destroy event to all registered lock handlers.
 * Called when a monitor is removed during lock.
 */
void
gowl_module_manager_dispatch_lock_output_destroy(
	GowlModuleManager *self,
	gpointer           monitor
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->lock_handlers->len; i++) {
		GowlLockHandler *handler;

		handler = (GowlLockHandler *)g_ptr_array_index(
			self->lock_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		gowl_lock_handler_on_output_destroy(handler, monitor);
	}
}

/**
 * gowl_module_manager_notify_lock_activity:
 * @self: a #GowlModuleManager
 *
 * Notifies all registered lock handlers that user input activity
 * occurred while the session is unlocked.  Used to reset idle
 * auto-lock timers maintained by lock handler modules.
 */
void
gowl_module_manager_notify_lock_activity(
	GowlModuleManager *self
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->lock_handlers->len; i++) {
		GowlLockHandler *handler;

		handler = (GowlLockHandler *)g_ptr_array_index(
			self->lock_handlers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(handler)))
			continue;

		gowl_lock_handler_on_activity(handler);
	}
}

/**
 * gowl_module_manager_get_bar_height:
 * @self: a #GowlModuleManager
 * @monitor: (nullable): the monitor being laid out
 *
 * Returns the bar height from the first active bar provider.
 *
 * Returns: the bar height in pixels, or 0 if no bar is active
 */
gint
gowl_module_manager_get_bar_height(
	GowlModuleManager *self,
	gpointer           monitor
){
	gint top = 0, bottom = 0;

	gowl_module_manager_get_bar_insets(self, monitor, &top, &bottom);
	return top;
}

/**
 * gowl_module_manager_get_bar_insets:
 * @self: a #GowlModuleManager
 * @monitor: (nullable): the monitor being laid out
 * @top: (out): accumulated top-edge inset in pixels
 * @bottom: (out): accumulated bottom-edge inset in pixels
 *
 * Sums the @top and @bottom insets reported by every active bar
 * provider.  Unlike gowl_module_manager_get_bar_height (which is
 * now a back-compat wrapper), this reports the full vertical
 * footprint of bars sitting on either edge of @monitor.
 */
void
gowl_module_manager_get_bar_insets(
	GowlModuleManager *self,
	gpointer           monitor,
	gint              *top,
	gint              *bottom
){
	guint i;
	gint  t_acc = 0, b_acc = 0;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->bar_providers->len; i++) {
		GowlBarProvider *provider;
		gint p_top = 0, p_bottom = 0;

		provider = (GowlBarProvider *)g_ptr_array_index(
			self->bar_providers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(provider)))
			continue;

		gowl_bar_provider_get_bar_insets(provider, monitor,
		                                  &p_top, &p_bottom);
		t_acc += p_top;
		b_acc += p_bottom;
	}

	if (top    != NULL) *top    = t_acc;
	if (bottom != NULL) *bottom = b_acc;
}

gint
gowl_module_manager_bar_tag_at(
	GowlModuleManager *self,
	gpointer           monitor,
	gint               x,
	gint               y
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), -1);

	for (i = 0; i < self->bar_providers->len; i++) {
		GowlBarProvider *provider;
		gint tag;

		provider = (GowlBarProvider *)g_ptr_array_index(
			self->bar_providers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(provider)))
			continue;

		tag = gowl_bar_provider_tag_at(provider, monitor, x, y);
		if (tag >= 0)
			return tag;
	}

	return -1;
}

/**
 * gowl_module_manager_bar_button:
 * @self: a #GowlModuleManager
 * @monitor: (nullable): the monitor under the pointer
 * @x: x relative to the monitor's left edge
 * @y: y relative to the monitor's top edge
 * @button: the libinput button code
 * @pressed: %TRUE on press, %FALSE on release
 * @modifiers: the keyboard modifiers held
 *
 * Returns: %TRUE when a bar provider consumed the button
 */
gboolean
gowl_module_manager_bar_button(
	GowlModuleManager *self,
	gpointer           monitor,
	gint               x,
	gint               y,
	guint              button,
	gboolean           pressed,
	guint              modifiers
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	for (i = 0; i < self->bar_providers->len; i++) {
		GowlBarProvider *provider;

		provider = (GowlBarProvider *)g_ptr_array_index(
			self->bar_providers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(provider)))
			continue;

		if (gowl_bar_provider_handle_button(provider, monitor, x, y,
		                                    button, pressed,
		                                    modifiers))
			return TRUE;
	}

	return FALSE;
}

/**
 * gowl_module_manager_bar_motion:
 * @self: a #GowlModuleManager
 * @monitor: (nullable): the monitor under the pointer
 * @x: x relative to the monitor's left edge
 * @y: y relative to the monitor's top edge
 *
 * Every provider is offered the motion even after one claims it: a
 * provider that is not claiming still needs to see the pointer leave
 * so it can drop its hover highlight.
 *
 * Returns: %TRUE when the pointer is over bar-owned pixels
 */
gboolean
gowl_module_manager_bar_motion(
	GowlModuleManager *self,
	gpointer           monitor,
	gint               x,
	gint               y
){
	gboolean claimed;
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	claimed = FALSE;
	for (i = 0; i < self->bar_providers->len; i++) {
		GowlBarProvider *provider;

		provider = (GowlBarProvider *)g_ptr_array_index(
			self->bar_providers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(provider)))
			continue;

		if (gowl_bar_provider_handle_motion(provider, monitor, x, y))
			claimed = TRUE;
	}

	return claimed;
}

/**
 * gowl_module_manager_bar_axis:
 * @self: a #GowlModuleManager
 * @monitor: (nullable): the monitor under the pointer
 * @x: x relative to the monitor's left edge
 * @y: y relative to the monitor's top edge
 * @delta: the scroll distance in surface units
 * @discrete: the scroll distance in wheel clicks
 * @modifiers: the keyboard modifiers held
 *
 * Returns: %TRUE when a bar provider consumed the scroll
 */
gboolean
gowl_module_manager_bar_axis(
	GowlModuleManager *self,
	gpointer           monitor,
	gint               x,
	gint               y,
	gdouble            delta,
	gint               discrete,
	guint              modifiers
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	for (i = 0; i < self->bar_providers->len; i++) {
		GowlBarProvider *provider;

		provider = (GowlBarProvider *)g_ptr_array_index(
			self->bar_providers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(provider)))
			continue;

		if (gowl_bar_provider_handle_axis(provider, monitor, x, y,
		                                  delta, discrete, modifiers))
			return TRUE;
	}

	return FALSE;
}

/**
 * gowl_module_manager_dispatch_bar_render:
 * @self: a #GowlModuleManager
 * @compositor: (nullable): the compositor instance
 * @monitor: (nullable): the monitor to render the bar for
 *
 * Broadcasts a render request to all active bar providers.
 */
void
gowl_module_manager_dispatch_bar_render(
	GowlModuleManager *self,
	gpointer           compositor,
	gpointer           monitor
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->bar_providers->len; i++) {
		GowlBarProvider *provider;

		provider = (GowlBarProvider *)g_ptr_array_index(
			self->bar_providers, i);

		if (!gowl_module_get_is_active(GOWL_MODULE(provider)))
			continue;

		gowl_bar_provider_render_bar(provider, monitor);
	}
}

/**
 * gowl_module_manager_get_layout_providers:
 * @self: a #GowlModuleManager
 *
 * Every module implementing #GowlLayoutProvider, priority-sorted.
 * Unlike the decorator this is not "first active wins": the user picks
 * a layout by name, so the caller wants the whole list.
 *
 * Returns: (transfer none) (element-type GowlLayoutProvider): the array
 */
GPtrArray *
gowl_module_manager_get_layout_providers(GowlModuleManager *self)
{
	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);

	return self->layout_providers;
}

/**
 * gowl_module_manager_get_decorator:
 * @self: a #GowlModuleManager
 *
 * Returns the first active #GowlClientDecorator module, or %NULL.
 *
 * Returns: (transfer none) (nullable): the active decorator
 */
gpointer
gowl_module_manager_get_recording_provider(GowlModuleManager *self)
{
	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);

	if (self->recording_providers == NULL
	    || self->recording_providers->len == 0)
		return NULL;
	return g_ptr_array_index(self->recording_providers, 0);
}

/**
 * gowl_module_manager_get_swallow_handler:
 * @self: a #GowlModuleManager
 *
 * The first ACTIVE module implementing #GowlSwallowHandler, in load
 * order.  Active only: swallowing is opt-in, and a loaded but disabled
 * swallow module must decide nothing.
 *
 * Returns: (transfer none) (nullable): the handler, or %NULL
 */
gpointer
gowl_module_manager_get_swallow_handler(GowlModuleManager *self)
{
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);

	for (i = 0; i < self->modules->len; i++) {
		GowlModule *mod = g_ptr_array_index(self->modules, i);

		if (GOWL_IS_SWALLOW_HANDLER(mod)
		    && gowl_module_get_is_active(mod))
			return mod;
	}
	return NULL;
}

gpointer
gowl_module_manager_get_input_remapper(GowlModuleManager *self)
{
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);

	/* Active only: a disabled remap module must release every device,
	 * and the core asks this to find out whether anything still
	 * claims them. */
	for (i = 0; i < self->input_remappers->len; i++) {
		GowlModule *mod;

		mod = (GowlModule *)g_ptr_array_index(self->input_remappers, i);
		if (gowl_module_get_is_active(mod))
			return mod;
	}
	return NULL;
}

/**
 * gowl_module_manager_focus_on_hover:
 * @self: a #GowlModuleManager
 * @client: the window the pointer just entered
 *
 * Whether sloppy focus may move the keyboard to @client.  Every active
 * #GowlFocusPolicy is asked and ANY of them may refuse: a policy is a
 * restriction a module adds -- the floating desktop wants focus to
 * follow clicks on its workspaces, not the pointer -- so the answer
 * without one is yes, and two modules can each veto without knowing of
 * the other.
 *
 * Returns: %TRUE if hovering @client may focus it
 */
gboolean
gowl_module_manager_focus_on_hover(
	GowlModuleManager *self,
	gpointer           client
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), TRUE);

	for (i = 0; i < self->focus_policies->len; i++) {
		GowlFocusPolicy *policy;

		policy = (GowlFocusPolicy *)g_ptr_array_index(
			self->focus_policies, i);
		if (!gowl_module_get_is_active(GOWL_MODULE(policy)))
			continue;
		if (!gowl_focus_policy_focus_on_hover(policy, client))
			return FALSE;
	}
	return TRUE;
}

/**
 * gowl_module_manager_has_input_observers:
 * @self: a #GowlModuleManager
 *
 * The core's fast path for every #GowlInputObserver hook: with no
 * active observer the hooks build nothing and call nothing.
 *
 * Returns: %TRUE when at least one active module observes input
 */
gboolean
gowl_module_manager_has_input_observers(GowlModuleManager *self)
{
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	for (i = 0; i < self->input_observers->len; i++)
		if (gowl_module_get_is_active(
			    GOWL_MODULE(g_ptr_array_index(self->input_observers, i))))
			return TRUE;
	return FALSE;
}

/**
 * gowl_module_manager_filter_key:
 * @self: a #GowlModuleManager
 * @key: (type gpointer): a #GowlInputObserverKey
 *
 * Offers a key to every active input observer in priority order; the
 * first to consume it stops the walk.
 *
 * Returns: %TRUE when an observer consumed the key
 */
gboolean
gowl_module_manager_filter_key(
	GowlModuleManager *self,
	gconstpointer      key
){
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), FALSE);

	for (i = 0; i < self->input_observers->len; i++) {
		GowlInputObserver *obs;

		obs = g_ptr_array_index(self->input_observers, i);
		if (!gowl_module_get_is_active(GOWL_MODULE(obs)))
			continue;
		if (gowl_input_observer_filter_key(obs,
			    (const GowlInputObserverKey *)key))
			return TRUE;
	}
	return FALSE;
}

/**
 * gowl_module_manager_key_forwarded:
 * @self: a #GowlModuleManager
 * @key: (type gpointer): a #GowlInputObserverKey
 *
 * Tells every active input observer about a key that reached the
 * focused window.  Broadcast: nobody can stop the others hearing it.
 */
void
gowl_module_manager_key_forwarded(
	GowlModuleManager *self,
	gconstpointer      key
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->input_observers->len; i++) {
		GowlInputObserver *obs;

		obs = g_ptr_array_index(self->input_observers, i);
		if (gowl_module_get_is_active(GOWL_MODULE(obs)))
			gowl_input_observer_key_forwarded(obs,
				(const GowlInputObserverKey *)key);
	}
}

/**
 * gowl_module_manager_button_forwarded:
 * @self: a #GowlModuleManager
 * @button: (type gpointer): a #GowlInputObserverButton
 *
 * Tells every active input observer about a button that reached a
 * window.
 */
void
gowl_module_manager_button_forwarded(
	GowlModuleManager *self,
	gconstpointer      button
){
	guint i;

	g_return_if_fail(GOWL_IS_MODULE_MANAGER(self));

	for (i = 0; i < self->input_observers->len; i++) {
		GowlInputObserver *obs;

		obs = g_ptr_array_index(self->input_observers, i);
		if (gowl_module_get_is_active(GOWL_MODULE(obs)))
			gowl_input_observer_button_forwarded(obs,
				(const GowlInputObserverButton *)button);
	}
}

gpointer
gowl_module_manager_get_screenshot_provider(GowlModuleManager *self)
{
	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);

	if (self->screenshot_providers == NULL
	    || self->screenshot_providers->len == 0)
		return NULL;
	return g_ptr_array_index(self->screenshot_providers, 0);
}

gpointer
gowl_module_manager_get_decorator(GowlModuleManager *self)
{
	guint i;

	g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);

	for (i = 0; i < self->decorator_providers->len; i++) {
		GowlClientDecorator *dec;

		dec = (GowlClientDecorator *)g_ptr_array_index(
			self->decorator_providers, i);

		if (gowl_module_get_is_active(GOWL_MODULE(dec)))
			return dec;
	}

	return NULL;
}

/*
 * Every active provider, in priority order.
 *
 * gowl used to hand scene presentation to the first one and stop there,
 * which was fine while `animation' was the only such module.  It stopped
 * being fine at six: the second module to load would have had to forward
 * all eight hooks to the first by hand, and a forward left out is not a
 * crash, it is a window animation that quietly stopped happening.
 * Dispatching over the whole set moves that decision into one place
 * (gowl-effects.c) where it is per event and testable.
 */
GPtrArray *
gowl_module_manager_get_scene_effects(GowlModuleManager *self)
{
 GPtrArray *out;
 guint i;

 g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);

 out = g_ptr_array_new();
 for (i = 0; i < self->scene_effects->len; i++) {
  GowlModule *mod = g_ptr_array_index(self->scene_effects, i);

  if (gowl_module_get_is_active(mod))
   g_ptr_array_add(out, mod);
 }
 return out;
}

/* The highest-priority active provider.  Still the answer to "who would
 * claim this first", which some callers want without the whole list. */
gpointer
gowl_module_manager_get_scene_effect(GowlModuleManager *self)
{
 guint i;
 g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);
 for (i = 0; i < self->scene_effects->len; i++) {
  GowlModule *mod = g_ptr_array_index(self->scene_effects, i);
  if (gowl_module_get_is_active(mod))
   return mod;
 }
 return NULL;
}

/*
 * The provider below a given one.
 *
 * Searching strictly after @module in the same priority order means an
 * answer can only ever point downwards, so a module walking the list
 * cannot loop back onto itself.
 */
gpointer
gowl_module_manager_get_scene_effect_after(GowlModuleManager *self,
                                            gpointer           module)
{
 guint i;
 gboolean seen = FALSE;

 g_return_val_if_fail(GOWL_IS_MODULE_MANAGER(self), NULL);

 if (module == NULL)
  return gowl_module_manager_get_scene_effect(self);

 for (i = 0; i < self->scene_effects->len; i++) {
  GowlModule *mod = g_ptr_array_index(self->scene_effects, i);
  if (mod == (GowlModule *)module) {
   seen = TRUE;
   continue;
  }
  if (seen && gowl_module_get_is_active(mod))
   return mod;
 }
 return NULL;
}
