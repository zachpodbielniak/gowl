/* test-stage.c -- staged windows: on no screen, still alive, drivable
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A staged window (gowl-stage.c) must be four things at once, and each
 * has a way to be quietly wrong:
 *
 *   - on no screen: the stage output is never a monitor and never in
 *     the output layout, and the window is on no tag and not focused;
 *   - alive: it keeps getting frame callbacks, which is exactly what a
 *     window hidden any other way stops getting;
 *   - capturable: a screenshot is a render of its own output, at its
 *     size, with what it drew in it;
 *   - drivable: a click lands in it at window-local coordinates and
 *     the seat's pointer goes back where it was.
 *
 * And presenting must make it an ordinary window again.  A real
 * Wayland client (in a thread of this process) maps in a real headless
 * compositor; it redraws on every frame callback and counts them, and
 * records the pointer events it is sent.
 */

#include <dlfcn.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <linux/input-event-codes.h>
#include <string.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>

#include "xdg-shell-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"

#include "gowl.h"
#include "core/gowl-core-private.h"

/* ── A stage output that cannot be made, on demand ────────────── */

/*
 * libgowl calls wlr_headless_add_output() through its PLT, so this
 * definition in the test program wins over wlroots' own.  With
 * fail_stage_outputs set it makes no output -- which is how a stage's
 * output creation fails (gowl-stage.c, stage_output_create()) -- and
 * otherwise it hands the call on.
 */
static gint fail_stage_outputs;

struct wlr_output *wlr_headless_add_output(struct wlr_backend *backend,
                                           unsigned int width,
                                           unsigned int height);

struct wlr_output *
wlr_headless_add_output(
	struct wlr_backend *backend,
	unsigned int        width,
	unsigned int        height
){
	static struct wlr_output *(*real)(struct wlr_backend *, unsigned int,
	                                  unsigned int) = NULL;

	if (g_atomic_int_get(&fail_stage_outputs))
		return NULL;
	if (real == NULL)
		*(gpointer *)&real = dlsym(RTLD_NEXT, "wlr_headless_add_output");
	g_assert_nonnull(real);
	return real(backend, width, height);
}

/* ── A client that keeps drawing and records its pointer ───────── */

typedef struct {
	const gchar *socket;
	const gchar *title;

	struct wl_display    *display;
	struct wl_registry   *registry;
	struct wl_compositor *compositor;
	struct wl_shm        *shm;
	struct wl_seat       *seat;
	struct wl_pointer    *pointer;
	struct xdg_wm_base   *wm_base;
	struct wl_surface    *surface;
	struct xdg_surface   *xdg_surface;
	struct xdg_toplevel  *toplevel;
	struct wl_callback   *frame;
	struct zwp_idle_inhibit_manager_v1 *idle_inhibit;

	gint     width;
	gint     height;

	/* Shared with the test thread, under @lock. */
	GMutex   lock;
	gint     frames;        /* frame callbacks answered */
	gint     presses;       /* button presses seen */
	gint     releases;
	gdouble  last_x;        /* where the pointer last was */
	gdouble  last_y;
	gdouble  press_x;       /* where the last press happened */
	gdouble  press_y;
	gint     mapped;
	gint     stop;
	/* A popup: the test sets want_popup to 1, the client thread opens
	 * one and records the position the compositor configures. */
	gint     want_popup;
	gint     popup_done;
	gint     popup_x;
	gint     popup_y;
	/* Set to 1 by the test: the client takes an idle inhibitor on
	 * its window, as a video player does; 2 once it has. */
	gint     want_inhibit;
} Client;

static void draw(Client *c);

static struct wl_buffer *
make_buffer(Client *c, gint w, gint h)
{
	struct wl_shm_pool *pool;
	struct wl_buffer   *buffer;
	g_autofree gchar   *path = NULL;
	gsize               size;
	gint                fd;
	void               *data;

	w = MAX(1, w);
	h = MAX(1, h);
	size = (gsize)w * (gsize)h * 4;
	fd = g_file_open_tmp("gowl-stage-XXXXXX", &path, NULL);
	g_assert_cmpint(fd, >=, 0);
	g_unlink(path);
	g_assert_cmpint(ftruncate(fd, (off_t)size), ==, 0);
	data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	g_assert_true(data != MAP_FAILED);
	/* Opaque mid-grey: plainly not the black of an empty render. */
	memset(data, 0x80, size);
	pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
	buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4,
	                                   WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	munmap(data, size);
	return buffer;
}

static void
on_buffer_release(void *data, struct wl_buffer *b)
{
	(void)data;
	wl_buffer_destroy(b);
}

static const struct wl_buffer_listener buffer_listener = {
	.release = on_buffer_release,
};

static void
on_frame_done(void *data, struct wl_callback *cb, uint32_t t)
{
	Client *c = data;

	(void)t;
	wl_callback_destroy(cb);
	c->frame = NULL;
	g_mutex_lock(&c->lock);
	c->frames++;
	g_mutex_unlock(&c->lock);
	/* An animating client: the next frame as soon as it may. */
	draw(c);
}

static const struct wl_callback_listener frame_listener = {
	.done = on_frame_done,
};

/* Draw a frame and ask to be told when to draw the next. */
static void
draw(Client *c)
{
	struct wl_buffer *buffer = make_buffer(c, c->width, c->height);

	wl_buffer_add_listener(buffer, &buffer_listener, c);
	if (c->frame == NULL) {
		c->frame = wl_surface_frame(c->surface);
		wl_callback_add_listener(c->frame, &frame_listener, c);
	}
	wl_surface_attach(c->surface, buffer, 0, 0);
	wl_surface_damage_buffer(c->surface, 0, 0, INT32_MAX, INT32_MAX);
	wl_surface_commit(c->surface);
}

