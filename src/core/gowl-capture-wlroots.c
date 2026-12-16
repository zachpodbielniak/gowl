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
 * GowlCaptureWlroots -- the wlroots-backed GowlCaptureProvider.
 *
 * Monitor capture (always): wlr-screencopy + the output image-capture
 * source manager.  Works on every supported wlroots (>= 0.19).
 *
 * Window capture (wlroots >= 0.20 only, GOWL_HAVE_CAPTURE_WINDOW): the
 * ext-image-copy-capture + ext-foreign-toplevel-list stack plus the
 * foreign-toplevel image-capture-source manager that bridges a window's
 * scene tree to a capture source.  This is the protocol set
 * xdg-desktop-portal-wlr 0.8.2 needs to enumerate and capture individual
 * windows (the "use system window capture" option).  On 0.19 these
 * functions do not exist in libwlroots, so the whole window path is
 * compiled out and the provider simply reports MONITOR-only.
 *
 * The window path keeps a hash table mapping each GowlClient to its
 * wlr_ext_foreign_toplevel_handle_v1.  Handles are created on map,
 * updated on title/app_id change, and destroyed on unmap.  When a client
 * requests to capture a toplevel, we look up the owning client's scene
 * tree and hand wlroots a scene-node capture source for it.
 *
 * Window sources are GATED.  The client never holds the scene-node
 * source itself: it holds a small source of ours (CaptureGate) that
 * forwards start/stop/frames/copies to the scene-node source.  A
 * scene-node source renders the window's own scene tree, so it goes on
 * showing the window after the session locks and the lock hides it --
 * and wlroots gives a compositor no way to end one short of destroying
 * the window's tree.  A source we own we can end: finishing it emits
 * its destroy signal, on which wlroots stops every session on it (the
 * client gets `stopped', a frame in flight fails with `stopped').  So
 * locking ends every gate (gowl_capture_wlroots_stop_window_captures,
 * called from gowl_compositor_notify_lock_state, which every lock route
 * goes through) and a share started before the lock goes dark at the
 * lock instead of streaming the hidden window behind it.
 */

#include "gowl-capture-wlroots.h"
#include "gowl-core-private.h"
#include "gowl-wlroots-compat.h"
#include "core/gowl-client.h"

#include <stdlib.h>
#include <string.h>

#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>

#if GOWL_HAVE_CAPTURE_WINDOW
#include <wlr/interfaces/wlr_ext_image_capture_source_v1.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#endif

struct _GowlCaptureWlroots {
	GObject parent_instance;

	/* Borrowed: the compositor owns us. */
	GowlCompositor *compositor;

#if GOWL_HAVE_CAPTURE_WINDOW
	struct wlr_ext_foreign_toplevel_list_v1               *toplevel_list;
	struct wlr_ext_image_copy_capture_manager_v1          *copy_capture;
	struct wlr_ext_output_image_capture_source_manager_v1 *output_source;
	struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1
	                                                      *toplevel_source;

	struct wl_listener toplevel_capture_request;

	/* GowlClient* -> struct wlr_ext_foreign_toplevel_handle_v1* */
	GHashTable *handles;

	/* CaptureGate*: every window source handed to a client and not yet
	 * ended.  Owned here; see the gate section below. */
	GList *gates;
#endif
};

static void gowl_capture_wlroots_iface_init(GowlCaptureProviderInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlCaptureWlroots, gowl_capture_wlroots, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_CAPTURE_PROVIDER,
	                      gowl_capture_wlroots_iface_init))

/* ------------------------------------------------------------------ *
 * Window-capture machinery (wlroots >= 0.20)
 * ------------------------------------------------------------------ */
#if GOWL_HAVE_CAPTURE_WINDOW

/* ------------------------------------------------------------------ *
 * Capture gates: window sources the compositor can end
 * ------------------------------------------------------------------ */

/*
 * A window capture source as the client sees it.  Every call wlroots'
 * image-copy-capture session makes on it is forwarded to @inner, the
 * scene-node source that does the rendering, and @inner's frames and
 * constraint changes are re-emitted on @base.  The gate exists so that
 * gowl owns the object the sessions are attached to, and can therefore
 * end them (see the file comment).
 */
