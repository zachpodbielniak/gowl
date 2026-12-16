/* test-capture-lock.c -- a window share does not outlive the lock
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A window capture (ext-image-copy-capture of one toplevel, which is
 * what a ScreenCast portal "share this window" is) renders the window's
 * own scene tree.  The lock hides the window on screen and nothing
 * else, so a share started before the lock went on streaming the window
 * behind it: a Zoom call kept showing what the lock was there to hide.
 * wlroots gives a compositor no call that ends a capture session, so
 * gowl hands clients a source of its own that wraps the scene-node one
 * and ends it at the lock, on which wlroots stops every session on it.
 *
 * So: a real headless compositor, and a real client on another thread
 * that does what xdg-desktop-portal-wlr does -- maps a window (here its
 * own), finds its foreign-toplevel handle, makes a capture source and a
 * session from it, and captures frames.  Then:
 *
 *   /capture-lock/stopped-by-lock     the session is told `stopped' and
 *                                     the frame in flight fails; no
 *                                     frame is delivered after the lock.
 *   /capture-lock/refused-while-locked a capture asked for under the
 *                                     lock gets a stopped session -- and
 *                                     not a protocol error, which is
 *                                     what an unanswered request was.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>

#include "xdg-shell-client-protocol.h"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "core/gowl-capture-wlroots.h"
#include "gowl-wlroots-compat.h"

#define TEST_APP_ID "gowl.test.CaptureLock"

/* ── The client ──────────────────────────────────────────────────── */

/* One capture: a source, its session, and the frame in flight. */
typedef struct {
	struct ext_image_capture_source_v1       *source;
	struct ext_image_copy_capture_session_v1 *session;
	struct ext_image_copy_capture_frame_v1   *frame;
	struct wl_buffer                         *buffer;
	guint32 width, height, shm_format;
	gboolean have_format;
} Capture;

typedef struct {
	const gchar *socket;

	struct wl_display    *display;
	struct wl_registry   *registry;
	struct wl_compositor *compositor;
	struct wl_shm        *shm;
	struct xdg_wm_base   *wm_base;
	struct ext_foreign_toplevel_list_v1 *toplevels;
	struct ext_foreign_toplevel_image_capture_source_manager_v1 *sources;
	struct ext_image_copy_capture_manager_v1 *copy;

	struct wl_surface   *surface;
	struct xdg_surface  *xdg_surface;
	struct xdg_toplevel *toplevel;
	gboolean             configured;

	/* Our own window's handle, once the list names it. */
	struct ext_foreign_toplevel_handle_v1 *handle;

	Capture first;   /* the share started before the lock */
	Capture second;  /* the one asked for under the lock */

	/* Written by the client thread, read by the test thread. */
	gint mapped;         /* the window has content */
	gint frames;         /* frames delivered on the first capture */
	gint first_stopped;  /* `stopped' on the first session */
	gint first_failed;   /* the frame in flight failed */
	gint fail_reason;
	gint second_stopped; /* `stopped' on the second session */
	gint protocol_error; /* the connection died */

	/* Written by the test thread. */
	gint want_first;
	gint want_second;
	gint stop;
} Client;

/* An XRGB/ARGB shm buffer of w x h, backed by an unlinked tmp file (no
 * memfd_create: that needs _GNU_SOURCE and this tree is gnu89). */
static struct wl_buffer *
make_buffer(Client *c, gint w, gint h, guint32 format, guint32 fill)
{
	g_autofree gchar *path = NULL;
	struct wl_shm_pool *pool;
	struct wl_buffer *buffer;
	gint stride = w * 4;
	gint size = stride * h;
	gint fd;
	guint32 *pixels;
	gint i;

	fd = g_file_open_tmp("gowl-capture-lock-XXXXXX", &path, NULL);
	if (fd < 0)
		return NULL;
	g_unlink(path);
	if (ftruncate(fd, size) != 0) {
		close(fd);
		return NULL;
	}
	pixels = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE,
	              MAP_SHARED, fd, 0);
	if (pixels == MAP_FAILED) {
		close(fd);
		return NULL;
	}
	for (i = 0; i < w * h; i++)
		pixels[i] = fill;
	munmap(pixels, (size_t)size);

	pool = wl_shm_create_pool(c->shm, fd, size);
	buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, format);
	wl_shm_pool_destroy(pool);
	close(fd);
	return buffer;
}

