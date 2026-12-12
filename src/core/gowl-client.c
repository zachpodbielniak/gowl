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

#include "gowl-core-private.h"
#include "gowl-layout-registry.h"
#include "gowl-effects.h"
#include "interfaces/gowl-client-decorator.h"

#include <string.h>
#include <unistd.h>

/* monotonically increasing client ID counter */
static guint next_client_id = 1;

/**
 * GowlClient:
 *
 * Represents a toplevel client surface (XDG or XWayland).  Holds
 * geometry, tag assignment, display state, and wlroots surface objects.
 * The struct definition lives in gowl-core-private.h.
 */

G_DEFINE_FINAL_TYPE(GowlClient, gowl_client, G_TYPE_OBJECT)

/* Signal identifiers */
enum {
	SIGNAL_MAP,
	SIGNAL_UNMAP,
	SIGNAL_SET_TITLE,
	SIGNAL_SET_APP_ID,
	SIGNAL_REQUEST_FULLSCREEN,
	SIGNAL_DESTROY,
	SIGNAL_TAGS_CHANGED,
	SIGNAL_STATE_CHANGED,
	SIGNAL_MIRROR_ADDED,
	SIGNAL_MIRROR_REMOVED,
	N_SIGNALS
};

static guint client_signals[N_SIGNALS] = { 0, };

/* --- GObject lifecycle --- */

/* Forward declaration from gowl-mirror.c. */
extern void _gowl_mirror_detach_from_client(GowlMirror *self);

gboolean
gowl_client_is_destroyed(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), TRUE);

	return self->destroyed;
}

/*
 * gowl_client_detach_mirrors:
 * @self: a client whose surface is about to be freed
 *
 * Tears every mirror down while the surface it listens to is still
 * valid -- each drops its commit listener and its scene buffer -- and
 * releases the client's references on them.  After this the mirrors
 * are dead handles to anyone else holding one.
 *
 * The compositor calls it when the window is destroyed
 * (on_client_destroy()), because the surface goes then whether or not
 * the #GowlClient does: with a reference held elsewhere, dispose came
 * after the surface and wlroots aborted on the listener left on its
 * commit signal.  Dispose calls it again for a client that never had a
 * surface destroyed under it; the second call finds nothing.
 */
void
gowl_client_detach_mirrors(GowlClient *self)
{
	GList *l;

	g_return_if_fail(GOWL_IS_CLIENT(self));

	for (l = self->mirrors; l != NULL; l = l->next) {
		GowlMirror *m = GOWL_MIRROR(l->data);
		if (m != NULL)
			_gowl_mirror_detach_from_client(m);
	}
	g_list_free_full(self->mirrors, g_object_unref);
	self->mirrors = NULL;
}

static void
gowl_client_dispose(GObject *object)
{
	GowlClient *self;

	self = GOWL_CLIENT(object);

	/* Tear down mirrors BEFORE the underlying surface is freed so
	 * each mirror can drop its commit listener while the surface
	 * pointer is still valid.  After detach the mirrors are dead
	 * handles and we drop our strong refs. */
	gowl_client_detach_mirrors(self);

	self->mon = NULL;
	self->compositor = NULL;

	G_OBJECT_CLASS(gowl_client_parent_class)->dispose(object);
}

static void
gowl_client_finalize(GObject *object)
{
	GowlClient *self;

	self = GOWL_CLIENT(object);

	g_free(self->title);
	g_free(self->app_id);
	g_weak_ref_clear(&self->swallowed_by);
	g_weak_ref_clear(&self->swallowing);

	G_OBJECT_CLASS(gowl_client_parent_class)->finalize(object);
}

/* --- class / instance init --- */

