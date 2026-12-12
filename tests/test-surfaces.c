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
 * Client surface lifecycle, against a real headless compositor and a
 * real Wayland client pumped on the test's own thread (the rig is
 * test-lifecycle's).
 *
 *  - a window holding an xdg-decoration disconnects: the decoration
 *    went after the window and its destroy wrote through the freed
 *    GowlClient.  glibc's M_PERTURB fills freed memory, so the old code
 *    dies here on a poisoned list pointer instead of corrupting quietly;
 *  - a popup destroyed before its first commit: the commit listener
 *    stayed on the surface, and wlroots asserts on that (an abort);
 *  - a popup lands where the client put it, inside the border and
 *    below a title-bar inset, not at the frame corner;
 *  - xdg_popup.reposition keeps the popup on the output;
 *  - an xdg-activation token with no seat marks the window urgent and
 *    does not take the keyboard;
 *  - an on_demand layer surface gets the keyboard on map and on click
 *    but holds no grab; an exclusive one still does;
 *  - GowlLayerSurface::map / ::unmap / ::destroy are emitted, and the
 *    wlroots pointers are cleared on destroy.
 */

#define _GNU_SOURCE
#include <glib.h>
#include <glib/gstdio.h>
#include <malloc.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_layer_shell_v1.h>

#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"

#include "gowl.h"
#include "core/gowl-core-private.h"

/* ── The client ─────────────────────────────────────────────────── */

typedef struct {
	struct wl_display    *display;
	struct wl_compositor *compositor;
	struct wl_shm        *shm;
	struct xdg_wm_base   *wm_base;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct zxdg_decoration_manager_v1 *deco_mgr;
	struct xdg_activation_v1 *activation;

	/* the current toplevel */
	struct wl_surface   *surface;
	struct xdg_surface  *xdg_surface;
	struct xdg_toplevel *toplevel;

	guint32  serial;
	gint     cw;
	gint     ch;
	gboolean configured;
	gboolean repositioned;
	gchar   *token;
} Cl;

typedef struct {
	gchar             *runtime;
	GowlConfig        *config;
	GowlModuleManager *modules;
	GowlCompositor    *comp;
	Cl                 c;
} Rig;

static struct wl_buffer *
make_buffer(
	Cl   *c,
	gint  w,
	gint  h
){
	struct wl_shm_pool *pool;
	struct wl_buffer *buf;
	gint fd, stride, size;

	stride = w * 4;
	size = stride * h;
	fd = memfd_create("gowl-surfaces", MFD_CLOEXEC);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(ftruncate(fd, size), ==, 0);
	pool = wl_shm_create_pool(c->shm, fd, size);
	buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
	                                WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	return buf;
}

static void
on_ping(void *d, struct xdg_wm_base *b, uint32_t s)
{
	(void)d;
	xdg_wm_base_pong(b, s);
}
static const struct xdg_wm_base_listener wm_base_listener = { on_ping };

static void
on_xdg_configure(void *d, struct xdg_surface *s, uint32_t serial)
{
	Cl *c = d;

	(void)s;
	c->serial = serial;
	c->configured = TRUE;
}
static const struct xdg_surface_listener xdg_surface_listener = {
	on_xdg_configure
};

static void
on_top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h,
                 struct wl_array *st)
{
	Cl *c = d;

	(void)t; (void)st;
	c->cw = w;
	c->ch = h;
}
static void on_top_close(void *d, struct xdg_toplevel *t)
{ (void)d; (void)t; }
static void on_top_bounds(void *d, struct xdg_toplevel *t, int32_t w,
                          int32_t h)
{ (void)d; (void)t; (void)w; (void)h; }
static void on_top_caps(void *d, struct xdg_toplevel *t, struct wl_array *a)
{ (void)d; (void)t; (void)a; }
static const struct xdg_toplevel_listener toplevel_listener = {
	on_top_configure, on_top_close, on_top_bounds, on_top_caps
};

static void
on_popup_configure(void *d, struct xdg_popup *p, int32_t x, int32_t y,
                   int32_t w, int32_t h)
{ (void)d; (void)p; (void)x; (void)y; (void)w; (void)h; }
static void on_popup_done(void *d, struct xdg_popup *p)
{ (void)d; (void)p; }
static void
on_popup_repositioned(void *d, struct xdg_popup *p, uint32_t t)
{
	(void)p; (void)t;
	((Cl *)d)->repositioned = TRUE;
}
static const struct xdg_popup_listener popup_listener = {
	on_popup_configure, on_popup_done, on_popup_repositioned
};

static void
on_layer_configure(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial,
                   uint32_t w, uint32_t h)
{
	Cl *c = d;

	(void)l;
	c->serial = serial;
	c->cw = (gint)w;
	c->ch = (gint)h;
	c->configured = TRUE;
}
static void
on_layer_closed(void *d, struct zwlr_layer_surface_v1 *l)
{ (void)d; (void)l; }
static const struct zwlr_layer_surface_v1_listener layer_listener = {
	on_layer_configure, on_layer_closed
};