/* xdg-shell: ping, configure. */
static void
wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
	.ping = wm_base_ping,
};

static void
xdg_surface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
	Client *c = (Client *)data;

	xdg_surface_ack_configure(s, serial);
	c->configured = TRUE;
}

static const struct xdg_surface_listener xdg_surface_listener = {
	.configure = xdg_surface_configure,
};

static void
toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w,
                   int32_t h, struct wl_array *states)
{
	(void)data; (void)t; (void)w; (void)h; (void)states;
}

static void
toplevel_close(void *data, struct xdg_toplevel *t)
{
	(void)data; (void)t;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close     = toplevel_close,
};

/* ext-foreign-toplevel-list: keep the handle whose app_id is ours. */
static void
handle_closed(void *data, struct ext_foreign_toplevel_handle_v1 *h)
{
	(void)data; (void)h;
}

static void
handle_done(void *data, struct ext_foreign_toplevel_handle_v1 *h)
{
	(void)data; (void)h;
}

static void
handle_title(void *data, struct ext_foreign_toplevel_handle_v1 *h,
             const char *title)
{
	(void)data; (void)h; (void)title;
}

static void
handle_app_id(void *data, struct ext_foreign_toplevel_handle_v1 *h,
              const char *app_id)
{
	Client *c = (Client *)data;

	if (c->handle == NULL && g_strcmp0(app_id, TEST_APP_ID) == 0)
		c->handle = h;
}

static void
handle_identifier(void *data, struct ext_foreign_toplevel_handle_v1 *h,
                  const char *identifier)
{
	(void)data; (void)h; (void)identifier;
}

static const struct ext_foreign_toplevel_handle_v1_listener handle_listener = {
	.closed     = handle_closed,
	.done       = handle_done,
	.title      = handle_title,
	.app_id     = handle_app_id,
	.identifier = handle_identifier,
};

static void
list_toplevel(void *data, struct ext_foreign_toplevel_list_v1 *list,
              struct ext_foreign_toplevel_handle_v1 *h)
{
	(void)list;
	ext_foreign_toplevel_handle_v1_add_listener(h, &handle_listener, data);
}

static void
list_finished(void *data, struct ext_foreign_toplevel_list_v1 *list)
{
	(void)data; (void)list;
}

static const struct ext_foreign_toplevel_list_v1_listener list_listener = {
	.toplevel = list_toplevel,
	.finished = list_finished,
};

/* ext-image-copy-capture: a frame, and the session it belongs to.  The
 * first capture keeps one frame in flight at all times, the way a
 * screencast does, so the lock always finds one waiting. */
static void capture_frame(Client *c, Capture *cap);

static void
frame_transform(void *data, struct ext_image_copy_capture_frame_v1 *f,
                uint32_t transform)
{
	(void)data; (void)f; (void)transform;
}

static void
frame_damage(void *data, struct ext_image_copy_capture_frame_v1 *f,
             int32_t x, int32_t y, int32_t w, int32_t h)
{
	(void)data; (void)f; (void)x; (void)y; (void)w; (void)h;
}

static void
frame_presentation_time(void *data, struct ext_image_copy_capture_frame_v1 *f,
                        uint32_t hi, uint32_t lo, uint32_t nsec)
{
	(void)data; (void)f; (void)hi; (void)lo; (void)nsec;
}