static void
gowl_client_class_init(GowlClientClass *klass)
{
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);

	object_class->dispose  = gowl_client_dispose;
	object_class->finalize = gowl_client_finalize;

	/**
	 * GowlClient::map:
	 * @client: the #GowlClient that emitted the signal
	 *
	 * Emitted when the client surface is mapped (becomes visible).
	 */
	client_signals[SIGNAL_MAP] =
		g_signal_new("map",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlClient::unmap:
	 * @client: the #GowlClient that emitted the signal
	 *
	 * Emitted when the client surface is unmapped (hidden).
	 */
	client_signals[SIGNAL_UNMAP] =
		g_signal_new("unmap",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlClient::set-title:
	 * @client: the #GowlClient that emitted the signal
	 * @title: the new title string
	 *
	 * Emitted when the client title changes.
	 */
	client_signals[SIGNAL_SET_TITLE] =
		g_signal_new("set-title",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             G_TYPE_STRING);

	/**
	 * GowlClient::set-app-id:
	 * @client: the #GowlClient that emitted the signal
	 * @app_id: the new app_id string
	 *
	 * Emitted when the client app_id changes.
	 */
	client_signals[SIGNAL_SET_APP_ID] =
		g_signal_new("set-app-id",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             G_TYPE_STRING);

	/**
	 * GowlClient::request-fullscreen:
	 * @client: the #GowlClient that emitted the signal
	 *
	 * Emitted when the client requests fullscreen mode.
	 */
	client_signals[SIGNAL_REQUEST_FULLSCREEN] =
		g_signal_new("request-fullscreen",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlClient::destroy:
	 * @client: the #GowlClient that emitted the signal
	 *
	 * Emitted when the client is being destroyed.
	 */
	client_signals[SIGNAL_DESTROY] =
		g_signal_new("destroy",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlClient::tags-changed:
	 * @client: the #GowlClient that emitted the signal
	 * @old_tags: the previous tag bitmask
	 * @new_tags: the new tag bitmask
	 *
	 * Emitted when the client tag assignment changes.
	 */
	client_signals[SIGNAL_TAGS_CHANGED] =
		g_signal_new("tags-changed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             2,
		             G_TYPE_UINT,
		             G_TYPE_UINT);

	/**
	 * GowlClient::state-changed:
	 * @client: the #GowlClient that emitted the signal
	 *
	 * Emitted when the client display state (floating, fullscreen,
	 * urgent) changes.
	 */
	client_signals[SIGNAL_STATE_CHANGED] =
		g_signal_new("state-changed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlClient::mirror-added:
	 * @client: the #GowlClient
	 * @mirror: the newly-added #GowlMirror
	 *
	 * Emitted when #gowl_client_add_mirror creates a new mirror
	 * scene node.  Listeners can record the mirror for
	 * reconciliation with Emacs window state.
	 */
	client_signals[SIGNAL_MIRROR_ADDED] =
		g_signal_new("mirror-added",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             GOWL_TYPE_MIRROR);

	/**
	 * GowlClient::mirror-removed:
	 * @client: the #GowlClient
	 * @mirror: the mirror about to be dropped
	 *
	 * Emitted just before the client's last reference on @mirror
	 * is released by #gowl_client_remove_mirror.  Listeners that
	 * index mirrors by id must drop their bookkeeping here.
	 */
	client_signals[SIGNAL_MIRROR_REMOVED] =
		g_signal_new("mirror-removed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             GOWL_TYPE_MIRROR);
}

static void
gowl_client_init(GowlClient *self)
{
	self->id            = next_client_id++;
	self->xdg_toplevel  = NULL;
#ifdef GOWL_HAVE_XWAYLAND
	self->xwayland_surface = NULL;
#endif
	self->scene         = NULL;
	self->scene_surface = NULL;
	memset(self->border, 0, sizeof(self->border));
	memset(&self->geom, 0, sizeof(self->geom));
	memset(&self->prev, 0, sizeof(self->prev));
	self->tags          = 1;
	self->bw            = 1;
	self->alpha         = 1.0f;
	/* Opaque until an animation says otherwise.  GObject zeroes the
	 * instance, and a zero here is an invisible window. */
	self->effect_alpha  = 1.0f;
	self->isfloating    = FALSE;
	self->isurgent      = FALSE;
	self->isfullscreen  = FALSE;
	self->resize        = 0;
	self->title         = NULL;
	self->app_id        = NULL;
	self->mon           = NULL;
	self->compositor    = NULL;
	self->pending_rule_tags     = 0;
	self->pending_rule_monitor  = -1;
	self->pending_rule_geom_set = FALSE;
	self->mirrors               = NULL;
	self->next_mirror_id        = 1;
	g_weak_ref_init(&self->swallowed_by, NULL);
	g_weak_ref_init(&self->swallowing, NULL);
}

/* --- Public API --- */

/**
 * gowl_client_new:
 *
 * Creates a new #GowlClient with default state.
 *
 * Returns: (transfer full): a newly allocated #GowlClient
 */
GowlClient *
gowl_client_new(void)
{
	return (GowlClient *)g_object_new(GOWL_TYPE_CLIENT, NULL);
}

/**
 * gowl_client_get_tags:
 * @self: a #GowlClient
 *
 * Returns the tag bitmask for this client.
 *
 * Returns: the tag bitmask
 */
guint32
gowl_client_get_tags(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), 0);

	return self->tags;
}

/**
 * gowl_client_set_tags:
 * @self: a #GowlClient
 * @tags: the new tag bitmask
 *
 * Sets the tag bitmask and emits "tags-changed" if it differs.  A
 * swallowed terminal or a minimized window stays on no tag: @tags
 * become the tags it returns to when it comes back.
 */
void
gowl_client_set_tags(
	GowlClient *self,
	guint32     tags
){
	guint32 old_tags;

	g_return_if_fail(GOWL_IS_CLIENT(self));

	/* A window put on a tag past the configured count is on no tag any
	 * bar draws or any keybind reaches; keep only tags that exist, and
	 * refuse a mask with none in it.  0 (no tag: hidden, minimized) is
	 * still allowed. */
	if (self->compositor != NULL && tags != 0) {
		tags &= gowl_compositor_get_tag_mask(self->compositor);
		if (tags == 0)
			return;
	}

	/* A swallowed terminal and a minimized window are hidden by being
	 * on no tag, with the tags they come back to kept aside.  Writing
	 * real tags here put them back on screen while still flagged
	 * hidden -- a terminal beside the program in its place, still
	 * "swallowed".  The tags asked for become the ones they return
	 * to, the way setmon() treats them. */
	if (tags != 0 && (self->isswallowed || self->isminimized)) {
		if (self->isswallowed)
			self->swallow_tags = tags;
		else
			self->minimized_tags = tags;
		return;
	}

	old_tags = self->tags;
	self->tags = tags;

	if (old_tags != tags)
		g_signal_emit(self, client_signals[SIGNAL_TAGS_CHANGED], 0,
		              old_tags, tags);
}

/**
 * gowl_client_get_floating:
 * @self: a #GowlClient
 *
 * Returns whether the client is floating.
 *
 * Returns: %TRUE if floating
 */
gboolean
gowl_client_get_floating(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), FALSE);

	return self->isfloating;
}

/**
 * gowl_client_set_floating:
 * @self: a #GowlClient
 * @floating: %TRUE to float the client
 *
 * Sets the floating state and emits "state-changed".
 */
void
gowl_client_set_floating(
	GowlClient *self,
	gboolean    floating
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	if (self->isoverlay)
		return;

	if (self->isfloating != floating) {
		self->isfloating = floating;
		g_signal_emit(self, client_signals[SIGNAL_STATE_CHANGED], 0);
	}
}

/**
 * gowl_client_get_fullscreen:
 * @self: a #GowlClient
 *
 * Returns whether the client is in fullscreen mode.
 *
 * Returns: %TRUE if fullscreen
 */
gboolean
gowl_client_get_fullscreen(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), FALSE);

	return self->isfullscreen;
}