typedef struct {
	struct wlr_ext_image_capture_source_v1  base;

	/* The scene-node source.  NULL once it has gone (its window's tree
	 * was destroyed), which ends the gate in the same turn. */
	struct wlr_ext_image_capture_source_v1 *inner;

	/* Borrowed: the provider owns the gate. */
	GowlCaptureWlroots *owner;

	/* start() calls forwarded to @inner and not yet balanced by a
	 * stop(): the scene-node source counts its starts, and one left
	 * standing would keep it rendering the window for nobody. */
	gint started;

	struct wl_listener inner_destroy;
	struct wl_listener inner_constraints;
	struct wl_listener inner_frame;
} CaptureGate;

static void gate_end(CaptureGate *gate);

/*
 * Copy @inner's buffer constraints onto the gate.  The gate's own copies
 * are freed by wlr_ext_image_capture_source_v1_finish(), so they are
 * deep copies, never @inner's arrays.
 */
static void
gate_sync_constraints(CaptureGate *gate)
{
	struct wlr_ext_image_capture_source_v1 *in = gate->inner;
	size_t i, j;

	if (in == NULL)
		return;

	gate->base.width  = in->width;
	gate->base.height = in->height;

	/* SHM formats. */
	free(gate->base.shm_formats);
	gate->base.shm_formats = NULL;
	gate->base.shm_formats_len = 0;
	if (in->shm_formats_len > 0 && in->shm_formats != NULL) {
		/* malloc'd, not g_malloc'd: wlroots free()s it. */
		gate->base.shm_formats = calloc(in->shm_formats_len,
		                                sizeof(*in->shm_formats));
		if (gate->base.shm_formats != NULL) {
			memcpy(gate->base.shm_formats, in->shm_formats,
			       in->shm_formats_len * sizeof(*in->shm_formats));
			gate->base.shm_formats_len = in->shm_formats_len;
		}
	}

	/* DMA-BUF device and formats, format by format and modifier by
	 * modifier (wlroots has no public set copy). */
	gate->base.dmabuf_device = in->dmabuf_device;
	wlr_drm_format_set_finish(&gate->base.dmabuf_formats);
	memset(&gate->base.dmabuf_formats, 0, sizeof(gate->base.dmabuf_formats));
	for (i = 0; i < in->dmabuf_formats.len; i++) {
		const struct wlr_drm_format *fmt = &in->dmabuf_formats.formats[i];

		for (j = 0; j < fmt->len; j++)
			wlr_drm_format_set_add(&gate->base.dmabuf_formats,
			                       fmt->format, fmt->modifiers[j]);
	}
}

static void
gate_start(struct wlr_ext_image_capture_source_v1 *base, bool with_cursors)
{
	CaptureGate *gate = wl_container_of(base, gate, base);

	if (gate->inner == NULL || gate->inner->impl->start == NULL)
		return;
	gate->started++;
	gate->inner->impl->start(gate->inner, with_cursors);
}

static void
gate_stop(struct wlr_ext_image_capture_source_v1 *base)
{
	CaptureGate *gate = wl_container_of(base, gate, base);

	if (gate->inner == NULL || gate->started <= 0)
		return;
	gate->started--;
	if (gate->inner->impl->stop != NULL)
		gate->inner->impl->stop(gate->inner);
}

static void
gate_request_frame(struct wlr_ext_image_capture_source_v1 *base,
                   bool schedule_frame)
{
	CaptureGate *gate = wl_container_of(base, gate, base);

	if (gate->inner != NULL && gate->inner->impl->request_frame != NULL)
		gate->inner->impl->request_frame(gate->inner, schedule_frame);
}

/*
 * The session hands back the very event pointer gate_on_inner_frame()
 * re-emitted, which is @inner's own (the scene-node source recovers its
 * buffer from it with wl_container_of), so it is passed through as is.
 */
static void
gate_copy_frame(struct wlr_ext_image_capture_source_v1 *base,
                struct wlr_ext_image_copy_capture_frame_v1 *frame,
                struct wlr_ext_image_capture_source_v1_frame_event *event)
{
	CaptureGate *gate = wl_container_of(base, gate, base);

	if (gate->inner != NULL && gate->inner->impl->copy_frame != NULL)
		gate->inner->impl->copy_frame(gate->inner, frame, event);
}

static const struct wlr_ext_image_capture_source_v1_interface gate_impl = {
	.start         = gate_start,
	.stop          = gate_stop,
	.request_frame = gate_request_frame,
	.copy_frame    = gate_copy_frame,
};

