/* test-pointer-grab.c -- a press keeps the pointer, and a grab ends whole
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The pointer's grabs, against a headless compositor and two real
 * xdg-shell windows (A at x 100..400, B at x 600..900, both floating)
 * whose clients bind the seat, take a wl_pointer and remember the serial
 * of every press:
 *
 *   - the implicit grab: a press in A dragged over B leaves the pointer
 *     -- and with sloppy focus, the keyboard -- in A until the button
 *     comes up, and the window under the cursor is entered when it does;
 *   - a second button pressed in the middle of a move is the move's: it
 *     neither ends it nor abandons it, the window keeps following, and
 *     the grab ends -- monitor, release, cursor -- with the last button;
 *   - a compositor pointer confinement holds while a button is down
 *     (it used to let go for every held button);
 *   - a window's own xdg_toplevel.move is honoured only for a press
 *     that is still down, given to it, with the serial it was sent;
 *   - a drag-and-drop dropped on B leaves the pointer in B, not in the
 *     window the drag came from;
 *   - a release a module takes still ends the press A was given;
 *   - while locked, nothing reaches A: not the pointer focus it had, a
 *     click, the wheel, nor a module's wheel hotkey; and a move running
 *     when the lock comes up ends there;
 *   - a pen (a fake tablet; B binds tablet-v2, A does not) releases the
 *     way it pressed, and a pen click on A is a click: it focuses A.
 *
 * Every case failed before the fix it is named for.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <linux/input-event-codes.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_seat.h>

#include <wlr/interfaces/wlr_tablet_tool.h>
#include <wlr/types/wlr_output_layout.h>

#include "xdg-shell-client-protocol.h"
#include "tablet-unstable-v2-client-protocol.h"
#include "primary-selection-unstable-v1-client-protocol.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "core/gowl-tablet.h"
#include "core/gowl-input-capture.h"
#include "boxed/gowl-input-barrier.h"
#include "boxed/gowl-input-zone.h"
#include "interfaces/gowl-mouse-handler.h"
#include "interfaces/gowl-lock-handler.h"
#include "core/gowl-cursor.h"
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/types/wlr_tablet_v2.h>
#include "module/gowl-module-manager.h"

/* ── A module that watches the pointer ───────────────────────────── */

/*
 * A GowlMouseHandler that counts what it is offered and claims nothing,
 * unless told to take the next release -- what the menu does when a
 * click outside closes it, and the screenshot selection when it ends.
 */
#define TEST_TYPE_MOUSE (test_mouse_get_type())
G_DECLARE_FINAL_TYPE(TestMouse, test_mouse, TEST, MOUSE, GowlModule)

struct _TestMouse {
	GowlModule parent_instance;
	gint       buttons;
	gint       axes;
	gboolean   eat_release;
	/* Set by a test: the releases offered while a move was running. */
	GowlCompositor *comp;
	gint       releases_in_move;
};

static void test_mouse_iface_init(GowlMouseHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(TestMouse, test_mouse, GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_MOUSE_HANDLER, test_mouse_iface_init))

static gboolean
test_mouse_button(GowlMouseHandler *h, guint button, guint state,
                  guint modifiers)
{
	TestMouse *self = TEST_MOUSE(h);

	(void)button;
	(void)modifiers;
	self->buttons++;
	if (state == 0 && self->comp != NULL
	    && self->comp->cursor_mode == GOWL_CURSOR_MODE_MOVE)
		self->releases_in_move++;
	if (state == 0 && self->eat_release) {
		self->eat_release = FALSE;
		return TRUE;
	}
	return FALSE;
}

static gboolean
test_mouse_motion(GowlMouseHandler *h, gdouble x, gdouble y)
{
	(void)h;
	(void)x;
	(void)y;
	return FALSE;
}

static gboolean
test_mouse_axis(GowlMouseHandler *h, guint axis, gdouble delta,
                gint discrete, guint modifiers)
{
	(void)axis;
	(void)delta;
	(void)discrete;
	(void)modifiers;
	TEST_MOUSE(h)->axes++;
	return FALSE;
}

static void
test_mouse_iface_init(GowlMouseHandlerInterface *iface)
{
	iface->handle_button = test_mouse_button;
	iface->handle_motion = test_mouse_motion;
	iface->handle_axis = test_mouse_axis;
}

static gboolean
test_mouse_activate(GowlModule *mod)
{
	(void)mod;
	return TRUE;
}

static const gchar *
test_mouse_get_name(GowlModule *mod)
{
	(void)mod;
	return "test-mouse";
}

static void
test_mouse_class_init(TestMouseClass *klass)
{
	GowlModuleClass *mod_class = GOWL_MODULE_CLASS(klass);

	mod_class->activate = test_mouse_activate;
	mod_class->get_name = test_mouse_get_name;
}

static void
test_mouse_init(TestMouse *self)
{
	(void)self;
}

/* ── A client with a pointer ─────────────────────────────────────── */

typedef struct {
	const gchar *socket;
	const gchar *title;

	struct wl_display    *display;
	struct wl_registry   *registry;
	struct wl_compositor *compositor;
	struct wl_shm        *shm;
	struct wl_seat       *seat;
	struct wl_pointer    *pointer;
	struct wl_data_device_manager *ddm;
	struct wl_data_device *data_device;
	struct wl_data_source *source;
	struct xdg_wm_base   *wm_base;
	struct zwp_tablet_manager_v2 *tablet_mgr;
	struct zwp_primary_selection_device_manager_v1 *psm;
	struct zwlr_data_control_manager_v1 *dcm;
	struct zwp_tablet_seat_v2    *tablet_seat;
	gboolean              speaks_tablet;   /* bind tablet-v2 */
	struct wl_surface    *surface;
	struct xdg_surface   *xdg_surface;
	struct xdg_toplevel  *toplevel;

	/* Shared with the test thread, under @lock. */
	GMutex   lock;
	guint32  press_serial;   /* serial of the newest button press */
	gint     presses;
	gint     releases;
	gint     axes;
	gboolean want_move;      /* send xdg_toplevel.move ... */
	guint32  move_serial;    /* ... with this serial */
	gboolean want_drag;      /* start a drag with press_serial */
	gboolean want_popup;     /* open a grabbing popup on press_serial */
	guint32  tool_down_serial;  /* serial of the newest pen tool down */
	guint32  enter_serial;   /* serial of the newest pointer enter */
	gboolean want_selection; /* set the clipboard with enter_serial */
	gboolean want_primary;   /* set the primary selection, enter_serial */
	gboolean want_dc;        /* set the clipboard through data-control */
	gint     tool_downs;
	gint     popup_enters;   /* pointer events on the popup */
	gint     popup_motions;
	gint     popup_releases;
	gint     parent_releases;

	/* The popup; client thread only, but read by the test after the
	 * thread has made it. */
	struct wl_surface   *psurf;
	struct xdg_surface  *pxdg;
	struct xdg_popup    *popup;
	struct wl_surface   *pointer_on;   /* surface the pointer is in */

	/* Client thread only. */
	gint     want_w, want_h;

	gint     mapped;
	gint     stop;
} Client;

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
	fd = g_file_open_tmp("gowl-grab-XXXXXX", &path, NULL);
	g_assert_cmpint(fd, >=, 0);
	g_unlink(path);
	g_assert_cmpint(ftruncate(fd, (off_t)size), ==, 0);
	data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	g_assert_true(data != MAP_FAILED);
	memset(data, 0xFF, size);
	pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
	buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4,
	                                   WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	munmap(data, size);
	return buffer;
}

static void
on_toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w,
                      int32_t h, struct wl_array *states)
{
	Client *c = data;

	(void)t;
	(void)states;
	c->want_w = w;
	c->want_h = h;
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
	Client           *c = data;
	struct wl_buffer *buffer;

	xdg_surface_ack_configure(s, serial);
	buffer = make_buffer(c, c->want_w > 0 ? c->want_w : 300,
	                     c->want_h > 0 ? c->want_h : 300);
	wl_surface_attach(c->surface, buffer, 0, 0);
	wl_surface_damage_buffer(c->surface, 0, 0, INT32_MAX, INT32_MAX);
	wl_surface_commit(c->surface);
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

/* The pointer: the buttons, and which surface (window or popup) the
 * pointer is in. */
static void
p_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf,
        wl_fixed_t x, wl_fixed_t y)
{
	Client *c = d;

	(void)p; (void)x; (void)y;
	g_mutex_lock(&c->lock);
	c->enter_serial = s;
	c->pointer_on = sf;
	if (sf != NULL && sf == c->psurf)
		c->popup_enters++;
	g_mutex_unlock(&c->lock);
}

static void
p_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf)
{
	Client *c = d;

	(void)p; (void)s; (void)sf;
	g_mutex_lock(&c->lock);
	c->pointer_on = NULL;
	g_mutex_unlock(&c->lock);
}