static void
on_toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w,
                      int32_t h, struct wl_array *states)
{
	Client *c = data;

	(void)t;
	(void)states;
	c->width = w > 0 ? w : 300;
	c->height = h > 0 ? h : 200;
}

static void
on_toplevel_close(void *data, struct xdg_toplevel *t)
{
	(void)data;
	(void)t;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = on_toplevel_configure, .close = on_toplevel_close,
};

static void
on_surface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
	Client *c = data;

	xdg_surface_ack_configure(s, serial);
	draw(c);
	g_atomic_int_set(&c->mapped, 1);
}

static const struct xdg_surface_listener surface_listener = {
	.configure = on_surface_configure,
};

static void
on_ping(void *data, struct xdg_wm_base *b, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(b, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
	.ping = on_ping,
};

/* ── The pointer ── */

static void
on_pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
                 struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{
	Client *c = data;

	(void)p; (void)serial; (void)s;
	g_mutex_lock(&c->lock);
	c->last_x = wl_fixed_to_double(x);
	c->last_y = wl_fixed_to_double(y);
	g_mutex_unlock(&c->lock);
}

static void
on_pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
                 struct wl_surface *s)
{
	(void)data; (void)p; (void)serial; (void)s;
}

static void
on_pointer_motion(void *data, struct wl_pointer *p, uint32_t t,
                  wl_fixed_t x, wl_fixed_t y)
{
	Client *c = data;

	(void)p; (void)t;
	g_mutex_lock(&c->lock);
	c->last_x = wl_fixed_to_double(x);
	c->last_y = wl_fixed_to_double(y);
	g_mutex_unlock(&c->lock);
}

static void
on_pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
                  uint32_t t, uint32_t button, uint32_t state)
{
	Client *c = data;

	(void)p; (void)serial; (void)t; (void)button;
	g_mutex_lock(&c->lock);
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		c->presses++;
		c->press_x = c->last_x;
		c->press_y = c->last_y;
	} else {
		c->releases++;
	}
	g_mutex_unlock(&c->lock);
}

static void
on_pointer_axis(void *data, struct wl_pointer *p, uint32_t t, uint32_t a,
                wl_fixed_t v)
{
	(void)data; (void)p; (void)t; (void)a; (void)v;
}

static void
on_pointer_frame(void *data, struct wl_pointer *p)
{
	(void)data; (void)p;
}

static void
on_pointer_axis_source(void *data, struct wl_pointer *p, uint32_t s)
{
	(void)data; (void)p; (void)s;
}

static void
on_pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t t, uint32_t a)
{
	(void)data; (void)p; (void)t; (void)a;
}

static void
on_pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t a,
                         int32_t d)
{
	(void)data; (void)p; (void)a; (void)d;
}

static const struct wl_pointer_listener pointer_listener = {
	.enter = on_pointer_enter,
	.leave = on_pointer_leave,
	.motion = on_pointer_motion,
	.button = on_pointer_button,
	.axis = on_pointer_axis,
	.frame = on_pointer_frame,
	.axis_source = on_pointer_axis_source,
	.axis_stop = on_pointer_axis_stop,
	.axis_discrete = on_pointer_axis_discrete,
};

static void
on_seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
	Client *c = data;

	if ((caps & WL_SEAT_CAPABILITY_POINTER) && c->pointer == NULL) {
		c->pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(c->pointer, &pointer_listener, c);
	}
}

static void
on_seat_name(void *data, struct wl_seat *seat, const char *name)
{
	(void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = on_seat_caps, .name = on_seat_name,
};

static void
on_global(void *data, struct wl_registry *reg, uint32_t name,
          const char *iface, uint32_t version)
{
	Client *c = data;

	(void)version;
	if (g_strcmp0(iface, wl_compositor_interface.name) == 0)
		c->compositor = wl_registry_bind(reg, name,
		                                 &wl_compositor_interface, 4);
	else if (g_strcmp0(iface, wl_shm_interface.name) == 0)
		c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	else if (g_strcmp0(iface, wl_seat_interface.name) == 0) {
		c->seat = wl_registry_bind(reg, name, &wl_seat_interface, 5);
		wl_seat_add_listener(c->seat, &seat_listener, c);
	} else if (g_strcmp0(iface, xdg_wm_base_interface.name) == 0)
		c->wm_base = wl_registry_bind(reg, name,
		                              &xdg_wm_base_interface, 1);
	else if (g_strcmp0(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0)
		c->idle_inhibit = wl_registry_bind(reg, name,
			&zwp_idle_inhibit_manager_v1_interface, 1);
}

static void
on_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = on_global, .global_remove = on_global_remove,
};

/* ── A popup, as a menu or a dropdown would open ───────────────── */

static void
on_popup_configure(void *data, struct xdg_popup *p, int32_t x, int32_t y,
                   int32_t w, int32_t h)
{
	Client *c = data;

	(void)p; (void)w; (void)h;
	g_mutex_lock(&c->lock);
	c->popup_x = x;
	c->popup_y = y;
	c->popup_done = 1;
	g_mutex_unlock(&c->lock);
}

static void
on_popup_done(void *data, struct xdg_popup *p)
{
	(void)data; (void)p;
}

static const struct xdg_popup_listener popup_listener = {
	.configure = on_popup_configure, .popup_done = on_popup_done,
};

static void
on_popup_surface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
	(void)data;
	xdg_surface_ack_configure(s, serial);
}

