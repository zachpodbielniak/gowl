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
#define G_LOG_DOMAIN "gowl-alpha"

#include <glib-object.h>
#include <gmodule.h>
#include <stdlib.h>

#include "module/gowl-module.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-shutdown-handler.h"
#include "interfaces/gowl-scene-effect.h"
#include "core/gowl-compositor.h"
#include "core/gowl-client.h"
#include "core/gowl-core-private.h"
#include <wlr/types/wlr_scene.h>

/**
 * GowlModuleAlpha:
 *
 * Per-client window opacity with automatic focus dimming.  When the
 * focused client changes, the previously focused client fades to
 * @unfocused_alpha and the newly focused client is set to
 * @focused_alpha.  Both values are configurable via the YAML
 * modules section or gowl_module_configure().
 *
 * Configuration keys:
 *   - "focused-alpha":   opacity for the focused window (default 1.0)
 *   - "unfocused-alpha": opacity for unfocused windows (default 0.8)
 *   - "dim-inactive":    darken unfocused windows with a translucent
 *                        black layer over them (default false)
 *   - "dim-strength":    how dark, 0.0 (nothing) to 1.0 (black),
 *                        default 0.25
 *
 * Opacity lets the wallpaper (and the blur module's frosted backdrop)
 * show through; dimming keeps the window opaque and darkens it, which
 * is what reads as "not this one" on a busy tag.  The dim is a
 * wlr_scene_rect child of the window's scene tree, sized to the frame
 * as drawn and re-sized from the client_placed effect hook, so it
 * follows a move and an animation.  Its node goes with the tree, so
 * the pointer to it is cleared from the node's destroy signal.
 */

#define GOWL_TYPE_MODULE_ALPHA (gowl_module_alpha_get_type())
G_DECLARE_FINAL_TYPE(GowlModuleAlpha, gowl_module_alpha,
                     GOWL, MODULE_ALPHA, GowlModule)

struct _GowlModuleAlpha {
	GowlModule parent_instance;
	gpointer   compositor;        /* GowlCompositor*, a weak pointer */
	gfloat     focused_alpha;     /* default 0.9 */
	gfloat     unfocused_alpha;   /* default 0.9 */
	/* Both default to the same value on purpose: the point of the
	   translucency here is the frosted look, not a focus cue -- the
	   border already says which window has focus, and a window that
	   changes opacity as you move between them is distracting. */
	gulong     focus_handler_id;  /* g_signal_connect handler */
	gulong     removed_handler_id; /* "client-removed" handler */
	/* The last focused GowlClient, as a WEAK pointer, and forgotten
	   the moment the window unmaps: see alpha_set_prev(). */
	gpointer   prev_focused;

	gboolean   dim_inactive;      /* darken unfocused windows */
	gfloat     dim_strength;      /* 0..1 */
};

/* The dim layer of one client: the rect and the listener that clears
 * the pointer when the scene tree takes the rect with it. */
typedef struct {
	struct wlr_scene_rect *rect;
	struct wl_listener     destroy;
} GowlAlphaDim;

#define GOWL_ALPHA_DIM_KEY "gowl-alpha-dim"

static void alpha_effect_init(GowlSceneEffectInterface *iface);

static void alpha_startup_init(GowlStartupHandlerInterface *iface);
static void alpha_shutdown_init(GowlShutdownHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleAlpha, gowl_module_alpha,
	GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER,
		alpha_startup_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_SHUTDOWN_HANDLER,
		alpha_shutdown_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_SCENE_EFFECT,
		alpha_effect_init))

/* --- The dim layer --- */

static void
alpha_on_dim_destroy(struct wl_listener *listener, void *data)
{
	GowlAlphaDim *d = wl_container_of(listener, d, destroy);
	(void)data;

	wl_list_remove(&d->destroy.link);
	wl_list_init(&d->destroy.link);
	d->rect = NULL;
}

static void
alpha_dim_free(gpointer data)
{
	GowlAlphaDim *d = (GowlAlphaDim *)data;

	if (d->rect != NULL) {
		wl_list_remove(&d->destroy.link);
		wlr_scene_node_destroy(&d->rect->node);
	}
	g_free(d);
}

/* Makes, sizes, shows or hides the client's dim layer to match
 * whether it is focused and whether dimming is on at all. */