/**
 * gowl_client_set_fullscreen:
 * @self: a #GowlClient
 * @fullscreen: %TRUE to enter fullscreen
 *
 * Sets the fullscreen state.  When entering fullscreen the current
 * geometry is saved; the actual resize will be handled by the
 * compositor.  Emits "state-changed".
 */
void
gowl_client_set_fullscreen(
	GowlClient *self,
	gboolean    fullscreen
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	if (self->isoverlay)
		return;

	if (self->isfullscreen == (fullscreen ? TRUE : FALSE))
		return;

	/*
	 * With a compositor attached this has to be the real thing: tell
	 * the client, move it between scene layers, restore its geometry,
	 * re-arrange.  Setting the flag alone left the window drawing at
	 * fullscreen size with the compositor believing otherwise, which
	 * is what `gowl-toggle-client-fullscreen' used to do from Lisp.
	 *
	 * Before a client is mapped there is no compositor on it yet, and
	 * a rule asking for fullscreen still just sets the flag -- which
	 * is what the map path reads.
	 */
	if (self->compositor != NULL) {
		gowl_compositor_set_client_fullscreen(self->compositor, self,
		                                      fullscreen);
		g_signal_emit(self, client_signals[SIGNAL_STATE_CHANGED], 0);
		return;
	}

	/* save geometry before going fullscreen */
	if (fullscreen && !self->isfullscreen)
		self->prev = self->geom;

	self->isfullscreen = fullscreen;
	g_signal_emit(self, client_signals[SIGNAL_STATE_CHANGED], 0);
}

/**
 * gowl_client_get_urgent:
 * @self: a #GowlClient
 *
 * Returns whether the client has the urgent hint set.
 *
 * Returns: %TRUE if urgent
 */
gboolean
gowl_client_get_urgent(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), FALSE);

	return self->isurgent;
}

/**
 * gowl_client_set_urgent:
 * @self: a #GowlClient
 * @urgent: %TRUE to mark urgent
 *
 * Sets the urgent flag and emits "state-changed".
 */
void
gowl_client_set_urgent(
	GowlClient *self,
	gboolean    urgent
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	if (self->isurgent != urgent) {
		self->isurgent = urgent;
		g_signal_emit(self, client_signals[SIGNAL_STATE_CHANGED], 0);
	}
}

guint
gowl_client_get_rule_flags(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), 0);

	return self->rule_flags;
}

void
gowl_client_set_rule_flags(
	GowlClient *self,
	guint       flags
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	guint gained;

	if (self->rule_flags == flags)
		return;
	gained = flags & ~self->rule_flags;
	self->rule_flags = flags;
	g_signal_emit(self, client_signals[SIGNAL_STATE_CHANGED], 0);

	/* A `confine-pointer' rule can match AFTER the window mapped -- on
	 * a title change -- while it already has the keyboard.  No focus
	 * change is coming to act on it, so ask the compositor now. */
	if ((gained & GOWL_CLIENT_RULE_CONFINE_POINTER) != 0
	    && self->compositor != NULL)
		gowl_compositor_pointer_confine_reevaluate(self->compositor);
}

gboolean
gowl_client_get_xwayland(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), FALSE);

#ifdef GOWL_HAVE_XWAYLAND
	return self->xwayland_surface != NULL;
#else
	return FALSE;
#endif
}

gboolean
gowl_client_get_sticky(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), FALSE);

	return self->issticky;
}