static void
frame_ready(void *data, struct ext_image_copy_capture_frame_v1 *f)
{
	Client *c = (Client *)data;

	ext_image_copy_capture_frame_v1_destroy(f);
	c->first.frame = NULL;
	g_atomic_int_inc(&c->frames);
	capture_frame(c, &c->first);
}

static void
frame_failed(void *data, struct ext_image_copy_capture_frame_v1 *f,
             uint32_t reason)
{
	Client *c = (Client *)data;

	ext_image_copy_capture_frame_v1_destroy(f);
	c->first.frame = NULL;
	g_atomic_int_set(&c->fail_reason, (gint)reason);
	g_atomic_int_set(&c->first_failed, 1);
}

static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
	.transform         = frame_transform,
	.damage            = frame_damage,
	.presentation_time = frame_presentation_time,
	.ready             = frame_ready,
	.failed            = frame_failed,
};

static void
capture_frame(Client *c, Capture *cap)
{
	if (cap->session == NULL || cap->frame != NULL || !cap->have_format
	    || cap->width == 0 || cap->height == 0)
		return;
	if (cap->buffer == NULL)
		cap->buffer = make_buffer(c, (gint)cap->width, (gint)cap->height,
		                          cap->shm_format, 0);
	if (cap->buffer == NULL)
		return;
	cap->frame = ext_image_copy_capture_session_v1_create_frame(cap->session);
	ext_image_copy_capture_frame_v1_add_listener(cap->frame,
	                                             &frame_listener, c);
	ext_image_copy_capture_frame_v1_attach_buffer(cap->frame, cap->buffer);
	ext_image_copy_capture_frame_v1_damage_buffer(cap->frame, 0, 0,
		(int32_t)cap->width, (int32_t)cap->height);
	ext_image_copy_capture_frame_v1_capture(cap->frame);
}

static Capture *
capture_of(Client *c, struct ext_image_copy_capture_session_v1 *s)
{
	return s == c->first.session ? &c->first : &c->second;
}

static void
session_buffer_size(void *data, struct ext_image_copy_capture_session_v1 *s,
                    uint32_t w, uint32_t h)
{
	Capture *cap = capture_of((Client *)data, s);

	cap->width = w;
	cap->height = h;
}

static void
session_shm_format(void *data, struct ext_image_copy_capture_session_v1 *s,
                   uint32_t format)
{
	Capture *cap = capture_of((Client *)data, s);

	/* Any format the client can fill: XRGB/ARGB are 4 bytes a pixel. */
	if (!cap->have_format && (format == WL_SHM_FORMAT_XRGB8888
	                          || format == WL_SHM_FORMAT_ARGB8888)) {
		cap->shm_format = format;
		cap->have_format = TRUE;
	}
}

static void
session_dmabuf_device(void *data, struct ext_image_copy_capture_session_v1 *s,
                      struct wl_array *dev)
{
	(void)data; (void)s; (void)dev;
}

static void
session_dmabuf_format(void *data, struct ext_image_copy_capture_session_v1 *s,
                      uint32_t format, struct wl_array *mods)
{
	(void)data; (void)s; (void)format; (void)mods;
}

static void
session_done(void *data, struct ext_image_copy_capture_session_v1 *s)
{
	Client *c = (Client *)data;

	if (s == c->first.session)
		capture_frame(c, &c->first);
}

static void
session_stopped(void *data, struct ext_image_copy_capture_session_v1 *s)
{
	Client *c = (Client *)data;

	if (s == c->first.session)
		g_atomic_int_set(&c->first_stopped, 1);
	else if (s == c->second.session)
		g_atomic_int_set(&c->second_stopped, 1);
}

static const struct ext_image_copy_capture_session_v1_listener session_listener = {
	.buffer_size   = session_buffer_size,
	.shm_format    = session_shm_format,
	.dmabuf_device = session_dmabuf_device,
	.dmabuf_format = session_dmabuf_format,
	.done          = session_done,
	.stopped       = session_stopped,
};