static void
alpha_dim_update(GowlModuleAlpha *self, GowlClient *c, gboolean focused)
{
	GowlAlphaDim *d;
	float color[4];
	gboolean want;

	if (c == NULL || c->scene == NULL || gowl_client_get_embedded(c))
		return;
	want = self->dim_inactive && !focused && self->dim_strength > 0.0f
	       && !c->isfullscreen;
	d = g_object_get_data(G_OBJECT(c), GOWL_ALPHA_DIM_KEY);
	if (!want) {
		if (d != NULL && d->rect != NULL)
			wlr_scene_node_set_enabled(&d->rect->node, FALSE);
		return;
	}
	color[0] = color[1] = color[2] = 0.0f;
	color[3] = CLAMP(self->dim_strength, 0.0f, 1.0f);
	if (d == NULL) {
		d = g_new0(GowlAlphaDim, 1);
		wl_list_init(&d->destroy.link);
		g_object_set_data_full(G_OBJECT(c), GOWL_ALPHA_DIM_KEY, d,
		                       alpha_dim_free);
	}
	if (d->rect == NULL) {
		d->rect = wlr_scene_rect_create(c->scene, MAX(c->frame.width, 1),
		                                MAX(c->frame.height, 1), color);
		if (d->rect == NULL)
			return;
		d->destroy.notify = alpha_on_dim_destroy;
		wl_signal_add(&d->rect->node.events.destroy, &d->destroy);
	}
	wlr_scene_rect_set_color(d->rect, color);
	wlr_scene_rect_set_size(d->rect, MAX(c->frame.width, 1),
	                        MAX(c->frame.height, 1));
	/* Above the content; the frame decoration a decorator draws is a
	 * sibling too, and the dim should cover it as well. */
	wlr_scene_node_raise_to_top(&d->rect->node);
	wlr_scene_node_set_enabled(&d->rect->node, TRUE);
}

static void
alpha_dim_all(GowlModuleAlpha *self)
{
	GowlCompositor *comp = (GowlCompositor *)self->compositor;
	GowlClient *focused;
	GList *clients, *l;

	if (comp == NULL)
		return;
	focused = gowl_compositor_get_focused_client(comp);
	clients = gowl_compositor_get_clients(comp);
	for (l = clients; l != NULL; l = l->next)
		alpha_dim_update(self, GOWL_CLIENT(l->data),
		                 GOWL_CLIENT(l->data) == focused);
}

/* --- GowlSceneEffect: the dim follows the frame as drawn --- */

static void
alpha_client_placed(GowlSceneEffect *effect, GowlCompositor *comp,
                    GowlClient *c, gboolean settled)
{
	GowlModuleAlpha *self = GOWL_MODULE_ALPHA(effect);
	(void)settled;

	if (c == NULL || !self->dim_inactive)
		return;
	alpha_dim_update(self, c,
	                 c == gowl_compositor_get_focused_client(comp));
}

static gboolean
alpha_client_event(GowlSceneEffect *effect, GowlCompositor *comp,
                   GowlClient *c, GowlSceneEffectEvent event,
                   const struct wlr_box *box, gboolean settled)
{
	(void)effect; (void)comp; (void)box; (void)settled;

	switch (event) {
	case GOWL_SCENE_EFFECT_UNMAP:
	case GOWL_SCENE_EFFECT_DESTROY:
		/* The tree goes, or is being taken over: drop our rect now
		 * rather than have the next placement find a dead one.  The
		 * destroy listener makes this safe either way. */
		if (c != NULL)
			g_object_set_data(G_OBJECT(c), GOWL_ALPHA_DIM_KEY, NULL);
		break;
	default:
		break;
	}
	/* Never claimed: the dim is decoration, not a placement. */
	return FALSE;
}

static void
alpha_effect_init(GowlSceneEffectInterface *iface)
{
	iface->client_event  = alpha_client_event;
	iface->client_placed = alpha_client_placed;
}

/* --- The previously focused window --- */

