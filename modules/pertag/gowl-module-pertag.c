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
#define G_LOG_DOMAIN "gowl-pertag"

#include <glib-object.h>
#include <gmodule.h>

#include "module/gowl-module.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-shutdown-handler.h"
#include "interfaces/gowl-tag-manager.h"
#include "core/gowl-compositor.h"
#include "core/gowl-monitor.h"
#include "core/gowl-core-private.h"
#include "config/gowl-config.h"

/**
 * GOWL_PERTAG_VIEWS_KEY:
 *
 * The object-data key under which each #GowlMonitor carries this
 * module's #PertagViews.
 */
#define GOWL_PERTAG_VIEWS_KEY "gowl-pertag-views"

/**
 * PertagState:
 *
 * What one view remembers: its master factor and master count.
 */
typedef struct {
	gdouble mfact;    /* master area factor (0.0 - 1.0) */
	gint    nmaster;  /* number of master windows */
} PertagState;

/**
 * PertagViews:
 *
 * One monitor's memory: the view (tag mask) it showed at the last
 * arrange, and a #PertagState for every view it has left.
 */
typedef struct {
	guint32     current;
	GHashTable *views;    /* GUINT_TO_POINTER(mask) -> PertagState* */
} PertagViews;

/**
 * GowlModulePertag:
 *
 * Per-tag master settings: every view of a monitor -- a tag, or a set
 * of tags shown together -- keeps its own master factor (mfact) and
 * master count (nmaster), and switching back to a view brings them
 * back.  The LAYOUT per view is the core's own (gowl-layout-registry.c
 * remembers a layout and scroll position per tag mask), so this module
 * does the rest of what dwm's pertag patch does and nothing twice.
 *
 * It works from the compositor's #GowlCompositor::pre-arrange signal,
 * which every way of changing a monitor's view ends in: when the view
 * a monitor is about to arrange differs from the one it arranged last,
 * the old view's values are stored and the new view's put back -- or,
 * for a view never seen, the configured defaults.  That is the same
 * place and the same rule the core uses for layouts.  This module used
 * to store per-tag values and apply nothing at all.
 */

#define GOWL_TYPE_MODULE_PERTAG (gowl_module_pertag_get_type())
G_DECLARE_FINAL_TYPE(GowlModulePertag, gowl_module_pertag,
                     GOWL, MODULE_PERTAG, GowlModule)

struct _GowlModulePertag {
	GowlModule      parent_instance;
	GowlCompositor *compositor;      /* weak pointer */
	gulong          pre_arrange_id;
};

static void pertag_startup_init(GowlStartupHandlerInterface *iface);
static void pertag_shutdown_init(GowlShutdownHandlerInterface *iface);
static void pertag_tag_manager_init(GowlTagManagerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModulePertag, gowl_module_pertag,
	GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER,
		pertag_startup_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_SHUTDOWN_HANDLER,
		pertag_shutdown_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_TAG_MANAGER,
		pertag_tag_manager_init))

/* --- The views --- */

static void
pertag_views_free(gpointer data)
{
	PertagViews *v = (PertagViews *)data;

	g_hash_table_unref(v->views);
	g_free(v);
}

/*
 * pertag_on_pre_arrange:
 * @compositor: the compositor
 * @monitor: the output about to be arranged
 * @user_data: the module
 *
 * Swaps the master settings when the monitor's view changed since its
 * last arrange.  Runs before the layout, and does not arrange itself
 * (the signal's contract): it only rewrites the two fields the layout
 * is about to read.
 */
static void
pertag_on_pre_arrange(GowlCompositor *compositor,
                      GowlMonitor    *monitor,
                      gpointer        user_data)
{
	PertagViews *v;
	PertagState *old_state, *new_state;
	GowlConfig *cfg;
	guint32 mask;

	(void)user_data;
	if (monitor == NULL)
		return;
	mask = monitor->tagset[monitor->seltags];
	v = g_object_get_data(G_OBJECT(monitor), GOWL_PERTAG_VIEWS_KEY);
	if (v == NULL) {
		/* First sight of this monitor: what it shows now is the
		 * starting point, nothing to swap. */
		v = g_new0(PertagViews, 1);
		v->current = mask;
		v->views = g_hash_table_new_full(g_direct_hash, g_direct_equal,
		                                 NULL, g_free);
		g_object_set_data_full(G_OBJECT(monitor), GOWL_PERTAG_VIEWS_KEY,
		                       v, pertag_views_free);
		return;
	}
	if (v->current == mask)
		return;

	/* Leaving v->current: remember what it was left at. */
	old_state = g_new0(PertagState, 1);
	old_state->mfact = monitor->mfact;
	old_state->nmaster = monitor->nmaster;
	g_hash_table_replace(v->views, GUINT_TO_POINTER(v->current), old_state);

	/* Arriving at @mask: its own values, or the defaults for a view
	 * never shown before (dwm's pertag starts every tag there too). */
	new_state = g_hash_table_lookup(v->views, GUINT_TO_POINTER(mask));
	if (new_state != NULL) {
		monitor->mfact = new_state->mfact;
		monitor->nmaster = new_state->nmaster;
	} else {
		cfg = gowl_compositor_get_config(compositor);
		if (cfg != NULL) {
			monitor->mfact = gowl_config_get_mfact(cfg);
			monitor->nmaster = gowl_config_get_nmaster(cfg);
		}
	}
	v->current = mask;
}