static const struct xdg_surface_listener popup_surface_listener = {
	.configure = on_popup_surface_configure,
};

/* A 100x50 popup at (10,10) of the window, allowed to slide and flip
 * wherever the compositor's constraint box says -- which is what lets
 * a wrong box carry it onto another screen. */
static void
make_popup(Client *c)
{
	struct xdg_positioner *pos;
	struct wl_surface *ps;
	struct xdg_surface *pxs;
	struct xdg_popup *pp;

	pos = xdg_wm_base_create_positioner(c->wm_base);
	ps = wl_compositor_create_surface(c->compositor);
	pxs = xdg_wm_base_get_xdg_surface(c->wm_base, ps);
	xdg_surface_add_listener(pxs, &popup_surface_listener, c);
	xdg_positioner_set_size(pos, 100, 50);
	xdg_positioner_set_anchor_rect(pos, 10, 10, 1, 1);
	xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
	xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
	xdg_positioner_set_constraint_adjustment(pos,
		XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X
		| XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y
		| XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X
		| XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y);
	pp = xdg_surface_get_popup(pxs, c->xdg_surface, pos);
	xdg_popup_add_listener(pp, &popup_listener, c);
	wl_surface_commit(ps);
	xdg_positioner_destroy(pos);
}

static gpointer
client_thread(gpointer data)
{
	Client *c = data;

	c->display = wl_display_connect(c->socket);
	if (c->display == NULL) {
		g_atomic_int_set(&c->stop, 1);
		return NULL;
	}
	c->registry = wl_display_get_registry(c->display);
	wl_registry_add_listener(c->registry, &registry_listener, c);
	wl_display_roundtrip(c->display);
	if (c->compositor == NULL || c->shm == NULL || c->wm_base == NULL) {
		g_atomic_int_set(&c->stop, 1);
		wl_display_disconnect(c->display);
		return NULL;
	}
	xdg_wm_base_add_listener(c->wm_base, &wm_base_listener, c);
	c->surface = wl_compositor_create_surface(c->compositor);
	c->xdg_surface = xdg_wm_base_get_xdg_surface(c->wm_base, c->surface);
	xdg_surface_add_listener(c->xdg_surface, &surface_listener, c);
	c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
	xdg_toplevel_add_listener(c->toplevel, &toplevel_listener, c);
	xdg_toplevel_set_title(c->toplevel, c->title);
	wl_surface_commit(c->surface);

	while (!g_atomic_int_get(&c->stop)) {
		if (g_atomic_int_get(&c->want_popup) == 1) {
			g_atomic_int_set(&c->want_popup, 2);
			make_popup(c);
		}
		if (g_atomic_int_get(&c->want_inhibit) == 1
		    && c->idle_inhibit != NULL) {
			zwp_idle_inhibit_manager_v1_create_inhibitor(c->idle_inhibit,
			                                             c->surface);
			g_atomic_int_set(&c->want_inhibit, 2);
		}
		wl_display_flush(c->display);
		g_usleep(1000);
		if (wl_display_prepare_read(c->display) == 0) {
			wl_display_read_events(c->display);
			wl_display_dispatch_pending(c->display);
		} else {
			wl_display_dispatch_pending(c->display);
		}
	}
	wl_display_disconnect(c->display);
	return NULL;
}

/* ── The rig ──────────────────────────────────────────────────── */

typedef struct {
	gchar             *runtime;
	GowlConfig        *config;
	GowlModuleManager *modules;
	GowlCompositor    *compositor;
	Client             client;
	GThread           *thread;
	GowlClient        *win;
} Rig;

static void
pump(Rig *r, gint ms)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

	do {
		wl_event_loop_dispatch(
			wl_display_get_event_loop(r->compositor->wl_display), 0);
		wl_display_flush_clients(r->compositor->wl_display);
		g_usleep(500);
	} while (g_get_monotonic_time() < deadline);
}

static gint
client_int(Rig *r, gint *field)
{
	gint n;

	g_mutex_lock(&r->client.lock);
	n = *field;
	g_mutex_unlock(&r->client.lock);
	return n;
}

/* Up to the moment before the client connects. */
static gboolean
rig_start(Rig *r)
{
	GError *error = NULL;

	memset(r, 0, sizeof(*r));
	r->runtime = g_build_filename(g_get_tmp_dir(), "gowl-stage-XXXXXX",
	                              NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);
	g_unsetenv("GOWL_STAGE");

	r->config = gowl_config_new();
	gowl_config_set_lock_command(r->config, "");
	r->modules = gowl_module_manager_new();
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	gowl_compositor_set_module_manager(r->compositor, r->modules);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_clear_error(&error);
		return FALSE;
	}
	wlr_seat_set_capabilities(r->compositor->wlr_seat,
	                          WL_SEAT_CAPABILITY_POINTER);
	g_mutex_init(&r->client.lock);
	return TRUE;
}

/* Connect the client and wait for its window. */
static gboolean
rig_connect(Rig *r)
{
	gint64 deadline;
	GList *l;

	r->client.socket = gowl_compositor_get_socket_name(r->compositor);
	r->client.title = "stage-me";
	r->thread = g_thread_new("wl-client", client_thread, &r->client);

	deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline && r->win == NULL) {
		pump(r, 10);
		if (g_atomic_int_get(&r->client.stop))
			return FALSE;
		for (l = gowl_compositor_get_clients(r->compositor); l; l = l->next)
			if (g_strcmp0(gowl_client_get_title(l->data), "stage-me") == 0
			    && gowl_client_get_wlr_surface(l->data) != NULL)
				r->win = l->data;
	}
	if (r->win == NULL)
		return FALSE;
	pump(r, 100);
	return TRUE;
}