/*
 * alpha_set_prev:
 * @self: the module
 * @client: (nullable): the window that has focus now
 *
 * Remembers @client as the window to dim on the next focus change.
 *
 * Held weakly, and also dropped when the window unmaps
 * (alpha_on_client_removed()).  A focus change that is refused is not
 * emitted at all -- the lock screen or a launcher's keyboard grab is
 * up, the focused window exits, and focus_client() on the next one
 * does nothing -- so the window can be unmapped and freed without
 * this module ever hearing of a focus change away from it.  A raw
 * pointer here was then read on the next focus change, after the lock
 * came down: a freed client handed to gowl_client_set_alpha().  The
 * weak pointer covers the free; the unmap covers a window that is gone
 * from the screen but still referenced (its scene is already
 * destroyed, so there is nothing to make translucent).
 */
static void
alpha_set_prev(GowlModuleAlpha *self, GowlClient *client)
{
	if (self->prev_focused == (gpointer)client)
		return;
	if (self->prev_focused != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->prev_focused),
		                             &self->prev_focused);
	self->prev_focused = client;
	if (client != NULL)
		g_object_add_weak_pointer(G_OBJECT(client), &self->prev_focused);
}

/* A window going away is never dimmed afterwards: see alpha_set_prev(). */
static void
alpha_on_client_removed(GowlCompositor *comp,
                        GObject        *client_obj,
                        gpointer        user_data)
{
	GowlModuleAlpha *self = GOWL_MODULE_ALPHA(user_data);

	(void)comp;
	if (client_obj != NULL && self->prev_focused == (gpointer)client_obj)
		alpha_set_prev(self, NULL);
}

/* --- Focus change callback --- */

static void
alpha_on_focus_changed(GowlCompositor *comp,
                       GObject        *client_obj,
                       gpointer        user_data)
{
	GowlModuleAlpha *self = GOWL_MODULE_ALPHA(user_data);
	GowlClient *client;
	GowlClient *prev;

	(void)comp;

	prev = (GowlClient *)self->prev_focused;
	client = (client_obj != NULL) ? GOWL_CLIENT(client_obj) : NULL;

	/* Dim the previously focused client (skip embedded — they render
	 * on top of their parent, not over the wallpaper).  A window with
	 * a pinned opacity gets that instead, every time: setting it to
	 * the focus value and letting something else put it back is the
	 * flash a pinned window must never show. */
	if (prev != NULL && prev != client
	    && !gowl_client_get_embedded(prev))
		gowl_client_set_alpha(prev, gowl_client_focus_alpha(prev, FALSE,
		                      self->focused_alpha, self->unfocused_alpha));

	/* Brighten the newly focused client */
	if (client != NULL && !gowl_client_get_embedded(client))
		gowl_client_set_alpha(client, gowl_client_focus_alpha(client, TRUE,
		                      self->focused_alpha, self->unfocused_alpha));

	if (self->dim_inactive) {
		if (prev != NULL && prev != client)
			alpha_dim_update(self, prev, FALSE);
		if (client != NULL)
			alpha_dim_update(self, client, TRUE);
	}

	alpha_set_prev(self, client);
}

/* --- Apply initial alpha to all existing clients --- */

static void
alpha_apply_initial(GowlModuleAlpha *self)
{
	GowlCompositor *comp;
	GowlClient *focused;
	GList *clients, *l;

	comp = (GowlCompositor *)self->compositor;
	if (comp == NULL)
		return;

	focused = gowl_compositor_get_focused_client(comp);
	clients = gowl_compositor_get_clients(comp);

	for (l = clients; l != NULL; l = l->next) {
		GowlClient *c = GOWL_CLIENT(l->data);

		/* Skip embedded clients — they render on top of their
		 * parent and should stay fully opaque. */
		if (gowl_client_get_embedded(c))
			continue;

		gowl_client_set_alpha(c, gowl_client_focus_alpha(c, c == focused,
		                      self->focused_alpha, self->unfocused_alpha));
	}

	alpha_set_prev(self, focused);
}

/* --- Reset all clients to opaque --- */

static void
alpha_reset_all(GowlModuleAlpha *self)
{
	GowlCompositor *comp;
	GList *clients, *l;

	comp = (GowlCompositor *)self->compositor;
	if (comp == NULL)
		return;

	clients = gowl_compositor_get_clients(comp);

	/* Opaque again -- except a pinned window, whose opacity was asked
	 * for per window and has nothing to do with focus dimming. */
	for (l = clients; l != NULL; l = l->next)
		gowl_client_set_alpha(GOWL_CLIENT(l->data),
		                      gowl_client_focus_alpha(GOWL_CLIENT(l->data),
		                                              TRUE, 1.0f, 1.0f));
}