void
gowl_client_set_sticky(
	GowlClient *self,
	gboolean    sticky
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	if (self->issticky == sticky)
		return;
	self->issticky = sticky;

	/*
	 * Only a floating window is pinned.  A tiled one on every tag is a
	 * tile in every tag's layout: pinning Element on tag 3 slotted it
	 * into tag 4's scrolling strip beside Steam and left it drawn over
	 * tag 2's terminal at whatever box the last layout gave it.  Sway
	 * and Hyprland both refuse that, and so does this -- pinning a tile
	 * floats it where it is, which is the one thing that makes "on
	 * every tag" mean something.  A fullscreen window is left alone:
	 * it is not floating and so is not pinned, until it leaves
	 * fullscreen and is floated.
	 */
	if (sticky && !self->isfloating && !self->isfullscreen
	    && !self->isoverlay) {
		if (self->compositor != NULL && self->scene != NULL)
			gowl_compositor_set_client_floating(self->compositor,
			                                    self, TRUE);
		else
			self->isfloating = TRUE;
	}

	g_signal_emit(self, client_signals[SIGNAL_STATE_CHANGED], 0);
	if (self->compositor != NULL && self->mon != NULL)
		gowl_compositor_arrange(self->compositor, self->mon);
}

/**
 * gowl_client_is_pinned:
 * @self: a #GowlClient
 *
 * Whether @self shows on every tag of its monitor: sticky AND floating
 * and not an overlay, whose owner decides where it shows.  This is the
 * test every visibility check makes -- the compositor's VISIBLEON, the
 * idle manager, and modules -- so that none of them tiles a sticky
 * window into a tag it does not belong to.
 *
 * Returns: %TRUE if the window is on every tag
 */
gboolean
gowl_client_is_pinned(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), FALSE);

	return GOWL_CLIENT_PINNED(self);
}

/**
 * gowl_client_get_compositor:
 * @self: a #GowlClient
 *
 * For a module handed a client and nothing else -- a decorator.
 *
 * Returns: (transfer none) (nullable): the compositor managing @self
 */
GowlCompositor *
gowl_client_get_compositor(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), NULL);

	return self->compositor;
}

/**
 * gowl_client_get_mode_floated:
 * @self: a #GowlClient
 *
 * Whether a workspace mode floated @self -- the floating desktop -- as
 * opposed to it floating for a reason of its own (a dialog, a rule, the
 * user).  The compositor only carries the flag; the module that set it
 * reads it back to know which windows to tile again when the mode ends.
 *
 * Returns: %TRUE if a workspace mode floated the window
 */
gboolean
gowl_client_get_mode_floated(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), FALSE);

	return self->mode_floated;
}

/**
 * gowl_client_set_mode_floated:
 * @self: a #GowlClient
 * @mode_floated: %TRUE when a workspace mode has just floated @self,
 *   %FALSE when it gives the window back
 *
 * Marks or unmarks @self as floated by a workspace mode.  Only the flag
 * changes: floating and tiling are the caller's to do.  Kept on the
 * client so it follows the window across tags, outputs and config
 * reloads and is gone with it.
 */
void
gowl_client_set_mode_floated(
	GowlClient *self,
	gboolean    mode_floated
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	self->mode_floated = mode_floated ? TRUE : FALSE;
}

/**
 * gowl_client_get_decoration_top:
 * @self: a #GowlClient
 *
 * Returns: the pixels kept at the top of the frame for a module's
 *   decoration (a title bar), 0 for none
 */
gint
gowl_client_get_decoration_top(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), 0);

	return self->deco_top;
}

/**
 * gowl_client_set_decoration_top:
 * @self: a #GowlClient
 * @pixels: the space to keep at the top of the frame, 0 for none
 *
 * Keeps @pixels at the top of the frame, inside the border, for a
 * decoration drawn there; the content is configured and placed below
 * it.  Only the number is stored -- the frame keeps its size, so the
 * caller re-places the window (gowl_compositor_place_client() with its
 * current geometry) for the content to move.  Negative values are
 * taken as 0.
 */
void
gowl_client_set_decoration_top(
	GowlClient *self,
	gint        pixels
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	self->deco_top = MAX(0, pixels);
}

/**
 * gowl_client_get_minimized:
 * @self: a #GowlClient
 *
 * Returns: %TRUE if the window is minimized (on no tag until restored)
 */
gboolean
gowl_client_get_minimized(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), FALSE);

	return self->isminimized;
}

/**
 * gowl_client_get_minimized_tags:
 * @self: a #GowlClient
 *
 * Returns: the tags a minimized window was on when it was minimized, 0
 *   for a window that is not minimized
 */
guint32
gowl_client_get_minimized_tags(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), 0);

	return self->isminimized ? self->minimized_tags : 0;
}

/**
 * gowl_client_get_title:
 * @self: a #GowlClient
 *
 * Returns the client window title.
 *
 * Returns: (transfer none) (nullable): the title string
 */
const gchar *
gowl_client_get_title(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), NULL);

	return self->title;
}

/**
 * gowl_client_set_title:
 * @self: a #GowlClient
 * @title: (nullable): the new title
 *
 * Sets the client title and emits "set-title".
 */
void
gowl_client_set_title(
	GowlClient  *self,
	const gchar *title
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	g_free(self->title);
	self->title = g_strdup(title);

	g_signal_emit(self, client_signals[SIGNAL_SET_TITLE], 0, self->title);
}

/**
 * gowl_client_get_app_id:
 * @self: a #GowlClient
 *
 * Returns the client application identifier.
 *
 * Returns: (transfer none) (nullable): the app_id string
 */
const gchar *
gowl_client_get_app_id(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), NULL);

	return self->app_id;
}