static void
p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x,
         wl_fixed_t y)
{
	Client *c = d;

	(void)p; (void)t; (void)x; (void)y;
	g_mutex_lock(&c->lock);
	if (c->pointer_on != NULL && c->pointer_on == c->psurf)
		c->popup_motions++;
	g_mutex_unlock(&c->lock);
}

static void
p_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
         uint32_t button, uint32_t state)
{
	Client *c = data;

	(void)p; (void)time; (void)button;
	g_mutex_lock(&c->lock);
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		c->press_serial = serial;
		c->presses++;
	} else {
		c->releases++;
		if (c->pointer_on != NULL && c->pointer_on == c->psurf)
			c->popup_releases++;
		else if (c->pointer_on != NULL && c->pointer_on == c->surface)
			c->parent_releases++;
	}
	g_mutex_unlock(&c->lock);
}

static void
p_axis(void *data, struct wl_pointer *p, uint32_t t, uint32_t a,
       wl_fixed_t v)
{
	Client *c = data;

	(void)p; (void)t; (void)a; (void)v;
	g_mutex_lock(&c->lock);
	c->axes++;
	g_mutex_unlock(&c->lock);
}

static const struct wl_pointer_listener pointer_listener = {
	.enter = p_enter, .leave = p_leave, .motion = p_motion,
	.button = p_button, .axis = p_axis,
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
	else if (g_strcmp0(iface, wl_seat_interface.name) == 0)
		c->seat = wl_registry_bind(reg, name, &wl_seat_interface, 1);
	else if (g_strcmp0(iface, wl_data_device_manager_interface.name) == 0)
		c->ddm = wl_registry_bind(reg, name,
		                          &wl_data_device_manager_interface, 1);
	else if (g_strcmp0(iface, xdg_wm_base_interface.name) == 0)
		c->wm_base = wl_registry_bind(reg, name,
		                              &xdg_wm_base_interface, 1);
	else if (g_strcmp0(iface,
	                   zwp_primary_selection_device_manager_v1_interface.name)
	         == 0)
		c->psm = wl_registry_bind(reg, name,
			&zwp_primary_selection_device_manager_v1_interface, 1);
	else if (g_strcmp0(iface, zwlr_data_control_manager_v1_interface.name)
	         == 0)
		c->dcm = wl_registry_bind(reg, name,
			&zwlr_data_control_manager_v1_interface, 1);
	else if (c->speaks_tablet
	         && g_strcmp0(iface, zwp_tablet_manager_v2_interface.name) == 0)
		c->tablet_mgr = wl_registry_bind(reg, name,
		                                 &zwp_tablet_manager_v2_interface,
		                                 1);
}

static void
on_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data;
	(void)reg;
	(void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = on_global, .global_remove = on_global_remove,
};

static void
src_target(void *d, struct wl_data_source *s, const char *m)
{
	(void)d; (void)s; (void)m;
}

static void
src_send(void *d, struct wl_data_source *s, const char *m, int32_t fd)
{
	(void)d; (void)s; (void)m;
	close(fd);
}

static void
src_cancelled(void *d, struct wl_data_source *s)
{
	(void)d;
	wl_data_source_destroy(s);
}

static const struct wl_data_source_listener source_listener = {
	.target = src_target, .send = src_send, .cancelled = src_cancelled,
};

/* A pen, the tablet-v2 way: only its down serial is read. */
static void tool_type(void *d, struct zwp_tablet_tool_v2 *t, uint32_t a)
{ (void)d; (void)t; (void)a; }
static void tool_hw_serial(void *d, struct zwp_tablet_tool_v2 *t,
                           uint32_t a, uint32_t b)
{ (void)d; (void)t; (void)a; (void)b; }
static void tool_hw_id(void *d, struct zwp_tablet_tool_v2 *t, uint32_t a,
                       uint32_t b)
{ (void)d; (void)t; (void)a; (void)b; }
static void tool_capability(void *d, struct zwp_tablet_tool_v2 *t,
                            uint32_t a)
{ (void)d; (void)t; (void)a; }
static void tool_done(void *d, struct zwp_tablet_tool_v2 *t)
{ (void)d; (void)t; }
static void tool_removed(void *d, struct zwp_tablet_tool_v2 *t)
{ (void)d; (void)t; }
static void tool_prox_in(void *d, struct zwp_tablet_tool_v2 *t, uint32_t s,
                         struct zwp_tablet_v2 *tb, struct wl_surface *sf)
{ (void)d; (void)t; (void)s; (void)tb; (void)sf; }
static void tool_prox_out(void *d, struct zwp_tablet_tool_v2 *t)
{ (void)d; (void)t; }
static void
tool_down(void *d, struct zwp_tablet_tool_v2 *t, uint32_t serial)
{
	Client *c = d;

	(void)t;
	g_mutex_lock(&c->lock);
	c->tool_down_serial = serial;
	c->tool_downs++;
	g_mutex_unlock(&c->lock);
}
static void tool_up(void *d, struct zwp_tablet_tool_v2 *t)
{ (void)d; (void)t; }
static void tool_motion(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t x,
                        wl_fixed_t y)
{ (void)d; (void)t; (void)x; (void)y; }
static void tool_u32(void *d, struct zwp_tablet_tool_v2 *t, uint32_t a)
{ (void)d; (void)t; (void)a; }
static void tool_tilt(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t a,
                      wl_fixed_t b)
{ (void)d; (void)t; (void)a; (void)b; }
static void tool_fixed(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t a)
{ (void)d; (void)t; (void)a; }
static void tool_slider(void *d, struct zwp_tablet_tool_v2 *t, int32_t a)
{ (void)d; (void)t; (void)a; }
static void tool_wheel(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t a,
                       int32_t b)
{ (void)d; (void)t; (void)a; (void)b; }
static void tool_button(void *d, struct zwp_tablet_tool_v2 *t, uint32_t s,
                        uint32_t b, uint32_t st)
{ (void)d; (void)t; (void)s; (void)b; (void)st; }

static const struct zwp_tablet_tool_v2_listener tool_listener = {
	.type = tool_type, .hardware_serial = tool_hw_serial,
	.hardware_id_wacom = tool_hw_id, .capability = tool_capability,
	.done = tool_done, .removed = tool_removed,
	.proximity_in = tool_prox_in, .proximity_out = tool_prox_out,
	.down = tool_down, .up = tool_up, .motion = tool_motion,
	.pressure = tool_u32, .distance = tool_u32, .tilt = tool_tilt,
	.rotation = tool_fixed, .slider = tool_slider, .wheel = tool_wheel,
	.button = tool_button, .frame = tool_u32,
};

static void
tseat_tablet(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_v2 *t)
{ (void)d; (void)s; (void)t; }
static void
tseat_tool(void *d, struct zwp_tablet_seat_v2 *s,
           struct zwp_tablet_tool_v2 *t)
{
	(void)s;
	zwp_tablet_tool_v2_add_listener(t, &tool_listener, d);
}
static void
tseat_pad(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_pad_v2 *p)
{ (void)d; (void)s; (void)p; }
static const struct zwp_tablet_seat_v2_listener tablet_seat_listener = {
	.tablet_added = tseat_tablet, .tool_added = tseat_tool,
	.pad_added = tseat_pad,
};

/* The popup: a 150x150 menu, drawn when configured. */
static void
popup_configure(void *d, struct xdg_popup *x, int32_t a, int32_t b,
                int32_t w, int32_t h)
{ (void)d; (void)x; (void)a; (void)b; (void)w; (void)h; }
static void
popup_done(void *d, struct xdg_popup *x)
{ (void)d; (void)x; }
static void
popup_repositioned(void *d, struct xdg_popup *x, uint32_t t)
{ (void)d; (void)x; (void)t; }
static const struct xdg_popup_listener popup_listener = {
	.configure = popup_configure, .popup_done = popup_done,
	.repositioned = popup_repositioned,
};

static void
popup_surface_configure(void *d, struct xdg_surface *s, uint32_t serial)
{
	Client *c = d;

	xdg_surface_ack_configure(s, serial);
	wl_surface_attach(c->psurf, make_buffer(c, 150, 150), 0, 0);
	wl_surface_damage_buffer(c->psurf, 0, 0, INT32_MAX, INT32_MAX);
	wl_surface_commit(c->psurf);
}
static const struct xdg_surface_listener popup_surface_listener = {
	.configure = popup_surface_configure,
};

/* A menu opened on a press: below and right of (150,150) in the
 * window, grabbing the pointer with that press's serial. */