/* --- Attaching to the compositor --- */

/**
 * alpha_detach:
 * @self: the module
 *
 * Takes the module off its compositor: the focus handler, then the weak
 * pointer.  Safe at any point and any number of times.
 *
 * The shutdown handler calls this while the compositor is alive, but
 * nothing makes an embedder dispatch shutdown -- cmacs's `gowl-stop'
 * does not -- and the module manager, which the compositor only
 * borrows, is released after the compositor and deactivates every
 * module that is still active.  So this can run with the compositor
 * already finalized.  By then GObject has cleared @self->compositor
 * through the weak pointer and destroyed the handler with the
 * compositor, and there is nothing left to disconnect.  With a
 * borrowed pointer here, that deactivate disconnected a handler from
 * freed memory.
 */
static void
alpha_detach(GowlModuleAlpha *self)
{
	if (self->compositor != NULL) {
		/* The dim layers are ours; a module switched off must not
		 * leave the windows dark. */
		{
			GList *clients, *l;

			clients = gowl_compositor_get_clients(
				(GowlCompositor *)self->compositor);
			for (l = clients; l != NULL; l = l->next)
				g_object_set_data(G_OBJECT(l->data),
				                  GOWL_ALPHA_DIM_KEY, NULL);
		}
		if (self->focus_handler_id != 0)
			g_signal_handler_disconnect(self->compositor,
			                            self->focus_handler_id);
		if (self->removed_handler_id != 0)
			g_signal_handler_disconnect(self->compositor,
			                            self->removed_handler_id);
		g_object_remove_weak_pointer(G_OBJECT(self->compositor),
		                             &self->compositor);
		self->compositor = NULL;
	}
	self->focus_handler_id = 0;
	self->removed_handler_id = 0;
	alpha_set_prev(self, NULL);
}

/* --- GowlModule virtual methods --- */

static gboolean
alpha_activate(GowlModule *mod)
{
	(void)mod;
	return TRUE;
}

static void
alpha_deactivate(GowlModule *mod)
{
	GowlModuleAlpha *self = GOWL_MODULE_ALPHA(mod);

	/* Restore all clients to fully opaque -- first, while the pointer
	 * to their compositor is still held.  With the compositor gone the
	 * pointer is NULL and this does nothing. */
	alpha_reset_all(self);

	/* Disconnect the focus signal and let go of the compositor */
	alpha_detach(self);
}

static const gchar *
alpha_get_name(GowlModule *mod)
{
	(void)mod;
	return "alpha";
}

static const gchar *
alpha_get_description(GowlModule *mod)
{
	(void)mod;
	return "Per-client window opacity with focus dimming";
}

static const gchar *
alpha_get_version(GowlModule *mod)
{
	(void)mod;
	return "0.1.0";
}

static void
alpha_configure(GowlModule *mod, gpointer config)
{
	GowlModuleAlpha *self;
	GHashTable *settings;
	const gchar *val;

	self = GOWL_MODULE_ALPHA(mod);

	if (config == NULL)
		return;

	settings = (GHashTable *)config;

	val = (const gchar *)g_hash_table_lookup(settings, "focused-alpha");
	if (val != NULL)
		self->focused_alpha = (gfloat)g_ascii_strtod(val, NULL);

	val = (const gchar *)g_hash_table_lookup(settings, "unfocused-alpha");
	if (val != NULL)
		self->unfocused_alpha = (gfloat)g_ascii_strtod(val, NULL);

	val = (const gchar *)g_hash_table_lookup(settings, "dim-inactive");
	if (val != NULL)
		self->dim_inactive = g_ascii_strcasecmp(val, "true") == 0
		                     || g_strcmp0(val, "1") == 0;
	val = (const gchar *)g_hash_table_lookup(settings, "dim-strength");
	if (val != NULL)
		self->dim_strength = CLAMP((gfloat)g_ascii_strtod(val, NULL),
		                           0.0f, 1.0f);

	/* Clamp to valid range */
	if (self->focused_alpha < 0.0f)   self->focused_alpha = 0.0f;
	if (self->focused_alpha > 1.0f)   self->focused_alpha = 0.9f;
	if (self->unfocused_alpha < 0.0f) self->unfocused_alpha = 0.0f;
	if (self->unfocused_alpha > 1.0f) self->unfocused_alpha = 1.0f;

	g_message("alpha: configured focused=%.2f unfocused=%.2f",
	          self->focused_alpha, self->unfocused_alpha);

	/* Re-apply to existing clients if compositor is running */
	if (self->compositor != NULL) {
		alpha_apply_initial(self);
		alpha_dim_all(self);
	}
}