static void
on_deco_configure(void *d, struct zxdg_toplevel_decoration_v1 *t,
                  uint32_t mode)
{ (void)d; (void)t; (void)mode; }
static const struct zxdg_toplevel_decoration_v1_listener deco_listener = {
	on_deco_configure
};

static void
on_token_done(void *d, struct xdg_activation_token_v1 *t, const char *token)
{
	Cl *c = d;

	(void)t;
	g_free(c->token);
	c->token = g_strdup(token);
}
static const struct xdg_activation_token_v1_listener token_listener = {
	on_token_done
};

static void
on_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface,
          uint32_t v)
{
	Cl *c = d;

	if (g_strcmp0(iface, wl_compositor_interface.name) == 0)
		c->compositor = wl_registry_bind(reg, name,
			&wl_compositor_interface, 4);
	else if (g_strcmp0(iface, wl_shm_interface.name) == 0)
		c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	else if (g_strcmp0(iface, xdg_wm_base_interface.name) == 0) {
		/* 3 for xdg_popup.reposition */
		c->wm_base = wl_registry_bind(reg, name,
			&xdg_wm_base_interface, MIN(v, 3));
		xdg_wm_base_add_listener(c->wm_base, &wm_base_listener, c);
	} else if (g_strcmp0(iface, zwlr_layer_shell_v1_interface.name) == 0)
		/* 4 for on_demand keyboard interactivity */
		c->layer_shell = wl_registry_bind(reg, name,
			&zwlr_layer_shell_v1_interface, MIN(v, 4));
	else if (g_strcmp0(iface,
	                   zxdg_decoration_manager_v1_interface.name) == 0)
		c->deco_mgr = wl_registry_bind(reg, name,
			&zxdg_decoration_manager_v1_interface, 1);
	else if (g_strcmp0(iface, xdg_activation_v1_interface.name) == 0)
		c->activation = wl_registry_bind(reg, name,
			&xdg_activation_v1_interface, 1);
}
static void on_global_remove(void *d, struct wl_registry *r, uint32_t n)
{ (void)d; (void)r; (void)n; }
static const struct wl_registry_listener registry_listener = {
	on_global, on_global_remove
};

/* ── The rig ────────────────────────────────────────────────────── */

/* Runs both ends for @ms. */
static void
pump(
	Rig  *r,
	gint  ms
){
	gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

	do {
		if (r->c.display != NULL)
			wl_display_flush(r->c.display);
		if (r->comp != NULL) {
			wl_event_loop_dispatch(
				wl_display_get_event_loop(r->comp->wl_display), 0);
			wl_display_flush_clients(r->comp->wl_display);
		}
		if (r->c.display != NULL) {
			if (wl_display_prepare_read(r->c.display) == 0)
				wl_display_read_events(r->c.display);
			wl_display_dispatch_pending(r->c.display);
		}
		g_usleep(500);
	} while (g_get_monotonic_time() < deadline);
}

/* A compositor with one headless output and a client bound to it.
 * FALSE (the case skipped) when there is no headless compositor here. */
static gboolean
rig_up(Rig *r)
{
	GError *error = NULL;
	struct wl_registry *reg;

	memset(r, 0, sizeof *r);
	r->runtime = g_build_filename(g_get_tmp_dir(), "gowl-surfaces-XXXXXX",
	                              NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);
	g_unsetenv("WAYLAND_DISPLAY");
	g_unsetenv("DISPLAY");

	r->config = gowl_config_new();
	gowl_config_set_lock_command(r->config, "");
	r->modules = gowl_module_manager_new();
	r->comp = gowl_compositor_new();
	gowl_compositor_set_config(r->comp, r->config);
	gowl_compositor_set_module_manager(r->comp, r->modules);
	if (!gowl_compositor_start(r->comp, &error)) {
		g_test_skip("no headless compositor here");
		g_clear_error(&error);
		return FALSE;
	}
	pump(r, 20);
	r->c.display = wl_display_connect(
		gowl_compositor_get_socket_name(r->comp));
	g_assert_nonnull(r->c.display);
	reg = wl_display_get_registry(r->c.display);
	wl_registry_add_listener(reg, &registry_listener, &r->c);
	pump(r, 50);
	g_assert_nonnull(r->c.compositor);
	g_assert_nonnull(r->c.wm_base);
	return TRUE;
}

static void
rig_down(Rig *r)
{
	if (r->c.display != NULL)
		wl_display_disconnect(r->c.display);
	r->c.display = NULL;
	if (r->comp != NULL)
		pump(r, 20);
	g_clear_object(&r->comp);
	g_clear_object(&r->modules);
	g_clear_object(&r->config);
	g_clear_pointer(&r->c.token, g_free);
	if (r->runtime != NULL)
		g_rmdir(r->runtime);
	g_clear_pointer(&r->runtime, g_free);
}

/* Maps a new toplevel; it becomes the client's current one.  With
 * @decorate, it asks for an xdg-decoration first. */