static void
open_popup(Client *c, guint32 serial)
{
	struct xdg_positioner *pos;

	c->psurf = wl_compositor_create_surface(c->compositor);
	c->pxdg = xdg_wm_base_get_xdg_surface(c->wm_base, c->psurf);
	xdg_surface_add_listener(c->pxdg, &popup_surface_listener, c);
	pos = xdg_wm_base_create_positioner(c->wm_base);
	xdg_positioner_set_size(pos, 150, 150);
	xdg_positioner_set_anchor_rect(pos, 150, 150, 1, 1);
	xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
	xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
	c->popup = xdg_surface_get_popup(c->pxdg, c->xdg_surface, pos);
	xdg_popup_add_listener(c->popup, &popup_listener, c);
	xdg_popup_grab(c->popup, c->seat, serial);
	xdg_positioner_destroy(pos);
	wl_surface_commit(c->psurf);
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
	if (c->compositor == NULL || c->shm == NULL || c->wm_base == NULL
	    || c->seat == NULL || c->ddm == NULL) {
		g_atomic_int_set(&c->stop, 1);
		wl_display_disconnect(c->display);
		return NULL;
	}
	/* A tablet seat is what makes this client's surfaces accept
	 * tablet-v2 (wlr_surface_accepts_tablet_v2()); nothing it is sent
	 * there is read. */
	if (c->tablet_mgr != NULL) {
		c->tablet_seat = zwp_tablet_manager_v2_get_tablet_seat(
			c->tablet_mgr, c->seat);
		zwp_tablet_seat_v2_add_listener(c->tablet_seat,
		                                &tablet_seat_listener, c);
	}
	c->pointer = wl_seat_get_pointer(c->seat);
	wl_pointer_add_listener(c->pointer, &pointer_listener, c);
	c->data_device = wl_data_device_manager_get_data_device(c->ddm,
	                                                        c->seat);
	xdg_wm_base_add_listener(c->wm_base, &wm_base_listener, c);
	c->surface = wl_compositor_create_surface(c->compositor);
	c->xdg_surface = xdg_wm_base_get_xdg_surface(c->wm_base, c->surface);
	xdg_surface_add_listener(c->xdg_surface, &surface_listener, c);
	c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
	xdg_toplevel_add_listener(c->toplevel, &toplevel_listener, c);
	xdg_toplevel_set_title(c->toplevel, c->title);
	wl_surface_commit(c->surface);

	while (!g_atomic_int_get(&c->stop)) {
		gboolean move, drag, popup, selection, primary, dc;
		guint32  move_serial, press_serial, enter_serial;

		g_mutex_lock(&c->lock);
		move = c->want_move;
		move_serial = c->move_serial;
		drag = c->want_drag;
		popup = c->want_popup;
		selection = c->want_selection;
		primary = c->want_primary;
		dc = c->want_dc;
		enter_serial = c->enter_serial;
		c->want_selection = FALSE;
		c->want_primary = FALSE;
		c->want_dc = FALSE;
		press_serial = c->press_serial;
		c->want_move = FALSE;
		c->want_drag = FALSE;
		c->want_popup = FALSE;
		g_mutex_unlock(&c->lock);

		if (popup)
			open_popup(c, press_serial);
		if (selection) {
			struct wl_data_source *src =
				wl_data_device_manager_create_data_source(
					c->ddm);

			wl_data_source_add_listener(src, &source_listener, c);
			wl_data_source_offer(src, "text/plain");
			wl_data_device_set_selection(c->data_device, src,
			                             enter_serial);
		}
		if (primary && c->psm != NULL) {
			struct zwp_primary_selection_source_v1 *psrc =
				zwp_primary_selection_device_manager_v1_create_source(
					c->psm);
			struct zwp_primary_selection_device_v1 *pdev =
				zwp_primary_selection_device_manager_v1_get_device(
					c->psm, c->seat);

			zwp_primary_selection_source_v1_offer(psrc, "text/plain");
			zwp_primary_selection_device_v1_set_selection(pdev, psrc,
			                                              enter_serial);
		}
		if (dc && c->dcm != NULL) {
			struct zwlr_data_control_source_v1 *dsrc =
				zwlr_data_control_manager_v1_create_data_source(
					c->dcm);
			struct zwlr_data_control_device_v1 *ddev =
				zwlr_data_control_manager_v1_get_data_device(
					c->dcm, c->seat);

			zwlr_data_control_source_v1_offer(dsrc, "text/plain");
			zwlr_data_control_device_v1_set_selection(ddev, dsrc);
		}

		if (move)
			xdg_toplevel_move(c->toplevel, c->seat, move_serial);
		if (drag) {
			c->source = wl_data_device_manager_create_data_source(
				c->ddm);
			wl_data_source_add_listener(c->source,
			                            &source_listener, c);
			wl_data_source_offer(c->source, "text/plain");
			wl_data_device_start_drag(c->data_device, c->source,
			                          c->surface, NULL,
			                          press_serial);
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

/* ── The rig ─────────────────────────────────────────────────────── */

typedef struct {
	gchar             *runtime;
	GowlConfig        *config;
	GowlModuleManager *modules;
	GowlCompositor    *compositor;
	Client             ca, cb;
	GThread           *ta, *tb;
	GowlClient        *a, *b;
	TestMouse         *mouse;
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

static gboolean
rig_up(Rig *r, gboolean sloppy)
{
	GError *error = NULL;
	gint64  deadline;
	GList  *l;

	memset(r, 0, sizeof(*r));
	r->runtime = g_build_filename(g_get_tmp_dir(), "gowl-grab-XXXXXX",
	                              NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);

	r->config = gowl_config_new();
	gowl_config_set_lock_command(r->config, "");
	g_object_set(r->config, "sloppyfocus", sloppy, NULL);
	r->modules = gowl_module_manager_new();
	g_assert_true(gowl_module_manager_register(r->modules,
	                                           TEST_TYPE_MOUSE, NULL));
	gowl_module_manager_activate_all(r->modules);
	r->mouse = TEST_MOUSE(gowl_module_manager_find_module(r->modules,
	                                                      "test-mouse"));
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	gowl_compositor_set_module_manager(r->compositor, r->modules);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_test_message("no compositor: %s",
		               error != NULL ? error->message : "?");
		g_clear_error(&error);
		g_clear_object(&r->compositor);
		return FALSE;
	}
	wlr_seat_set_capabilities(r->compositor->wlr_seat,
	                          WL_SEAT_CAPABILITY_POINTER);

	g_mutex_init(&r->ca.lock);
	g_mutex_init(&r->cb.lock);
	r->ca.socket = gowl_compositor_get_socket_name(r->compositor);
	r->cb.socket = r->ca.socket;
	r->ca.title = "win-a";
	r->cb.title = "win-b";
	/* B is the tablet-aware one: an inking canvas beside A's plain
	 * widgets. */
	r->cb.speaks_tablet = TRUE;
	r->ta = g_thread_new("a", client_thread, &r->ca);
	pump(r, 100);
	r->tb = g_thread_new("b", client_thread, &r->cb);

	deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline
	       && (r->a == NULL || r->b == NULL)) {
		pump(r, 10);
		for (l = gowl_compositor_get_clients(r->compositor); l != NULL;
		     l = l->next) {
			if (gowl_client_get_wlr_surface(l->data) == NULL)
				continue;
			if (g_strcmp0(gowl_client_get_title(l->data),
			              "win-a") == 0)
				r->a = l->data;
			if (g_strcmp0(gowl_client_get_title(l->data),
			              "win-b") == 0)
				r->b = l->data;
		}
	}
	if (r->a == NULL || r->b == NULL)
		return FALSE;
	gowl_compositor_set_client_floating(r->compositor, r->a, TRUE);
	gowl_compositor_resize_client(r->compositor, r->a, 100, 100, 300, 300);
	gowl_compositor_set_client_floating(r->compositor, r->b, TRUE);
	gowl_compositor_resize_client(r->compositor, r->b, 600, 100, 300, 300);
	pump(r, 150);
	return TRUE;
}

static void
rig_down(Rig *r)
{
	g_atomic_int_set(&r->ca.stop, 1);
	g_atomic_int_set(&r->cb.stop, 1);
	if (r->ta != NULL)
		g_thread_join(r->ta);
	if (r->tb != NULL)
		g_thread_join(r->tb);
	if (r->compositor != NULL)
		pump(r, 20);
	g_clear_object(&r->compositor);
	g_clear_object(&r->modules);
	g_clear_object(&r->config);
	g_mutex_clear(&r->ca.lock);
	g_mutex_clear(&r->cb.lock);
	g_rmdir(r->runtime);
	g_free(r->runtime);
}

#define RIG_OR_SKIP(r, sloppy) \
	G_STMT_START { \
		if (!rig_up((r), (sloppy))) { \
			g_test_skip("no headless compositor here"); \
			rig_down(r); \
			return; \
		} \
	} G_STMT_END

static struct wlr_surface *
ptr_focus(Rig *r)
{
	return r->compositor->wlr_seat->pointer_state.focused_surface;
}

static gint
client_count(Client *c, gint *field)
{
	gint v;

	g_mutex_lock(&c->lock);
	v = *field;
	g_mutex_unlock(&c->lock);
	return v;
}

/* ── The cases ───────────────────────────────────────────────────── */

/*
 * Press in A, drag over B, let go.  While held, A keeps the pointer and
 * (sloppy focus on) the keyboard; A sees its own release; afterwards B
 * is entered without waiting for another motion.
 */
static void
test_implicit_grab(void)
{
	Rig r;

	RIG_OR_SKIP(&r, TRUE);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	g_assert_true(ptr_focus(&r) == gowl_client_get_wlr_surface(r.a));
	g_assert_true(gowl_compositor_get_focused_client(r.compositor) == r.a);

	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 30);
	gowl_compositor_inject_pointer_warp(r.compositor, 700, 200);
	pump(&r, 30);

	/* Still A's, both of them. */
	g_assert_true(ptr_focus(&r) == gowl_client_get_wlr_surface(r.a));
	g_assert_true(gowl_compositor_get_focused_client(r.compositor) == r.a);
	/* And the surface-local position runs on past A's right edge. */
	g_assert_cmpfloat(r.compositor->wlr_seat->pointer_state.sx, >, 300.0);

	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 50);
	g_assert_cmpint(client_count(&r.ca, &r.ca.releases), ==, 1);
	g_assert_cmpuint(r.compositor->wlr_seat->pointer_state.button_count,
	                 ==, 0);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	g_assert_true(ptr_focus(&r) == gowl_client_get_wlr_surface(r.b));

	rig_down(&r);
}