static gboolean
rig_up(Rig *r)
{
	return rig_start(r) && rig_connect(r);
}

static void
rig_down(Rig *r)
{
	if (r->thread != NULL) {
		g_atomic_int_set(&r->client.stop, 1);
		g_thread_join(r->thread);
	}
	if (r->compositor != NULL)
		pump(r, 20);
	g_clear_object(&r->compositor);
	g_clear_object(&r->modules);
	g_clear_object(&r->config);
	g_rmdir(r->runtime);
	g_free(r->runtime);
	g_mutex_clear(&r->client.lock);
}

/* How many outputs the layout holds. */
static gint
layout_outputs(Rig *r)
{
	struct wlr_output_layout_output *lo;
	gint n = 0;

	wl_list_for_each(lo, &r->compositor->output_layout->outputs, link)
		n++;
	return n;
}

#define RIG_OR_SKIP(r) \
	do { \
		if (!rig_up(r)) { \
			g_test_skip("no headless compositor or client"); \
			rig_down(r); \
			return; \
		} \
	} while (0)

/* ── The cases ────────────────────────────────────────────────── */

/* On no screen: no monitor, no layout output, no tag, no focus. */
static void
test_staged_is_on_no_screen(void)
{
	Rig r;
	g_autoptr(GError) error = NULL;
	GList *staged;
	gint monitors, outputs;

	RIG_OR_SKIP(&r);
	g_assert_true(gowl_compositor_stage_available(r.compositor));
	monitors = (gint)g_list_length(r.compositor->monitors);
	outputs = layout_outputs(&r);

	g_assert_true(gowl_compositor_stage_client(r.compositor, r.win, 320, 240,
	                                           &error));
	g_assert_no_error(error);
	pump(&r, 50);

	g_assert_true(gowl_compositor_client_is_staged(r.compositor, r.win));
	g_assert_cmpint((gint)g_list_length(r.compositor->monitors), ==, monitors);
	g_assert_cmpint(layout_outputs(&r), ==, outputs);
	g_assert_cmpuint(r.win->tags, ==, 0);
	g_assert_true(gowl_compositor_get_focused_client(r.compositor) != r.win);
	/* Out of every real monitor's box. */
	g_assert_cmpint(r.win->geom.x + r.win->geom.width, <, 0);

	staged = gowl_compositor_get_staged_clients(r.compositor);
	g_assert_cmpuint(g_list_length(staged), ==, 1);
	g_assert_true(staged->data == r.win);
	g_list_free(staged);

	/* Twice is refused. */
	g_assert_false(gowl_compositor_stage_client(r.compositor, r.win, 0, 0,
	                                            NULL));
	rig_down(&r);
}

/* Alive: frame callbacks keep coming while staged. */
static void
test_staged_keeps_drawing(void)
{
	Rig r;
	gint before;

	RIG_OR_SKIP(&r);
	g_assert_true(gowl_compositor_stage_client(r.compositor, r.win, 320, 240,
	                                           NULL));
	pump(&r, 100);
	before = client_int(&r, &r.client.frames);
	pump(&r, 400);
	/* 30 Hz for 400 ms is about twelve; anything above a couple says
	 * the frames did not stop. */
	g_assert_cmpint(client_int(&r, &r.client.frames) - before, >=, 3);
	rig_down(&r);
}

/* Capturable: its own output, its own size, its own pixels. */
static void
test_staged_screenshot(void)
{
	Rig r;
	g_autoptr(GBytes) px = NULL;
	g_autoptr(GError) error = NULL;
	const guint8 *data;
	gsize size, i, lit = 0;
	gint w = 0, h = 0;

	RIG_OR_SKIP(&r);
	g_assert_true(gowl_compositor_stage_client(r.compositor, r.win, 320, 240,
	                                           NULL));
	pump(&r, 200);
	/* The generic per-window screenshot goes to the stage. */
	px = gowl_compositor_screenshot_client(r.compositor, r.win, &w, &h, &error);
	g_assert_no_error(error);
	g_assert_nonnull(px);
	g_assert_cmpint(w, ==, 320);
	g_assert_cmpint(h, ==, 240);
	data = g_bytes_get_data(px, &size);
	for (i = 0; i < size; i += 4)
		if (data[i] == 0x80 && data[i + 1] == 0x80 && data[i + 2] == 0x80)
			lit++;
	/* The grey the client drew fills (nearly) the whole stage. */
	g_assert_cmpuint(lit, >, (gsize)(w * h) * 9 / 10);
	rig_down(&r);
}

/* Drivable: a click lands at window-local coordinates, and the seat's
 * pointer is handed back. */
static void
test_staged_click(void)
{
	Rig r;
	GowlStagePointerEvent ev[3];
	struct wlr_surface *before;

	RIG_OR_SKIP(&r);
	g_assert_true(gowl_compositor_stage_client(r.compositor, r.win, 320, 240,
	                                           NULL));
	pump(&r, 50);
	before = r.compositor->wlr_seat->pointer_state.focused_surface;

	memset(ev, 0, sizeof(ev));
	ev[0].kind = GOWL_STAGE_POINTER_MOTION;
	ev[0].x = 40.0;
	ev[0].y = 30.0;
	ev[1].kind = GOWL_STAGE_POINTER_BUTTON;
	ev[1].button = BTN_LEFT;
	ev[1].pressed = TRUE;
	ev[2].kind = GOWL_STAGE_POINTER_BUTTON;
	ev[2].button = BTN_LEFT;
	ev[2].pressed = FALSE;
	g_assert_true(gowl_compositor_stage_pointer(r.compositor, r.win, ev, 3));
	pump(&r, 100);

	g_assert_cmpint(client_int(&r, &r.client.presses), ==, 1);
	g_assert_cmpint(client_int(&r, &r.client.releases), ==, 1);
	g_mutex_lock(&r.client.lock);
	g_assert_cmpfloat_with_epsilon(r.client.press_x, 40.0, 1.0);
	g_assert_cmpfloat_with_epsilon(r.client.press_y, 30.0, 1.0);
	g_mutex_unlock(&r.client.lock);
	g_assert_true(r.compositor->wlr_seat->pointer_state.focused_surface
	              == before);

	/* Not a staged window: refused. */
	g_assert_true(gowl_compositor_present_client(r.compositor, r.win, NULL));
	g_assert_false(gowl_compositor_stage_pointer(r.compositor, r.win, ev, 3));
	rig_down(&r);
}