/* Ask for a capture of our window: source, then session. */
static void
start_capture(Client *c, Capture *cap)
{
	cap->source = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(
		c->sources, c->handle);
	cap->session = ext_image_copy_capture_manager_v1_create_session(
		c->copy, cap->source, 0);
	ext_image_copy_capture_session_v1_add_listener(cap->session,
	                                               &session_listener, c);
}

static void
capture_drop(Capture *cap)
{
	if (cap->frame != NULL)
		ext_image_copy_capture_frame_v1_destroy(cap->frame);
	if (cap->session != NULL)
		ext_image_copy_capture_session_v1_destroy(cap->session);
	if (cap->source != NULL)
		ext_image_capture_source_v1_destroy(cap->source);
	if (cap->buffer != NULL)
		wl_buffer_destroy(cap->buffer);
	memset(cap, 0, sizeof(*cap));
}

static void
registry_global(void *data, struct wl_registry *r, uint32_t name,
                const char *interface, uint32_t version)
{
	Client *c = (Client *)data;

	(void)version;
	if (g_strcmp0(interface, wl_compositor_interface.name) == 0)
		c->compositor = wl_registry_bind(r, name,
			&wl_compositor_interface, 4);
	else if (g_strcmp0(interface, wl_shm_interface.name) == 0)
		c->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (g_strcmp0(interface, xdg_wm_base_interface.name) == 0)
		c->wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
	else if (g_strcmp0(interface,
	                   ext_foreign_toplevel_list_v1_interface.name) == 0)
		c->toplevels = wl_registry_bind(r, name,
			&ext_foreign_toplevel_list_v1_interface, 1);
	else if (g_strcmp0(interface,
	           ext_foreign_toplevel_image_capture_source_manager_v1_interface.name) == 0)
		c->sources = wl_registry_bind(r, name,
			&ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
	else if (g_strcmp0(interface,
	                   ext_image_copy_capture_manager_v1_interface.name) == 0)
		c->copy = wl_registry_bind(r, name,
			&ext_image_copy_capture_manager_v1_interface, 1);
}

static void
registry_global_remove(void *data, struct wl_registry *r, uint32_t name)
{
	(void)data; (void)r; (void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global        = registry_global,
	.global_remove = registry_global_remove,
};

/* The client's whole life, on its own thread. */
static gpointer
client_thread(gpointer data)
{
	Client *c = (Client *)data;

	c->display = wl_display_connect(c->socket);
	if (c->display == NULL) {
		g_atomic_int_set(&c->protocol_error, 1);
		return NULL;
	}
	c->registry = wl_display_get_registry(c->display);
	wl_registry_add_listener(c->registry, &registry_listener, c);
	wl_display_roundtrip(c->display);

	if (c->compositor == NULL || c->shm == NULL || c->wm_base == NULL
	    || c->toplevels == NULL || c->sources == NULL || c->copy == NULL)
		goto out;
	xdg_wm_base_add_listener(c->wm_base, &wm_base_listener, c);
	ext_foreign_toplevel_list_v1_add_listener(c->toplevels,
	                                          &list_listener, c);

	/* Map a window: configure, ack, then a buffer. */
	c->surface = wl_compositor_create_surface(c->compositor);
	c->xdg_surface = xdg_wm_base_get_xdg_surface(c->wm_base, c->surface);
	xdg_surface_add_listener(c->xdg_surface, &xdg_surface_listener, c);
	c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
	xdg_toplevel_add_listener(c->toplevel, &toplevel_listener, c);
	xdg_toplevel_set_app_id(c->toplevel, TEST_APP_ID);
	xdg_toplevel_set_title(c->toplevel, "capture-lock");
	wl_surface_commit(c->surface);
	while (!c->configured)
		if (wl_display_roundtrip(c->display) < 0)
			goto out;
	{
		struct wl_buffer *b = make_buffer(c, 64, 64,
			WL_SHM_FORMAT_XRGB8888, 0xff3366ffu);

		if (b == NULL)
			goto out;
		wl_surface_attach(c->surface, b, 0, 0);
		wl_surface_damage(c->surface, 0, 0, 64, 64);
		wl_surface_commit(c->surface);
	}
	wl_display_roundtrip(c->display);
	g_atomic_int_set(&c->mapped, 1);

	/* Turn the connection until told to stop, acting on the test's
	 * requests as they come. */
	while (!g_atomic_int_get(&c->stop)) {
		struct pollfd pfd;

		if (c->handle != NULL && c->first.session == NULL
		    && g_atomic_int_get(&c->want_first))
			start_capture(c, &c->first);
		if (c->handle != NULL && c->second.session == NULL
		    && g_atomic_int_get(&c->want_second))
			start_capture(c, &c->second);

		while (wl_display_prepare_read(c->display) != 0) {
			if (wl_display_dispatch_pending(c->display) < 0)
				goto out;
		}
		if (wl_display_flush(c->display) < 0 && errno != EAGAIN) {
			wl_display_cancel_read(c->display);
			goto out;
		}
		pfd.fd = wl_display_get_fd(c->display);
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, 20) > 0 && (pfd.revents & POLLIN) != 0)
			wl_display_read_events(c->display);
		else
			wl_display_cancel_read(c->display);
		if (wl_display_dispatch_pending(c->display) < 0)
			goto out;
	}

out:
	if (wl_display_get_error(c->display) != 0)
		g_atomic_int_set(&c->protocol_error, 1);
	capture_drop(&c->first);
	capture_drop(&c->second);
	wl_display_disconnect(c->display);
	c->display = NULL;
	return NULL;
}