/*
 * Two buttons down, one let go: the grab is still the press's until the
 * last one comes up.
 */
static void
test_implicit_grab_needs_every_button_up(void)
{
	Rig r;

	RIG_OR_SKIP(&r, FALSE);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	gowl_compositor_inject_button(r.compositor, BTN_RIGHT, TRUE);
	gowl_compositor_inject_button(r.compositor, BTN_RIGHT, FALSE);
	pump(&r, 30);
	g_assert_cmpint(r.compositor->cursor_mode, ==,
	                GOWL_CURSOR_MODE_PRESSED);
	gowl_compositor_inject_pointer_warp(r.compositor, 700, 200);
	pump(&r, 30);
	g_assert_true(ptr_focus(&r) == gowl_client_get_wlr_surface(r.a));
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 30);
	g_assert_true(ptr_focus(&r) == gowl_client_get_wlr_surface(r.b));

	rig_down(&r);
}

/*
 * A move A asked for on the press of its title bar; a second button
 * pressed in the middle.  The window keeps following, letting go of
 * the first button does not drop it, and the last release ends the grab
 * whole: mode, grabbed window, and A's own press handed back.
 */
static void
test_second_button_keeps_move(void)
{
	Rig r;
	gint x0;

	RIG_OR_SKIP(&r, FALSE);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 30);
	g_assert_true(gowl_compositor_begin_move(r.compositor, r.a));
	gowl_compositor_inject_pointer_warp(r.compositor, 250, 200);
	pump(&r, 30);
	x0 = r.a->geom.x;

	gowl_compositor_inject_button(r.compositor, BTN_RIGHT, TRUE);
	pump(&r, 30);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_MOVE);
	g_assert_true(r.compositor->grabbed_client == r.a);

	gowl_compositor_inject_pointer_warp(r.compositor, 350, 200);
	pump(&r, 30);
	g_assert_cmpint(r.a->geom.x, ==, x0 + 100);

	/* The button that started it comes up first: still moving. */
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 30);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_MOVE);

	gowl_compositor_inject_button(r.compositor, BTN_RIGHT, FALSE);
	pump(&r, 50);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	g_assert_null(r.compositor->grabbed_client);
	g_assert_cmpuint(r.compositor->wlr_seat->pointer_state.button_count,
	                 ==, 0);
	/* A was pressed and must see that press end. */
	g_assert_cmpint(client_count(&r.ca, &r.ca.releases), ==, 1);

	rig_down(&r);
}

/*
 * A compositor confinement on A holds the cursor inside A with a
 * button down, as it does with none.
 */
static void
test_confine_holds_while_pressed(void)
{
	Rig r;

	RIG_OR_SKIP(&r, FALSE);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	g_assert_true(gowl_compositor_confine_pointer(r.compositor, r.a));
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 30);
	gowl_compositor_inject_pointer_motion(r.compositor, 500, 0);
	pump(&r, 30);
	g_assert_cmpfloat(r.compositor->wlr_cursor->x, <, 400.0);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 30);

	rig_down(&r);
}

/* Ask B's client to send xdg_toplevel.move with @serial. */
static void
request_move(Rig *r, guint32 serial)
{
	g_mutex_lock(&r->cb.lock);
	r->cb.move_serial = serial;
	r->cb.want_move = TRUE;
	g_mutex_unlock(&r->cb.lock);
	pump(r, 60);
}

/*
 * B's own move request: refused with no button down, refused for a
 * serial that is not its press, honoured for the press it was sent.
 */
static void
test_client_move_needs_its_press(void)
{
	Rig r;
	guint32 serial;

	RIG_OR_SKIP(&r, FALSE);

	gowl_compositor_inject_pointer_warp(r.compositor, 700, 200);
	pump(&r, 30);

	/* Nothing held: a move now would never end. */
	request_move(&r, 1);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	g_assert_null(r.compositor->grabbed_client);

	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 50);
	g_assert_cmpint(client_count(&r.cb, &r.cb.presses), ==, 1);
	g_mutex_lock(&r.cb.lock);
	serial = r.cb.press_serial;
	g_mutex_unlock(&r.cb.lock);

	/* Held, but not the press this serial names. */
	request_move(&r, serial + 1000);
	g_assert_cmpint(r.compositor->cursor_mode, !=, GOWL_CURSOR_MODE_MOVE);

	/* The real one. */
	request_move(&r, serial);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_MOVE);
	g_assert_true(r.compositor->grabbed_client == r.b);

	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 50);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	g_assert_null(r.compositor->grabbed_client);

	rig_down(&r);
}

/*
 * A drags something out of itself and drops it on B.  Enter is not sent
 * during a drag, so after the drop the pointer focus has to be given to
 * B; it used to stay on A until the pointer moved again.
 */
/*
 * A KVM barrier crossed mid-drag (InputCapture activating while a
 * button is down): the press is let go of here.  The implicit grab
 * stayed up and the release went to the other machine, so on the way
 * back the pointer was pinned to the window the press went to and the
 * seat held the button.  Now the window is sent its release, the mode
 * is NORMAL and nothing is held; after the capture ends, the pointer
 * enters what is under it.
 */
static void
test_barrier_mid_drag_lets_go(void)
{
	Rig r;
	g_autoptr(GowlInputCapture) cap = gowl_input_capture_new();
	struct wlr_box box;
	GList *zones = NULL, *bars = NULL;

	RIG_OR_SKIP(&r, FALSE);
	wlr_output_layout_get_box(r.compositor->output_layout, NULL, &box);
	zones = g_list_append(zones, gowl_input_zone_new(box.width, box.height,
	                                                 box.x, box.y, "X"));
	gowl_input_capture_set_zones(cap, zones);
	g_list_free_full(zones, (GDestroyNotify)gowl_input_zone_free);
	bars = g_list_append(bars, gowl_input_barrier_new(1, box.x, box.y,
	                     box.x, box.y + box.height));
	g_assert_true(gowl_input_capture_set_barriers(cap, bars, NULL, NULL));
	g_list_free_full(bars, (GDestroyNotify)gowl_input_barrier_free);
	gowl_input_capture_enable(cap);
	gowl_compositor_set_input_capture(r.compositor, cap);

	/* Press in A and drag over B: the implicit grab holds it in A. */
	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 30);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_PRESSED);

	/* The pointer goes through the barrier. */
	g_assert_true(gowl_input_capture_check_crossing(cap, box.x + 5, 200,
	                                                box.x - 5, 200));
	pump(&r, 30);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	g_assert_cmpuint(r.compositor->held_count, ==, 0);
	g_assert_cmpuint(r.compositor->wlr_seat->pointer_state.button_count,
	                 ==, 0);
	g_assert_cmpint(client_count(&r.ca, &r.ca.releases), ==, 1);

	/* The release happens on the other machine; then it comes back. */
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	gowl_input_capture_deactivate(cap);
	gowl_compositor_inject_pointer_warp(r.compositor, 700, 200);
	pump(&r, 30);
	g_assert_true(ptr_focus(&r) == gowl_client_get_wlr_surface(r.b));

	gowl_compositor_set_input_capture(r.compositor, NULL);
	rig_down(&r);
}

/*
 * The modules hear every button of a move, the last release included,
 * while the mode is still MOVE: a hotkey or an observer counting
 * buttons used to miss them, and floatdesk's drop never ran because the
 * release ended the grab and returned before any module was asked.
 * What a module answers does not change the grab.
 */
static void
test_modules_hear_the_drag(void)
{
	Rig r;

	RIG_OR_SKIP(&r, FALSE);
	r.mouse->comp = r.compositor;
	r.mouse->eat_release = TRUE;   /* answered TRUE: must not matter */
	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 30);
	g_assert_true(gowl_compositor_begin_move(r.compositor, r.a));
	gowl_compositor_inject_pointer_warp(r.compositor, 300, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 30);
	g_assert_cmpint(r.mouse->releases_in_move, ==, 1);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	g_assert_null(r.compositor->grabbed_client);
	r.mouse->comp = NULL;
	rig_down(&r);
}