static void
gate_on_inner_frame(struct wl_listener *listener, void *data)
{
	CaptureGate *gate = wl_container_of(listener, gate, inner_frame);

	wl_signal_emit_mutable(&gate->base.events.frame, data);
}

static void
gate_on_inner_constraints(struct wl_listener *listener, void *data)
{
	CaptureGate *gate = wl_container_of(listener, gate, inner_constraints);

	(void)data;
	gate_sync_constraints(gate);
	wl_signal_emit_mutable(&gate->base.events.constraints_update, NULL);
}

/*
 * The scene-node source is going (its window's tree was destroyed).
 * Our listeners on it must be off before its finish() returns -- it
 * asserts its signals are empty -- and nothing may be forwarded to it
 * from here on, so @inner is cleared before the gate ends.
 */
static void
gate_on_inner_destroy(struct wl_listener *listener, void *data)
{
	CaptureGate *gate = wl_container_of(listener, gate, inner_destroy);

	(void)data;
	wl_list_remove(&gate->inner_destroy.link);
	wl_list_remove(&gate->inner_constraints.link);
	wl_list_remove(&gate->inner_frame.link);
	wl_list_init(&gate->inner_destroy.link);
	wl_list_init(&gate->inner_constraints.link);
	wl_list_init(&gate->inner_frame.link);
	gate->inner = NULL;
	gate->started = 0;
	gate_end(gate);
}

/*
 * Wrap @inner in a new gate the provider tracks.  Returns NULL on
 * allocation failure (the caller then refuses the request).
 */
static CaptureGate *
gate_new(GowlCaptureWlroots *self, struct wlr_ext_image_capture_source_v1 *inner)
{
	CaptureGate *gate;

	gate = g_try_new0(CaptureGate, 1);
	if (gate == NULL)
		return NULL;

	wlr_ext_image_capture_source_v1_init(&gate->base, &gate_impl);
	gate->inner = inner;
	gate->owner = self;

	gate->inner_destroy.notify = gate_on_inner_destroy;
	wl_signal_add(&inner->events.destroy, &gate->inner_destroy);
	gate->inner_constraints.notify = gate_on_inner_constraints;
	wl_signal_add(&inner->events.constraints_update, &gate->inner_constraints);
	gate->inner_frame.notify = gate_on_inner_frame;
	wl_signal_add(&inner->events.frame, &gate->inner_frame);

	gate_sync_constraints(gate);
	self->gates = g_list_prepend(self->gates, gate);
	return gate;
}

/*
 * End a gate.  finish() emits the gate's destroy signal, on which
 * wlroots destroys every session attached to it: each one fails a frame
 * in flight with `stopped', calls our stop() (balancing its start on
 * @inner), and sends the client `stopped'.  Source resources the client
 * still holds are made inert, so a session created from one later is
 * stopped at once.
 *
 * The scene-node source itself is left to wlroots: it has no public
 * destroy and lives until its window's tree goes.  With every start
 * balanced it has disabled its output and renders nothing.
 */
static void
gate_end(CaptureGate *gate)
{
	GowlCaptureWlroots *self = gate->owner;

	self->gates = g_list_remove(self->gates, gate);

	wlr_ext_image_capture_source_v1_finish(&gate->base);

	/* Defensive: every session balanced its start in finish(). */
	while (gate->inner != NULL && gate->started > 0)
		gate_stop(&gate->base);

	if (gate->inner != NULL) {
		wl_list_remove(&gate->inner_destroy.link);
		wl_list_remove(&gate->inner_constraints.link);
		wl_list_remove(&gate->inner_frame.link);
	}
	g_free(gate);
}

/*
 * End every gate, i.e. every window capture source a client holds.
 * Returns how many there were.
 */
static guint
gates_end_all(GowlCaptureWlroots *self)
{
	guint n = 0;

	while (self->gates != NULL) {
		gate_end((CaptureGate *)self->gates->data);
		n++;
	}
	return n;
}

/*
 * A client asked to capture a specific toplevel.  Find the GowlClient
 * whose foreign-toplevel handle matches the request, build a capture
 * source from that client's scene tree, and accept.  If we cannot
 * resolve it, leave the request unaccepted (wlroots replies with a
 * stopped source to the client).
 */