/* --- GowlStartupHandler --- */

static void
alpha_on_startup(GowlStartupHandler *handler, gpointer compositor)
{
	GowlModuleAlpha *self = GOWL_MODULE_ALPHA(handler);

	/* Already started with this compositor: a second dispatch would
	 * connect the focus handler twice. */
	if (self->compositor == compositor)
		return;
	alpha_detach(self);

	/* Weak, so that a deactivate after the compositor is gone finds
	 * NULL here instead of freed memory: see alpha_detach(). */
	self->compositor = compositor;
	g_object_add_weak_pointer(G_OBJECT(compositor), &self->compositor);

	/* Connect to focus-changed signal.  The signal passes a
	 * GObject* (GowlClient or NULL) as the first argument. */
	self->focus_handler_id =
		g_signal_connect(compositor, "focus-changed",
		                 G_CALLBACK(alpha_on_focus_changed), self);
	self->removed_handler_id =
		g_signal_connect(compositor, "client-removed",
		                 G_CALLBACK(alpha_on_client_removed), self);

	/* Apply initial alpha to any clients already present */
	alpha_apply_initial(self);
	alpha_dim_all(self);

	g_debug("alpha: startup, focused=%.2f unfocused=%.2f",
	        self->focused_alpha, self->unfocused_alpha);
}

static void
alpha_startup_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = alpha_on_startup;
}

/* --- GowlShutdownHandler --- */

static void
alpha_on_shutdown(GowlShutdownHandler *handler, gpointer compositor)
{
	(void)compositor;

	/* Disconnect while the compositor is still alive, and let go of it:
	 * the deactivate that follows once it is finalized then has nothing
	 * left to do. */
	alpha_detach(GOWL_MODULE_ALPHA(handler));
}

static void
alpha_shutdown_init(GowlShutdownHandlerInterface *iface)
{
	iface->on_shutdown = alpha_on_shutdown;
}

/* --- GObject lifecycle --- */

static void
gowl_module_alpha_finalize(GObject *object)
{
	/* A module finalized while its compositor lives must take its weak
	 * pointer back, or GObject writes NULL into freed memory when the
	 * compositor goes. */
	alpha_detach(GOWL_MODULE_ALPHA(object));

	G_OBJECT_CLASS(gowl_module_alpha_parent_class)->finalize(object);
}

static void
gowl_module_alpha_class_init(GowlModuleAlphaClass *klass)
{
	GObjectClass    *object_class;
	GowlModuleClass *mod_class;

	object_class = G_OBJECT_CLASS(klass);
	mod_class = GOWL_MODULE_CLASS(klass);

	object_class->finalize = gowl_module_alpha_finalize;

	mod_class->activate        = alpha_activate;
	mod_class->deactivate      = alpha_deactivate;
	mod_class->get_name        = alpha_get_name;
	mod_class->get_description = alpha_get_description;
	mod_class->get_version     = alpha_get_version;
	mod_class->configure       = alpha_configure;
}

static void
gowl_module_alpha_init(GowlModuleAlpha *self)
{
	self->compositor       = NULL;
	/*
	 * Both the same on purpose.  The translucency here is for the
	 * frosted look, not a focus cue: the border already says which
	 * window has focus, and a window that changes opacity as you move
	 * between them is distracting rather than informative.
	 */
	self->focused_alpha    = 0.9f;
	self->unfocused_alpha  = 0.9f;
	self->focus_handler_id = 0;
	self->removed_handler_id = 0;
	self->prev_focused     = NULL;
	self->dim_inactive     = FALSE;
	self->dim_strength     = 0.25f;
}

/* --- Shared-object entry point --- */

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_ALPHA;
}