/* ── The compositor ──────────────────────────────────────────────── */

typedef struct {
	gchar             *runtime;
	gchar             *parent;
	GowlConfig        *config;
	GowlModuleManager *modules;
	GowlCompositor    *compositor;
} Rig;

static gboolean
rig_up(Rig *r)
{
	const gchar *parent;
	GError      *error = NULL;

	memset(r, 0, sizeof(*r));
	g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_FATAL_MASK);

	r->parent = g_strdup(g_getenv("XDG_RUNTIME_DIR"));
	parent = r->parent;
	if (parent == NULL || !g_file_test(parent, G_FILE_TEST_IS_DIR))
		parent = g_get_tmp_dir();
	r->runtime = g_build_filename(parent, "gowl-capture-lock-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);

	r->config = gowl_config_new();
	gowl_config_set_lock_command(r->config, "");
	r->modules = gowl_module_manager_new();
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	gowl_compositor_set_module_manager(r->compositor, r->modules);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_test_skip("no headless compositor here");
		g_clear_error(&error);
		return FALSE;
	}
	return TRUE;
}

static void
rig_down(Rig *r)
{
	g_clear_object(&r->compositor);
	g_clear_object(&r->modules);
	g_clear_object(&r->config);
	if (r->runtime != NULL)
		g_rmdir(r->runtime);
	g_free(r->runtime);
	if (r->parent != NULL)
		g_setenv("XDG_RUNTIME_DIR", r->parent, TRUE);
	g_free(r->parent);
	memset(r, 0, sizeof(*r));
}

/* Turn the compositor's loop until *@flag is at least @want, for at
 * most two seconds. */
static gboolean
await(Rig *r, gint *flag, gint want)
{
	gint64 deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline) {
		wl_event_loop_dispatch(r->compositor->event_loop, 5);
		wl_display_flush_clients(r->compositor->wl_display);
		if (g_atomic_int_get(flag) >= want)
			return TRUE;
	}
	return FALSE;
}

static void
pump(Rig *r, gint ms)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < deadline) {
		wl_event_loop_dispatch(r->compositor->event_loop, 5);
		wl_display_flush_clients(r->compositor->wl_display);
	}
}

static guint
n_window_captures(Rig *r)
{
	return gowl_capture_wlroots_get_n_window_captures(
		GOWL_CAPTURE_WLROOTS(r->compositor->capture_provider));
}