static void
xdg_map(
	Rig         *r,
	const gchar *title,
	gboolean     decorate
){
	Cl *c = &r->c;

	c->surface = wl_compositor_create_surface(c->compositor);
	c->xdg_surface = xdg_wm_base_get_xdg_surface(c->wm_base, c->surface);
	xdg_surface_add_listener(c->xdg_surface, &xdg_surface_listener, c);
	c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
	xdg_toplevel_add_listener(c->toplevel, &toplevel_listener, c);
	xdg_toplevel_set_title(c->toplevel, title);
	if (decorate) {
		struct zxdg_toplevel_decoration_v1 *deco;

		g_assert_nonnull(c->deco_mgr);
		deco = zxdg_decoration_manager_v1_get_toplevel_decoration(
			c->deco_mgr, c->toplevel);
		zxdg_toplevel_decoration_v1_add_listener(deco,
			&deco_listener, c);
	}
	c->configured = FALSE;
	wl_surface_commit(c->surface);
	pump(r, 50);
	g_assert_true(c->configured);
	xdg_surface_ack_configure(c->xdg_surface, c->serial);
	wl_surface_attach(c->surface,
		make_buffer(c, c->cw > 0 ? c->cw : 200, c->ch > 0 ? c->ch : 200),
		0, 0);
	wl_surface_commit(c->surface);
	pump(r, 50);
}

static GowlClient *
client_titled(
	Rig         *r,
	const gchar *title
){
	GList *l;

	for (l = r->comp->clients; l != NULL; l = l->next)
		if (g_strcmp0(gowl_client_get_title(l->data), title) == 0)
			return l->data;
	return NULL;
}

/* A popup of the current toplevel from @pos, committed and mapped at
 * 100x100.  Its xdg_surface and wl_surface come back through @pxs and
 * @ps for the caller to destroy. */
static struct xdg_popup *
popup_map(
	Rig                    *r,
	struct xdg_positioner  *pos,
	struct xdg_surface    **pxs,
	struct wl_surface     **ps
){
	Cl *c = &r->c;
	struct xdg_popup *popup;

	*ps = wl_compositor_create_surface(c->compositor);
	*pxs = xdg_wm_base_get_xdg_surface(c->wm_base, *ps);
	xdg_surface_add_listener(*pxs, &xdg_surface_listener, c);
	popup = xdg_surface_get_popup(*pxs, c->xdg_surface, pos);
	xdg_popup_add_listener(popup, &popup_listener, c);
	c->configured = FALSE;
	wl_surface_commit(*ps);
	pump(r, 50);
	g_assert_true(c->configured);
	xdg_surface_ack_configure(*pxs, c->serial);
	wl_surface_attach(*ps, make_buffer(c, 100, 100), 0, 0);
	wl_surface_commit(*ps);
	pump(r, 50);
	return popup;
}

/* The compositor's side of @w's first popup. */
static struct wlr_xdg_popup *
server_popup(GowlClient *w)
{
	struct wlr_xdg_popup *sp;

	g_assert_nonnull(w->xdg_toplevel);
	g_assert_false(wl_list_empty(&w->xdg_toplevel->base->popups));
	sp = wl_container_of(w->xdg_toplevel->base->popups.next, sp, link);
	return sp;
}

/* ── Decorations ────────────────────────────────────────────────── */

/* What a window still pointed at when it was disposed: dispose runs
 * weak notifies with the object intact.  A decoration still set there
 * is a listener still on the decoration's signals -- whose destroy
 * then runs on the freed window. */
typedef struct {
	gboolean disposed;
	gboolean had_decoration;
} DisposeNote;

static void
note_dispose(gpointer data, GObject *obj)
{
	DisposeNote *n = data;

	n->disposed = TRUE;
	n->had_decoration = ((GowlClient *)obj)->decoration != NULL;
}

/*
 * The toplevel goes before its decoration on every disconnect.  The
 * decoration's destroy listener was still on the GowlClient that the
 * toplevel's destroy had just freed.
 */
static void
test_decoration_outlives_toplevel(void)
{
	Rig r;
	GowlClient *w;
	DisposeNote note = { FALSE, FALSE };

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	if (r.c.deco_mgr == NULL) {
		g_test_skip("no xdg-decoration here");
		rig_down(&r);
		return;
	}
	xdg_map(&r, "decorated", TRUE);
	w = client_titled(&r, "decorated");
	g_assert_nonnull(w);
	g_assert_nonnull(w->decoration);
	g_object_weak_ref(G_OBJECT(w), note_dispose, &note);

	/* Poison what free() releases from here, so a write through the
	 * freed window is a crash on a garbage list pointer. */
	g_assert_cmpint(mallopt(M_PERTURB, 0xa5), ==, 1);
	wl_display_disconnect(r.c.display);
	r.c.display = NULL;
	pump(&r, 50);
	mallopt(M_PERTURB, 0);

	g_assert_null(client_titled(&r, "decorated"));
	g_assert_true(note.disposed);
	g_assert_false(note.had_decoration);
	rig_down(&r);
}

