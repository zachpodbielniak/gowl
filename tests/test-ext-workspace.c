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
 * ext-workspace-v1 with a raw client (src/protocols/gowl-ext-workspace.c).
 *
 * A real headless compositor with the frame workspace manager cmacs
 * installs, and a real Wayland client -- a bar -- on the SAME thread:
 * roundtrip() turns the compositor's loop and the client's connection
 * alternately until a wl_display.sync comes back, so every step is
 * deterministic and nothing waits on a second thread.
 *
 * What it holds:
 *   - `activate' switches workspaces, and the workspace left is told it
 *     is no longer active.  activate once read the workspace id as a
 *     wl_resource pointer: SIGSEGV on the first click of any bar;
 *   - a client that destroys a workspace handle or the group, then a
 *     switch / a removal: nothing is posted on the freed resources (the
 *     old destroy callbacks were empty, so the tables kept them);
 *   - stopping the compositor with the client still bound: the manager
 *     is unregistered at dispose but the client's resources die in
 *     finalize, whose destroy callback wrote into the freed manager;
 *   - `stop' is answered with `finished' AND the object is destroyed
 *     (the server-side resource is gone), a removed workspace leaves
 *     the group before `removed', and a new workspace that is the
 *     active one is announced active.
 *
 * A use-after-free is silent while the freed memory still holds what
 * it held, so main() re-executes the binary once with glibc's tcache
 * off and MALLOC_PERTURB_ set: freed chunks are overwritten, and the
 * old code's stale pointers crash the case instead of passing it.
 * (One of the fixes here was found that way: a removed workspace's
 * handle kept pointing at its client.)
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-server-core.h>

#include "ext-workspace-v1-client-protocol.h"

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "core/gowl-frame-workspace-manager.h"

/* ── The client ──────────────────────────────────────────────────── */

typedef struct _Bar Bar;

/* One workspace handle as the client sees it. */
typedef struct {
	Bar                            *bar;
	struct ext_workspace_handle_v1 *handle;
	gchar                          *id;
	guint32                         state;
	gboolean                        removed;
	gboolean                        in_group;
} BarWs;

struct _Bar {
	struct wl_display                *display;
	struct wl_registry               *registry;
	struct ext_workspace_manager_v1  *manager;
	struct ext_workspace_group_handle_v1 *group;
	GPtrArray                        *workspaces;   /* BarWs* */
	GString                          *log;          /* events in order */
	gboolean                          finished;
	gint                              dones;
};

static BarWs *
bar_ws_by_id(Bar *b, const gchar *id)
{
	guint i;

	for (i = 0; i < b->workspaces->len; i++) {
		BarWs *w = g_ptr_array_index(b->workspaces, i);

		if (g_strcmp0(w->id, id) == 0)
			return w;
	}
	return NULL;
}

static BarWs *
bar_ws_by_handle(Bar *b, struct ext_workspace_handle_v1 *h)
{
	guint i;

	for (i = 0; i < b->workspaces->len; i++) {
		BarWs *w = g_ptr_array_index(b->workspaces, i);

		if (w->handle == h)
			return w;
	}
	return NULL;
}

static void
ws_id(void *data, struct ext_workspace_handle_v1 *h, const char *id)
{
	BarWs *w = data;
	(void)h;

	g_free(w->id);
	w->id = g_strdup(id);
}

static void
ws_name(void *data, struct ext_workspace_handle_v1 *h, const char *name)
{
	(void)data; (void)h; (void)name;
}

static void
ws_coordinates(void *data, struct ext_workspace_handle_v1 *h,
               struct wl_array *c)
{
	(void)data; (void)h; (void)c;
}

static void
ws_state(void *data, struct ext_workspace_handle_v1 *h, uint32_t state)
{
	BarWs *w = data;
	(void)h;

	w->state = state;
	g_string_append_printf(w->bar->log, "state %s %u;",
	                       w->id != NULL ? w->id : "?", state);
}

static void
ws_capabilities(void *data, struct ext_workspace_handle_v1 *h, uint32_t c)
{
	(void)data; (void)h; (void)c;
}

static void
ws_removed(void *data, struct ext_workspace_handle_v1 *h)
{
	BarWs *w = data;
	(void)h;

	/* The spec: a workspace still in a group must not be removed. */
	g_string_append_printf(w->bar->log, "removed %s%s;", w->id,
	                       w->in_group ? " (still in group)" : "");
	w->removed = TRUE;
}

static const struct ext_workspace_handle_v1_listener ws_listener = {
	.id           = ws_id,
	.name         = ws_name,
	.coordinates  = ws_coordinates,
	.state        = ws_state,
	.capabilities = ws_capabilities,
	.removed      = ws_removed,
};

static void
group_capabilities(void *data, struct ext_workspace_group_handle_v1 *g,
                   uint32_t c)
{
	(void)data; (void)g; (void)c;
}

static void
group_output_enter(void *data, struct ext_workspace_group_handle_v1 *g,
                   struct wl_output *o)
{
	(void)data; (void)g; (void)o;
}

static void
group_output_leave(void *data, struct ext_workspace_group_handle_v1 *g,
                   struct wl_output *o)
{
	(void)data; (void)g; (void)o;
}

static void
group_workspace_enter(void *data, struct ext_workspace_group_handle_v1 *g,
                      struct ext_workspace_handle_v1 *h)
{
	BarWs *w = bar_ws_by_handle(data, h);
	(void)g;

	if (w != NULL)
		w->in_group = TRUE;
}

static void
group_workspace_leave(void *data, struct ext_workspace_group_handle_v1 *g,
                      struct ext_workspace_handle_v1 *h)
{
	Bar   *b = data;
	BarWs *w = bar_ws_by_handle(b, h);
	(void)g;

	if (w != NULL) {
		w->in_group = FALSE;
		g_string_append_printf(b->log, "leave %s;", w->id);
	}
}

static void
group_removed(void *data, struct ext_workspace_group_handle_v1 *g)
{
	(void)data; (void)g;
}

static const struct ext_workspace_group_handle_v1_listener group_listener = {
	.capabilities    = group_capabilities,
	.output_enter    = group_output_enter,
	.output_leave    = group_output_leave,
	.workspace_enter = group_workspace_enter,
	.workspace_leave = group_workspace_leave,
	.removed         = group_removed,
};

static void
mgr_workspace_group(void *data, struct ext_workspace_manager_v1 *m,
                    struct ext_workspace_group_handle_v1 *g)
{
	Bar *b = data;
	(void)m;

	b->group = g;
	ext_workspace_group_handle_v1_add_listener(g, &group_listener, b);
}

static void
mgr_workspace(void *data, struct ext_workspace_manager_v1 *m,
              struct ext_workspace_handle_v1 *h)
{
	Bar   *b = data;
	BarWs *w = g_new0(BarWs, 1);
	(void)m;

	w->bar = b;
	w->handle = h;
	g_ptr_array_add(b->workspaces, w);
	ext_workspace_handle_v1_add_listener(h, &ws_listener, w);
}

static void
mgr_done(void *data, struct ext_workspace_manager_v1 *m)
{
	(void)m;
	((Bar *)data)->dones++;
}

static void
mgr_finished(void *data, struct ext_workspace_manager_v1 *m)
{
	Bar *b = data;

	/* A destructor event: the proxy is ours to free now. */
	b->finished = TRUE;
	g_string_append(b->log, "finished;");
	wl_proxy_destroy((struct wl_proxy *)m);
	b->manager = NULL;
}

static const struct ext_workspace_manager_v1_listener mgr_listener = {
	.workspace_group = mgr_workspace_group,
	.workspace       = mgr_workspace,
	.done            = mgr_done,
	.finished        = mgr_finished,
};

static void
reg_global(void *data, struct wl_registry *r, uint32_t name,
           const char *iface, uint32_t version)
{
	Bar *b = data;
	(void)version;

	if (g_strcmp0(iface, ext_workspace_manager_v1_interface.name) == 0) {
		b->manager = wl_registry_bind(r, name,
			&ext_workspace_manager_v1_interface, 1);
		ext_workspace_manager_v1_add_listener(b->manager,
		                                      &mgr_listener, b);
	}
}

static void
reg_global_remove(void *data, struct wl_registry *r, uint32_t name)
{
	(void)data; (void)r; (void)name;
}

static const struct wl_registry_listener reg_listener = {
	.global        = reg_global,
	.global_remove = reg_global_remove,
};

/* ── The compositor ──────────────────────────────────────────────── */

typedef struct {
	gchar                 *runtime;
	gchar                 *parent;
	GowlConfig            *config;
	GowlCompositor        *compositor;
	GowlWorkspaceProvider *provider;
	Bar                    bar;
} Rig;

static void
sync_done(void *data, struct wl_callback *cb, uint32_t serial)
{
	(void)serial;
	*(gboolean *)data = TRUE;
	wl_callback_destroy(cb);
}

static const struct wl_callback_listener sync_listener = {
	.done = sync_done,
};

/*
 * One step of both sides: the compositor dispatches what the client
 * sent and flushes its answer; the client reads what has arrived
 * (never blocking) and dispatches it.
 */
static void
turn(Rig *r)
{
	struct pollfd pfd;

	wl_display_flush(r->bar.display);
	wl_event_loop_dispatch(r->compositor->event_loop, 1);
	wl_display_flush_clients(r->compositor->wl_display);

	while (wl_display_prepare_read(r->bar.display) != 0)
		wl_display_dispatch_pending(r->bar.display);
	pfd.fd = wl_display_get_fd(r->bar.display);
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, 1) > 0 && (pfd.revents & POLLIN) != 0)
		wl_display_read_events(r->bar.display);
	else
		wl_display_cancel_read(r->bar.display);
	wl_display_dispatch_pending(r->bar.display);
}

/* Everything sent so far, answered: a wl_display.sync round trip. */
static void
roundtrip(Rig *r)
{
	gboolean            done = FALSE;
	struct wl_callback *cb;
	gint64              deadline;

	cb = wl_display_sync(r->bar.display);
	wl_callback_add_listener(cb, &sync_listener, &done);
	deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
	while (!done && g_get_monotonic_time() < deadline)
		turn(r);
	g_assert_true(done);
	g_assert_cmpint(wl_display_get_error(r->bar.display), ==, 0);
}

static gboolean
rig_up(Rig *r)
{
	const gchar *parent;
	GError      *error = NULL;

	memset(r, 0, sizeof(*r));
	r->parent = g_strdup(g_getenv("XDG_RUNTIME_DIR"));
	parent = r->parent;
	if (parent == NULL || !g_file_test(parent, G_FILE_TEST_IS_DIR))
		parent = g_get_tmp_dir();
	r->runtime = g_build_filename(parent, "gowl-extws-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);

	r->config = gowl_config_new();
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_test_skip("no headless compositor here");
		g_clear_error(&error);
		return FALSE;
	}
	/* What cmacs --gowl installs. */
	r->provider = GOWL_WORKSPACE_PROVIDER(
		gowl_frame_workspace_manager_new());
	gowl_compositor_set_workspace_provider(r->compositor, r->provider);

	r->bar.workspaces = g_ptr_array_new();
	r->bar.log = g_string_new(NULL);
	r->bar.display = wl_display_connect(r->compositor->socket_name);
	g_assert_nonnull(r->bar.display);
	r->bar.registry = wl_display_get_registry(r->bar.display);
	wl_registry_add_listener(r->bar.registry, &reg_listener, &r->bar);
	roundtrip(r);
	g_assert_nonnull(r->bar.manager);
	roundtrip(r);
	g_assert_nonnull(r->bar.group);
	return TRUE;
}

static void
bar_free_workspaces(Bar *b)
{
	guint i;

	for (i = 0; i < b->workspaces->len; i++) {
		BarWs *w = g_ptr_array_index(b->workspaces, i);

		g_free(w->id);
		g_free(w);
	}
	g_ptr_array_unref(b->workspaces);
	b->workspaces = NULL;
}

static void
rig_disconnect(Rig *r)
{
	if (r->bar.display != NULL) {
		wl_display_disconnect(r->bar.display);
		r->bar.display = NULL;
	}
}

static void
rig_down(Rig *r)
{
	rig_disconnect(r);
	g_clear_object(&r->compositor);
	g_clear_object(&r->provider);
	g_clear_object(&r->config);
	if (r->bar.workspaces != NULL)
		bar_free_workspaces(&r->bar);
	if (r->bar.log != NULL)
		g_string_free(r->bar.log, TRUE);
	if (r->runtime != NULL)
		g_rmdir(r->runtime);
	g_free(r->runtime);
	if (r->parent != NULL)
		g_setenv("XDG_RUNTIME_DIR", r->parent, TRUE);
	g_free(r->parent);
}

/* The three cmacs DEFUNs (gowl-workspace-create/-switch/-destroy). */
static guint64
ws_create(Rig *r, const gchar *name)
{
	GowlWorkspace *ws;

	ws = gowl_workspace_provider_create(r->provider, name, 1);
	g_assert_nonnull(ws);
	gowl_compositor_emit_workspace_created(r->compositor, ws);
	return gowl_workspace_get_id(ws);
}

static void
ws_switch(Rig *r, guint64 id)
{
	GowlWorkspace *from = gowl_workspace_provider_get_current(r->provider);
	GowlWorkspace *to = gowl_workspace_provider_lookup(r->provider, id);

	g_assert_nonnull(to);
	if (gowl_workspace_provider_switch_to(r->provider, to))
		gowl_compositor_emit_workspace_switched(r->compositor, from, to);
}

static void
ws_destroy(Rig *r, guint64 id)
{
	GowlWorkspace *ws = gowl_workspace_provider_lookup(r->provider, id);

	g_assert_nonnull(ws);
	g_object_ref(ws);
	gowl_compositor_emit_workspace_destroyed(r->compositor, ws);
	gowl_workspace_provider_destroy(r->provider, ws);
	g_object_unref(ws);
}

static BarWs *
bar_ws(Rig *r, guint64 id)
{
	gchar buf[32];

	g_snprintf(buf, sizeof buf, "%" G_GUINT64_FORMAT, id);
	return bar_ws_by_id(&r->bar, buf);
}

/* ── The cases ───────────────────────────────────────────────────── */

/*
 * The first workspace the provider makes is current as it is created,
 * and a bar must hear that -- it used to be announced idle.
 */
static void
test_new_active_workspace_is_announced_active(void)
{
	Rig     r;
	guint64 a, b;

	if (!rig_up(&r))
		return;
	a = ws_create(&r, "one");
	b = ws_create(&r, "two");
	roundtrip(&r);

	g_assert_nonnull(bar_ws(&r, a));
	g_assert_nonnull(bar_ws(&r, b));
	g_assert_cmpuint(bar_ws(&r, a)->state, ==,
	                 EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE);
	g_assert_cmpuint(bar_ws(&r, b)->state, ==, 0);
	g_assert_true(bar_ws(&r, a)->in_group);
	rig_down(&r);
}

/*
 * A bar clicks a workspace.  The old handler dereferenced the
 * workspace id as a wl_resource pointer -- this case was a SIGSEGV --
 * and, past that, never told the workspace being left.
 */
static void
test_activate_switches_and_deactivates(void)
{
	Rig     r;
	guint64 a, b;

	if (!rig_up(&r))
		return;
	a = ws_create(&r, "one");
	b = ws_create(&r, "two");
	roundtrip(&r);

	ext_workspace_handle_v1_activate(bar_ws(&r, b)->handle);
	ext_workspace_manager_v1_commit(r.bar.manager);
	roundtrip(&r);

	g_assert_true(gowl_workspace_provider_get_current(r.provider)
	              == gowl_workspace_provider_lookup(r.provider, b));
	g_assert_cmpuint(bar_ws(&r, b)->state, ==,
	                 EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE);
	/* Exactly one active workspace. */
	g_assert_cmpuint(bar_ws(&r, a)->state, ==, 0);
	rig_down(&r);
}

/*
 * A client destroys a workspace handle and then the group; the
 * compositor then switches to, and removes, that workspace and
 * creates another.  Nothing may be posted on the freed resources (the
 * client would see a protocol error or the compositor touch freed
 * memory), and the client's connection must stay healthy.
 */
static void
test_destroyed_handles_are_forgotten(void)
{
	Rig     r;
	guint64 a, b, c;
	BarWs  *wb;

	if (!rig_up(&r))
		return;
	a = ws_create(&r, "one");
	b = ws_create(&r, "two");
	roundtrip(&r);

	wb = bar_ws(&r, b);
	ext_workspace_handle_v1_destroy(wb->handle);
	wb->handle = NULL;
	roundtrip(&r);

	ws_switch(&r, b);
	roundtrip(&r);
	ws_switch(&r, a);
	ws_destroy(&r, b);
	roundtrip(&r);
	/* The bar never hears of b again: its handle is gone. */
	g_assert_false(wb->removed);

	ext_workspace_group_handle_v1_destroy(r.bar.group);
	r.bar.group = NULL;
	roundtrip(&r);
	c = ws_create(&r, "three");
	ws_switch(&r, c);
	ws_destroy(&r, a);
	roundtrip(&r);

	g_assert_nonnull(bar_ws(&r, c));
	g_assert_cmpuint(bar_ws(&r, c)->state, ==,
	                 EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE);
	g_assert_true(bar_ws(&r, a)->removed);
	rig_down(&r);
}

/*
 * The spec: a workspace leaves its group before it is removed.
 */
static void
test_removed_after_leaving_the_group(void)
{
	Rig     r;
	guint64 b;

	if (!rig_up(&r))
		return;
	ws_create(&r, "one");
	b = ws_create(&r, "two");
	roundtrip(&r);
	g_string_truncate(r.bar.log, 0);

	ws_destroy(&r, b);
	roundtrip(&r);
	g_assert_true(bar_ws(&r, b)->removed);
	g_assert_false(bar_ws(&r, b)->in_group);
	g_assert_nonnull(strstr(r.bar.log->str, "leave"));
	g_assert_null(strstr(r.bar.log->str, "still in group"));
	g_assert_true(strstr(r.bar.log->str, "leave")
	              < strstr(r.bar.log->str, "removed"));
	rig_down(&r);
}

/*
 * `stop' is answered with `finished', a destructor event: the server
 * destroys the manager object then and there.  It used to only set a
 * flag, so the object lived until the client disconnected.
 */