/* Presenting makes it ordinary: on the monitor's tags, focused, its
 * stage output gone. */
static void
test_present(void)
{
	Rig r;
	GowlMonitor *m;

	RIG_OR_SKIP(&r);
	g_assert_true(gowl_compositor_stage_client(r.compositor, r.win, 320, 240,
	                                           NULL));
	pump(&r, 50);
	g_assert_true(gowl_compositor_stage_ready(r.compositor, r.win,
	                                          "the report is done"));
	g_assert_true(gowl_compositor_present_client(r.compositor, r.win, NULL));
	pump(&r, 50);

	m = r.compositor->selmon;
	g_assert_nonnull(m);
	g_assert_false(gowl_compositor_client_is_staged(r.compositor, r.win));
	g_assert_false(r.win->isembedded);
	g_assert_true(r.win->mon == m);
	g_assert_cmpuint(r.win->tags, ==, m->tagset[m->seltags]);
	g_assert_true(gowl_compositor_get_focused_client(r.compositor) == r.win);
	g_assert_null(gowl_compositor_get_staged_clients(r.compositor));
	/* Back inside the monitor. */
	g_assert_cmpint(r.win->geom.x, >=, m->m.x);
	rig_down(&r);
}

/* A pid named before its window maps: the window maps staged and never
 * takes the focus on the way.  The client is a thread of this process,
 * so the pid is ours. */
static void
test_stage_pid_on_map(void)
{
	Rig r;

	if (!rig_start(&r)) {
		g_test_skip("no headless compositor");
		rig_down(&r);
		return;
	}
	gowl_compositor_stage_pid(r.compositor, getpid(), 400, 300);
	if (!rig_connect(&r)) {
		g_test_skip("no client");
		rig_down(&r);
		return;
	}
	g_assert_true(gowl_compositor_client_is_staged(r.compositor, r.win));
	g_assert_cmpuint(r.win->tags, ==, 0);
	g_assert_true(gowl_compositor_get_focused_client(r.compositor) != r.win);
	{
		gint w = 0, h = 0;

		g_assert_true(gowl_compositor_get_stage_info(r.compositor, r.win,
		                                             &w, &h, NULL, NULL));
		g_assert_cmpint(w, ==, 400);
		g_assert_cmpint(h, ==, 300);
	}
	rig_down(&r);
}

/* Another client of this process, titled @title; returns its window. */
static GowlClient *
extra_connect(Rig *r, Client *c, GThread **thread, const gchar *title)
{
	gint64 deadline;
	GList *l;

	memset(c, 0, sizeof(*c));
	g_mutex_init(&c->lock);
	c->socket = gowl_compositor_get_socket_name(r->compositor);
	c->title = title;
	*thread = g_thread_new("wl-client-extra", client_thread, c);

	deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline) {
		pump(r, 10);
		if (g_atomic_int_get(&c->stop))
			return NULL;
		for (l = gowl_compositor_get_clients(r->compositor); l; l = l->next)
			if (g_strcmp0(gowl_client_get_title(l->data), title) == 0
			    && gowl_client_get_wlr_surface(l->data) != NULL) {
				pump(r, 100);
				return l->data;
			}
	}
	return NULL;
}

static void
extra_down(Rig *r, Client *c, GThread *thread)
{
	if (thread == NULL)
		return;
	g_atomic_int_set(&c->stop, 1);
	g_thread_join(thread);
	pump(r, 20);
	g_mutex_clear(&c->lock);
}

/* An every-window entry (what cmacs gives a program gowl-hop moves in)
 * stages each window the program maps, until one of them is presented;
 * after that its windows are shown like anyone's. */
static void
test_stage_pid_every(void)
{
	Rig r;
	Client second, third;
	GThread *second_thread = NULL, *third_thread = NULL;
	GowlClient *w2, *w3;

	if (!rig_start(&r)) {
		g_test_skip("no headless compositor");
		rig_down(&r);
		return;
	}
	gowl_compositor_stage_pid_full(r.compositor, getpid(), 400, 300, TRUE);
	if (!rig_connect(&r)) {
		g_test_skip("no client");
		rig_down(&r);
		return;
	}
	g_assert_true(gowl_compositor_client_is_staged(r.compositor, r.win));

	/* The second window of the same program is staged too. */
	w2 = extra_connect(&r, &second, &second_thread, "stage-me-2");
	g_assert_nonnull(w2);
	g_assert_true(gowl_compositor_client_is_staged(r.compositor, w2));
	g_assert_cmpuint(w2->tags, ==, 0);

	/* Presenting one presents the program: the next window is shown. */
	g_assert_true(gowl_compositor_present_client(r.compositor, r.win, NULL));
	g_assert_false(gowl_compositor_forget_stage_pid(r.compositor, getpid()));
	w3 = extra_connect(&r, &third, &third_thread, "stage-me-3");
	g_assert_nonnull(w3);
	g_assert_false(gowl_compositor_client_is_staged(r.compositor, w3));
	g_assert_true(gowl_compositor_client_is_staged(r.compositor, w2));

	extra_down(&r, &third, third_thread);
	extra_down(&r, &second, second_thread);
	rig_down(&r);
}