/*
 * Press on a window, a menu opens on the press with a popup grab, drag
 * into the menu, let go on it.  The implicit grab pinned the pointer to
 * the window while the button was down, so the menu saw no hover, and
 * the release went to the window at window coordinates -- the menu item
 * under the pointer was never chosen.  Under a popup grab the pointer
 * follows the hit test (within the client, as wlroots' grab enforces),
 * and the release goes to the menu: wlroots forgot the press when the
 * pointer entered the menu, so the compositor sends it there itself.
 */
static void
test_popup_press_drag_release(void)
{
	Rig r;

	RIG_OR_SKIP(&r, FALSE);
	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 50);
	g_mutex_lock(&r.ca.lock);
	r.ca.want_popup = TRUE;
	g_mutex_unlock(&r.ca.lock);
	pump(&r, 200);

	gowl_compositor_inject_pointer_warp(r.compositor, 300, 300);
	pump(&r, 50);
	gowl_compositor_inject_pointer_warp(r.compositor, 320, 320);
	pump(&r, 50);
	g_assert_cmpint(client_count(&r.ca, &r.ca.popup_enters), >=, 1);
	g_assert_cmpint(client_count(&r.ca, &r.ca.popup_motions), >=, 1);

	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 80);
	g_assert_cmpint(client_count(&r.ca, &r.ca.popup_releases), ==, 1);
	g_assert_cmpint(client_count(&r.ca, &r.ca.parent_releases), ==, 0);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	g_assert_cmpuint(r.compositor->held_count, ==, 0);
	rig_down(&r);
}

static void
test_drop_enters_the_target(void)
{
	Rig r;
	gint64 deadline;

	RIG_OR_SKIP(&r, FALSE);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 50);
	g_assert_cmpint(client_count(&r.ca, &r.ca.presses), ==, 1);

	g_mutex_lock(&r.ca.lock);
	r.ca.want_drag = TRUE;
	g_mutex_unlock(&r.ca.lock);
	deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
	while (r.compositor->wlr_seat->drag == NULL
	       && g_get_monotonic_time() < deadline)
		pump(&r, 10);
	g_assert_nonnull(r.compositor->wlr_seat->drag);

	gowl_compositor_inject_pointer_warp(r.compositor, 700, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 80);

	g_assert_null(r.compositor->wlr_seat->drag);
	g_assert_true(ptr_focus(&r) == gowl_client_get_wlr_surface(r.b));

	rig_down(&r);
}

/*
 * A module takes the release of a press A was given.  A must still be
 * told the button came up, or the seat holds it for good and drops
 * every later click on A as a repeat.
 */
static void
test_module_release_reaches_the_window(void)
{
	Rig r;

	RIG_OR_SKIP(&r, FALSE);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 30);
	g_assert_cmpint(client_count(&r.ca, &r.ca.presses), ==, 1);

	r.mouse->eat_release = TRUE;
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 50);
	g_assert_false(r.mouse->eat_release);
	g_assert_cmpuint(r.compositor->wlr_seat->pointer_state.button_count,
	                 ==, 0);
	g_assert_cmpint(client_count(&r.ca, &r.ca.releases), ==, 1);

	/* And the next click is a click, not a repeat. */
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 50);
	g_assert_cmpint(client_count(&r.ca, &r.ca.presses), ==, 2);

	rig_down(&r);
}

/*
 * The built-in lock, with no lock surface up: what a lock client that
 * has not mapped yet, or has died, leaves.  The backdrop has no surface,
 * and the hit test used to go on down to A behind it.  Nothing may reach
 * A -- not the pointer focus it had, not a click, not the wheel -- and
 * no module (a wheel hotkey) hears the wheel either.
 */
static void
test_locked_pointer_reaches_no_window(void)
{
	Rig r;
	gint axes_before;

	RIG_OR_SKIP(&r, FALSE);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	g_assert_true(ptr_focus(&r) == gowl_client_get_wlr_surface(r.a));

	gowl_compositor_set_locked(r.compositor, TRUE);
	pump(&r, 30);
	/* Taken away at once, not at the next motion. */
	g_assert_null(ptr_focus(&r));

	gowl_compositor_inject_pointer_warp(r.compositor, 250, 250);
	pump(&r, 30);
	g_assert_null(ptr_focus(&r));

	axes_before = r.mouse->axes;
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	gowl_compositor_inject_axis(r.compositor, FALSE, 10.0, 1);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 50);
	g_assert_cmpint(client_count(&r.ca, &r.ca.presses), ==, 0);
	g_assert_cmpint(client_count(&r.ca, &r.ca.axes), ==, 0);
	g_assert_cmpint(r.mouse->axes, ==, axes_before);

	gowl_compositor_set_locked(r.compositor, FALSE);
	pump(&r, 30);
	g_assert_true(ptr_focus(&r) == gowl_client_get_wlr_surface(r.a));

	rig_down(&r);
}

/*
 * A move running when the lock comes up ends there: the window does
 * not follow the pointer behind the lock, and A gets its press back.
 */
static void
test_lock_ends_a_move(void)
{
	Rig r;
	gint x0;

	RIG_OR_SKIP(&r, FALSE);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 30);
	g_assert_true(gowl_compositor_begin_move(r.compositor, r.a));

	gowl_compositor_set_locked(r.compositor, TRUE);
	pump(&r, 30);
	g_assert_cmpint(r.compositor->cursor_mode, !=, GOWL_CURSOR_MODE_MOVE);
	g_assert_null(r.compositor->grabbed_client);
	g_assert_cmpint(client_count(&r.ca, &r.ca.releases), ==, 1);

	x0 = r.a->geom.x;
	gowl_compositor_inject_pointer_warp(r.compositor, 400, 200);
	pump(&r, 30);
	g_assert_cmpint(r.a->geom.x, ==, x0);

	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	gowl_compositor_set_locked(r.compositor, FALSE);
	pump(&r, 30);
	g_assert_cmpint(r.a->geom.x, ==, x0);

	rig_down(&r);
}

/* ── A pen ───────────────────────────────────────────────────────── */

/*
 * A tablet device and a pen of our own, handed straight to
 * gowl_tablet_new_device() the way the backend's new-input handler
 * does, and driven by emitting the events libinput would.
 */
typedef struct {
	struct wlr_tablet      tablet;
	struct wlr_tablet_tool tool;
} Pen;

static const struct wlr_tablet_impl pen_impl = { .name = "test-pen" };

static void
pen_up(Rig *r, Pen *p)
{
	memset(p, 0, sizeof(*p));
	wlr_tablet_init(&p->tablet, &pen_impl, "test-pen");
	p->tool.type = WLR_TABLET_TOOL_TYPE_PEN;
	wl_signal_init(&p->tool.events.destroy);
	g_assert_true(gowl_tablet_new_device(r->compositor, &p->tablet.base));
	pump(r, 50);   /* the clients hear about the tablet */
}

static void
pen_down(Rig *r, Pen *p)
{
	(void)r;
	wl_signal_emit_mutable(&p->tool.events.destroy, &p->tool);
	wlr_tablet_finish(&p->tablet);
}

/* Moves the pen to layout position @x, @y. */
static void
pen_move(Rig *r, Pen *p, gdouble x, gdouble y)
{
	struct wlr_tablet_tool_axis_event ev;
	struct wlr_box box;

	wlr_output_layout_get_box(r->compositor->output_layout, NULL, &box);
	memset(&ev, 0, sizeof ev);
	ev.tablet = &p->tablet;
	ev.tool = &p->tool;
	ev.updated_axes = WLR_TABLET_TOOL_AXIS_X | WLR_TABLET_TOOL_AXIS_Y;
	ev.x = (x - box.x) / (gdouble)box.width;
	ev.y = (y - box.y) / (gdouble)box.height;
	wl_signal_emit_mutable(&p->tablet.events.axis, &ev);
	pump(r, 20);
}

static void
pen_tip(Rig *r, Pen *p, gboolean down)
{
	struct wlr_tablet_tool_tip_event ev;

	memset(&ev, 0, sizeof ev);
	ev.tablet = &p->tablet;
	ev.tool = &p->tool;
	ev.state = down ? WLR_TABLET_TOOL_TIP_DOWN : WLR_TABLET_TOOL_TIP_UP;
	wl_signal_emit_mutable(&p->tablet.events.tip, &ev);
	pump(r, 30);
}

/*
 * A stroke that begins on A (plain: the pen is a mouse there) and is
 * lifted over B (tablet-aware).  The press went to the seat as
 * BTN_LEFT, so the release must too; deciding it by what was under the
 * pen at the time sent a tool up instead, and the seat held BTN_LEFT
 * for good.  And the press is a click in every sense: it focuses A.
 */