static void
on_toplevel_capture_request(struct wl_listener *listener, void *data)
{
	GowlCaptureWlroots *self;
	struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request
		*request;
	GHashTableIter iter;
	gpointer key, value;
	GowlClient *client = NULL;

	self = wl_container_of(listener, self, toplevel_capture_request);
	request = data;

	/* Not while the session is locked: a window source renders the
	 * window's own scene tree, past the lock screen, so a capture
	 * started now would show what the lock hides.  (One started before
	 * the lock was ended by it: gowl_capture_wlroots_stop_window_captures.) */
	if (self->compositor != NULL && self->compositor->locked) {
		g_debug("capture: window capture refused while locked");
		goto refuse;
	}

	/* Reverse-map the requested handle back to its GowlClient. */
	g_hash_table_iter_init(&iter, self->handles);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		if (value == request->toplevel_handle) {
			client = (GowlClient *)key;
			break;
		}
	}

	if (client != NULL) {
		struct wlr_scene_tree *tree = gowl_client_get_scene(client);
		if (tree != NULL && self->compositor != NULL) {
			struct wlr_ext_image_capture_source_v1 *source;

			source = wlr_ext_image_capture_source_v1_create_with_scene_node(
				&tree->node,
				self->compositor->event_loop,
				self->compositor->allocator,
				self->compositor->renderer);
			if (source != NULL) {
				CaptureGate *gate = gate_new(self, source);

				/* On failure the scene-node source is left to
				 * wlroots, which ends it with the window. */
				if (gate != NULL) {
					if (!wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
						request, &gate->base))
						gate_end(gate);
					return;
				}
			}
		}
	}

	g_debug("capture: could not resolve toplevel capture request");

refuse:
	/*
	 * The request carries a new_id the client is already using, so it
	 * must get SOME object: left unanswered, the id never exists, and
	 * the client's next request on it (the portal's create_session) is
	 * a protocol error that disconnects the client.  Accepting with no
	 * source makes an inert one, and a session on an inert source is
	 * told `stopped' at once -- the refusal the client can understand.
	 */
	wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
		request, NULL);
}

/* Create (or refresh) the foreign-toplevel handle for a client. */
static void
window_add(GowlCaptureWlroots *self, GowlClient *client)
{
	struct wlr_ext_foreign_toplevel_handle_v1_state state;
	struct wlr_ext_foreign_toplevel_handle_v1 *handle;

	if (self->toplevel_list == NULL || client == NULL)
		return;
	if (g_hash_table_contains(self->handles, client))
		return;

	state.title  = gowl_client_get_title(client);
	state.app_id = gowl_client_get_app_id(client);

	handle = wlr_ext_foreign_toplevel_handle_v1_create(
		self->toplevel_list, &state);
	if (handle == NULL)
		return;

	g_hash_table_insert(self->handles, client, handle);
}

static void
window_update(GowlCaptureWlroots *self, GowlClient *client)
{
	struct wlr_ext_foreign_toplevel_handle_v1 *handle;
	struct wlr_ext_foreign_toplevel_handle_v1_state state;

	if (client == NULL)
		return;

	handle = g_hash_table_lookup(self->handles, client);
	if (handle == NULL) {
		/* Not yet tracked (e.g. title set before map finished); add. */
		window_add(self, client);
		return;
	}

	state.title  = gowl_client_get_title(client);
	state.app_id = gowl_client_get_app_id(client);
	wlr_ext_foreign_toplevel_handle_v1_update_state(handle, &state);
}

static void
window_remove(GowlCaptureWlroots *self, GowlClient *client)
{
	struct wlr_ext_foreign_toplevel_handle_v1 *handle;

	if (client == NULL)
		return;

	handle = g_hash_table_lookup(self->handles, client);
	if (handle != NULL) {
		wlr_ext_foreign_toplevel_handle_v1_destroy(handle);
		g_hash_table_remove(self->handles, client);
	}
}

#endif /* GOWL_HAVE_CAPTURE_WINDOW */

/* ------------------------------------------------------------------ *
 * GowlCaptureProvider implementation
 * ------------------------------------------------------------------ */