/* A forgotten entry stages nothing. */
static void
test_stage_pid_forget(void)
{
	Rig r;

	if (!rig_start(&r)) {
		g_test_skip("no headless compositor");
		rig_down(&r);
		return;
	}
	gowl_compositor_stage_pid_full(r.compositor, getpid(), 0, 0, TRUE);
	g_assert_true(gowl_compositor_forget_stage_pid(r.compositor, getpid()));
	g_assert_false(gowl_compositor_forget_stage_pid(r.compositor, getpid()));
	if (!rig_connect(&r)) {
		g_test_skip("no client");
		rig_down(&r);
		return;
	}
	g_assert_false(gowl_compositor_client_is_staged(r.compositor, r.win));
	rig_down(&r);
}

/* The program's only staged window unmaps and the program carries on
 * (a splash giving way to the main window, a toplevel hidden and shown
 * again): its next window is staged too.  The entry used to go with
 * the last window, so that next window mapped on the person's screen
 * with the keyboard. */
static void
test_stage_pid_every_outlives_windows(void)
{
	Rig r;
	Client second, third;
	GThread *second_thread = NULL, *third_thread = NULL;
	GowlClient *w2, *w3;

	if (!rig_start(&r)) {
		g_test_skip("no headless compositor");
		rig_down(&r);
		return;
	}
	if (!rig_connect(&r)) {
		g_test_skip("no client");
		rig_down(&r);
		return;
	}
	gowl_compositor_stage_pid_full(r.compositor, getpid(), 0, 0, TRUE);
	w2 = extra_connect(&r, &second, &second_thread, "stage-me-2");
	g_assert_nonnull(w2);
	g_assert_true(gowl_compositor_client_is_staged(r.compositor, w2));
	extra_down(&r, &second, second_thread);

	/* The process is alive: the next window is staged, not shown. */
	w3 = extra_connect(&r, &third, &third_thread, "stage-me-3");
	g_assert_nonnull(w3);
	g_assert_true(gowl_compositor_client_is_staged(r.compositor, w3));
	g_assert_cmpuint(w3->tags, ==, 0);
	g_assert_true(r.compositor->wlr_seat->keyboard_state.focused_surface
	              != gowl_client_get_wlr_surface(w3));
	extra_down(&r, &third, third_thread);

	/* Still there until it is taken back. */
	g_assert_true(gowl_compositor_forget_stage_pid(r.compositor, getpid()));
	rig_down(&r);
}

/* An every-window entry ends when its process exits, so a process that
 * later reuses the pid is not staged by it. */
static void
test_stage_pid_every_ends_with_process(void)
{
	Rig r;
	pid_t child;
	gint status = 0;

	if (!rig_start(&r)) {
		g_test_skip("no headless compositor");
		rig_down(&r);
		return;
	}
	child = fork();
	g_assert_cmpint(child, >=, 0);
	if (child == 0) {
		pause();
		_exit(0);
	}
	gowl_compositor_stage_pid_full(r.compositor, child, 0, 0, TRUE);
	pump(&r, 20);
	kill(child, SIGKILL);
	g_assert_cmpint(waitpid(child, &status, 0), ==, child);
	pump(&r, 100);
	g_assert_false(gowl_compositor_forget_stage_pid(r.compositor, child));
	rig_down(&r);
}

/* A staged window's popup stays on its stage.  The constraint box was
 * the monitor's, measured from a window tens of thousands of pixels
 * away from it, so slide/flip carried every menu, dropdown and tooltip
 * of a staged program onto the person's real screen -- drawn over the
 * desktop and taking their clicks. */
static void
test_staged_popup_stays_on_stage(void)
{
	Rig r;
	GowlMonitor *m;
	gint px, py;

	RIG_OR_SKIP(&r);
	g_assert_true(gowl_compositor_stage_client(r.compositor, r.win, 320, 240,
	                                           NULL));
	pump(&r, 100);
	g_atomic_int_set(&r.client.want_popup, 1);
	pump(&r, 300);
	g_assert_cmpint(client_int(&r, &r.client.popup_done), ==, 1);
	px = client_int(&r, &r.client.popup_x);
	py = client_int(&r, &r.client.popup_y);

	/* Where it asked to be, inside the 320x240 window ... */
	g_assert_cmpint(px, ==, 10);
	g_assert_cmpint(py, ==, 10);
	g_assert_cmpint(px + 100, <=, r.win->geom.width);
	g_assert_cmpint(py + 50, <=, r.win->geom.height);
	/* ... and so nowhere near any monitor. */
	m = r.compositor->selmon;
	g_assert_nonnull(m);
	g_assert_cmpint(r.win->geom.x + px + 100, <, m->m.x);
	rig_down(&r);
}

/* A window that was to map staged when every stage is taken maps
 * minimized: on no tag, not focused, not staged.  It used to map as an
 * ordinary window and take the keyboard, putting an agent's program on
 * the person's screen. */