static void
test_pen_release_follows_its_press(void)
{
	Rig r;
	Pen pen;

	RIG_OR_SKIP(&r, FALSE);
	pen_up(&r, &pen);

	gowl_compositor_focus_client(r.compositor, r.b, TRUE);
	pen_move(&r, &pen, 200, 200);
	pen_tip(&r, &pen, TRUE);
	g_assert_cmpint(client_count(&r.ca, &r.ca.presses), ==, 1);
	/* Focus on click, which the seat-only path never did. */
	g_assert_true(gowl_compositor_get_focused_client(r.compositor) == r.a);

	pen_move(&r, &pen, 700, 200);
	pen_tip(&r, &pen, FALSE);
	g_assert_cmpint(client_count(&r.ca, &r.ca.releases), ==, 1);
	g_assert_cmpuint(r.compositor->wlr_seat->pointer_state.button_count,
	                 ==, 0);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);

	pen_down(&r, &pen);
	rig_down(&r);
}

/*
 * A stroke that begins on B (ink) and is lifted over A ends as ink: no
 * pointer button is left down, and A is not clicked.
 */
static void
test_pen_ink_stays_ink(void)
{
	Rig r;
	Pen pen;

	RIG_OR_SKIP(&r, FALSE);
	pen_up(&r, &pen);

	pen_move(&r, &pen, 700, 200);
	pen_tip(&r, &pen, TRUE);
	g_assert_cmpint(client_count(&r.cb, &r.cb.presses), ==, 0);
	pen_move(&r, &pen, 200, 200);
	pen_tip(&r, &pen, FALSE);
	g_assert_cmpint(client_count(&r.ca, &r.ca.presses), ==, 0);
	g_assert_cmpint(client_count(&r.ca, &r.ca.releases), ==, 0);
	g_assert_cmpuint(r.compositor->wlr_seat->pointer_state.button_count,
	                 ==, 0);

	pen_down(&r, &pen);
	rig_down(&r);
}

/*
 * A tablet-aware window moved by its title bar with a pen: the toolkit
 * asks with the pen's tool-down serial, not a pointer press's.
 * client_may_start_grab() only knew pointer serials, so the pen could
 * not move such a window at all.  Now the grab is the pen's: its motion
 * moves the window and its tip coming up ends the move.
 */
static void
test_pen_moves_a_tablet_window(void)
{
	Rig r;
	Pen pen;
	struct wlr_box before;
	guint32 serial;
	gint i;

	RIG_OR_SKIP(&r, FALSE);
	pen_up(&r, &pen);

	pen_move(&r, &pen, 700, 200);
	pen_tip(&r, &pen, TRUE);
	g_assert_cmpint(client_count(&r.cb, &r.cb.tool_downs), ==, 1);
	g_mutex_lock(&r.cb.lock);
	serial = r.cb.tool_down_serial;
	r.cb.move_serial = serial;
	r.cb.want_move = TRUE;
	g_mutex_unlock(&r.cb.lock);
	for (i = 0; i < 100 && r.compositor->grabbed_client != r.b; i++)
		pump(&r, 5);
	g_assert_true(r.compositor->grabbed_client == r.b);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_MOVE);
	before = r.b->geom;

	pen_move(&r, &pen, 760, 260);
	g_assert_cmpint(r.b->geom.x, ==, before.x + 60);
	g_assert_cmpint(r.b->geom.y, ==, before.y + 60);

	pen_tip(&r, &pen, FALSE);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	g_assert_null(r.compositor->grabbed_client);
	g_assert_null(r.compositor->grab_tool);
	/* Lifted, the pen moves nothing. */
	pen_move(&r, &pen, 800, 300);
	g_assert_cmpint(r.b->geom.x, ==, before.x + 60);

	pen_down(&r, &pen);
	rig_down(&r);
}

/* ── Hunt 3: pointer ─────────────────────────────────────────────── */

/*
 * A lock module that only counts the activity it is told about: what
 * the screenlock module re-arms its auto-lock timer on.  Registered by
 * the one case that needs it, after the rig is up, so no other case
 * runs with a lock handler.
 */
#define TEST_TYPE_LOCK_ACT (test_lock_act_get_type())
G_DECLARE_FINAL_TYPE(TestLockAct, test_lock_act, TEST, LOCK_ACT, GowlModule)

struct _TestLockAct {
	GowlModule parent_instance;
	gint       activity;
};

static void test_lock_act_iface_init(GowlLockHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(TestLockAct, test_lock_act, GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_LOCK_HANDLER, test_lock_act_iface_init))

static void
lock_act_on_activity(GowlLockHandler *h)
{
	TEST_LOCK_ACT(h)->activity++;
}

static void
test_lock_act_iface_init(GowlLockHandlerInterface *iface)
{
	iface->on_activity = lock_act_on_activity;
}

static gboolean
test_lock_act_activate(GowlModule *mod)
{
	(void)mod;
	return TRUE;
}

static const gchar *
test_lock_act_get_name(GowlModule *mod)
{
	(void)mod;
	return "test-lock-act";
}

static void
test_lock_act_class_init(TestLockActClass *klass)
{
	GowlModuleClass *mod_class = GOWL_MODULE_CLASS(klass);

	mod_class->activate = test_lock_act_activate;
	mod_class->get_name = test_lock_act_get_name;
}

static void
test_lock_act_init(TestLockAct *self)
{
	(void)self;
}

/*
 * Moving the mouse is activity.  Only keys, buttons and the wheel used
 * to be: a mouse move did not wake outputs dpms had switched off,
 * ext-idle-notify clients saw a seat in use as idle, and the screenlock
 * module's auto-lock -- re-armed from the key path alone -- locked the
 * session on someone reading and scrolling.  A pen is activity too.
 */
static void
test_motion_is_activity(void)
{
	Rig r;
	Pen pen;
	TestLockAct *lock;

	RIG_OR_SKIP(&r, FALSE);
	g_assert_true(gowl_module_manager_register(r.modules,
	                                           TEST_TYPE_LOCK_ACT, NULL));
	gowl_module_manager_activate_all(r.modules);
	lock = TEST_LOCK_ACT(gowl_module_manager_find_module(r.modules,
	                                                     "test-lock-act"));
	g_assert_nonnull(lock);
	g_assert_nonnull(r.compositor->idle_mgr);

	/* The seat has gone idle; the mouse moves (the real motion path:
	 * a remapped stick ends where a mouse's motion does). */
	r.compositor->idle_mgr->state = 1;
	gowl_compositor_remap_handle_motion(r.compositor, 5, 5, 1);
	pump(&r, 20);
	g_assert_cmpint(r.compositor->idle_mgr->state, ==, 0);
	g_assert_cmpint(lock->activity, >, 0);

	/* A program's injected input is not someone at the machine: an
	 * agent driving the desktop must not keep it from locking, nor
	 * wake it -- moves, clicks or keys. */
	r.compositor->idle_mgr->state = 1;
	lock->activity = 0;
	gowl_compositor_inject_pointer_warp(r.compositor, 220, 220);
	gowl_compositor_inject_pointer_motion_absolute(r.compositor, 0.3, 0.3);
	gowl_compositor_inject_button(r.compositor, BTN_RIGHT, TRUE);
	gowl_compositor_inject_button(r.compositor, BTN_RIGHT, FALSE);
	gowl_compositor_inject_key(r.compositor, KEY_LEFTSHIFT, TRUE);
	gowl_compositor_inject_key(r.compositor, KEY_LEFTSHIFT, FALSE);
	pump(&r, 20);
	g_assert_cmpint(r.compositor->idle_mgr->state, ==, 1);
	g_assert_cmpint(lock->activity, ==, 0);
	g_assert_cmpuint(r.compositor->inject_depth, ==, 0);

	/* The RemoteDesktop/KVM ingress is a person, and says so. */
	gowl_compositor_note_remote_presence(r.compositor);
	g_assert_cmpint(r.compositor->idle_mgr->state, ==, 0);
	g_assert_cmpint(lock->activity, >, 0);

	/* And a pen. */
	pen_up(&r, &pen);
	r.compositor->idle_mgr->state = 1;
	lock->activity = 0;
	pen_move(&r, &pen, 230, 230);
	g_assert_cmpint(r.compositor->idle_mgr->state, ==, 0);
	g_assert_cmpint(lock->activity, >, 0);

	/* While locked the auto-lock is not re-armed (it has fired). */
	gowl_compositor_set_locked(r.compositor, TRUE);
	pump(&r, 20);
	lock->activity = 0;
	gowl_compositor_remap_handle_motion(r.compositor, 5, 5, 1);
	pump(&r, 20);
	g_assert_cmpint(lock->activity, ==, 0);
	gowl_compositor_set_locked(r.compositor, FALSE);
	pump(&r, 20);

	pen_down(&r, &pen);
	rig_down(&r);
}