/* Bring up the rig and a client streaming one window capture.  Returns
 * FALSE (having skipped and torn down) when the host cannot. */
static gboolean
start_streaming(Rig *r, Client *c, GThread **thread)
{
	if (!rig_up(r))
		return FALSE;

	memset(c, 0, sizeof(*c));
	c->socket = r->compositor->socket_name;
	*thread = g_thread_new("capture-client", client_thread, c);

	if (!await(r, &c->mapped, 1)) {
		g_atomic_int_set(&c->stop, 1);
		g_thread_join(*thread);
		g_test_skip("the client never mapped (no capture globals?)");
		rig_down(r);
		return FALSE;
	}

	g_atomic_int_set(&c->want_first, 1);
	if (!await(r, &c->frames, 1)) {
		g_atomic_int_set(&c->stop, 1);
		pump(r, 50);
		g_thread_join(*thread);
		g_test_skip("the window capture never delivered a frame");
		rig_down(r);
		return FALSE;
	}
	return TRUE;
}

static void
finish(Rig *r, Client *c, GThread *thread)
{
	g_atomic_int_set(&c->stop, 1);
	pump(r, 60);
	g_thread_join(thread);
	rig_down(r);
}

/* ── The cases ───────────────────────────────────────────────────── */

static void
capture_stopped_by_lock(void)
{
	Rig r;
	Client c;
	GThread *thread;
	gint frames_at_lock;

	if (!start_streaming(&r, &c, &thread))
		return;

	/* A share is live, with a frame waiting for the next damage. */
	g_assert_cmpuint(n_window_captures(&r), ==, 1);

	gowl_compositor_set_locked(r.compositor, TRUE);
	frames_at_lock = g_atomic_int_get(&c.frames);

	/* The share is stopped -- the line the fix is about: before it,
	 * the session went on, and every damage behind the lock was a
	 * frame of the window the lock hides. */
	g_assert_true(await(&r, &c.first_stopped, 1));
	g_assert_cmpint(g_atomic_int_get(&c.first_failed), ==, 1);
	g_assert_cmpint(g_atomic_int_get(&c.fail_reason), ==,
	                EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
	g_assert_cmpuint(n_window_captures(&r), ==, 0);

	/* Nothing more arrives while locked. */
	pump(&r, 200);
	g_assert_cmpint(g_atomic_int_get(&c.frames), ==, frames_at_lock);
	g_assert_cmpint(g_atomic_int_get(&c.protocol_error), ==, 0);

	gowl_compositor_set_locked(r.compositor, FALSE);
	finish(&r, &c, thread);
	g_assert_cmpint(c.protocol_error, ==, 0);
}

static void
capture_refused_while_locked(void)
{
	Rig r;
	Client c;
	GThread *thread;

	if (!start_streaming(&r, &c, &thread))
		return;

	gowl_compositor_set_locked(r.compositor, TRUE);
	g_assert_true(await(&r, &c.first_stopped, 1));

	/* Asked for under the lock: a stopped session, not a hang and not
	 * a protocol error (an unanswered new_id was both). */
	g_atomic_int_set(&c.want_second, 1);
	g_assert_true(await(&r, &c.second_stopped, 1));
	g_assert_cmpuint(n_window_captures(&r), ==, 0);
	pump(&r, 100);
	g_assert_cmpint(g_atomic_int_get(&c.protocol_error), ==, 0);

	gowl_compositor_set_locked(r.compositor, FALSE);
	finish(&r, &c, thread);
	g_assert_cmpint(c.protocol_error, ==, 0);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

#if GOWL_HAVE_CAPTURE_WINDOW
	g_test_add_func("/capture-lock/stopped-by-lock",
	                capture_stopped_by_lock);
	g_test_add_func("/capture-lock/refused-while-locked",
	                capture_refused_while_locked);
#endif
	return g_test_run();
}