static void
test_stop_destroys_the_manager(void)
{
	Rig               r;
	struct wl_client *server_client;
	guint32           id;
	guint64           b;

	if (!rig_up(&r))
		return;
	ws_create(&r, "one");
	b = ws_create(&r, "two");
	roundtrip(&r);

	id = wl_proxy_get_id((struct wl_proxy *)r.bar.manager);
	server_client = wl_client_from_link(
		wl_display_get_client_list(r.compositor->wl_display)->next);
	g_assert_nonnull(wl_client_get_object(server_client, id));

	ext_workspace_manager_v1_stop(r.bar.manager);
	roundtrip(&r);
	g_assert_true(r.bar.finished);
	g_assert_null(wl_client_get_object(server_client, id));

	/* Its handles outlive it, inert: activating one does nothing and
	 * later workspace changes are not sent on it. */
	ext_workspace_handle_v1_activate(bar_ws(&r, b)->handle);
	roundtrip(&r);
	g_assert_cmpuint(
		gowl_workspace_get_id(
			gowl_workspace_provider_get_current(r.provider)), !=, b);
	ws_destroy(&r, b);
	roundtrip(&r);
	g_assert_false(bar_ws(&r, b)->removed);
	rig_down(&r);
}

/*
 * The compositor goes while a bar is bound (gowl-stop, or standalone
 * gowl exiting): the manager is unregistered at dispose, and the bar's
 * resources are destroyed only in finalize.  Their destroy callback
 * used to unlink itself from the freed manager.  Both orders: the bar's
 * objects intact, and the bar having let go of a handle first.
 */