static void
test_stage_full_maps_minimized(void)
{
	Rig r;
	Client second;
	GThread *second_thread = NULL;
	GowlClient *w2;
	GowlClient *focused_before;

	RIG_OR_SKIP(&r);
	gowl_compositor_set_stage_limits(r.compositor, 1, 0);
	/* Something ordinary is focused, as the person's window would be. */
	gowl_compositor_focus_client(r.compositor, r.win, TRUE);
	focused_before = gowl_compositor_get_focused_client(r.compositor);
	g_assert_true(focused_before == r.win);

	/* The one stage is taken by a second window of this program. */
	gowl_compositor_stage_pid(r.compositor, getpid(), 320, 240);
	w2 = extra_connect(&r, &second, &second_thread, "stage-me-2");
	g_assert_nonnull(w2);
	g_assert_true(gowl_compositor_client_is_staged(r.compositor, w2));

	/* Now the stage is full: the next window of the program asked for
	 * one and cannot have it. */
	{
		Client third;
		GThread *third_thread = NULL;
		GowlClient *w3;

		gowl_compositor_stage_pid(r.compositor, getpid(), 320, 240);
		w3 = extra_connect(&r, &third, &third_thread, "stage-me-3");
		g_assert_nonnull(w3);
		g_assert_false(gowl_compositor_client_is_staged(r.compositor, w3));
		g_assert_true(w3->isminimized);
		g_assert_cmpuint(w3->tags, ==, 0);
		g_assert_true(gowl_compositor_get_focused_client(r.compositor) != w3);
		g_assert_true(gowl_compositor_get_focused_client(r.compositor)
		              == focused_before);
		g_assert_true(r.compositor->wlr_seat->keyboard_state.focused_surface
		              != gowl_client_get_wlr_surface(w3));
		/* The person can still restore it. */
		g_assert_true(gowl_compositor_unminimize_client(r.compositor, w3,
		                                                NULL, 0));
		g_assert_cmpuint(w3->tags, !=, 0);
		extra_down(&r, &third, third_thread);
	}
	extra_down(&r, &second, second_thread);
	rig_down(&r);
}

/*
 * GTest makes every warning fatal, and a stage output that cannot be
 * made warns on purpose.  This writer swallows that one warning while
 * fail_stage_outputs is set, and counts it; gowl logs structured, which
 * g_test_expect_message() does not see.
 */
static guint saw_stage_warning;

static GLogWriterOutput
stage_warning_writer(
	GLogLevelFlags   level,
	const GLogField *fields,
	gsize            n_fields,
	gpointer         user_data
){
	gsize i;

	if (g_atomic_int_get(&fail_stage_outputs)
	    && (level & G_LOG_LEVEL_WARNING)) {
		for (i = 0; i < n_fields; i++) {
			if (g_strcmp0(fields[i].key, "MESSAGE") == 0
			    && strstr((const gchar *)fields[i].value,
			              "could not stage") != NULL) {
				saw_stage_warning++;
				return G_LOG_WRITER_HANDLED;
			}
		}
	}
	return g_log_writer_default(level, fields, n_fields, user_data);
}

/* The order a refused window is announced in, by signal. */
typedef struct {
	const gchar *title;
	gint         seq;
	gint         added;      /* seq at its client-added, or 0 */
	gint         minimized;  /* seq at its client-minimized, or 0 */
	gint         refused;    /* seq at its stage-changed "refused", or 0 */
} Announce;

static void
on_announce_added(GowlCompositor *comp, GowlClient *c, gpointer data)
{
	Announce *a = data;

	(void)comp;
	if (g_strcmp0(gowl_client_get_title(c), a->title) == 0 && a->added == 0)
		a->added = ++a->seq;
}

static void
on_announce_minimized(GowlCompositor *comp, GowlClient *c, gboolean on,
                      gpointer data)
{
	Announce *a = data;

	(void)comp;
	if (on && g_strcmp0(gowl_client_get_title(c), a->title) == 0
	    && a->minimized == 0)
		a->minimized = ++a->seq;
}

static void
on_announce_stage(GowlCompositor *comp, GowlClient *c, const gchar *what,
                  const gchar *note, gpointer data)
{
	Announce *a = data;

	(void)comp; (void)note;
	if (g_strcmp0(what, "refused") == 0
	    && g_strcmp0(gowl_client_get_title(c), a->title) == 0
	    && a->refused == 0)
		a->refused = ++a->seq;
}

static void
announce_watch(Rig *r, Announce *a, const gchar *title)
{
	memset(a, 0, sizeof(*a));
	a->title = title;
	g_signal_connect(r->compositor, "client-added",
	                 G_CALLBACK(on_announce_added), a);
	g_signal_connect(r->compositor, "client-minimized",
	                 G_CALLBACK(on_announce_minimized), a);
	g_signal_connect(r->compositor, "stage-changed",
	                 G_CALLBACK(on_announce_stage), a);
}

static void
announce_unwatch(Rig *r, Announce *a)
{
	g_signal_handlers_disconnect_by_data(r->compositor, a);
}

/* A refused window is announced (client-added) before it is reported
 * minimized and refused.  The refusal ran from inside the map, ahead of
 * client-added, the taskbar listing and the IPC client-added: whoever
 * listened heard of an id it had never seen. */
static void
assert_refused_after_added(Announce *a)
{
	g_assert_cmpint(a->added, >, 0);
	g_assert_cmpint(a->minimized, >, a->added);
	g_assert_cmpint(a->refused, >, a->added);
}

/* The stage output of an every-window program's first window cannot be
 * made: that window maps minimized, and the program's NEXT window is
 * still staged.  The failure dropped the every-window entry, so the
 * next window (a main window after a splash, a dialog) mapped on the
 * person's screen with the keyboard. */