/*
 * A client that destroys the toplevel before its decoration (a
 * protocol error, which disconnects it: the decoration then goes after
 * the window was freed).
 */
static void
test_decoration_toplevel_destroyed_first(void)
{
	Rig r;
	DisposeNote note = { FALSE, FALSE };

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	if (r.c.deco_mgr == NULL) {
		g_test_skip("no xdg-decoration here");
		rig_down(&r);
		return;
	}
	xdg_map(&r, "orphan", TRUE);
	g_assert_nonnull(client_titled(&r, "orphan"));
	g_object_weak_ref(G_OBJECT(client_titled(&r, "orphan")),
	                  note_dispose, &note);

	g_assert_cmpint(mallopt(M_PERTURB, 0xa5), ==, 1);
	xdg_toplevel_destroy(r.c.toplevel);
	pump(&r, 50);
	mallopt(M_PERTURB, 0);

	g_assert_null(client_titled(&r, "orphan"));
	g_assert_true(note.disposed);
	g_assert_false(note.had_decoration);
	rig_down(&r);
}

/*
 * The same with a reference held across the destroy: the decoration is
 * taken off the window there and then, so nothing of it is left to
 * reach the window later.
 */
static void
test_decoration_cleared_on_destroy(void)
{
	Rig r;
	GowlClient *w;

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	if (r.c.deco_mgr == NULL) {
		g_test_skip("no xdg-decoration here");
		rig_down(&r);
		return;
	}
	xdg_map(&r, "held", TRUE);
	w = client_titled(&r, "held");
	g_assert_nonnull(w);
	g_object_ref(w);
	xdg_toplevel_destroy(r.c.toplevel);
	pump(&r, 50);
	g_assert_true(w->destroyed);
	g_assert_null(w->decoration);
	g_object_unref(w);
	rig_down(&r);
}

/* ── Popups ─────────────────────────────────────────────────────── */

/*
 * A popup that never commits.  Its commit listener came off only in
 * its own handler, and wlroots aborts when a surface with a listener
 * left on its commit signal is destroyed.
 */
static void
test_popup_destroyed_unshown(void)
{
	Rig r;
	Cl *c;
	struct wl_surface *ps;
	struct xdg_surface *pxs;
	struct xdg_positioner *pos;
	struct xdg_popup *popup;

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	xdg_map(&r, "parent", FALSE);

	ps = wl_compositor_create_surface(c->compositor);
	pxs = xdg_wm_base_get_xdg_surface(c->wm_base, ps);
	pos = xdg_wm_base_create_positioner(c->wm_base);
	xdg_positioner_set_size(pos, 50, 50);
	xdg_positioner_set_anchor_rect(pos, 0, 0, 10, 10);
	popup = xdg_surface_get_popup(pxs, c->xdg_surface, pos);
	xdg_positioner_destroy(pos);
	pump(&r, 30);

	xdg_popup_destroy(popup);
	xdg_surface_destroy(pxs);
	wl_surface_destroy(ps);
	pump(&r, 50);
	g_assert_cmpint(wl_display_get_error(c->display), ==, 0);
	g_assert_nonnull(client_titled(&r, "parent"));
	rig_down(&r);
}

/*
 * A popup is placed relative to its parent's window geometry, which
 * gowl draws inside the border and below any title bar a module keeps
 * (deco_top).  The popup was drawn from the frame corner instead.
 */
static void
test_popup_offset_by_frame(void)
{
	Rig r;
	Cl *c;
	GowlClient *w;
	struct wl_surface *ps;
	struct xdg_surface *pxs;
	struct xdg_positioner *pos;
	struct xdg_popup *popup;
	struct wlr_xdg_popup *sp;
	struct wlr_scene_tree *tree;
	gint lx, ly;

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	xdg_map(&r, "framed", FALSE);
	w = client_titled(&r, "framed");
	g_assert_nonnull(w);

	/* A visible frame: a thick border and a title-bar inset. */
	w->bw = 4;
	w->deco_top = 20;
	gowl_compositor_resize_client(r.comp, w, 100, 100, 600, 400);
	pump(&r, 30);
	g_assert_cmpint(w->geom.x, ==, 100);
	g_assert_cmpint(w->geom.y, ==, 100);

	pos = xdg_wm_base_create_positioner(c->wm_base);
	xdg_positioner_set_size(pos, 100, 100);
	xdg_positioner_set_anchor_rect(pos, 0, 0, 10, 10);
	xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT);
	xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
	popup = popup_map(&r, pos, &pxs, &ps);
	xdg_positioner_destroy(pos);

	sp = server_popup(w);
	tree = (struct wlr_scene_tree *)sp->base->surface->data;
	g_assert_nonnull(tree);
	g_assert_true(wlr_scene_node_coords(&tree->node, &lx, &ly));
	g_assert_cmpint(sp->current.geometry.x, ==, 0);
	g_assert_cmpint(sp->current.geometry.y, ==, 10);
	g_assert_cmpint(lx, ==, 100 + 4 + 0);
	g_assert_cmpint(ly, ==, 100 + 4 + 20 + 10);

	xdg_popup_destroy(popup);
	xdg_surface_destroy(pxs);
	wl_surface_destroy(ps);
	pump(&r, 30);
	g_assert_cmpint(wl_display_get_error(c->display), ==, 0);
	rig_down(&r);
}