/**
 * gowl_client_set_app_id:
 * @self: a #GowlClient
 * @app_id: (nullable): the new app_id
 *
 * Sets the client app_id and emits "set-app-id".
 */
void
gowl_client_set_app_id(
	GowlClient  *self,
	const gchar *app_id
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	g_free(self->app_id);
	self->app_id = g_strdup(app_id);

	g_signal_emit(self, client_signals[SIGNAL_SET_APP_ID], 0, self->app_id);
}

/**
 * gowl_client_get_geometry:
 * @self: a #GowlClient
 * @x: (out) (nullable): return location for x
 * @y: (out) (nullable): return location for y
 * @width: (out) (nullable): return location for width
 * @height: (out) (nullable): return location for height
 *
 * Retrieves the current geometry of the client.
 */
void
gowl_client_get_geometry(
	GowlClient *self,
	gint       *x,
	gint       *y,
	gint       *width,
	gint       *height
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	if (x != NULL)
		*x = self->geom.x;
	if (y != NULL)
		*y = self->geom.y;
	if (width != NULL)
		*width = self->geom.width;
	if (height != NULL)
		*height = self->geom.height;
}

/**
 * gowl_client_set_geometry:
 * @self: a #GowlClient
 * @x: horizontal position
 * @y: vertical position
 * @width: width in pixels
 * @height: height in pixels
 *
 * Sets the geometry of the client.
 */
void
gowl_client_set_geometry(
	GowlClient *self,
	gint        x,
	gint        y,
	gint        width,
	gint        height
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	if (self->isoverlay)
		return;

	self->geom.x      = x;
	self->geom.y      = y;
	self->geom.width   = width;
	self->geom.height  = height;
}

/**
 * gowl_client_get_monitor:
 * @self: a #GowlClient
 *
 * Returns the monitor this client is assigned to.
 *
 * Returns: (transfer none) (nullable): a #GowlMonitor pointer, or %NULL
 */
gpointer
gowl_client_get_monitor(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), NULL);

	return (gpointer)self->mon;
}

/**
 * gowl_client_set_monitor:
 * @self: a #GowlClient
 * @monitor: (nullable): the #GowlMonitor to assign, or %NULL
 *
 * Assigns the client to a monitor.
 */
void
gowl_client_set_monitor(
	GowlClient *self,
	gpointer    monitor
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	if (self->isoverlay)
		return;

	self->mon = (GowlMonitor *)monitor;
}

/**
 * gowl_client_get_id:
 * @self: a #GowlClient
 *
 * Returns a unique identifier for this client.  The ID is assigned
 * at creation time from a monotonically increasing counter and is
 * never reused within the compositor session.
 *
 * Returns: the unique client ID
 */
guint
gowl_client_get_id(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), 0);

	return self->id;
}

/**
 * gowl_client_close:
 * @self: a #GowlClient
 *
 * The compositor's client-close-request signal may veto this operation.
 * Otherwise sends a close request to the client's shell surface, over XDG or
 * XWayland as appropriate (see gowl_close_route_for()).  The client
 * may choose to ignore the request (e.g. to prompt the user about
 * unsaved changes).
 *
 * This is the ONLY place in the tree allowed to call
 * wlr_xdg_toplevel_send_close() / wlr_xwayland_surface_close();
 * `tests/test-close-guard.sh' enforces that.  Calling the XDG close
 * directly on a client that turns out to be an X11 window derefs a
 * %NULL toplevel inside wlroots and SIGSEGVs the compositor -- which
 * under `emacs --gowl' takes the user's whole session with it.
 */
void
gowl_client_close(GowlClient *self)
{
	gboolean has_xwayland;
	gboolean prevented = FALSE;

	g_return_if_fail(GOWL_IS_CLIENT(self));

	if (self->compositor != NULL) {
		g_signal_emit_by_name(self->compositor, "client-close-request",
		                      self, &prevented);
		if (prevented)
			return;
	}

	has_xwayland = FALSE;
#ifdef GOWL_HAVE_XWAYLAND
	has_xwayland = (self->xwayland_surface != NULL);
#endif

	switch (gowl_close_route_for(has_xwayland,
	                             self->xdg_toplevel != NULL)) {
#ifdef GOWL_HAVE_XWAYLAND
	case GOWL_CLOSE_ROUTE_XWAYLAND:
		wlr_xwayland_surface_close(self->xwayland_surface);
		break;
#else
	case GOWL_CLOSE_ROUTE_XWAYLAND:
		/* Unreachable: has_xwayland is hardcoded FALSE without
		 * XWayland support.  Listed so the switch stays
		 * exhaustive and -Wswitch stays quiet. */
		break;
#endif
	case GOWL_CLOSE_ROUTE_XDG:
		wlr_xdg_toplevel_send_close(self->xdg_toplevel);
		break;
	case GOWL_CLOSE_ROUTE_NONE:
		/* Between map and unmap -- nothing left to close. */
		break;
	}
}

/**
 * gowl_client_get_pid:
 * @self: a #GowlClient
 *
 * Returns the PID of the process that owns this client's Wayland
 * connection.  Uses wl_client_get_credentials() on the underlying
 * Wayland client resource.
 *
 * Returns: the process ID, or (pid_t)-1 if unavailable
 */