/*
 * pertag_detach:
 * @self: the module
 *
 * Off the compositor: the handler, every monitor's memory, the weak
 * pointer.  Safe at any point and more than once; with the compositor
 * already finalized the weak pointer is NULL and there is nothing left
 * to undo.
 */
static void
pertag_detach(GowlModulePertag *self)
{
	GList *l;

	if (self->compositor == NULL) {
		self->pre_arrange_id = 0;
		return;
	}
	if (self->pre_arrange_id != 0)
		g_signal_handler_disconnect(self->compositor, self->pre_arrange_id);
	self->pre_arrange_id = 0;
	for (l = gowl_compositor_get_monitors(self->compositor); l != NULL;
	     l = l->next)
		g_object_set_data(G_OBJECT(l->data), GOWL_PERTAG_VIEWS_KEY, NULL);
	g_object_remove_weak_pointer(G_OBJECT(self->compositor),
	                             (gpointer *)&self->compositor);
	self->compositor = NULL;
}

/* --- GowlModule virtual methods --- */

static gboolean
pertag_activate(GowlModule *mod)
{
	(void)mod;
	return TRUE;
}

static const gchar *
pertag_get_name(GowlModule *mod)
{
	(void)mod;
	return "pertag";
}

static const gchar *
pertag_get_description(GowlModule *mod)
{
	(void)mod;
	return "Per-tag mfact and nmaster (the layout per tag is the core's)";
}

static const gchar *
pertag_get_version(GowlModule *mod)
{
	(void)mod;
	return "0.1.0";
}

/* --- GowlStartupHandler --- */

static void
pertag_on_startup(GowlStartupHandler *handler, gpointer compositor)
{
	GowlModulePertag *self;

	self = GOWL_MODULE_PERTAG(handler);
	if (self->compositor == compositor)
		return;
	pertag_detach(self);
	self->compositor = GOWL_COMPOSITOR(compositor);
	g_object_add_weak_pointer(G_OBJECT(compositor),
	                          (gpointer *)&self->compositor);
	self->pre_arrange_id = g_signal_connect(compositor, "pre-arrange",
		G_CALLBACK(pertag_on_pre_arrange), self);
	g_debug("pertag: startup");
}

static void
pertag_startup_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = pertag_on_startup;
}

/* --- GowlShutdownHandler --- */

static void
pertag_on_shutdown(GowlShutdownHandler *handler, gpointer compositor)
{
	(void)compositor;
	pertag_detach(GOWL_MODULE_PERTAG(handler));
}

static void
pertag_shutdown_init(GowlShutdownHandlerInterface *iface)
{
	iface->on_shutdown = pertag_on_shutdown;
}

/* --- GowlTagManager --- */

/**
 * pertag_get_tag_name:
 *
 * Returns the display name for a tag: its 1-based number, for every
 * tag the configuration has (`tags:' may be more than nine; this used
 * to answer "?" past the ninth).  Nothing in the compositor dispatches
 * #GowlTagManager yet.
 */
static gchar *
pertag_get_tag_name(GowlTagManager *self, gint tag_index)
{
	(void)self;

	if (tag_index < 0)
		return g_strdup("?");

	return g_strdup_printf("%d", tag_index + 1);
}

/**
 * pertag_should_hide_vacant:
 *
 * Returns whether vacant (empty) tags should be hidden from
 * the bar display.  Defaults to FALSE (show all tags).
 */
static gboolean
pertag_should_hide_vacant(GowlTagManager *self, gint tag_index)
{
	(void)self;
	(void)tag_index;

	return FALSE;
}

static void
pertag_tag_manager_init(GowlTagManagerInterface *iface)
{
	iface->get_tag_name       = pertag_get_tag_name;
	iface->should_hide_vacant = pertag_should_hide_vacant;
}

/* --- GObject lifecycle --- */

static void
pertag_deactivate(GowlModule *mod)
{
	pertag_detach(GOWL_MODULE_PERTAG(mod));
}

static void
gowl_module_pertag_finalize(GObject *object)
{
	/* A module finalized while its compositor lives must take its weak
	 * pointer back, or GObject writes into freed memory later. */
	pertag_detach(GOWL_MODULE_PERTAG(object));

	G_OBJECT_CLASS(gowl_module_pertag_parent_class)->finalize(object);
}

static void
gowl_module_pertag_class_init(GowlModulePertagClass *klass)
{
	GObjectClass    *object_class;
	GowlModuleClass *mod_class;

	object_class = G_OBJECT_CLASS(klass);
	mod_class = GOWL_MODULE_CLASS(klass);

	object_class->finalize = gowl_module_pertag_finalize;

	mod_class->activate        = pertag_activate;
	mod_class->deactivate      = pertag_deactivate;
	mod_class->get_name        = pertag_get_name;
	mod_class->get_description = pertag_get_description;
	mod_class->get_version     = pertag_get_version;
}

static void
gowl_module_pertag_init(GowlModulePertag *self)
{
	self->compositor = NULL;
	self->pre_arrange_id = 0;
}

/* --- Shared-object entry point --- */

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_PERTAG;
}