/* What floatdesk's title bar does on every title or focus change:
 * redraw and raise itself to the top of the window's tree. */
static void
on_title_raise_bar(GowlCompositor *comp, GowlClient *c, gpointer data)
{
	(void)comp;
	(void)c;
	wlr_scene_node_raise_to_top(&((struct wlr_scene_rect *)data)->node);
}

static gboolean
popups_on_top(GowlClient *w)
{
	struct wlr_scene_node *last;

	last = wl_container_of(w->scene->children.prev, last, link);
	return last == &w->popups->node;
}

/*
 * An open menu stays over the window's title bar and decorations when
 * those redraw: a module raising its node on a title change put it over
 * the popups, hiding the part of a header-bar menu that hung over the
 * bar and sending its clicks to the bar.
 */
static void
test_popup_stays_over_decorations(void)
{
	Rig r;
	Cl *c;
	GowlClient *w;
	struct wl_surface *ps;
	struct xdg_surface *pxs;
	struct xdg_positioner *pos;
	struct xdg_popup *popup;
	struct wlr_scene_rect *bar;
	const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
	gulong id;

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	xdg_map(&r, "menu-owner", FALSE);
	w = client_titled(&r, "menu-owner");
	g_assert_nonnull(w);
	g_assert_nonnull(w->popups);

	pos = xdg_wm_base_create_positioner(c->wm_base);
	xdg_positioner_set_size(pos, 100, 100);
	xdg_positioner_set_anchor_rect(pos, 0, 0, 10, 10);
	popup = popup_map(&r, pos, &pxs, &ps);
	xdg_positioner_destroy(pos);
	g_assert_true(popups_on_top(w));

	/* A title bar drawn into the window's tree, raised on a title
	 * change as floatdesk's is. */
	bar = wlr_scene_rect_create(w->scene, 200, 20, grey);
	id = g_signal_connect(r.comp, "client-title-changed",
	                      G_CALLBACK(on_title_raise_bar), bar);
	xdg_toplevel_set_title(c->toplevel, "menu-owner renamed");
	pump(&r, 30);
	g_assert_true(popups_on_top(w));

	/* And a focus change, the other redraw. */
	g_signal_handler_disconnect(r.comp, id);
	id = g_signal_connect(r.comp, "focus-changed",
	                      G_CALLBACK(on_title_raise_bar), bar);
	gowl_compositor_focus_client(r.comp, w, TRUE);
	pump(&r, 30);
	g_assert_true(popups_on_top(w));
	g_signal_handler_disconnect(r.comp, id);

	xdg_popup_destroy(popup);
	xdg_surface_destroy(pxs);
	wl_surface_destroy(ps);
	pump(&r, 30);
	wlr_scene_node_destroy(&bar->node);
	g_assert_cmpint(wl_display_get_error(c->display), ==, 0);
	rig_down(&r);
}

/*
 * xdg_popup.reposition to a place past the output's edge: the
 * compositor applies the positioner's constraints there too.  Only
 * the first commit was ever constrained.
 */
static void
test_popup_reposition_constrained(void)
{
	Rig r;
	Cl *c;
	GowlClient *w;
	struct wl_surface *ps;
	struct xdg_surface *pxs;
	struct xdg_positioner *pos;
	struct xdg_popup *popup;
	struct wlr_xdg_popup *sp;
	gint right;

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	if (xdg_wm_base_get_version(c->wm_base) < 3) {
		g_test_skip("xdg_wm_base below version 3");
		rig_down(&r);
		return;
	}
	xdg_map(&r, "wide", FALSE);
	w = client_titled(&r, "wide");
	g_assert_nonnull(w);
	g_assert_nonnull(w->mon);
	/* 250 px from the output's right edge; the client's buffer is
	 * 200 wide. */
	gowl_compositor_resize_client(r.comp, w,
		w->mon->w.x + w->mon->w.width - 250, w->mon->w.y + 100,
		250, 300);
	pump(&r, 30);

	pos = xdg_wm_base_create_positioner(c->wm_base);
	xdg_positioner_set_size(pos, 100, 100);
	xdg_positioner_set_anchor_rect(pos, 10, 10, 10, 10);
	xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT);
	xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
	xdg_positioner_set_constraint_adjustment(pos,
		XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X);
	popup = popup_map(&r, pos, &pxs, &ps);
	xdg_positioner_destroy(pos);

	/* Moved to hang off the window's right edge, 300 wide. */
	pos = xdg_wm_base_create_positioner(c->wm_base);
	xdg_positioner_set_size(pos, 300, 100);
	xdg_positioner_set_anchor_rect(pos, 190, 10, 10, 10);
	xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
	xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
	xdg_positioner_set_constraint_adjustment(pos,
		XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X);
	c->repositioned = FALSE;
	xdg_popup_reposition(popup, pos, 7);
	xdg_positioner_destroy(pos);
	pump(&r, 50);
	g_assert_true(c->repositioned);

	sp = server_popup(w);
	right = w->geom.x + (gint)w->bw + sp->scheduled.geometry.x
	        + sp->scheduled.geometry.width;
	g_assert_cmpint(sp->scheduled.geometry.width, ==, 300);
	g_assert_cmpint(right, <=, w->mon->w.x + w->mon->w.width);

	xdg_popup_destroy(popup);
	xdg_surface_destroy(pxs);
	wl_surface_destroy(ps);
	pump(&r, 30);
	g_assert_cmpint(wl_display_get_error(c->display), ==, 0);
	rig_down(&r);
}