pid_t
gowl_client_get_pid(GowlClient *self)
{
	struct wl_client *wl_client;
	pid_t pid;

	g_return_val_if_fail(GOWL_IS_CLIENT(self), (pid_t)-1);

#ifdef GOWL_HAVE_XWAYLAND
	if (self->xwayland_surface != NULL)
		return self->xwayland_surface->pid;
#endif

	if (self->xdg_toplevel == NULL ||
	    self->xdg_toplevel->base == NULL ||
	    self->xdg_toplevel->base->resource == NULL)
		return (pid_t)-1;

	wl_client = wl_resource_get_client(self->xdg_toplevel->base->resource);
	if (wl_client == NULL)
		return (pid_t)-1;

	wl_client_get_credentials(wl_client, &pid, NULL, NULL);
	return pid;
}

/**
 * gowl_client_get_process_info:
 * @self: a #GowlClient
 *
 * Returns process information for the owning process by reading
 * /proc.  Returns %NULL if the PID is unavailable.
 *
 * Returns: (transfer full) (nullable): a #GowlProcessInfo
 */
GowlProcessInfo *
gowl_client_get_process_info(GowlClient *self)
{
	pid_t pid;

	g_return_val_if_fail(GOWL_IS_CLIENT(self), NULL);

	pid = gowl_client_get_pid(self);
	if (pid == (pid_t)-1)
		return NULL;

	return gowl_process_info_new(pid);
}

/**
 * gowl_client_get_wlr_surface:
 * @self: a #GowlClient
 *
 * Returns the underlying wlr_surface for this client.  The surface
 * is owned by wlroots and must not be freed by the caller.
 *
 * Returns: (transfer none) (nullable): the wlr_surface, or %NULL
 */
struct wlr_surface *
gowl_client_get_wlr_surface(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), NULL);

#ifdef GOWL_HAVE_XWAYLAND
	if (self->xwayland_surface != NULL)
		return self->xwayland_surface->surface;
#endif

	if (self->xdg_toplevel == NULL ||
	    self->xdg_toplevel->base == NULL)
		return NULL;

	return self->xdg_toplevel->base->surface;
}

struct wlr_scene_tree *
gowl_client_get_scene(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), NULL);
	return self->scene;
}

/**
 * gowl_client_get_border_width:
 * @self: a #GowlClient
 *
 * Returns the border width in pixels.
 *
 * Returns: the border width
 */
guint
gowl_client_get_border_width(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), 0);

	return self->bw;
}

/**
 * gowl_client_set_border_width:
 * @self: a #GowlClient
 * @width: new border width in pixels
 *
 * Sets the border width and updates the border scene rects.
 */
void
gowl_client_set_border_width(
	GowlClient *self,
	guint       width
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	self->bw = width;

	/* Update scene rect sizes to match new border width. */
	if (self->border[0] != NULL) {
		gint w = self->geom.width;
		gint h = self->geom.height;

		/* top */
		wlr_scene_rect_set_size(self->border[0], w, width);
		/* bottom */
		wlr_scene_rect_set_size(self->border[1], w, width);
		wlr_scene_node_set_position(&self->border[1]->node,
		                            0, h - width);
		/* left */
		wlr_scene_rect_set_size(self->border[2], width,
		                        h - 2 * width);
		wlr_scene_node_set_position(&self->border[2]->node,
		                            0, width);
		/* right */
		wlr_scene_rect_set_size(self->border[3], width,
		                        h - 2 * width);
		wlr_scene_node_set_position(&self->border[3]->node,
		                            w - width, width);
	}
}

/**
 * gowl_client_set_visible:
 * @self: a #GowlClient
 * @visible: %TRUE to show, %FALSE to hide
 *
 * Shows or hides the client's scene node without destroying it.
 */
void
gowl_client_set_visible(
	GowlClient *self,
	gboolean    visible
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	/* An effect sheet holding this window down takes the change over
	 * and applies it when it goes (cmacs hiding an embedded window
	 * mid-transition must stay hidden afterwards). */
	if (gowl_fx_sheet_claim_visibility(self, visible))
		return;
	if (self->scene != NULL)
		wlr_scene_node_set_enabled(&self->scene->node, visible);
}

/**
 * gowl_client_get_embedded:
 */
gboolean
gowl_client_get_embedded(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), FALSE);
	return self->isembedded;
}

/**
 * gowl_client_set_embedded:
 */
void
gowl_client_set_embedded(
	GowlClient *self,
	gboolean    embedded
){
	gboolean was;

	g_return_if_fail(GOWL_IS_CLIENT(self));
	was = self->isembedded;
	self->isembedded = embedded ? TRUE : FALSE;

	/* A move or resize in progress lets go: the window's place is
	 * Emacs's from now on, and the grab would go on placing it until
	 * the button came up and then setmon() it onto an output.
	 * begin_interactive() refuses an embedded window; this is the same
	 * rule for one embedded mid-drag. */
	if (self->isembedded && !was && self->compositor != NULL)
		gowl_compositor_abandon_interactive(self->compositor, self);

	/* Embedding is usually decided after map (M-x gowl-embed-client,
	 * an xwidget view), and unembedding always is.  An embedded window
	 * is on no taskbar, screencast window list or IPC client list, so
	 * those follow the flag -- a taskbar entry left on an embedded
	 * window could fullscreen it over Emacs. */
	if (self->compositor != NULL && was != self->isembedded)
		gowl_foreign_toplevel_client_relist(self->compositor, self,
		                                    TRUE);
}