static GowlCaptureCapability
impl_get_capabilities(GowlCaptureProvider *provider)
{
	(void)provider;
#if GOWL_HAVE_CAPTURE_WINDOW
	return GOWL_CAPTURE_CAP_MONITOR | GOWL_CAPTURE_CAP_WINDOW;
#else
	return GOWL_CAPTURE_CAP_MONITOR;
#endif
}

static gboolean
impl_create_globals(GowlCaptureProvider *provider, gpointer display)
{
	struct wl_display *wl_display = display;
#if GOWL_HAVE_CAPTURE_WINDOW
	GowlCaptureWlroots *self = GOWL_CAPTURE_WLROOTS(provider);
#else
	(void)provider;
#endif

	g_return_val_if_fail(wl_display != NULL, FALSE);

	/* Monitor capture: always.  wlr-screencopy is the legacy path
	 * (still used by older portal backends and grim); the output
	 * image-capture source manager is the modern path. */
	wlr_screencopy_manager_v1_create(wl_display);
	wlr_ext_output_image_capture_source_manager_v1_create(wl_display, 1);

#if GOWL_HAVE_CAPTURE_WINDOW
	/* Window capture: enumerate toplevels + the image-copy-capture
	 * manager + the foreign-toplevel source bridge. */
	self->toplevel_list =
		wlr_ext_foreign_toplevel_list_v1_create(wl_display, 1);
	self->copy_capture =
		wlr_ext_image_copy_capture_manager_v1_create(wl_display, 1);
	self->toplevel_source =
		wlr_ext_foreign_toplevel_image_capture_source_manager_v1_create(
			wl_display, 1);

	if (self->toplevel_source != NULL) {
		self->toplevel_capture_request.notify =
			on_toplevel_capture_request;
		wl_signal_add(&self->toplevel_source->events.new_request,
		              &self->toplevel_capture_request);
	}
#endif

	return TRUE;
}

static GList *
impl_list_sources(GowlCaptureProvider *provider)
{
	GowlCaptureWlroots *self = GOWL_CAPTURE_WLROOTS(provider);
	GList *sources = NULL;
	GList *l;

	if (self->compositor == NULL)
		return NULL;

	/* Monitors: one source per output. */
	for (l = self->compositor->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;
		const gchar *name;

		if (m->wlr_output == NULL)
			continue;
		name = gowl_monitor_get_name(m);
		sources = g_list_prepend(sources,
			gowl_capture_source_new(GOWL_CAPTURE_SOURCE_MONITOR,
			                        name, name, NULL));
	}

#if GOWL_HAVE_CAPTURE_WINDOW
	/* Windows: one source per tracked toplevel. */
	{
		GHashTableIter iter;
		gpointer key, value;

		g_hash_table_iter_init(&iter, self->handles);
		while (g_hash_table_iter_next(&iter, &key, &value)) {
			GowlClient *c = (GowlClient *)key;
			struct wlr_ext_foreign_toplevel_handle_v1 *h = value;

			sources = g_list_prepend(sources,
				gowl_capture_source_new(
					GOWL_CAPTURE_SOURCE_WINDOW,
					h->identifier,
					gowl_client_get_title(c),
					gowl_client_get_app_id(c)));
		}
	}
#endif

	return g_list_reverse(sources);
}

static void
impl_add_window(GowlCaptureProvider *provider, gpointer client)
{
#if GOWL_HAVE_CAPTURE_WINDOW
	GowlCaptureWlroots *self = GOWL_CAPTURE_WLROOTS(provider);
	GowlClient *c = client;

	if (c == NULL)
		return;
	window_add(self, c);

	{
		GowlCaptureSource *src = gowl_capture_source_new(
			GOWL_CAPTURE_SOURCE_WINDOW, NULL,
			gowl_client_get_title(c), gowl_client_get_app_id(c));
		g_signal_emit_by_name(provider, "source-added", src);
		gowl_capture_source_free(src);
	}
#else
	(void)provider;
	(void)client;
#endif
}

static void
impl_remove_window(GowlCaptureProvider *provider, gpointer client)
{
#if GOWL_HAVE_CAPTURE_WINDOW
	GowlCaptureWlroots *self = GOWL_CAPTURE_WLROOTS(provider);
	GowlClient *c = client;

	if (c == NULL || !g_hash_table_contains(self->handles, c))
		return;

	{
		GowlCaptureSource *src = gowl_capture_source_new(
			GOWL_CAPTURE_SOURCE_WINDOW, NULL,
			gowl_client_get_title(c), gowl_client_get_app_id(c));
		g_signal_emit_by_name(provider, "source-removed", src);
		gowl_capture_source_free(src);
	}

	window_remove(self, c);
#else
	(void)provider;
	(void)client;
#endif
}