/* ── xdg-activation ─────────────────────────────────────────────── */

/*
 * A token made with no seat and no serial -- which any client may do
 * at any time -- does not take the keyboard from the focused window;
 * the window asking is marked urgent.
 */
static void
test_activation_unseated_token_is_urgent(void)
{
	Rig r;
	Cl *c;
	GowlClient *a, *b;
	struct wl_surface *b_surface;
	struct xdg_activation_token_v1 *tok;

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	if (c->activation == NULL) {
		g_test_skip("no xdg-activation here");
		rig_down(&r);
		return;
	}
	xdg_map(&r, "typing-here", FALSE);
	xdg_map(&r, "thief", FALSE);
	b_surface = c->surface;
	a = client_titled(&r, "typing-here");
	b = client_titled(&r, "thief");
	g_assert_nonnull(a);
	g_assert_nonnull(b);

	gowl_compositor_focus_client(r.comp, a, TRUE);
	pump(&r, 20);
	g_assert_true(r.comp->wlr_seat->keyboard_state.focused_surface
	              == a->xdg_toplevel->base->surface);

	tok = xdg_activation_v1_get_activation_token(c->activation);
	xdg_activation_token_v1_add_listener(tok, &token_listener, c);
	xdg_activation_token_v1_commit(tok);
	pump(&r, 30);
	g_assert_nonnull(c->token);
	xdg_activation_v1_activate(c->activation, c->token, b_surface);
	xdg_activation_token_v1_destroy(tok);
	pump(&r, 30);

	g_assert_true(r.comp->wlr_seat->keyboard_state.focused_surface
	              == a->xdg_toplevel->base->surface);
	g_assert_true(b->isurgent);
	g_assert_cmpint(wl_display_get_error(c->display), ==, 0);
	rig_down(&r);
}

/*
 * A token gowl minted for one of its own launches
 * (gowl_compositor_launch_environ(): a spawn bind, the menu, IPC spawn)
 * is proof the person asked: re-launching a single-instance program
 * hands it to the running one, whose window comes up -- not only
 * marked urgent, which is all an unseated token of its own gets.
 */
static void
test_activation_gowl_token_focuses(void)
{
	Rig r;
	Cl *c;
	GowlClient *a, *b;
	struct wl_surface *b_surface;
	gchar **envp;
	const gchar *tok;

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	if (c->activation == NULL) {
		g_test_skip("no xdg-activation here");
		rig_down(&r);
		return;
	}
	xdg_map(&r, "typing-here", FALSE);
	xdg_map(&r, "relaunched", FALSE);
	b_surface = c->surface;
	a = client_titled(&r, "typing-here");
	b = client_titled(&r, "relaunched");
	g_assert_nonnull(a);
	g_assert_nonnull(b);

	gowl_compositor_focus_client(r.comp, a, TRUE);
	pump(&r, 20);
	g_assert_true(r.comp->wlr_seat->keyboard_state.focused_surface
	              == a->xdg_toplevel->base->surface);

	/* An inherited token is replaced, never passed on. */
	envp = g_environ_setenv(g_get_environ(), "XDG_ACTIVATION_TOKEN",
	                        "stale", TRUE);
	envp = gowl_compositor_launch_environ(r.comp, envp);
	tok = g_environ_getenv(envp, "XDG_ACTIVATION_TOKEN");
	g_assert_nonnull(tok);
	g_assert_cmpstr(tok, !=, "stale");
	g_assert_cmpstr(g_environ_getenv(envp, "DESKTOP_STARTUP_ID"), ==, tok);

	xdg_activation_v1_activate(c->activation, tok, b_surface);
	pump(&r, 30);
	g_strfreev(envp);

	g_assert_true(r.comp->wlr_seat->keyboard_state.focused_surface
	              == b->xdg_toplevel->base->surface);
	g_assert_false(b->isurgent);
	g_assert_cmpint(wl_display_get_error(c->display), ==, 0);
	rig_down(&r);
}