/*
 * The pen goes away -- tablet unplugged -- with its tip down on A, where
 * it is a mouse.  No tip-up or proximity-out ever comes, and the seat
 * held BTN_LEFT for good: every later left press from any device was
 * dropped as a repeat.  Now A gets its release and the seat holds
 * nothing.
 */
static void
test_pen_unplugged_mid_stroke(void)
{
	Rig r;
	Pen pen;

	RIG_OR_SKIP(&r, FALSE);
	pen_up(&r, &pen);

	pen_move(&r, &pen, 200, 200);
	pen_tip(&r, &pen, TRUE);
	g_assert_cmpint(client_count(&r.ca, &r.ca.presses), ==, 1);

	pen_down(&r, &pen);
	pump(&r, 30);
	g_assert_cmpint(client_count(&r.ca, &r.ca.releases), ==, 1);
	g_assert_cmpuint(r.compositor->wlr_seat->pointer_state.button_count,
	                 ==, 0);
	g_assert_cmpuint(r.compositor->held_count, ==, 0);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);

	/* A click still clicks. */
	gowl_compositor_inject_pointer_warp(r.compositor, 210, 210);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	pump(&r, 30);
	g_assert_cmpint(client_count(&r.ca, &r.ca.presses), ==, 2);

	rig_down(&r);
}

/* The same for a mouse unplugged with a button down. */
static const struct wlr_pointer_impl fake_mouse_impl = {
	.name = "test-mouse-device",
};

static void
test_mouse_unplugged_mid_press(void)
{
	Rig r;
	struct wlr_pointer mouse;

	RIG_OR_SKIP(&r, FALSE);
	memset(&mouse, 0, sizeof mouse);
	wlr_pointer_init(&mouse, &fake_mouse_impl, "test-mouse-device");
	gowl_input_config_track_device(r.compositor, &mouse.base);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 20);
	/* What on_cursor_button does with a real press. */
	gowl_input_config_note_button(r.compositor, &mouse.base, BTN_LEFT,
	                              TRUE);
	gowl_compositor_handle_pointer_button(r.compositor, BTN_LEFT,
		WL_POINTER_BUTTON_STATE_PRESSED, 1);
	pump(&r, 30);
	g_assert_cmpint(client_count(&r.ca, &r.ca.presses), ==, 1);
	g_assert_cmpint(r.compositor->cursor_mode, ==,
	                GOWL_CURSOR_MODE_PRESSED);

	wlr_pointer_finish(&mouse);
	pump(&r, 30);
	g_assert_cmpint(client_count(&r.ca, &r.ca.releases), ==, 1);
	g_assert_cmpuint(r.compositor->wlr_seat->pointer_state.button_count,
	                 ==, 0);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);

	rig_down(&r);
}

/*
 * A pen stroke on B (ink) when the lock comes up.  The implicit tool
 * grab kept every pen motion going to B behind the lock until the pen
 * was lifted; now the stroke ends and the tool leaves B at once, and
 * moving over B again does not reach it.
 */
static void
test_lock_ends_a_pen_stroke(void)
{
	Rig r;
	Pen pen;
	GowlTabletTool *tool;

	RIG_OR_SKIP(&r, FALSE);
	pen_up(&r, &pen);

	pen_move(&r, &pen, 700, 200);
	pen_tip(&r, &pen, TRUE);
	g_assert_cmpint(client_count(&r.cb, &r.cb.tool_downs), ==, 1);
	tool = (GowlTabletTool *)pen.tool.data;
	g_assert_nonnull(tool);
	g_assert_true(tool->tool_v2->is_down);

	gowl_compositor_set_locked(r.compositor, TRUE);
	pump(&r, 30);
	g_assert_false(tool->tool_v2->is_down);
	g_assert_null(tool->tool_v2->focused_surface);
	g_assert_cmpint(tool->tip_route, ==, GOWL_TABLET_ROUTE_NONE);

	pen_move(&r, &pen, 720, 220);
	g_assert_null(tool->tool_v2->focused_surface);

	pen_tip(&r, &pen, FALSE);
	gowl_compositor_set_locked(r.compositor, FALSE);
	pump(&r, 20);
	pen_down(&r, &pen);
	rig_down(&r);
}

/*
 * A window that goes fullscreen, or is embedded, in the middle of a
 * move lets go of it: the grab went on dragging a fullscreen window off
 * its output until the button came up.
 */
static void
test_fullscreen_or_embed_ends_a_move(void)
{
	Rig r;

	RIG_OR_SKIP(&r, FALSE);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 30);
	g_assert_true(gowl_compositor_begin_move(r.compositor, r.a));
	gowl_compositor_set_client_fullscreen(r.compositor, r.a, TRUE);
	pump(&r, 30);
	g_assert_cmpint(r.compositor->cursor_mode, !=, GOWL_CURSOR_MODE_MOVE);
	g_assert_null(r.compositor->grabbed_client);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	gowl_compositor_set_client_fullscreen(r.compositor, r.a, FALSE);
	pump(&r, 30);

	gowl_compositor_inject_pointer_warp(r.compositor, 700, 200);
	pump(&r, 30);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	pump(&r, 30);
	g_assert_true(gowl_compositor_begin_move(r.compositor, r.b));
	gowl_client_set_embedded(r.b, TRUE);
	g_assert_cmpint(r.compositor->cursor_mode, !=, GOWL_CURSOR_MODE_MOVE);
	g_assert_null(r.compositor->grabbed_client);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	gowl_client_set_embedded(r.b, FALSE);
	pump(&r, 30);

	rig_down(&r);
}

static void
on_cursor_motion_count(GowlCursor *cursor, gdouble x, gdouble y,
                       gpointer data)
{
	(void)cursor;
	(void)x;
	(void)y;
	(*(gint *)data)++;
}

static void
on_cursor_button_count(GowlCursor *cursor, guint button, guint state,
                       gpointer data)
{
	(void)cursor;
	(void)button;
	(void)state;
	(*(gint *)data)++;
}

/*
 * GowlCursor was a dead object: nothing emitted its signals, its mode
 * read 0 in the middle of a drag, and setting it changed nothing.  Its
 * signals are the person's pointer: not a program's injected input, and
 * nothing at all while locked.  set_mode(NORMAL) may come from any
 * thread, so it is a request the next pointer event acts on.
 */
static void
test_cursor_object_is_live(void)
{
	Rig r;
	GowlCursor *cursor;
	gint motions = 0;
	gint buttons = 0;
	gint mode = -1;

	RIG_OR_SKIP(&r, FALSE);
	cursor = gowl_compositor_get_cursor(r.compositor);
	g_assert_nonnull(cursor);
	g_signal_connect(cursor, "motion",
	                 G_CALLBACK(on_cursor_motion_count), &motions);
	g_signal_connect(cursor, "button",
	                 G_CALLBACK(on_cursor_button_count), &buttons);

	/* Injected: silent. */
	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	gowl_compositor_inject_button(r.compositor, BTN_RIGHT, TRUE);
	gowl_compositor_inject_button(r.compositor, BTN_RIGHT, FALSE);
	pump(&r, 20);
	g_assert_cmpint(motions, ==, 0);
	g_assert_cmpint(buttons, ==, 0);

	/* The person's: heard. */
	gowl_compositor_remap_handle_motion(r.compositor, 3, 3, 1);
	pump(&r, 20);
	g_assert_cmpint(motions, >, 0);
	gowl_compositor_handle_pointer_button(r.compositor, BTN_LEFT,
		WL_POINTER_BUTTON_STATE_PRESSED, 1);
	pump(&r, 20);
	g_assert_cmpint(buttons, ==, 1);
	g_assert_true(gowl_compositor_begin_move(r.compositor, r.a));
	g_assert_cmpint(gowl_cursor_get_mode(cursor), ==,
	                GOWL_CURSOR_MODE_MOVE);
	g_object_get(cursor, "mode", &mode, NULL);
	g_assert_cmpint(mode, ==, GOWL_CURSOR_MODE_MOVE);

	/* Normal is the one mode that can be set: it ends the move -- at
	 * once as far as the getter goes, and for the compositor at the
	 * next pointer event, before that event moves the window. */
	gowl_cursor_set_mode(cursor, GOWL_CURSOR_MODE_NORMAL);
	g_assert_cmpint(gowl_cursor_get_mode(cursor), ==,
	                GOWL_CURSOR_MODE_NORMAL);
	gowl_compositor_remap_handle_motion(r.compositor, 4, 4, 2);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	g_assert_null(r.compositor->grabbed_client);
	g_assert_cmpint(g_atomic_int_get(
		&r.compositor->cursor_abandon_request), ==, 0);

	gowl_compositor_handle_pointer_button(r.compositor, BTN_LEFT,
		WL_POINTER_BUTTON_STATE_RELEASED, 3);
	pump(&r, 20);
	g_assert_cmpint(buttons, ==, 2);

	/* Locked: nothing, real or not. */
	gowl_compositor_set_locked(r.compositor, TRUE);
	pump(&r, 20);
	motions = 0;
	buttons = 0;
	gowl_compositor_remap_handle_motion(r.compositor, 6, 6, 4);
	gowl_compositor_handle_pointer_button(r.compositor, BTN_LEFT,
		WL_POINTER_BUTTON_STATE_PRESSED, 5);
	gowl_compositor_handle_pointer_button(r.compositor, BTN_LEFT,
		WL_POINTER_BUTTON_STATE_RELEASED, 6);
	pump(&r, 20);
	g_assert_cmpint(motions, ==, 0);
	g_assert_cmpint(buttons, ==, 0);
	gowl_compositor_set_locked(r.compositor, FALSE);
	pump(&r, 20);

	g_signal_handlers_disconnect_by_data(cursor, &motions);
	g_signal_handlers_disconnect_by_data(cursor, &buttons);

	/* A reference kept past the compositor -- (gowl-cursor) in cmacs
	 * does this -- reads and writes nothing that went with it. */
	g_object_ref(cursor);
	rig_down(&r);
	g_assert_null(cursor->compositor);
	g_assert_null(cursor->wlr_cursor);
	g_assert_null(cursor->xcursor_manager);
	g_assert_cmpint(gowl_cursor_get_mode(cursor), ==,
	                GOWL_CURSOR_MODE_NORMAL);
	gowl_cursor_set_mode(cursor, GOWL_CURSOR_MODE_NORMAL);
	g_object_unref(cursor);
}

