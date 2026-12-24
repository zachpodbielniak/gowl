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
 * Lifecycle: windows, layer surfaces, outputs and the lock coming and
 * going under each other, against a real headless compositor and a
 * real Wayland client.
 *
 * The client runs on the test's own thread, pumped in step with the
 * compositor (pump()), so every case reads the compositor's state at a
 * point where nothing is in flight.
 *
 * Several of the bugs these cases hold were use-after-frees, found
 * under AddressSanitizer.  The suite does not build with ASan, so each
 * case asserts the thing that made the memory error impossible -- the
 * pointer that dangled is cleared, the object that outlived its owner
 * is gone -- rather than waiting for a crash that an ordinary build may
 * not have.
 *
 *  - a layer surface on an output that is unplugged is closed (it kept
 *    a pointer to the freed monitor and arranged it on its next commit);
 *  - the only output going and another coming gives the windows back
 *    (they stayed on no output for good), and so does a window that
 *    mapped while there was no output at all;
 *  - an output switched off over the IPC (as wlr-randr --off does over
 *    output management) hands its windows and the selection on, and
 *    takes new windows no more;
 *  - an unmapped toplevel's surface no longer points at its freed
 *    scene tree, where a popup made on it was built;
 *  - a minimized window stays minimized when its output goes, and a
 *    minimized window that unmaps maps again as an ordinary one;
 *  - a mirrored window destroyed while someone holds a reference loses
 *    its mirrors and its wlroots pointers at once (wlroots aborted on
 *    the mirror's listener left on the freed surface);
 *  - a geometry past any output cannot overflow the core's arithmetic;
 *  - stopping a locked compositor does not start the lock program;
 *  - a layer surface that changes layer takes its open popups along;
 *  - an output that refuses to tear still gets its frames.
 */

#define _GNU_SOURCE
#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/multi.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <json-glib/json-glib.h>

#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "ext-session-lock-v1-client-protocol.h"

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "ipc/gowl-ipc.h"
#include "core/gowl-cairo-embed-renderer.h"
#include "interfaces/gowl-embed-renderer.h"
#include "interfaces/gowl-mouse-handler.h"
#include "module/gowl-module-manager.h"
#include "core/gowl-layout-registry.h"
#include <linux/input-event-codes.h>
#include <wlr/types/wlr_cursor.h>

/* ── The client ─────────────────────────────────────────────────── */

typedef struct {
	struct wl_display    *display;
	struct wl_compositor *compositor;
	struct wl_shm        *shm;
	struct xdg_wm_base   *wm_base;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct ext_session_lock_manager_v1 *lock_mgr;

	/* the current toplevel */
	struct wl_surface   *surface;
	struct xdg_surface  *xdg_surface;
	struct xdg_toplevel *toplevel;

	guint32  serial;
	gint     cw;
	gint     ch;
	gboolean configured;
	gboolean layer_closed;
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
	fd = memfd_create("gowl-lifecycle", MFD_CLOEXEC);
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
{
	(void)l;
	((Cl *)d)->layer_closed = TRUE;
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {
	on_layer_configure, on_layer_closed
};

static void
on_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface,
          uint32_t v)
{
	Cl *c = d;

	(void)v;
	if (g_strcmp0(iface, wl_compositor_interface.name) == 0)
		c->compositor = wl_registry_bind(reg, name,
			&wl_compositor_interface, 4);
	else if (g_strcmp0(iface, wl_shm_interface.name) == 0)
		c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	else if (g_strcmp0(iface, xdg_wm_base_interface.name) == 0) {
		c->wm_base = wl_registry_bind(reg, name,
			&xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(c->wm_base, &wm_base_listener, c);
	} else if (g_strcmp0(iface,
	                     ext_session_lock_manager_v1_interface.name) == 0)
		c->lock_mgr = wl_registry_bind(reg, name,
			&ext_session_lock_manager_v1_interface, 1);
	else if (g_strcmp0(iface, zwlr_layer_shell_v1_interface.name) == 0)
		c->layer_shell = wl_registry_bind(reg, name,
			&zwlr_layer_shell_v1_interface, 2);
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

/* A compositor with @outputs headless outputs and a client bound to it.
 * FALSE (the case skipped) when there is no headless compositor here. */
static gboolean
rig_up(
	Rig         *r,
	const gchar *outputs
){
	GError *error = NULL;
	struct wl_registry *reg;

	memset(r, 0, sizeof *r);
	r->runtime = g_build_filename(g_get_tmp_dir(), "gowl-lifecycle-XXXXXX",
	                              NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", outputs, TRUE);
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
	if (r->runtime != NULL)
		g_rmdir(r->runtime);
	g_clear_pointer(&r->runtime, g_free);
}

/* Maps a new toplevel; it becomes the client's current one. */
static void
xdg_map(
	Rig         *r,
	const gchar *title
){
	Cl *c = &r->c;

	c->surface = wl_compositor_create_surface(c->compositor);
	c->xdg_surface = xdg_wm_base_get_xdg_surface(c->wm_base, c->surface);
	xdg_surface_add_listener(c->xdg_surface, &xdg_surface_listener, c);
	c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
	xdg_toplevel_add_listener(c->toplevel, &toplevel_listener, c);
	xdg_toplevel_set_title(c->toplevel, title);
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

/* The current toplevel unmaps (a NULL buffer) ... */
static void
xdg_unmap(Rig *r)
{
	wl_surface_attach(r->c.surface, NULL, 0, 0);
	wl_surface_commit(r->c.surface);
	pump(r, 50);
}

/* ... and maps again. */
static void
xdg_remap(Rig *r)
{
	Cl *c = &r->c;

	c->configured = FALSE;
	wl_surface_commit(c->surface);
	pump(r, 50);
	g_assert_true(c->configured);
	xdg_surface_ack_configure(c->xdg_surface, c->serial);
	wl_surface_attach(c->surface, make_buffer(c, 300, 300), 0, 0);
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

static struct wlr_backend *found_headless;

static void
find_headless(
	struct wlr_backend *b,
	void               *d
){
	Rig *r = d;

	if (wlr_backend_is_headless(b) && b != r->comp->stage_backend
	    && found_headless == NULL)
		found_headless = b;
}

/* Plugs a new headless output in. */
static void
plug_output(Rig *r)
{
	found_headless = NULL;
	wlr_multi_for_each_backend(r->comp->backend, find_headless, r);
	g_assert_nonnull(found_headless);
	g_assert_nonnull(wlr_headless_add_output(found_headless, 1280, 720));
	pump(r, 100);
}

static GowlMonitor *
other_monitor(
	Rig         *r,
	GowlMonitor *m
){
	GList *l;

	for (l = r->comp->monitors; l != NULL; l = l->next)
		if (l->data != m)
			return l->data;
	return NULL;
}

/* ── Layer surfaces and outputs ─────────────────────────────────── */

/*
 * A layer surface on an output that is unplugged.  wlroots does not
 * destroy it with the output, and it kept ls->mon pointing at the freed
 * monitor: the client's next commit arranged freed memory.  Now it is
 * closed, as dwl's cleanupmon() closes it, and the client is told.
 */
static void
test_layer_on_removed_output(void)
{
	Rig r;
	Cl *c;
	struct zwlr_layer_surface_v1 *layer;
	GowlMonitor *m = NULL;
	GowlMonitor *other;
	GList *l;

	if (!rig_up(&r, "2")) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	g_assert_nonnull(c->layer_shell);
	g_assert_cmpuint(g_list_length(r.comp->monitors), ==, 2);

	c->surface = wl_compositor_create_surface(c->compositor);
	layer = zwlr_layer_shell_v1_get_layer_surface(c->layer_shell,
		c->surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "bar");
	zwlr_layer_surface_v1_add_listener(layer, &layer_listener, c);
	zwlr_layer_surface_v1_set_size(layer, 0, 30);
	zwlr_layer_surface_v1_set_anchor(layer,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP
		| ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
		| ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(layer, 30);
	c->configured = FALSE;
	wl_surface_commit(c->surface);
	pump(&r, 50);
	g_assert_true(c->configured);
	zwlr_layer_surface_v1_ack_configure(layer, c->serial);
	wl_surface_attach(c->surface, make_buffer(c, c->cw, 30), 0, 0);
	wl_surface_commit(c->surface);
	pump(&r, 50);

	for (l = r.comp->monitors; l != NULL; l = l->next)
		if (((GowlMonitor *)l->data)->layer_surfaces != NULL)
			m = l->data;
	g_assert_nonnull(m);
	other = other_monitor(&r, m);

	wlr_output_destroy(m->wlr_output);
	pump(&r, 50);

	/* Closed, and on no list the compositor walks. */
	g_assert_true(c->layer_closed);
	g_assert_cmpuint(g_list_length(r.comp->monitors), ==, 1);
	g_assert_null(other->layer_surfaces);
	g_assert_null(r.comp->exclusive_layer);

	/* The client goes on using the surface it had: inert now. */
	zwlr_layer_surface_v1_set_size(layer, 0, 40);
	wl_surface_commit(c->surface);
	pump(&r, 50);
	zwlr_layer_surface_v1_destroy(layer);
	wl_surface_destroy(c->surface);
	pump(&r, 50);
	g_assert_cmpint(wl_display_get_error(c->display), ==, 0);
	rig_down(&r);
}

/*
 * The only output goes and another comes -- a single monitor switched
 * off at the wall, a dock unplugged and plugged back.  The windows went
 * onto no output with the first and nothing gave them the second, so
 * they were gone from the screen for good.  dwl re-homes them in
 * updatemons(); so does this now.
 */
static void
test_single_output_replug(void)
{
	Rig r;
	GowlClient *win;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	xdg_map(&r, "replug");
	win = client_titled(&r, "replug");
	g_assert_nonnull(win);
	g_assert_nonnull(win->mon);

	wlr_output_destroy(r.comp->selmon->wlr_output);
	pump(&r, 50);
	g_assert_null(r.comp->selmon);
	g_assert_null(win->mon);

	plug_output(&r);
	g_assert_nonnull(r.comp->selmon);
	g_assert_true(win->mon == r.comp->selmon);
	g_assert_cmpuint(win->tags, !=, 0);
	g_assert_true(win->scene->node.enabled);
	g_assert_true(gowl_compositor_get_focused_client(r.comp) == win);
	rig_down(&r);
}

/* A window that maps while there is no output at all gets the first
 * one that comes. */
static void
test_window_mapped_without_output(void)
{
	Rig r;
	GowlClient *win;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	wlr_output_destroy(r.comp->selmon->wlr_output);
	pump(&r, 50);
	g_assert_null(r.comp->selmon);

	xdg_map(&r, "homeless");
	win = client_titled(&r, "homeless");
	g_assert_nonnull(win);
	g_assert_null(win->mon);

	plug_output(&r);
	g_assert_true(win->mon == r.comp->selmon);
	g_assert_true(win->scene->node.enabled);
	rig_down(&r);
}

/*
 * An output switched off over the IPC -- the same as wlr-randr --off
 * over output management, which goes through the same function --
 * leaves the layout, and its windows, the selection and every window
 * mapped after go to the output still lit.  Only the lid used to do
 * this; any other way left everything on a dark screen.  Switched back
 * on, it is in the layout again.
 */
static void
test_output_switched_off(void)
{
	Rig r;
	g_autofree gchar *sock = NULL;
	g_autoptr(GowlIpc) ipc = NULL;
	g_autoptr(JsonObject) params = NULL;
	GError *error = NULL;
	JsonNode *n;
	GowlClient *win, *second;
	GowlMonitor *m, *other;

	if (!rig_up(&r, "2")) {
		rig_down(&r);
		return;
	}
	sock = g_build_filename(r.runtime, "gowl.sock", NULL);
	ipc = gowl_ipc_new(sock);
	g_assert_true(gowl_ipc_start(ipc, r.comp->event_loop, &error));
	g_assert_no_error(error);
	gowl_compositor_set_ipc(r.comp, ipc);

	xdg_map(&r, "offscreen");
	win = client_titled(&r, "offscreen");
	g_assert_nonnull(win);
	m = win->mon;
	g_assert_true(m == r.comp->selmon);
	other = other_monitor(&r, m);

	params = json_object_new();
	json_object_set_string_member(params, "monitor",
	                              gowl_monitor_get_name(m));
	json_object_set_boolean_member(params, "enabled", FALSE);
	n = gowl_ipc_call(ipc, "monitor.configure", params, &error);
	g_assert_no_error(error);
	json_node_unref(n);
	pump(&r, 50);

	g_assert_false(m->wlr_output->enabled);
	g_assert_false(m->in_layout);
	g_assert_null(wlr_output_layout_get(r.comp->output_layout,
	                                    m->wlr_output));
	g_assert_true(r.comp->selmon == other);
	g_assert_true(win->mon == other);

	r.c.surface = NULL;
	xdg_map(&r, "second");
	second = client_titled(&r, "second");
	g_assert_nonnull(second);
	g_assert_true(second->mon == other);

	json_object_set_boolean_member(params, "enabled", TRUE);
	n = gowl_ipc_call(ipc, "monitor.configure", params, &error);
	g_assert_no_error(error);
	json_node_unref(n);
	pump(&r, 50);
	g_assert_true(m->wlr_output->enabled);
	g_assert_true(m->in_layout);
	g_assert_nonnull(wlr_output_layout_get(r.comp->output_layout,
	                                       m->wlr_output));

	gowl_compositor_set_ipc(r.comp, NULL);
	gowl_ipc_stop(ipc);
	g_unlink(sock);
	rig_down(&r);
}

/*
 * The selected output unplugged while another output is switched off:
 * the selection, and the windows, go to the output that is still lit.
 * The first in the list was taken, which with a laptop docked is often
 * the lid-closed panel, and every window of the unplugged screen went
 * onto a dark output.
 */
static void
test_unplug_skips_dark_output(void)
{
	Rig r;
	GowlMonitor *dark, *sel, *lit;
	GowlClient *win;

	if (!rig_up(&r, "3")) {
		rig_down(&r);
		return;
	}
	g_assert_cmpuint(g_list_length(r.comp->monitors), ==, 3);
	dark = g_list_nth_data(r.comp->monitors, 0);
	sel = g_list_nth_data(r.comp->monitors, 1);
	lit = g_list_nth_data(r.comp->monitors, 2);
	g_assert_true(gowl_compositor_set_output_enabled(r.comp, dark, FALSE));
	pump(&r, 30);
	r.comp->selmon = sel;
	xdg_map(&r, "evacuee");
	win = client_titled(&r, "evacuee");
	g_assert_nonnull(win);
	g_assert_true(win->mon == sel);

	wlr_output_destroy(sel->wlr_output);
	pump(&r, 50);
	g_assert_true(r.comp->selmon == lit);
	g_assert_true(win->mon == lit);
	rig_down(&r);
}

/*
 * A position given to an output that is switched off (the `monitors:'
 * config re-applied with the lid shut, monitor.configure {enabled:
 * false, x: ...}) is kept for when it comes back.  It used to add the
 * output to the layout there and then, behind the compositor's back:
 * a dark output in the layout, its scene output linked to nothing, and
 * the join later found it "already in" and did nothing.
 */
static void
test_position_while_off(void)
{
	Rig r;
	g_autofree gchar *sock = NULL;
	g_autoptr(GowlIpc) ipc = NULL;
	g_autoptr(JsonObject) params = NULL;
	GError *error = NULL;
	struct wlr_box box;
	JsonNode *n;
	GowlMonitor *m;

	if (!rig_up(&r, "2")) {
		rig_down(&r);
		return;
	}
	sock = g_build_filename(r.runtime, "gowl.sock", NULL);
	ipc = gowl_ipc_new(sock);
	g_assert_true(gowl_ipc_start(ipc, r.comp->event_loop, &error));
	gowl_compositor_set_ipc(r.comp, ipc);
	m = g_list_nth_data(r.comp->monitors, 0);

	params = json_object_new();
	json_object_set_string_member(params, "monitor",
	                              gowl_monitor_get_name(m));
	json_object_set_boolean_member(params, "enabled", FALSE);
	json_object_set_int_member(params, "x", 5000);
	json_object_set_int_member(params, "y", 0);
	n = gowl_ipc_call(ipc, "monitor.configure", params, &error);
	g_assert_no_error(error);
	json_node_unref(n);
	pump(&r, 50);
	g_assert_false(m->in_layout);
	g_assert_null(wlr_output_layout_get(r.comp->output_layout,
	                                    m->wlr_output));

	/* Back on: where it was asked to be. */
	g_assert_true(gowl_compositor_set_output_enabled(r.comp, m, TRUE));
	pump(&r, 50);
	g_assert_true(m->in_layout);
	wlr_output_layout_get_box(r.comp->output_layout, m->wlr_output, &box);
	g_assert_cmpint(box.x, ==, 5000);

	gowl_compositor_set_ipc(r.comp, NULL);
	gowl_ipc_stop(ipc);
	g_unlink(sock);
	rig_down(&r);
}

static void on_popup_configure(void *d, struct xdg_popup *p, int32_t x,
                               int32_t y, int32_t w, int32_t h)
{ (void)d; (void)p; (void)x; (void)y; (void)w; (void)h; }
static void on_popup_done(void *d, struct xdg_popup *p)
{ (void)d; (void)p; }
static void on_popup_repositioned(void *d, struct xdg_popup *p, uint32_t t)
{ (void)d; (void)p; (void)t; }
static const struct xdg_popup_listener popup_listener = {
	on_popup_configure, on_popup_done, on_popup_repositioned
};

/*
 * A popup of a layer surface -- a bar's menu, a launcher's completion
 * list -- is shown.  Nothing set the layer surface's data, which is
 * where on_popup_commit() looks for the tree to build a popup in, so
 * the popup mapped and was never put in the scene.
 */
static void
test_layer_popup_is_shown(void)
{
	Rig r;
	Cl *c;
	struct zwlr_layer_surface_v1 *layer;
	struct wl_surface *ps;
	struct xdg_surface *pxs;
	struct xdg_positioner *pos;
	struct xdg_popup *popup;
	struct wlr_scene_node *n;
	struct wlr_scene_buffer *buf;
	struct wlr_scene_surface *ss;
	GowlLayerSurface *ls;
	GList *l;
	gdouble sx, sy;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	g_assert_nonnull(c->layer_shell);
	c->surface = wl_compositor_create_surface(c->compositor);
	layer = zwlr_layer_shell_v1_get_layer_surface(c->layer_shell,
		c->surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "bar");
	zwlr_layer_surface_v1_add_listener(layer, &layer_listener, c);
	zwlr_layer_surface_v1_set_size(layer, 0, 30);
	zwlr_layer_surface_v1_set_anchor(layer,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP
		| ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
		| ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	c->configured = FALSE;
	wl_surface_commit(c->surface);
	pump(&r, 50);
	g_assert_true(c->configured);
	zwlr_layer_surface_v1_ack_configure(layer, c->serial);
	wl_surface_attach(c->surface, make_buffer(c, c->cw, 30), 0, 0);
	wl_surface_commit(c->surface);
	pump(&r, 50);

	ps = wl_compositor_create_surface(c->compositor);
	pxs = xdg_wm_base_get_xdg_surface(c->wm_base, ps);
	xdg_surface_add_listener(pxs, &xdg_surface_listener, c);
	pos = xdg_wm_base_create_positioner(c->wm_base);
	xdg_positioner_set_size(pos, 100, 100);
	xdg_positioner_set_anchor_rect(pos, 0, 0, 10, 10);
	xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT);
	xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
	popup = xdg_surface_get_popup(pxs, NULL, pos);
	xdg_popup_add_listener(popup, &popup_listener, c);
	zwlr_layer_surface_v1_get_popup(layer, popup);
	c->configured = FALSE;
	wl_surface_commit(ps);
	pump(&r, 50);
	g_assert_true(c->configured);
	xdg_surface_ack_configure(pxs, c->serial);
	wl_surface_attach(ps, make_buffer(c, 100, 100), 0, 0);
	wl_surface_commit(ps);
	pump(&r, 50);

	/* Under the popup is the popup's own surface. */
	n = wlr_scene_node_at(&r.comp->scene->tree.node, 50, 60, &sx, &sy);
	g_assert_nonnull(n);
	g_assert_cmpint(n->type, ==, WLR_SCENE_NODE_BUFFER);
	buf = wlr_scene_buffer_from_node(n);
	ss = wlr_scene_surface_try_from_buffer(buf);
	g_assert_nonnull(ss);
	g_assert_cmpint(wl_resource_get_id(ss->surface->resource), ==,
	                wl_proxy_get_id((struct wl_proxy *)ps));

	/* The bar goes to another layer with its menu open, and the menu
	 * goes with it: it stayed behind, and the bar was drawn over it and
	 * took its clicks.  Down to the bottom layer it stops at TOP. */
	ls = NULL;
	for (l = r.comp->monitors; l != NULL && ls == NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;

		if (m->layer_surfaces != NULL)
			ls = (GowlLayerSurface *)m->layer_surfaces->data;
	}
	g_assert_nonnull(ls);
	g_assert_true(ls->popups->node.parent
	              == r.comp->layers[GOWL_SCENE_LAYER_TOP]);
	zwlr_layer_surface_v1_set_layer(layer,
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY);
	wl_surface_commit(c->surface);
	pump(&r, 50);
	g_assert_true(ls->scene->node.parent
	              == r.comp->layers[GOWL_SCENE_LAYER_OVERLAY]);
	g_assert_true(ls->popups->node.parent == ls->scene->node.parent);
	zwlr_layer_surface_v1_set_layer(layer,
		ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM);
	wl_surface_commit(c->surface);
	pump(&r, 50);
	g_assert_true(ls->scene->node.parent
	              == r.comp->layers[GOWL_SCENE_LAYER_BOTTOM]);
	g_assert_true(ls->popups->node.parent
	              == r.comp->layers[GOWL_SCENE_LAYER_TOP]);

	xdg_popup_destroy(popup);
	xdg_surface_destroy(pxs);
	wl_surface_destroy(ps);
	zwlr_layer_surface_v1_destroy(layer);
	wl_surface_destroy(c->surface);
	pump(&r, 50);
	g_assert_cmpint(wl_display_get_error(c->display), ==, 0);
	rig_down(&r);
}

/* ── Windows ────────────────────────────────────────────────────── */


/*
 * A popup made on a toplevel that has unmapped.  The unmap destroyed
 * the window's scene tree and left the surface's data pointing at it,
 * and on_popup_commit() builds a popup into its parent surface's data:
 * into freed memory, inside wlroots.  The pointer is cleared with the
 * tree now, and the popup is simply not shown.
 */
static void
test_popup_after_parent_unmap(void)
{
	Rig r;
	Cl *c;
	GowlClient *w;
	struct wlr_surface *surface;
	struct wl_surface *ps;
	struct xdg_surface *pxs;
	struct xdg_positioner *pos;
	struct xdg_popup *popup;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	xdg_map(&r, "popparent");
	w = client_titled(&r, "popparent");
	g_assert_nonnull(w);
	surface = gowl_client_get_wlr_surface(w);
	g_assert_nonnull(surface);
	g_assert_true(surface->data == (void *)w->scene);

	xdg_unmap(&r);
	g_assert_null(w->scene);
	g_assert_null(surface->data);

	ps = wl_compositor_create_surface(c->compositor);
	pxs = xdg_wm_base_get_xdg_surface(c->wm_base, ps);
	pos = xdg_wm_base_create_positioner(c->wm_base);
	xdg_positioner_set_size(pos, 50, 50);
	xdg_positioner_set_anchor_rect(pos, 0, 0, 10, 10);
	popup = xdg_surface_get_popup(pxs, c->xdg_surface, pos);
	xdg_popup_add_listener(popup, &popup_listener, c);
	wl_surface_commit(ps);
	pump(&r, 50);
	g_assert_null(surface->data);

	/* And the window maps again with a tree of its own. */
	xdg_remap(&r);
	g_assert_nonnull(w->scene);
	g_assert_true(surface->data == (void *)w->scene);
	rig_down(&r);
}

/*
 * A minimized window whose output is unplugged stays minimized.  It is
 * on no tag, so the move passed setmon() tags of 0, which meant "what
 * the new output views": it came back visible and focused, still
 * flagged minimized.
 */
static void
test_minimized_on_unplug(void)
{
	Rig r;
	GowlClient *w;
	GowlMonitor *m;
	guint32 was;

	if (!rig_up(&r, "2")) {
		rig_down(&r);
		return;
	}
	xdg_map(&r, "mini");
	w = client_titled(&r, "mini");
	g_assert_nonnull(w);
	m = w->mon;
	was = w->tags;
	g_assert_true(gowl_compositor_minimize_client(r.comp, w));
	pump(&r, 30);

	wlr_output_destroy(m->wlr_output);
	pump(&r, 50);
	g_assert_nonnull(w->mon);
	g_assert_true(w->isminimized);
	g_assert_cmpuint(w->tags, ==, 0);
	g_assert_cmpuint(w->minimized_tags, ==, was);
	g_assert_false(w->scene->node.enabled);
	g_assert_true(r.comp->wlr_seat->keyboard_state.focused_surface
	              != gowl_client_get_wlr_surface(w));

	/* And it still restores. */
	g_assert_true(gowl_compositor_unminimize_client(r.comp, w, NULL, 0));
	pump(&r, 30);
	g_assert_false(w->isminimized);
	g_assert_cmpuint(w->tags, !=, 0);
	g_assert_true(w->scene->node.enabled);
	rig_down(&r);
}

/*
 * A minimized window that unmaps and maps again is an ordinary window.
 * The flag survived the unmap: the window came back visible but
 * "minimized", and minimize then refused it.
 */
static void
test_minimized_remap(void)
{
	Rig r;
	GowlClient *w;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	xdg_map(&r, "mini2");
	w = client_titled(&r, "mini2");
	g_assert_nonnull(w);
	g_assert_true(gowl_compositor_minimize_client(r.comp, w));
	pump(&r, 30);

	xdg_unmap(&r);
	g_assert_false(w->isminimized);
	g_assert_cmpuint(w->minimized_tags, ==, 0);

	xdg_remap(&r);
	g_assert_nonnull(g_list_find(r.comp->clients, w));
	g_assert_false(w->isminimized);
	g_assert_cmpuint(w->tags, !=, 0);
	g_assert_true(w->scene->node.enabled);
	g_assert_true(gowl_compositor_minimize_client(r.comp, w));
	rig_down(&r);
}

/*
 * A mirrored window destroyed while something else holds a reference
 * to it (a module, an embedder's wrapper).  Mirrors came off only in
 * dispose, at the last unref: the surface went first with the mirror's
 * listener still on its commit signal, and wlroots aborts on that.  Now
 * the destroy takes the mirrors and the wlroots pointers with it, and
 * the object that outlives it answers "not mapped".
 */
static void
test_mirror_outlives_surface(void)
{
	Rig r;
	Cl *c;
	GowlClient *w;
	GowlFocusToken *token;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	xdg_map(&r, "mirrored");
	w = client_titled(&r, "mirrored");
	g_assert_nonnull(w);
	g_assert_nonnull(gowl_client_add_mirror(w, 0, 0, 100, 100));
	g_object_ref(w);
	g_assert_false(gowl_client_is_destroyed(w));
	/* A focus token an embedder holds across the window's end. */
	token = gowl_focus_token_new(w, GOWL_FOCUS_REASON_EXPLICIT);
	g_assert_true(gowl_focus_token_get_saved_client(token) == w);

	xdg_toplevel_destroy(c->toplevel);
	xdg_surface_destroy(c->xdg_surface);
	wl_surface_destroy(c->surface);
	pump(&r, 50);

	g_assert_null(w->mirrors);
	g_assert_null(w->xdg_toplevel);
	/* Destroyed, though alive: holders can tell, and the token no
	 * longer hands it out. */
	g_assert_true(gowl_client_is_destroyed(w));
	g_assert_null(gowl_focus_token_get_saved_client(token));
	g_assert_null(gowl_focus_token_dup_saved_client(token));
	g_assert_null(gowl_client_get_wlr_surface(w));
	g_assert_cmpint(gowl_client_get_pid(w), ==, -1);
	g_assert_null(gowl_client_add_mirror(w, 0, 0, 10, 10));
	gowl_client_close(w);   /* nothing left to close: a no-op */
	g_object_unref(w);
	gowl_focus_token_free(token);
	rig_down(&r);
}

/*
 * A geometry no output comes near.  The core's bounds were int
 * arithmetic on position plus size, so 2^31 - 1 wrapped and the
 * renderer aborted on the rectangle; the IPC clamps what it is sent,
 * but the public resize does not go through it.
 */
static void
test_geometry_cannot_overflow(void)
{
	Rig r;
	GowlClient *w;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	xdg_map(&r, "huge");
	w = client_titled(&r, "huge");
	g_assert_nonnull(w);
	gowl_compositor_set_client_floating(r.comp, w, TRUE);

	gowl_compositor_resize_client(r.comp, w, 100, 100, G_MAXINT, G_MAXINT);
	pump(&r, 30);
	g_assert_cmpint(w->geom.width, >=, 1);
	g_assert_cmpint(w->geom.width, <=, 1 << 20);
	g_assert_cmpint(w->geom.height, <=, 1 << 20);
	g_assert_cmpint((gint64)w->geom.x + w->geom.width, <=, G_MAXINT);

	gowl_compositor_resize_client(r.comp, w, G_MAXINT - 10, G_MININT + 10,
	                              G_MAXINT, 50);
	pump(&r, 30);
	g_assert_cmpint(ABS((gint64)w->geom.x), <=, 1 << 20);
	g_assert_cmpint(ABS((gint64)w->geom.y), <=, 1 << 20);
	g_assert_cmpint((gint64)w->geom.x + w->geom.width, <=, G_MAXINT);
	rig_down(&r);
}

/*
 * The box a floating window goes back to when it leaves fullscreen.  It
 * was overwritten with the fullscreen box by any repeated fullscreen
 * request and by any move to another output while fullscreen, so the
 * window came out of fullscreen still covering the whole output.
 */
static void
test_fullscreen_restore_box(void)
{
	Rig r;
	GowlClient *w;
	GowlMonitor *from, *to;

	if (!rig_up(&r, "2")) {
		rig_down(&r);
		return;
	}
	xdg_map(&r, "fsbox");
	w = client_titled(&r, "fsbox");
	g_assert_nonnull(w);
	from = w->mon;
	to = r.comp->monitors->data == from && r.comp->monitors->next != NULL
		? r.comp->monitors->next->data : r.comp->monitors->data;
	g_assert_true(to != from);
	gowl_compositor_set_client_floating(r.comp, w, TRUE);
	gowl_compositor_resize_client(r.comp, w, from->w.x + 40,
	                              from->w.y + 30, 400, 300);
	pump(&r, 30);

	gowl_compositor_set_client_fullscreen(r.comp, w, TRUE);
	gowl_compositor_set_client_fullscreen(r.comp, w, TRUE);
	pump(&r, 30);
	gowl_compositor_move_client(r.comp, w, to, 0);
	pump(&r, 30);
	g_assert_true(w->mon == to);
	g_assert_true(w->isfullscreen);
	gowl_compositor_set_client_fullscreen(r.comp, w, FALSE);
	pump(&r, 30);
	g_assert_cmpint(w->geom.width, ==, 400);
	g_assert_cmpint(w->geom.height, ==, 300);
	/* On the output it was moved to, at the same place on it. */
	g_assert_cmpint(w->geom.x, ==, to->w.x + 40);
	g_assert_cmpint(w->geom.y, ==, to->w.y + 30);
	rig_down(&r);
}

/*
 * A pinned (sticky floating) window is on every tag only while it is an
 * ordinary window.  Minimized, it stayed drawn and was focused again at
 * once; fullscreen, it and its black background followed every tag.
 */
static void
test_pinned_minimize_and_fullscreen(void)
{
	Rig r;
	GowlClient *w;
	GowlMonitor *m;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	xdg_map(&r, "pin");
	w = client_titled(&r, "pin");
	g_assert_nonnull(w);
	m = w->mon;
	gowl_compositor_set_client_floating(r.comp, w, TRUE);
	gowl_client_set_sticky(w, TRUE);
	pump(&r, 30);
	g_assert_true(gowl_client_is_pinned(w));

	g_assert_true(gowl_compositor_minimize_client(r.comp, w));
	pump(&r, 30);
	g_assert_false(w->scene->node.enabled);
	g_assert_true(r.comp->wlr_seat->keyboard_state.focused_surface
	              != gowl_client_get_wlr_surface(w));
	g_assert_true(gowl_compositor_unminimize_client(r.comp, w, NULL, 0));
	pump(&r, 30);
	g_assert_true(w->scene->node.enabled);

	/* Pinned from tag 1, fullscreened while tag 2 is viewed: it stays
	 * on tag 2 and is gone from tag 3. */
	gowl_monitor_set_tags(m, 2);
	pump(&r, 30);
	g_assert_true(w->scene->node.enabled);
	gowl_compositor_set_client_fullscreen(r.comp, w, TRUE);
	pump(&r, 30);
	g_assert_true(w->scene->node.enabled);
	gowl_monitor_set_tags(m, 4);
	gowl_compositor_arrange(r.comp, m);
	pump(&r, 30);
	g_assert_false(w->scene->node.enabled);
	gowl_monitor_set_tags(m, 2);
	gowl_compositor_arrange(r.comp, m);
	pump(&r, 30);
	g_assert_true(w->scene->node.enabled);
	rig_down(&r);
}

/*
 * A layout allowed to overflow the output (scrolling) skips
 * applybounds, and with it the minimum size: a column narrower than
 * its own borders made the xdg configure width negative.
 */
static void
test_overflow_layout_min_size(void)
{
	Rig r;
	GowlClient *w;
	GowlMonitor *m;
	GError *error = NULL;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	g_assert_true(gowl_module_manager_load_module(r.modules,
		GOWL_TEST_MODULE_DIR "/scrolling.so", &error));
	g_assert_no_error(error);
	gowl_module_manager_activate_all(r.modules);
	gowl_module_manager_dispatch_startup(r.modules, r.comp);
	gowl_layout_adopt_providers(r.comp);
	xdg_map(&r, "narrow");
	w = client_titled(&r, "narrow");
	g_assert_nonnull(w);
	m = w->mon;
	g_assert_true(gowl_layout_set(r.comp, m, "scrolling"));
	gowl_compositor_arrange(r.comp, m);
	pump(&r, 30);
	g_assert_true(gowl_layout_allows_overflow(r.comp, m));
	g_assert_cmpuint(w->bw, >, 0);

	gowl_compositor_place_client(r.comp, w, m->w.x, m->w.y, 1, 1);
	g_assert_cmpint(w->geom.width, >=, 1 + 2 * (gint)w->bw);
	g_assert_cmpint(w->geom.height, >=, 1 + 2 * (gint)w->bw);
	g_assert_cmpint(w->xdg_toplevel->scheduled.width, >=, 1);
	g_assert_cmpint(w->xdg_toplevel->scheduled.height, >=, 1);
	pump(&r, 30);
	rig_down(&r);
}

/* ── The tabbed layout's strip ─────────────────────────────────── */

/* Buffers that are direct children of the tiling layer: the tabbed
 * strips, shown or hidden, one per output that has had one (a window is
 * a tree, never a bare buffer in that layer). */
static gint
tile_layer_buffers(Rig *r)
{
	struct wlr_scene_node *n;
	gint count = 0;

	wl_list_for_each(n, &r->comp->layers[GOWL_SCENE_LAYER_TILE]->children,
	                 link)
		if (n->type == WLR_SCENE_NODE_BUFFER)
			count++;
	return count;
}

/*
 * The strip is in the TILE layer and its click handler runs before the
 * compositor's hit test.  A click on a floating window drawn over the
 * strip focused a tile behind it; and unplugging the output left the
 * strip drawn in the scene (it was never the output's to take along).
 */
static void
test_tabbed_strip(void)
{
	Rig r;
	GowlClient *a, *b;
	GowlMonitor *m;
	GowlModule *mod;
	GError *error = NULL;

	if (!rig_up(&r, "2")) {
		rig_down(&r);
		return;
	}
	g_assert_true(gowl_module_manager_load_module(r.modules,
		GOWL_TEST_MODULE_DIR "/tabbed.so", &error));
	g_assert_no_error(error);
	gowl_module_manager_activate_all(r.modules);
	gowl_module_manager_dispatch_startup(r.modules, r.comp);
	gowl_layout_adopt_providers(r.comp);
	mod = gowl_module_manager_find_module(r.modules, "tabbed");
	g_assert_nonnull(mod);

	xdg_map(&r, "tab-a");
	xdg_map(&r, "tab-b");
	a = client_titled(&r, "tab-a");
	b = client_titled(&r, "tab-b");
	g_assert_nonnull(a);
	g_assert_nonnull(b);
	m = a->mon;
	g_assert_true(b->mon == m);
	g_assert_true(gowl_layout_set(r.comp, m, "tabbed"));
	gowl_compositor_arrange(r.comp, m);
	pump(&r, 30);
	/* One strip: the other output (tabbed is the only layout loaded,
	 * so it is that one's too) has no windows, so it draws none. */
	g_assert_cmpint(tile_layer_buffers(&r), ==, 1);

	/* Nothing over the strip: the click is the strip's. */
	wlr_cursor_warp_closest(r.comp->wlr_cursor, NULL,
	                        m->w.x + 20, m->w.y + 10);
	g_assert_true(gowl_mouse_handler_handle_button(
		GOWL_MOUSE_HANDLER(mod), BTN_LEFT, 1, 0));

	/* A floating window over it: the click is the window's. */
	gowl_compositor_set_client_floating(r.comp, b, TRUE);
	gowl_compositor_resize_client(r.comp, b, m->w.x, m->w.y, 300, 150);
	pump(&r, 30);
	g_assert_false(gowl_mouse_handler_handle_button(
		GOWL_MOUSE_HANDLER(mod), BTN_LEFT, 1, 0));

	/* The output goes, and its strip with it: the one strip left is
	 * the remaining output's, which the windows moved to. */
	wlr_output_destroy(m->wlr_output);
	pump(&r, 100);
	g_assert_cmpint(tile_layer_buffers(&r), ==, 1);
	rig_down(&r);
}

/* ── The lock ───────────────────────────────────────────────────── */

/*
 * Stopping a compositor while a lock client holds the session.  The
 * teardown took the lock client down, its destroy read as "the lock
 * program died", and the program was started again into a session that
 * was ending.
 */
static void
test_teardown_while_locked(void)
{
	Rig r;
	Cl *c;
	struct ext_session_lock_v1 *lock;
	g_autofree gchar *marker = NULL;
	g_autofree gchar *cmd = NULL;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	g_assert_nonnull(c->lock_mgr);
	marker = g_build_filename(r.runtime, "respawned", NULL);
	cmd = g_strdup_printf("touch %s", marker);
	gowl_config_set_lock_command(r.config, cmd);

	lock = ext_session_lock_manager_v1_lock(c->lock_mgr);
	pump(&r, 50);
	g_assert_true(r.comp->locked);
	g_assert_nonnull(r.comp->cur_lock);

	/* Down with the client still connected and holding the lock. */
	g_clear_object(&r.comp);
	g_usleep(300 * 1000);
	g_assert_false(g_file_test(marker, G_FILE_TEST_EXISTS));

	(void)lock;
	wl_display_disconnect(c->display);
	c->display = NULL;
	g_unlink(marker);
	rig_down(&r);
}

/* The seat's keyboard focus, as a surface. */
static struct wlr_surface *
kb_focus(Rig *r)
{
	return r->comp->wlr_seat->keyboard_state.focused_surface;
}

/*
 * The built-in lock (the screenlock module's path) clears the keyboard
 * focus.  It set `locked' first and then asked the focus gate, whose
 * first rule refuses every change while locked: the window behind the
 * lock kept wl_keyboard focus, its text input and its X focus.
 */
static void
test_builtin_lock_clears_focus(void)
{
	Rig r;
	GowlClient *w;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	wlr_seat_set_capabilities(r.comp->wlr_seat,
	                          WL_SEAT_CAPABILITY_KEYBOARD
	                          | WL_SEAT_CAPABILITY_POINTER);
	xdg_map(&r, "behind-the-lock");
	w = client_titled(&r, "behind-the-lock");
	g_assert_nonnull(w);
	gowl_compositor_focus_client(r.comp, w, TRUE);
	pump(&r, 20);
	g_assert_true(kb_focus(&r) == gowl_client_get_wlr_surface(w));

	gowl_compositor_set_locked(r.comp, TRUE);
	pump(&r, 20);
	g_assert_true(r.comp->locked);
	g_assert_null(kb_focus(&r));

	gowl_compositor_set_locked(r.comp, FALSE);
	pump(&r, 20);
	g_assert_true(kb_focus(&r) == gowl_client_get_wlr_surface(w));
	rig_down(&r);
}

/* Maps a keyboard-exclusive layer surface (a launcher) on the TOP
 * layer and returns it. */
static struct zwlr_layer_surface_v1 *
map_launcher(Rig *r)
{
	Cl *c = &r->c;
	struct zwlr_layer_surface_v1 *layer;

	c->surface = wl_compositor_create_surface(c->compositor);
	layer = zwlr_layer_shell_v1_get_layer_surface(c->layer_shell,
		c->surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "launcher");
	zwlr_layer_surface_v1_add_listener(layer, &layer_listener, c);
	zwlr_layer_surface_v1_set_size(layer, 300, 200);
	zwlr_layer_surface_v1_set_keyboard_interactivity(layer,
		ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	c->configured = FALSE;
	wl_surface_commit(c->surface);
	pump(r, 50);
	g_assert_true(c->configured);
	zwlr_layer_surface_v1_ack_configure(layer, c->serial);
	wl_surface_attach(c->surface, make_buffer(c, 300, 200), 0, 0);
	wl_surface_commit(c->surface);
	pump(r, 50);
	return layer;
}

/*
 * A launcher open when the session locks has the keyboard again after
 * unlock -- on every unlock path.  Locking drops its grab, and none of
 * the unlock paths gave it back: the launcher stayed on screen and
 * every key, Escape included, went to the window under it.
 */
static void
test_unlock_regrants_launcher(void)
{
	Rig r;
	struct zwlr_layer_surface_v1 *layer;
	struct wl_surface *launcher;
	GowlLayerSurface *grab;
	gint pass;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	g_assert_nonnull(r.c.layer_shell);
	wlr_seat_set_capabilities(r.comp->wlr_seat,
	                          WL_SEAT_CAPABILITY_KEYBOARD
	                          | WL_SEAT_CAPABILITY_POINTER);
	xdg_map(&r, "under-the-launcher");
	layer = map_launcher(&r);
	launcher = r.c.surface;
	grab = r.comp->exclusive_layer;
	g_assert_nonnull(grab);
	g_assert_true(kb_focus(&r) == grab->wlr_layer_surface->surface);

	/* The built-in unlock, then the administrative one. */
	for (pass = 0; pass < 2; pass++) {
		gowl_compositor_set_locked(r.comp, TRUE);
		pump(&r, 20);
		g_assert_null(r.comp->exclusive_layer);
		if (pass == 0)
			gowl_compositor_set_locked(r.comp, FALSE);
		else
			gowl_compositor_unlock_session(r.comp);
		pump(&r, 20);
		g_assert_false(r.comp->locked);
		g_assert_true(r.comp->exclusive_layer == grab);
		g_assert_true(kb_focus(&r) == grab->wlr_layer_surface->surface);
	}

	/* And a lock client's own unlock (ext-session-lock-v1). */
	if (r.c.lock_mgr != NULL) {
		struct ext_session_lock_v1 *lock;

		lock = ext_session_lock_manager_v1_lock(r.c.lock_mgr);
		pump(&r, 50);
		g_assert_true(r.comp->locked);
		g_assert_null(r.comp->exclusive_layer);
		ext_session_lock_v1_unlock_and_destroy(lock);
		pump(&r, 50);
		g_assert_false(r.comp->locked);
		g_assert_true(r.comp->exclusive_layer == grab);
		g_assert_true(kb_focus(&r) == grab->wlr_layer_surface->surface);
	}

	zwlr_layer_surface_v1_destroy(layer);
	wl_surface_destroy(launcher);
	pump(&r, 50);
	rig_down(&r);
}

/*
 * A window's own buffer in a format that is not 4 bytes a pixel.  A
 * wl_shm client may attach RGB565; the window screenshot copied its
 * bytes verbatim and reported the buffer's width, so every consumer --
 * the PNG writer, the IPC result, the recorder -- read width * 4 bytes
 * a row out of a buffer half that size: a heap over-read, into a PNG
 * handed to a model.  The screenshot is now always packed ARGB8888.
 */
static void
test_window_shot_of_rgb565_is_packed(void)
{
	Rig r;
	Cl *c;
	GowlClient *gc;
	struct wl_shm_pool *pool;
	struct wl_buffer *buf;
	g_autoptr(GBytes) shot = NULL;
	gint fd, w = 0, h = 0;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	xdg_map(&r, "rgb565");
	gc = client_titled(&r, "rgb565");
	g_assert_nonnull(gc);

	/* 64x32 at 2 bytes a pixel, all 0xffff (white). */
	fd = memfd_create("gowl-rgb565", MFD_CLOEXEC);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(ftruncate(fd, 64 * 2 * 32), ==, 0);
	{
		guint8 *map = mmap(NULL, 64 * 2 * 32, PROT_WRITE, MAP_SHARED,
		                   fd, 0);

		g_assert_true(map != MAP_FAILED);
		memset(map, 0xff, 64 * 2 * 32);
		munmap(map, 64 * 2 * 32);
	}
	pool = wl_shm_create_pool(c->shm, fd, 64 * 2 * 32);
	buf = wl_shm_pool_create_buffer(pool, 0, 64, 32, 64 * 2,
	                                WL_SHM_FORMAT_RGB565);
	wl_shm_pool_destroy(pool);
	close(fd);
	wl_surface_attach(c->surface, buf, 0, 0);
	wl_surface_commit(c->surface);
	pump(&r, 50);

	shot = gowl_compositor_screenshot_client(r.comp, gc, &w, &h, NULL);
	g_assert_nonnull(shot);
	g_assert_cmpint(w, ==, 64);
	g_assert_cmpint(h, ==, 32);
	g_assert_cmpuint(g_bytes_get_size(shot), ==, (gsize)64 * 4 * 32);
	/* And it is the picture: white, opaque. */
	{
		const guint8 *p = g_bytes_get_data(shot, NULL);

		g_assert_cmpuint(p[0], >, 200);
		g_assert_cmpuint(p[1], >, 200);
		g_assert_cmpuint(p[2], >, 200);
		g_assert_cmpuint(p[3], ==, 0xff);
	}

	xdg_unmap(&r);
	rig_down(&r);
}

/*
 * A window that draws its own shadow says which part of its buffer is
 * the window (xdg window geometry), and the screenshot is the whole
 * buffer.  clawtilla's Point and Chat mapped the pointer from the
 * window's geometry straight into the picture, so under gowl every
 * crop -- and the ring marking the pointer -- was off by the shadow
 * (twenty pixels on a GTK window) and scaled by it too.  The content
 * box says where the frame is; a window with no geometry is all frame.
 */
static void
test_window_shot_content_is_the_xdg_geometry(void)
{
	Rig r;
	Cl *c;
	GowlClient *gc;
	struct wl_shm_pool *pool;
	struct wl_buffer *buf;
	g_autoptr(GBytes) shot = NULL;
	gint fd, w = 0, h = 0;
	gint x = -1, y = -1, cw = -1, ch = -1;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	c = &r.c;
	xdg_map(&r, "shadowed");
	gc = client_titled(&r, "shadowed");
	g_assert_nonnull(gc);

	/* A 64x32 buffer whose window is the 48x24 inside a margin of
	 * 8 (left), 4 (top), 8 (right) and 4 (bottom). */
	fd = memfd_create("gowl-shadowed", MFD_CLOEXEC);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(ftruncate(fd, 64 * 4 * 32), ==, 0);
	pool = wl_shm_create_pool(c->shm, fd, 64 * 4 * 32);
	buf = wl_shm_pool_create_buffer(pool, 0, 64, 32, 64 * 4,
	                                WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);

	/* First no geometry at all: the whole picture is the window. */
	wl_surface_attach(c->surface, buf, 0, 0);
	wl_surface_commit(c->surface);
	pump(&r, 50);
	shot = gowl_compositor_screenshot_client(r.comp, gc, &w, &h, NULL);
	g_assert_nonnull(shot);
	gowl_compositor_screenshot_content(r.comp, gc, w, h, &x, &y, &cw, &ch);
	g_assert_cmpint(w, ==, 64);
	g_assert_cmpint(h, ==, 32);
	g_assert_true(x == 0 && y == 0 && cw == 64 && ch == 32);

	/* Then the window inside its shadow. */
	xdg_surface_set_window_geometry(c->xdg_surface, 8, 4, 48, 24);
	wl_surface_attach(c->surface, buf, 0, 0);
	wl_surface_commit(c->surface);
	pump(&r, 50);
	gowl_compositor_screenshot_content(r.comp, gc, w, h, &x, &y, &cw, &ch);
	g_assert_cmpint(x, ==, 8);
	g_assert_cmpint(y, ==, 4);
	g_assert_cmpint(cw, ==, 48);
	g_assert_cmpint(ch, ==, 24);

	xdg_unmap(&r);
	rig_down(&r);
}

/*
 * Pushes a lock frame the size of @m's layout box, as the screensaver
 * does: a frame only counts as covering an output it is as big as.
 */
static void
push_full_lock_frame(
	Rig         *r,
	GowlMonitor *m
){
	g_autofree guint8 *px = NULL;

	g_assert_cmpint(m->m.width, >, 0);
	g_assert_cmpint(m->m.height, >, 0);
	px = g_malloc0((gsize)m->m.width * 4 * (gsize)m->m.height);
	gowl_compositor_push_lock_frame(r->comp, gowl_monitor_get_name(m),
	                                px, m->m.width, m->m.height,
	                                m->m.width * 4);
}

/*
 * The solid lock backdrop stays until EVERY output has an animated lock
 * frame.  It went as soon as any one did, and the lock client draws
 * transparently over the animation: the other monitors showed the
 * desktop through the lock (at lock-up, after a hotplug, after a mode
 * change cleared one frame).
 */
static void
test_lock_cover_waits_for_every_output(void)
{
	Rig r;
	GowlMonitor *a, *b;

	if (!rig_up(&r, "2")) {
		rig_down(&r);
		return;
	}
	g_assert_cmpuint(g_list_length(r.comp->monitors), ==, 2);
	a = r.comp->monitors->data;
	b = r.comp->monitors->next->data;

	gowl_compositor_set_locked(r.comp, TRUE);
	pump(&r, 20);
	g_assert_true(r.comp->locked_bg->node.enabled);

	/* One output's frame: the other is still uncovered. */
	push_full_lock_frame(&r, a);
	g_assert_true(r.comp->locked_bg->node.enabled);

	/* Both: the animation shows. */
	push_full_lock_frame(&r, b);
	g_assert_false(r.comp->locked_bg->node.enabled);

	/* One cleared (a mode change does that): covered again. */
	gowl_compositor_clear_lock_frame(r.comp, gowl_monitor_get_name(a));
	g_assert_true(r.comp->locked_bg->node.enabled);

	/* A third output plugged in mid-lock has no frame yet. */
	push_full_lock_frame(&r, a);
	g_assert_false(r.comp->locked_bg->node.enabled);
	plug_output(&r);
	g_assert_true(r.comp->locked_bg->node.enabled);

	gowl_compositor_clear_lock_frame(r.comp, NULL);
	gowl_compositor_set_locked(r.comp, FALSE);
	pump(&r, 20);
	g_assert_false(r.comp->locked_bg->node.enabled);
	rig_down(&r);
}

/*
 * The animated lock frames go with the lock.  They sit above every
 * window and only their producer (a timer on Emacs's main thread) took
 * them back, so after an unlock the desktop stayed covered until that
 * timer came round -- for good if the producer was gone.  Nor is one
 * taken that was on its way when the session unlocked.
 */
static void
test_lock_frames_go_with_the_lock(void)
{
	Rig r;
	GowlMonitor *m;
	gint i;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	m = r.comp->monitors->data;

	/* Not locked: nothing to be the background of. */
	push_full_lock_frame(&r, m);
	g_assert_null(r.comp->lock_sink);

	/* The module's unlock, and the administrative one. */
	for (i = 0; i < 2; i++) {
		gowl_compositor_set_locked(r.comp, TRUE);
		pump(&r, 20);
		push_full_lock_frame(&r, m);
		g_assert_nonnull(r.comp->lock_sink);
		if (i == 0)
			gowl_compositor_set_locked(r.comp, FALSE);
		else
			gowl_compositor_unlock_session(r.comp);
		g_assert_false(gowl_compositor_is_locked(r.comp));
		g_assert_null(r.comp->lock_sink);
		g_assert_false(r.comp->locked_bg->node.enabled);
	}
	rig_down(&r);
}

/*
 * A lock frame covers its output only where it was pushed.  The cover
 * used to be "a frame exists under that output's name", so rotating,
 * rescaling or moving an output while locked left the backdrop off and
 * the newly exposed part of the screen showed the desktop until the
 * producer (a timer on Emacs's main thread) pushed a frame of the new
 * size.  The compositor now brings the backdrop back on the resize.
 */
static void
test_lock_cover_follows_output_resize(void)
{
	Rig r;
	GowlMonitor *a, *b;

	if (!rig_up(&r, "2")) {
		rig_down(&r);
		return;
	}
	a = r.comp->monitors->data;
	b = r.comp->monitors->next->data;

	gowl_compositor_set_locked(r.comp, TRUE);
	pump(&r, 20);
	push_full_lock_frame(&r, a);
	push_full_lock_frame(&r, b);
	g_assert_false(r.comp->locked_bg->node.enabled);

	/* A quarter turn: the frame is the old shape, so part of the
	 * output is uncovered and the backdrop must come back now. */
	g_assert_true(gowl_monitor_set_transform(a, 1));
	pump(&r, 20);
	g_assert_cmpint(a->m.width, <, a->m.height);
	g_assert_true(r.comp->locked_bg->node.enabled);

	/* A frame of the new shape covers it again. */
	push_full_lock_frame(&r, a);
	push_full_lock_frame(&r, b);
	g_assert_false(r.comp->locked_bg->node.enabled);

	gowl_compositor_clear_lock_frame(r.comp, NULL);
	gowl_compositor_set_locked(r.comp, FALSE);
	pump(&r, 20);
	rig_down(&r);
}

/*
 * A DPMS-off output does not hold the lock backdrop up.  It stays in
 * the layout (powered_off) but the screensaver renders no lock frame
 * for a disabled output, so counting it kept the solid backdrop over
 * every screen for the whole lock and the animation never showed.
 */
static void
test_lock_cover_skips_powered_off(void)
{
	Rig r;
	GowlMonitor *a, *b;

	if (!rig_up(&r, "2")) {
		rig_down(&r);
		return;
	}
	g_assert_cmpuint(g_list_length(r.comp->monitors), ==, 2);
	a = r.comp->monitors->data;
	b = r.comp->monitors->next->data;

	gowl_compositor_set_monitor_powered(r.comp, b, FALSE);
	pump(&r, 20);
	g_assert_true(b->powered_off);
	g_assert_false(b->wlr_output->enabled);
	g_assert_nonnull(wlr_output_layout_get(r.comp->output_layout,
	                                       b->wlr_output));

	gowl_compositor_set_locked(r.comp, TRUE);
	pump(&r, 20);
	g_assert_true(r.comp->locked_bg->node.enabled);

	/* The one lit output's frame is all there is to wait for. */
	push_full_lock_frame(&r, a);
	g_assert_false(r.comp->locked_bg->node.enabled);

	gowl_compositor_clear_lock_frame(r.comp, NULL);
	gowl_compositor_set_locked(r.comp, FALSE);
	pump(&r, 20);
	rig_down(&r);
}

/*
 * Locking clears an X11 popup's keyboard grab (exclusive_focus) with
 * the layer grab, on both lock paths.  Only the layer grab was cleared,
 * so the focus gate refused the clear (DENY_EXCLUSIVE_CLIENT) and the
 * window holding the grab kept wl_keyboard focus and its text-input
 * under the lock.  An xdg window stands in for the popup: the gate
 * asks only that the holder wants focus.
 */
static void
test_lock_clears_popup_grab(void)
{
	Rig r;
	GowlClient *w;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	wlr_seat_set_capabilities(r.comp->wlr_seat,
	                          WL_SEAT_CAPABILITY_KEYBOARD
	                          | WL_SEAT_CAPABILITY_POINTER);
	xdg_map(&r, "holds-the-grab");
	w = client_titled(&r, "holds-the-grab");
	g_assert_nonnull(w);
	gowl_compositor_focus_client(r.comp, w, TRUE);
	pump(&r, 20);
	g_assert_true(kb_focus(&r) == gowl_client_get_wlr_surface(w));

	/* The built-in lock. */
	r.comp->exclusive_focus = w;
	gowl_compositor_set_locked(r.comp, TRUE);
	pump(&r, 20);
	g_assert_null(r.comp->exclusive_focus);
	g_assert_null(kb_focus(&r));
	gowl_compositor_set_locked(r.comp, FALSE);
	pump(&r, 20);
	g_assert_true(kb_focus(&r) == gowl_client_get_wlr_surface(w));

	/* A lock client (ext-session-lock-v1). */
	if (r.c.lock_mgr != NULL) {
		struct ext_session_lock_v1 *lock;

		r.comp->exclusive_focus = w;
		lock = ext_session_lock_manager_v1_lock(r.c.lock_mgr);
		pump(&r, 50);
		g_assert_true(r.comp->locked);
		g_assert_null(r.comp->exclusive_focus);
		g_assert_null(kb_focus(&r));
		ext_session_lock_v1_unlock_and_destroy(lock);
		pump(&r, 50);
		g_assert_false(r.comp->locked);
	}
	rig_down(&r);
}

/*
 * A focus token outliving its client reads NULL rather than a freed
 * pointer: it held the client raw, and an embedder holding a token
 * across an embedded application's exit focused freed memory.  And an
 * embed renderer lets go of a client that goes the same way.
 */
static void
test_token_and_renderer_hold_weakly(void)
{
	GowlClient *c = gowl_client_new();
	GowlFocusToken *token, *copy;
	GowlEmbedRenderer *renderer;
	GowlClient *got;

	token = gowl_focus_token_new(c, GOWL_FOCUS_REASON_EXPLICIT);
	copy = gowl_focus_token_copy(token);
	renderer = GOWL_EMBED_RENDERER(gowl_cairo_embed_renderer_new());
	gowl_embed_renderer_attach(renderer, c);
	got = gowl_embed_renderer_dup_client(renderer);
	g_assert_true(got == c);
	g_object_unref(got);

	g_object_unref(c);
	g_assert_null(gowl_focus_token_get_saved_client(token));
	g_assert_null(gowl_focus_token_get_saved_client(copy));
	g_assert_null(gowl_embed_renderer_dup_client(renderer));
	gowl_embed_renderer_commit(renderer);   /* nothing to read */

	/* A window destroyed while attached detaches the renderer. */
	c = gowl_client_new();
	gowl_embed_renderer_attach(renderer, c);
	g_signal_emit_by_name(c, "destroy");
	g_assert_null(gowl_embed_renderer_dup_client(renderer));
	g_object_unref(c);

	g_object_unref(renderer);
	gowl_focus_token_free(copy);
	gowl_focus_token_free(token);
}

/* An output whose driver will not flip asynchronously: the real one with
 * its test and commit refusing any state that asks to tear. */
static const struct wlr_output_impl *real_impl;
static gboolean refuse_in_test;

/* The backend knows its outputs by their implementation, so it is put
   back for the call. */
static bool
on_real_output(struct wlr_output *output, const struct wlr_output_state *state,
               bool (*call)(struct wlr_output *,
                            const struct wlr_output_state *))
{
	const struct wlr_output_impl *ours = output->impl;
	bool ok;

	if (call == NULL)
		return true;
	output->impl = real_impl;
	ok = call(output, state);
	output->impl = ours;
	return ok;
}

static bool
no_tear_test(struct wlr_output *output, const struct wlr_output_state *state)
{
	if (refuse_in_test && state->tearing_page_flip)
		return false;
	return on_real_output(output, state, real_impl->test);
}

static bool
no_tear_commit(struct wlr_output *output, const struct wlr_output_state *state)
{
	if (state->tearing_page_flip)
		return false;
	return on_real_output(output, state, real_impl->commit);
}

/*
 * A frame that asked to tear on an output that will not is shown without
 * tearing.  The refusal failed the whole commit and nothing asked again,
 * so a fullscreen game got no frames.  Refused up front by the test, as
 * a driver that knows does, and only at the commit, as one that does not.
 */
static void
test_tearing_refused_still_commits(void)
{
	Rig r;
	GowlMonitor *m;
	struct wlr_output_impl impl;
	gint pass;

	if (!rig_up(&r, "1")) {
		rig_down(&r);
		return;
	}
	m = (GowlMonitor *)r.comp->monitors->data;
	real_impl = m->wlr_output->impl;
	impl = *real_impl;
	impl.test = no_tear_test;
	impl.commit = no_tear_commit;
	m->wlr_output->impl = &impl;

	for (pass = 0; pass < 2; pass++) {
		struct wlr_output_state state;
		guint32 seq = m->wlr_output->commit_seq;

		refuse_in_test = pass == 0;
		wlr_output_state_init(&state);
		g_assert_true(wlr_scene_output_build_state(m->scene_output,
		                                           &state, NULL));
		state.tearing_page_flip = true;
		g_assert_true(gowl_monitor_commit_frame(m, &state));
		g_assert_false(state.tearing_page_flip);
		g_assert_cmpuint(m->wlr_output->commit_seq, >, seq);
		wlr_output_state_finish(&state);
		pump(&r, 30);
	}
	m->wlr_output->impl = real_impl;
	rig_down(&r);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/lifecycle/layer-on-removed-output",
	                test_layer_on_removed_output);
	g_test_add_func("/lifecycle/single-output-replug",
	                test_single_output_replug);
	g_test_add_func("/lifecycle/window-mapped-without-output",
	                test_window_mapped_without_output);
	g_test_add_func("/lifecycle/output-switched-off",
	                test_output_switched_off);
	g_test_add_func("/lifecycle/tearing-refused-still-commits",
	                test_tearing_refused_still_commits);
	g_test_add_func("/lifecycle/layer-popup-is-shown",
	                test_layer_popup_is_shown);
	g_test_add_func("/lifecycle/unplug-skips-dark-output",
	                test_unplug_skips_dark_output);
	g_test_add_func("/lifecycle/position-while-off",
	                test_position_while_off);
	g_test_add_func("/lifecycle/popup-after-parent-unmap",
	                test_popup_after_parent_unmap);
	g_test_add_func("/lifecycle/minimized-on-unplug",
	                test_minimized_on_unplug);
	g_test_add_func("/lifecycle/minimized-remap", test_minimized_remap);
	g_test_add_func("/lifecycle/fullscreen-restore-box",
	                test_fullscreen_restore_box);
	g_test_add_func("/lifecycle/pinned-minimize-and-fullscreen",
	                test_pinned_minimize_and_fullscreen);
	g_test_add_func("/lifecycle/tabbed-strip", test_tabbed_strip);
	g_test_add_func("/lifecycle/overflow-layout-min-size",
	                test_overflow_layout_min_size);
	g_test_add_func("/lifecycle/mirror-outlives-surface",
	                test_mirror_outlives_surface);
	g_test_add_func("/lifecycle/geometry-cannot-overflow",
	                test_geometry_cannot_overflow);
	g_test_add_func("/lifecycle/token-and-renderer-hold-weakly",
	                test_token_and_renderer_hold_weakly);
	g_test_add_func("/lifecycle/builtin-lock-clears-focus",
	                test_builtin_lock_clears_focus);
	g_test_add_func("/lifecycle/unlock-regrants-launcher",
	                test_unlock_regrants_launcher);
	g_test_add_func("/lifecycle/lock-cover-skips-powered-off",
	                test_lock_cover_skips_powered_off);
	g_test_add_func("/lifecycle/lock-clears-popup-grab",
	                test_lock_clears_popup_grab);
	g_test_add_func("/lifecycle/lock-cover-waits-for-every-output",
	                test_lock_cover_waits_for_every_output);
	g_test_add_func("/lifecycle/lock-frames-go-with-the-lock",
	                test_lock_frames_go_with_the_lock);
	g_test_add_func("/lifecycle/lock-cover-follows-output-resize",
	                test_lock_cover_follows_output_resize);
	g_test_add_func("/lifecycle/window-shot-of-rgb565-is-packed",
	                test_window_shot_of_rgb565_is_packed);
	g_test_add_func("/lifecycle/window-shot-content-is-the-xdg-geometry",
	                test_window_shot_content_is_the_xdg_geometry);
	g_test_add_func("/lifecycle/teardown-while-locked",
	                test_teardown_while_locked);

	return g_test_run();
}