/*
 * focus-client id:N refuses a swallowed terminal, as window.focus and
 * the menu's window list do: it is a shell hidden behind the program it
 * started, and showing it is that program's exit, not a jump.
 */
static void
test_focus_client_id_refuses_swallowed(void)
{
	Rig r;
	GowlClient *a, *t;
	GowlKeybindEntry kb;
	g_autofree gchar *arg = NULL;

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	xdg_map(&r, "program", FALSE);
	xdg_map(&r, "terminal", FALSE);
	a = client_titled(&r, "program");
	t = client_titled(&r, "terminal");
	g_assert_nonnull(a);
	g_assert_nonnull(t);
	gowl_compositor_focus_client(r.comp, a, TRUE);
	pump(&r, 20);

	memset(&kb, 0, sizeof kb);
	kb.action = GOWL_ACTION_FOCUS_CLIENT;
	arg = g_strdup_printf("id:%" G_GUINT64_FORMAT, (guint64)t->id);
	kb.arg = arg;

	t->isswallowed = TRUE;
	g_assert_false(gowl_compositor_run_keybind_entry(r.comp, &kb));
	pump(&r, 20);
	g_assert_true(r.comp->wlr_seat->keyboard_state.focused_surface
	              == a->xdg_toplevel->base->surface);

	/* The same id, not swallowed: taken there. */
	t->isswallowed = FALSE;
	g_assert_true(gowl_compositor_run_keybind_entry(r.comp, &kb));
	pump(&r, 20);
	g_assert_true(r.comp->wlr_seat->keyboard_state.focused_surface
	              == t->xdg_toplevel->base->surface);
	rig_down(&r);
}

/* ── Layer surfaces ─────────────────────────────────────────────── */

/* A TOP layer bar across the top of the output, @height tall, asking
 * for the keyboard as @ki; mapped.  The surface comes back in @surface. */