static void
test_compositor_stops_with_a_bar_bound(void)
{
	Rig     r;
	guint64 b;
	BarWs  *wb;

	if (!rig_up(&r))
		return;
	ws_create(&r, "one");
	b = ws_create(&r, "two");
	roundtrip(&r);
	wb = bar_ws(&r, b);
	ext_workspace_handle_v1_destroy(wb->handle);
	wb->handle = NULL;
	wl_display_flush(r.bar.display);

	/* The client is still connected while the compositor goes. */
	g_clear_object(&r.compositor);
	rig_down(&r);
}

int
main(int argc, char **argv)
{
	/* Once, before anything is allocated: freed memory scribbled over
	 * (see the top of the file).  If the exec fails, run as we are. */
	if (g_getenv("GOWL_TEST_EXTWS_PERTURBED") == NULL) {
		g_setenv("GOWL_TEST_EXTWS_PERTURBED", "1", TRUE);
		g_setenv("GLIBC_TUNABLES", "glibc.malloc.tcache_count=0", TRUE);
		g_setenv("MALLOC_PERTURB_", "170", TRUE);
		execv("/proc/self/exe", argv);
	}

	g_test_init(&argc, &argv, NULL);
	g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_FATAL_MASK);

	g_test_add_func("/ext-workspace/new-active-workspace-announced-active",
	                test_new_active_workspace_is_announced_active);
	g_test_add_func("/ext-workspace/activate-switches-and-deactivates",
	                test_activate_switches_and_deactivates);
	g_test_add_func("/ext-workspace/destroyed-handles-are-forgotten",
	                test_destroyed_handles_are_forgotten);
	g_test_add_func("/ext-workspace/removed-after-leaving-the-group",
	                test_removed_after_leaving_the_group);
	g_test_add_func("/ext-workspace/stop-destroys-the-manager",
	                test_stop_destroys_the_manager);
	g_test_add_func("/ext-workspace/compositor-stops-with-a-bar-bound",
	                test_compositor_stops_with_a_bar_bound);
	return g_test_run();
}