/* --- Alpha / opacity --- */

static void
set_opacity_iter(struct wlr_scene_buffer *buffer,
                 int sx, int sy, void *data)
{
	gfloat *alpha = (gfloat *)data;
	(void)sx;
	(void)sy;
	wlr_scene_buffer_set_opacity(buffer, *alpha);
}

/*
 * Pushes the composed opacity --- the client's own, times the
 * animation's --- down onto every buffer.
 */
static void
apply_alpha(GowlClient *self)
{
	gfloat effective;
	gfloat color[4];
	gint i;

	effective = self->alpha * self->effect_alpha;
	if (effective < 0.0f) effective = 0.0f;
	if (effective > 1.0f) effective = 1.0f;

	/* Walk only the client's own surface tree, not the full scene
	 * container.  The container (self->scene) may include reparented
	 * child clients (embedded apps) whose opacity is managed
	 * separately --- walking the container would overwrite their
	 * alpha. */
	if (self->scene_surface != NULL)
		wlr_scene_node_for_each_buffer(&self->scene_surface->node,
		                                set_opacity_iter, &effective);
	else if (self->scene != NULL)
		wlr_scene_node_for_each_buffer(&self->scene->node,
		                                set_opacity_iter, &effective);
	gowl_effects_alpha_changed(self, effective);
	for (i = 0; i < 4; i++)
		color[i] = self->border_color[i] * self->effect_alpha;
	for (i = 0; i < 4; i++) {
		if (self->border[i] != NULL)
			wlr_scene_rect_set_color(self->border[i], color);
	}

	/* Decorations are independent scene nodes. Repaint them with the
	 * composed opacity and provider's displayed geometry, including the
	 * final reset when an effect is disabled.  Not on a window mapped
	 * as an X11 override-redirect popup: it carries no frame, and a
	 * frame on one (SteamVR's vrmonitor got one) outlived the scene
	 * tree it hung from when the popup unmapped. */
	if (!gowl_effects_has_geometry(self) && !self->isunmanaged
	    && self->compositor != NULL
	    && self->compositor->module_mgr != NULL) {
		GowlClientDecorator *dec = gowl_module_manager_get_decorator(
			self->compositor->module_mgr);

		if (dec != NULL) {
			struct wlr_box box = gowl_effects_geometry(self);
			if (self->mon != NULL && !self->isfloating && !self->isfullscreen
			    && gowl_layout_allows_overflow(self->compositor, self->mon)) {
				struct wlr_box clipped;
				if (!wlr_box_intersection(&clipped, &box, &self->mon->w)) return;
				box = clipped;
			}
			gowl_client_decorator_render_decoration(dec, self,
				box.width, box.height, self->bw, color);
		}
	}
}

/**
 * gowl_client_get_alpha:
 */
gfloat
gowl_client_get_alpha(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), 1.0f);
	return self->alpha;
}

/**
 * gowl_client_set_effect_alpha:
 * @self: a #GowlClient
 * @alpha: an opacity multiplier, 0.0 to 1.0
 *
 * Sets a scene effect's opacity factor, which is multiplied with the
 * client's own opacity rather than replacing it.  Used by the open
 * fade; anything else setting a client's opacity is unaffected by it
 * and unaffected BY it.
 */
void
gowl_client_set_effect_alpha(
	GowlClient *self,
	gfloat      alpha
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	if (alpha < 0.0f) alpha = 0.0f;
	if (alpha > 1.0f) alpha = 1.0f;

	self->effect_alpha = alpha;
	apply_alpha(self);
}

/* Preserve the existing C/GI entry point while scene effects share
 * the generic opacity multiplier. No animation engine lives here. */
void
gowl_client_set_anim_alpha(GowlClient *self, gfloat alpha)
{
	gowl_client_set_effect_alpha(self, alpha);
}

/**
 * gowl_client_get_pinned_alpha:
 */
gfloat
gowl_client_get_pinned_alpha(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), 0.0f);

	return self->pinned_alpha;
}

/**
 * gowl_client_set_pinned_alpha:
 */
void
gowl_client_set_pinned_alpha(
	GowlClient *self,
	gfloat      alpha
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	/* Zero (or less) is "not pinned": a pinned fully transparent
	 * window is not something anybody asks for, and the zero reading
	 * keeps a freshly zeroed client unpinned for free. */
	if (alpha <= 0.0f) {
		self->pinned_alpha = 0.0f;
		return;
	}
	if (alpha > 1.0f)
		alpha = 1.0f;
	self->pinned_alpha = alpha;
	gowl_client_set_alpha(self, alpha);
}

/**
 * gowl_client_focus_alpha:
 */