/*
 * A tablet is an input device like any other: the `input:' section
 * reaches it, which needs the device tracked.
 */
static void
test_tablet_is_tracked_by_input_config(void)
{
	Rig r;
	Pen pen;
	guint before;

	RIG_OR_SKIP(&r, FALSE);
	before = g_list_length(r.compositor->input_devices);
	pen_up(&r, &pen);
	g_assert_cmpuint(g_list_length(r.compositor->input_devices), ==,
	                 before + 1);
	pen_down(&r, &pen);
	g_assert_cmpuint(g_list_length(r.compositor->input_devices), ==,
	                 before);
	rig_down(&r);
}

/* Waits for @kind to own the clipboard (or primary). */
static GowlSelectionOwnerKind
await_owner(Rig *r, gboolean primary, GowlSelectionOwnerKind kind,
            pid_t *pid)
{
	GowlSeat *seat = gowl_compositor_get_seat(r->compositor);
	GowlSelectionOwnerKind got = GOWL_SELECTION_OWNER_NONE;
	gint i;

	for (i = 0; i < 100; i++) {
		got = primary ? gowl_seat_get_primary_owner(seat, pid)
		              : gowl_seat_get_clipboard_owner(seat, pid);
		if (got == kind)
			break;
		pump(r, 10);
	}
	return got;
}

/*
 * Whose is the clipboard, and whose the primary selection: nobody, a
 * client's own source (its pid -- this test process: the client is a
 * thread of it), gowl itself, or a data-control client (a clipboard
 * manager, whose pid wlroots does not give away).  cmacs asks this to
 * tell its own selection from another application's without GDK.  The
 * *_owner_pid() forms answer the client's pid and -1 for the rest.
 */
static void
test_selection_owners(void)
{
	Rig r;
	GowlSeat *seat;
	pid_t pid;

	RIG_OR_SKIP(&r, FALSE);
	seat = gowl_compositor_get_seat(r.compositor);
	g_assert_cmpint(gowl_seat_get_clipboard_owner(seat, &pid), ==,
	                GOWL_SELECTION_OWNER_NONE);
	g_assert_cmpint(pid, ==, -1);
	g_assert_cmpint(gowl_seat_get_primary_owner(seat, &pid), ==,
	                GOWL_SELECTION_OWNER_NONE);
	g_assert_cmpint(gowl_seat_get_clipboard_owner_pid(seat), ==, -1);

	gowl_compositor_inject_pointer_warp(r.compositor, 200, 200);
	pump(&r, 30);

	/* A client's own wl_data_source, and its primary selection. */
	g_mutex_lock(&r.ca.lock);
	r.ca.want_selection = TRUE;
	r.ca.want_primary = TRUE;
	g_mutex_unlock(&r.ca.lock);
	g_assert_cmpint(await_owner(&r, FALSE, GOWL_SELECTION_OWNER_CLIENT,
	                            &pid), ==, GOWL_SELECTION_OWNER_CLIENT);
	g_assert_cmpint(pid, ==, getpid());
	g_assert_cmpint(gowl_seat_get_clipboard_owner_pid(seat), ==, getpid());
	g_assert_cmpint(await_owner(&r, TRUE, GOWL_SELECTION_OWNER_CLIENT,
	                            &pid), ==, GOWL_SELECTION_OWNER_CLIENT);
	g_assert_cmpint(pid, ==, getpid());
	g_assert_cmpint(gowl_seat_get_primary_owner_pid(seat), ==, getpid());

	/* gowl's own. */
	gowl_seat_set_clipboard(seat, "gowl's own");
	gowl_seat_set_primary_selection(seat, "gowl's own");
	pump(&r, 30);
	g_assert_cmpint(gowl_seat_get_clipboard_owner(seat, &pid), ==,
	                GOWL_SELECTION_OWNER_COMPOSITOR);
	g_assert_cmpint(pid, ==, -1);
	g_assert_cmpint(gowl_seat_get_primary_owner(seat, &pid), ==,
	                GOWL_SELECTION_OWNER_COMPOSITOR);
	g_assert_cmpint(gowl_seat_get_clipboard_owner_pid(seat), ==, -1);
	g_assert_cmpint(gowl_seat_get_primary_owner_pid(seat), ==, -1);

	/* A clipboard manager, through data-control. */
	g_mutex_lock(&r.cb.lock);
	r.cb.want_dc = TRUE;
	g_mutex_unlock(&r.cb.lock);
	g_assert_cmpint(await_owner(&r, FALSE,
	                            GOWL_SELECTION_OWNER_DATA_CONTROL, &pid),
	                ==, GOWL_SELECTION_OWNER_DATA_CONTROL);
	g_assert_cmpint(pid, ==, -1);
	g_assert_cmpint(gowl_seat_get_clipboard_owner_pid(seat), ==, -1);

	g_assert_true(G_TYPE_IS_ENUM(GOWL_TYPE_SELECTION_OWNER_KIND));
	rig_down(&r);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/pointer-grab/implicit-grab", test_implicit_grab);
	g_test_add_func("/pointer-grab/implicit-grab-every-button",
	                test_implicit_grab_needs_every_button_up);
	g_test_add_func("/pointer-grab/second-button-keeps-move",
	                test_second_button_keeps_move);
	g_test_add_func("/pointer-grab/confine-holds-while-pressed",
	                test_confine_holds_while_pressed);
	g_test_add_func("/pointer-grab/client-move-needs-its-press",
	                test_client_move_needs_its_press);
	g_test_add_func("/pointer-grab/barrier-mid-drag-lets-go",
	                test_barrier_mid_drag_lets_go);
	g_test_add_func("/pointer-grab/modules-hear-the-drag",
	                test_modules_hear_the_drag);
	g_test_add_func("/pointer-grab/popup-press-drag-release",
	                test_popup_press_drag_release);
	g_test_add_func("/pointer-grab/drop-enters-the-target",
	                test_drop_enters_the_target);
	g_test_add_func("/pointer-grab/module-release-reaches-the-window",
	                test_module_release_reaches_the_window);
	g_test_add_func("/pointer-grab/locked-pointer-reaches-no-window",
	                test_locked_pointer_reaches_no_window);
	g_test_add_func("/pointer-grab/lock-ends-a-move",
	                test_lock_ends_a_move);
	g_test_add_func("/pointer-grab/pen-release-follows-its-press",
	                test_pen_release_follows_its_press);
	g_test_add_func("/pointer-grab/pen-moves-a-tablet-window",
	                test_pen_moves_a_tablet_window);
	g_test_add_func("/pointer-grab/selection-owners",
	                test_selection_owners);
	g_test_add_func("/pointer-grab/pen-ink-stays-ink",
	                test_pen_ink_stays_ink);
	g_test_add_func("/pointer-grab/motion-is-activity",
	                test_motion_is_activity);
	g_test_add_func("/pointer-grab/pen-unplugged-mid-stroke",
	                test_pen_unplugged_mid_stroke);
	g_test_add_func("/pointer-grab/mouse-unplugged-mid-press",
	                test_mouse_unplugged_mid_press);
	g_test_add_func("/pointer-grab/lock-ends-a-pen-stroke",
	                test_lock_ends_a_pen_stroke);
	g_test_add_func("/pointer-grab/fullscreen-or-embed-ends-a-move",
	                test_fullscreen_or_embed_ends_a_move);
	g_test_add_func("/pointer-grab/cursor-object-is-live",
	                test_cursor_object_is_live);
	g_test_add_func("/pointer-grab/tablet-tracked-by-input-config",
	                test_tablet_is_tracked_by_input_config);

	return g_test_run();
}