static struct zwlr_layer_surface_v1 *
layer_map(
	Rig                 *r,
	guint32              ki,
	struct wl_surface  **surface
){
	Cl *c = &r->c;
	struct zwlr_layer_surface_v1 *layer;

	g_assert_nonnull(c->layer_shell);
	*surface = wl_compositor_create_surface(c->compositor);
	layer = zwlr_layer_shell_v1_get_layer_surface(c->layer_shell,
		*surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel");
	zwlr_layer_surface_v1_add_listener(layer, &layer_listener, c);
	zwlr_layer_surface_v1_set_size(layer, 0, 30);
	zwlr_layer_surface_v1_set_anchor(layer,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP
		| ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
		| ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_keyboard_interactivity(layer, ki);
	c->configured = FALSE;
	wl_surface_commit(*surface);
	pump(r, 50);
	g_assert_true(c->configured);
	zwlr_layer_surface_v1_ack_configure(layer, c->serial);
	wl_surface_attach(*surface, make_buffer(c, c->cw, 30), 0, 0);
	wl_surface_commit(*surface);
	pump(r, 50);
	return layer;
}

static struct wlr_surface *
seat_focus(Rig *r)
{
	return r->comp->wlr_seat->keyboard_state.focused_surface;
}

/*
 * An on_demand panel gets the keyboard when it maps and when it is
 * clicked, and gives it up to the next focus change: it used to take
 * the exclusive grab, and no window could be focused while it was up.
 * An exclusive one still holds it.
 */
static void
test_layer_on_demand_no_grab(void)
{
	Rig r;
	Cl *c;
	GowlClient *w;
	struct wl_surface *ls_surface;
	struct zwlr_layer_surface_v1 *layer;
	struct wlr_surface *win;

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	if (zwlr_layer_shell_v1_get_version(c->layer_shell) < 4) {
		g_test_skip("layer shell below version 4");
		rig_down(&r);
		return;
	}
	xdg_map(&r, "window", FALSE);
	w = client_titled(&r, "window");
	g_assert_nonnull(w);
	win = w->xdg_toplevel->base->surface;
	g_assert_true(seat_focus(&r) == win);

	layer = layer_map(&r,
		ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND,
		&ls_surface);
	/* Given the keyboard on map ... */
	g_assert_true(seat_focus(&r) != NULL && seat_focus(&r) != win);
	g_assert_false(gowl_compositor_keyboard_is_grabbed(r.comp));

	/* ... without a grab: a window can have it back. */
	gowl_compositor_focus_client(r.comp, w, TRUE);
	pump(&r, 20);
	g_assert_true(seat_focus(&r) == win);

	/* A click on the panel gives it the keyboard again. */
	gowl_compositor_warp_cursor(r.comp, 100, 15);
	gowl_compositor_inject_button(r.comp, BTN_LEFT, TRUE);
	gowl_compositor_inject_button(r.comp, BTN_LEFT, FALSE);
	pump(&r, 20);
	g_assert_true(seat_focus(&r) != win);
	g_assert_true(wlr_layer_surface_v1_try_from_wlr_surface(
		seat_focus(&r)) != NULL);

	/* Exclusive: the grab is back, and refuses the window. */
	zwlr_layer_surface_v1_set_keyboard_interactivity(layer,
		ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	wl_surface_commit(ls_surface);
	pump(&r, 30);
	g_assert_true(gowl_compositor_keyboard_is_grabbed(r.comp));
	gowl_compositor_focus_client(r.comp, w, TRUE);
	pump(&r, 20);
	g_assert_true(seat_focus(&r) != win);

	zwlr_layer_surface_v1_destroy(layer);
	wl_surface_destroy(ls_surface);
	pump(&r, 30);
	g_assert_false(gowl_compositor_keyboard_is_grabbed(r.comp));
	g_assert_cmpint(wl_display_get_error(c->display), ==, 0);
	rig_down(&r);
}

static void
count_signal(GowlLayerSurface *ls, gpointer data)
{
	(void)ls;
	(*(gint *)data)++;
}

/*
 * GowlLayerSurface::map, ::unmap and ::destroy were declared, in the
 * GIR, and never emitted.  A holder of a reference past the destroy
 * finds the wlroots pointers cleared rather than dangling.
 */
static void
test_layer_signals(void)
{
	Rig r;
	Cl *c;
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	GowlMonitor *m;
	GowlLayerSurface *ls;
	gint maps = 0, unmaps = 0, destroys = 0;

	if (!rig_up(&r)) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	g_assert_nonnull(c->layer_shell);
	surface = wl_compositor_create_surface(c->compositor);
	layer = zwlr_layer_shell_v1_get_layer_surface(c->layer_shell,
		surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "signals");
	zwlr_layer_surface_v1_add_listener(layer, &layer_listener, c);
	zwlr_layer_surface_v1_set_size(layer, 0, 30);
	zwlr_layer_surface_v1_set_anchor(layer,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP
		| ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
		| ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	c->configured = FALSE;
	wl_surface_commit(surface);
	pump(&r, 50);
	g_assert_true(c->configured);

	m = r.comp->monitors->data;
	g_assert_nonnull(m->layer_surfaces);
	ls = g_object_ref(g_list_last(m->layer_surfaces)->data);
	g_signal_connect(ls, "map", G_CALLBACK(count_signal), &maps);
	g_signal_connect(ls, "unmap", G_CALLBACK(count_signal), &unmaps);
	g_signal_connect(ls, "destroy", G_CALLBACK(count_signal), &destroys);

	zwlr_layer_surface_v1_ack_configure(layer, c->serial);
	wl_surface_attach(surface, make_buffer(c, c->cw, 30), 0, 0);
	wl_surface_commit(surface);
	pump(&r, 50);
	g_assert_cmpint(maps, ==, 1);
	g_assert_true(gowl_layer_surface_is_mapped(ls));

	wl_surface_attach(surface, NULL, 0, 0);
	wl_surface_commit(surface);
	pump(&r, 50);
	g_assert_cmpint(unmaps, ==, 1);
	g_assert_false(gowl_layer_surface_is_mapped(ls));

	zwlr_layer_surface_v1_destroy(layer);
	wl_surface_destroy(surface);
	pump(&r, 50);
	g_assert_cmpint(destroys, ==, 1);
	g_assert_null(ls->wlr_layer_surface);
	g_assert_null(ls->scene_layer_surface);
	g_assert_null(ls->scene);
	g_object_unref(ls);
	g_assert_cmpint(maps, ==, 1);
	g_assert_cmpint(unmaps, ==, 1);

	g_assert_cmpint(wl_display_get_error(c->display), ==, 0);
	rig_down(&r);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/surfaces/decoration/outlives-toplevel",
	                test_decoration_outlives_toplevel);
	g_test_add_func("/surfaces/decoration/toplevel-destroyed-first",
	                test_decoration_toplevel_destroyed_first);
	g_test_add_func("/surfaces/decoration/cleared-on-destroy",
	                test_decoration_cleared_on_destroy);
	g_test_add_func("/surfaces/popup/destroyed-unshown",
	                test_popup_destroyed_unshown);
	g_test_add_func("/surfaces/popup/offset-by-frame",
	                test_popup_offset_by_frame);
	g_test_add_func("/surfaces/popup/reposition-constrained",
	                test_popup_reposition_constrained);
	g_test_add_func("/surfaces/popup/stays-over-decorations",
	                test_popup_stays_over_decorations);
	g_test_add_func("/surfaces/activation/unseated-token-is-urgent",
	                test_activation_unseated_token_is_urgent);
	g_test_add_func("/surfaces/activation/gowl-token-focuses",
	                test_activation_gowl_token_focuses);
	g_test_add_func("/surfaces/focus-client/id-refuses-swallowed",
	                test_focus_client_id_refuses_swallowed);
	g_test_add_func("/surfaces/layer/on-demand-no-grab",
	                test_layer_on_demand_no_grab);
	g_test_add_func("/surfaces/layer/signals",
	                test_layer_signals);

	return g_test_run();
}