gfloat
gowl_client_focus_alpha(
	GowlClient *self,
	gboolean    focused,
	gfloat      focused_alpha,
	gfloat      unfocused_alpha
){
	g_return_val_if_fail(GOWL_IS_CLIENT(self), focused_alpha);

	if (self->pinned_alpha > 0.0f)
		return self->pinned_alpha;
	return focused ? focused_alpha : unfocused_alpha;
}

/**
 * gowl_client_set_alpha:
 */
void
gowl_client_set_alpha(
	GowlClient *self,
	gfloat      alpha
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	if (alpha < 0.0f) alpha = 0.0f;
	if (alpha > 1.0f) alpha = 1.0f;

	self->alpha = alpha;
	apply_alpha(self);
}

/**
 * gowl_client_set_rule_overrides:
 *
 * Stashes initial-placement overrides for on_client_map() to
 * consume after the client-pre-map signal handlers run.  The
 * compositor clears these fields after reading them, so this
 * setter is only meaningful when called from a client-pre-map
 * handler on a client that has not yet been placed.
 */
void
gowl_client_set_rule_overrides(
	GowlClient *self,
	guint32     tags,
	gint        monitor,
	gboolean    geom_set
){
	g_return_if_fail(GOWL_IS_CLIENT(self));

	self->pending_rule_tags     = tags;
	self->pending_rule_monitor  = monitor;
	self->pending_rule_geom_set = geom_set;
}

/* -------------------------------------------------------------------
 * Mirror views.  Implementation delegates the wlroots plumbing to
 * gowl-mirror.c via two private helpers:
 *   _gowl_mirror_new_for_client()      — constructs a GowlMirror
 *                                        bound to the given scene
 *                                        tree and surface.
 *   _gowl_mirror_update_geometry()     — move/resize.
 *   _gowl_mirror_detach_from_client()  — drop listeners before the
 *                                        client's surface is freed.
 * ------------------------------------------------------------------- */

extern GowlMirror *_gowl_mirror_new_for_client(GowlClient            *client,
                                                struct wlr_scene_tree *parent,
                                                struct wlr_surface    *surface,
                                                guint64                view_id,
                                                gint                   x,
                                                gint                   y,
                                                gint                   w,
                                                gint                   h);

extern void _gowl_mirror_update_geometry(GowlMirror *self,
                                          gint        x,
                                          gint        y,
                                          gint        w,
                                          gint        h);

GowlMirror *
gowl_client_add_mirror(GowlClient *self,
                        gint        x,
                        gint        y,
                        gint        w,
                        gint        h)
{
	GowlMirror            *mirror;
	struct wlr_scene_tree *parent;
	struct wlr_surface    *surface;

	g_return_val_if_fail(GOWL_IS_CLIENT(self), NULL);
	g_return_val_if_fail(self->compositor != NULL, NULL);
	/* No toplevel: an X11 window, or one already destroyed that a
	 * reference kept alive.  Nothing to mirror, and not a caller's
	 * error worth a critical -- it can lose that race innocently. */
	if (self->xdg_toplevel == NULL || self->xdg_toplevel->base == NULL)
		return NULL;

	/* Mirror scene node lives on the overlay layer so it floats
	 * above tiled clients, matching emskin's behaviour when the
	 * same client is shown in multiple Emacs windows. */
	parent = self->compositor->layers[GOWL_SCENE_LAYER_OVERLAY];
	surface = self->xdg_toplevel->base->surface;

	mirror = _gowl_mirror_new_for_client(self,
	                                      parent,
	                                      surface,
	                                      self->next_mirror_id++,
	                                      x, y, w, h);
	if (mirror == NULL)
		return NULL;

	self->mirrors = g_list_append(self->mirrors, g_object_ref(mirror));

	g_signal_emit(self, client_signals[SIGNAL_MIRROR_ADDED], 0, mirror);

	/* Drop the factory reference — the client's GList now holds
	 * the strong ref, and callers get a borrowed pointer. */
	g_object_unref(mirror);
	return mirror;
}

void
gowl_client_update_mirror(GowlClient *self,
                           GowlMirror *mirror,
                           gint        x,
                           gint        y,
                           gint        w,
                           gint        h)
{
	g_return_if_fail(GOWL_IS_CLIENT(self));
	g_return_if_fail(GOWL_IS_MIRROR(mirror));

	if (g_list_find(self->mirrors, mirror) == NULL)
		return;

	_gowl_mirror_update_geometry(mirror, x, y, w, h);
}

void
gowl_client_remove_mirror(GowlClient *self,
                           GowlMirror *mirror)
{
	GList *link;

	g_return_if_fail(GOWL_IS_CLIENT(self));
	g_return_if_fail(GOWL_IS_MIRROR(mirror));

	link = g_list_find(self->mirrors, mirror);
	if (link == NULL)
		return;

	/* Emit before teardown so listeners see a live GObject. */
	g_signal_emit(self, client_signals[SIGNAL_MIRROR_REMOVED],
	              0, mirror);

	_gowl_mirror_detach_from_client(mirror);

	self->mirrors = g_list_delete_link(self->mirrors, link);
	g_object_unref(mirror);
}

GList *
gowl_client_list_mirrors(GowlClient *self)
{
	g_return_val_if_fail(GOWL_IS_CLIENT(self), NULL);

	return g_list_copy(self->mirrors);
}