static void
test_stage_output_failure_keeps_every(void)
{
	Rig r;
	Announce a;
	Client second;
	GThread *second_thread = NULL;
	GowlClient *w2;

	if (!rig_start(&r)) {
		g_test_skip("no headless compositor");
		rig_down(&r);
		return;
	}
	gowl_compositor_stage_pid_full(r.compositor, getpid(), 320, 240, TRUE);
	announce_watch(&r, &a, "stage-me");
	g_atomic_int_set(&fail_stage_outputs, 1);
	if (!rig_connect(&r)) {
		g_atomic_int_set(&fail_stage_outputs, 0);
		announce_unwatch(&r, &a);
		g_test_skip("no client");
		rig_down(&r);
		return;
	}
	g_atomic_int_set(&fail_stage_outputs, 0);
	announce_unwatch(&r, &a);
	g_assert_cmpuint(saw_stage_warning, ==, 1);

	/* Not staged, not shown, not focused. */
	g_assert_false(gowl_compositor_client_is_staged(r.compositor, r.win));
	g_assert_true(r.win->isminimized);
	g_assert_cmpuint(r.win->tags, ==, 0);
	g_assert_true(r.compositor->wlr_seat->keyboard_state.focused_surface
	              != gowl_client_get_wlr_surface(r.win));
	assert_refused_after_added(&a);

	/* The entry is still there: the next window is staged. */
	w2 = extra_connect(&r, &second, &second_thread, "stage-me-2");
	g_assert_nonnull(w2);
	g_assert_true(gowl_compositor_client_is_staged(r.compositor, w2));
	g_assert_cmpuint(w2->tags, ==, 0);
	g_assert_true(r.compositor->wlr_seat->keyboard_state.focused_surface
	              != gowl_client_get_wlr_surface(w2));

	extra_down(&r, &second, second_thread);
	rig_down(&r);
}

/* The same order for a window refused because every stage is taken. */
static void
test_stage_full_announced_after_added(void)
{
	Rig r;
	Announce a;
	Client second, third;
	GThread *second_thread = NULL, *third_thread = NULL;
	GowlClient *w3;

	RIG_OR_SKIP(&r);
	gowl_compositor_set_stage_limits(r.compositor, 1, 0);
	gowl_compositor_stage_pid(r.compositor, getpid(), 320, 240);
	g_assert_nonnull(extra_connect(&r, &second, &second_thread,
	                               "stage-me-2"));

	gowl_compositor_stage_pid(r.compositor, getpid(), 320, 240);
	announce_watch(&r, &a, "stage-me-3");
	w3 = extra_connect(&r, &third, &third_thread, "stage-me-3");
	announce_unwatch(&r, &a);
	g_assert_nonnull(w3);
	g_assert_true(w3->isminimized);
	assert_refused_after_added(&a);

	extra_down(&r, &third, third_thread);
	extra_down(&r, &second, second_thread);
	rig_down(&r);
}

/* A staged window's idle inhibitor does not count.  Staged windows are
 * isembedded, and an embedded window's inhibitor counted as visible --
 * so an agent's staged video player kept the person's session from
 * ever blanking or locking. */
static void
test_staged_idle_inhibitor_ignored(void)
{
	Rig r;

	RIG_OR_SKIP(&r);
	if (r.compositor->idle_mgr == NULL || r.client.idle_inhibit == NULL) {
		g_test_skip("no idle manager or idle-inhibit global");
		rig_down(&r);
		return;
	}
	g_atomic_int_set(&r.client.want_inhibit, 1);
	pump(&r, 100);
	g_assert_cmpint(g_atomic_int_get(&r.client.want_inhibit), ==, 2);
	/* On screen, it counts. */
	g_assert_true(r.compositor->idle_mgr->inhibited);

	g_assert_true(gowl_compositor_stage_client(r.compositor, r.win, 320, 240,
	                                           NULL));
	pump(&r, 50);
	g_assert_false(r.compositor->idle_mgr->inhibited);

	/* Presented, it counts again. */
	g_assert_true(gowl_compositor_present_client(r.compositor, r.win, NULL));
	pump(&r, 50);
	g_assert_true(r.compositor->idle_mgr->inhibited);
	rig_down(&r);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	g_log_set_writer_func(stage_warning_writer, NULL, NULL);

	g_test_add_func("/stage/on-no-screen", test_staged_is_on_no_screen);
	g_test_add_func("/stage/keeps-drawing", test_staged_keeps_drawing);
	g_test_add_func("/stage/screenshot", test_staged_screenshot);
	g_test_add_func("/stage/click", test_staged_click);
	g_test_add_func("/stage/present", test_present);
	g_test_add_func("/stage/pid-on-map", test_stage_pid_on_map);
	g_test_add_func("/stage/pid-every", test_stage_pid_every);
	g_test_add_func("/stage/pid-every-outlives-windows",
	                test_stage_pid_every_outlives_windows);
	g_test_add_func("/stage/pid-every-ends-with-process",
	                test_stage_pid_every_ends_with_process);
	g_test_add_func("/stage/pid-forget", test_stage_pid_forget);
	g_test_add_func("/stage/popup-stays-on-stage",
	                test_staged_popup_stays_on_stage);
	g_test_add_func("/stage/full-maps-minimized",
	                test_stage_full_maps_minimized);
	g_test_add_func("/stage/output-failure-keeps-every",
	                test_stage_output_failure_keeps_every);
	g_test_add_func("/stage/full-announced-after-added",
	                test_stage_full_announced_after_added);
	g_test_add_func("/stage/idle-inhibitor-ignored",
	                test_staged_idle_inhibitor_ignored);
	return g_test_run();
}