static void
impl_update_window(GowlCaptureProvider *provider, gpointer client)
{
#if GOWL_HAVE_CAPTURE_WINDOW
	window_update(GOWL_CAPTURE_WLROOTS(provider), client);
#else
	(void)provider;
	(void)client;
#endif
}

static void
gowl_capture_wlroots_iface_init(GowlCaptureProviderInterface *iface)
{
	iface->get_capabilities = impl_get_capabilities;
	iface->create_globals   = impl_create_globals;
	iface->list_sources     = impl_list_sources;
	iface->add_window       = impl_add_window;
	iface->remove_window    = impl_remove_window;
	iface->update_window    = impl_update_window;
}

/* ------------------------------------------------------------------ *
 * GObject lifecycle
 * ------------------------------------------------------------------ */

static void
gowl_capture_wlroots_finalize(GObject *object)
{
#if GOWL_HAVE_CAPTURE_WINDOW
	GowlCaptureWlroots *self = GOWL_CAPTURE_WLROOTS(object);

	/* End the gates while their scene-node sources still exist: a gate
	 * outliving us would keep listeners on them that nothing removes. */
	gates_end_all(self);

	/* Handles are owned by wlroots and torn down with the display; we
	 * just drop our tracking table. */
	if (self->handles != NULL) {
		g_hash_table_destroy(self->handles);
		self->handles = NULL;
	}

	/* The capture-request listener is NOT taken off for us when the
	 * manager's global goes: wlroots asserts that the signal has no
	 * listeners left, and the abort takes the session with it.  The
	 * compositor drops us in its dispose, while the display and this
	 * manager still exist, so this is the moment.  The link is NULL if
	 * impl_create_globals() never ran, as GObject zeroes the instance. */
	if (self->toplevel_capture_request.link.next != NULL) {
		wl_list_remove(&self->toplevel_capture_request.link);
		wl_list_init(&self->toplevel_capture_request.link);
	}
#endif

	G_OBJECT_CLASS(gowl_capture_wlroots_parent_class)->finalize(object);
}

static void
gowl_capture_wlroots_class_init(GowlCaptureWlrootsClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = gowl_capture_wlroots_finalize;
}

static void
gowl_capture_wlroots_init(GowlCaptureWlroots *self)
{
#if GOWL_HAVE_CAPTURE_WINDOW
	self->handles = g_hash_table_new(g_direct_hash, g_direct_equal);
#else
	(void)self;
#endif
}

GowlCaptureProvider *
gowl_capture_wlroots_new(gpointer compositor)
{
	GowlCaptureWlroots *self;

	self = g_object_new(GOWL_TYPE_CAPTURE_WLROOTS, NULL);
	self->compositor = (GowlCompositor *)compositor;

	return GOWL_CAPTURE_PROVIDER(self);
}

/**
 * gowl_capture_wlroots_stop_window_captures:
 * @self: a #GowlCaptureWlroots
 *
 * Ends every window capture source a client holds: every session on
 * one is told `stopped' and a frame in flight fails.  Monitor captures
 * are untouched -- they capture the output, which shows the lock.
 *
 * Returns: how many window sources were ended (0 when built against
 *          wlroots without window capture).
 */
guint
gowl_capture_wlroots_stop_window_captures(GowlCaptureWlroots *self)
{
	g_return_val_if_fail(GOWL_IS_CAPTURE_WLROOTS(self), 0);

#if GOWL_HAVE_CAPTURE_WINDOW
	return gates_end_all(self);
#else
	return 0;
#endif
}

/**
 * gowl_capture_wlroots_get_n_window_captures:
 * @self: a #GowlCaptureWlroots
 *
 * Returns: how many window capture sources clients hold right now.
 */
guint
gowl_capture_wlroots_get_n_window_captures(GowlCaptureWlroots *self)
{
	g_return_val_if_fail(GOWL_IS_CAPTURE_WLROOTS(self), 0);

#if GOWL_HAVE_CAPTURE_WINDOW
	return g_list_length(self->gates);
#else
	return 0;
#endif
}
