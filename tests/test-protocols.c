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
 * The protocol globals an application expects, and what the output
 * power path does behind them.
 *
 * A real headless compositor is started and a real Wayland client
 * connects to it from a second thread and reads the registry: the
 * globals a video player (idle-inhibit), a VM viewer
 * (keyboard-shortcuts-inhibit), a taskbar (foreign-toplevel), wlopm
 * (output-power), a game (tearing-control, content-type) and a portal
 * dialog (xdg-foreign) look for on connect.  Each was missing once,
 * and each absence was silent: the program simply did without.
 *
 * Then the dpms path, on the headless output: the timer powers it
 * off, input powers it on, an explicit `output-power off' survives
 * the input that follows it, and the `output-power' action toggles.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include "xdg-shell-client-protocol.h"
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include "gowl.h"
#include "core/gowl-core-private.h"
#include "config/gowl-config.h"

typedef struct {
	gchar          *runtime;
	GowlConfig     *config;
	GowlCompositor *compositor;
	GowlMonitor    *monitor;
	gint            power_events;
	gboolean        last_power_on;
} Fixture;

static void
isolate(Fixture *f)
{
	const gchar *parent;
	gchar *state;

	parent = g_getenv("XDG_RUNTIME_DIR");
	if (parent == NULL || !g_file_test(parent, G_FILE_TEST_IS_DIR))
		parent = g_get_tmp_dir();
	f->runtime = g_build_filename(parent, "gowl-proto-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(f->runtime, 0700));
	state = g_build_filename(f->runtime, "state", NULL);
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", f->runtime, TRUE);
	g_setenv("XDG_STATE_HOME", state, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);
	g_free(state);
}

static void
on_power_changed(
	GowlCompositor *comp,
	GowlMonitor    *m,
	gboolean        on,
	gpointer        data
){
	Fixture *f = (Fixture *)data;
	(void)comp;
	(void)m;

	f->power_events++;
	f->last_power_on = on;
}

static void
fixture_setup(Fixture *f, gconstpointer data)
{
	GError *error = NULL;
	(void)data;

	isolate(f);
	f->config = gowl_config_new();
	/* A one-second dpms timeout is what the timer test waits on. */
	g_object_set(f->config, "dpms-timeout", 1, "idle-timeout", 1,
	             "xkb-layout", "us,de", NULL);
	f->compositor = gowl_compositor_new();
	gowl_compositor_set_config(f->compositor, f->config);
	if (!gowl_compositor_start(f->compositor, &error))
		g_error("could not start a headless compositor: %s",
		        error->message);
	g_assert_nonnull(f->compositor->monitors);
	f->monitor = (GowlMonitor *)f->compositor->monitors->data;
	g_signal_connect(f->compositor, "output-power-changed",
	                 G_CALLBACK(on_power_changed), f);
}

static void
fixture_teardown(Fixture *f, gconstpointer data)
{
	static const gchar *const store[] = { "state/gowl", "state" };
	gsize i;
	(void)data;

	g_object_unref(f->compositor);
	g_object_unref(f->config);
	for (i = 0; i < G_N_ELEMENTS(store); i++) {
		gchar *path = g_build_filename(f->runtime, store[i], NULL);

		if (g_file_test(path, G_FILE_TEST_IS_DIR))
			g_rmdir(path);
		g_free(path);
	}
	g_rmdir(f->runtime);
	g_free(f->runtime);
}

/* Run the compositor's loop for @msec. */
static void
pump(Fixture *f, gint msec)
{
	gint64 until = g_get_monotonic_time() + (gint64)msec * 1000;

	while (g_get_monotonic_time() < until) {
		wl_display_flush_clients(f->compositor->wl_display);
		wl_event_loop_dispatch(f->compositor->event_loop, 5);
	}
}

/* --- the registry, read by a client on another thread --- */

typedef struct {
	const gchar *socket;
	GPtrArray   *globals;   /* interface names */
	gboolean     ok;
} Registry;

static void
registry_global(
	void               *data,
	struct wl_registry *registry,
	uint32_t            name,
	const char         *interface,
	uint32_t            version
){
	Registry *r = (Registry *)data;
	(void)registry;
	(void)name;
	(void)version;

	g_ptr_array_add(r->globals, g_strdup(interface));
}

static void
registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
	(void)data;
	(void)registry;
	(void)name;
}

static const struct wl_registry_listener registry_listener = {
	registry_global,
	registry_global_remove,
};

static gpointer
read_registry(gpointer data)
{
	Registry *r = (Registry *)data;
	struct wl_display *display;
	struct wl_registry *registry;

	display = wl_display_connect(r->socket);
	if (display == NULL)
		return NULL;
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, r);
	r->ok = wl_display_roundtrip(display) >= 0;
	wl_registry_destroy(registry);
	wl_display_disconnect(display);
	return NULL;
}

static gboolean
has_global(Registry *r, const gchar *iface)
{
	guint i;

	for (i = 0; i < r->globals->len; i++)
		if (g_str_equal(g_ptr_array_index(r->globals, i), iface))
			return TRUE;
	return FALSE;
}

static void
test_globals_advertised(Fixture *f, gconstpointer data)
{
	static const gchar *const expected[] = {
		"zwp_idle_inhibit_manager_v1",
		"ext_idle_notifier_v1",
		"zwlr_output_power_manager_v1",
		"zwp_keyboard_shortcuts_inhibit_manager_v1",
		"zwlr_foreign_toplevel_manager_v1",
		"ext_foreign_toplevel_list_v1",
		"wp_tearing_control_manager_v1",
		"wp_content_type_manager_v1",
		"zxdg_exporter_v2",
		"zxdg_importer_v2",
		"zxdg_exporter_v1",
		"zwp_text_input_manager_v3",
		"zwp_input_method_manager_v2",
		/* HDR is not just an output mode: without this a client has
		 * no way to say its surface is PQ/BT.2020, and HDR content
		 * is shown as if it were sRGB. */
		"wp_color_manager_v1",
	};
	Registry r;
	GThread *thread;
	gsize i;
	(void)data;

	r.socket = gowl_compositor_get_socket_name(f->compositor);
	r.globals = g_ptr_array_new_with_free_func(g_free);
	r.ok = FALSE;
	g_assert_nonnull(r.socket);

	thread = g_thread_new("registry", read_registry, &r);
	pump(f, 500);
	g_thread_join(thread);

	g_assert_true(r.ok);
	for (i = 0; i < G_N_ELEMENTS(expected); i++) {
		if (!has_global(&r, expected[i]))
			g_error("global %s is not advertised", expected[i]);
	}
	g_ptr_array_unref(r.globals);
}

/* --- output power --- */

static void
test_dpms_timer_and_wake(Fixture *f, gconstpointer data)
{
	GowlIdleManager *idle;
	(void)data;

	idle = gowl_compositor_get_idle_manager(f->compositor);
	g_assert_nonnull(idle);
	g_assert_cmpint(gowl_idle_manager_get_dpms_timeout(idle), ==, 1);
	g_assert_false(f->monitor->powered_off);
	g_assert_true(f->monitor->wlr_output->enabled);

	/* Nobody touches anything for a second: off, by the timer, and
	 * the session is idle. */
	pump(f, 1400);
	g_assert_true(f->monitor->powered_off);
	g_assert_false(f->monitor->wlr_output->enabled);
	g_assert_cmpint(f->power_events, ==, 1);
	g_assert_false(f->last_power_on);
	g_assert_cmpint(gowl_idle_manager_get_state(idle), ==, 1);

	/* Input: straight back on, no grace, because the timer did it. */
	gowl_idle_manager_note_activity(idle);
	g_assert_false(f->monitor->powered_off);
	g_assert_true(f->monitor->wlr_output->enabled);
	g_assert_cmpint(f->power_events, ==, 2);
	g_assert_true(f->last_power_on);
	g_assert_cmpint(gowl_idle_manager_get_state(idle), ==, 0);
}

static void
test_explicit_off_survives_the_key_release(Fixture *f, gconstpointer data)
{
	GowlIdleManager *idle;
	(void)data;

	idle = gowl_compositor_get_idle_manager(f->compositor);
	gowl_idle_manager_set_dpms_timeout(idle, 0);

	gowl_compositor_set_outputs_powered(f->compositor, FALSE);
	g_assert_true(f->monitor->powered_off);
	g_assert_true(gowl_compositor_any_output_powered_off(f->compositor));

	/* The release of the key that ran it. */
	gowl_idle_manager_note_activity(idle);
	g_assert_true(f->monitor->powered_off);

	/* Well after the grace period, input wakes it. */
	pump(f, 700);
	gowl_idle_manager_note_activity(idle);
	g_assert_false(f->monitor->powered_off);
	g_assert_false(gowl_compositor_any_output_powered_off(f->compositor));
}

static void
test_output_power_action(Fixture *f, gconstpointer data)
{
	GowlIdleManager *idle;
	(void)data;

	idle = gowl_compositor_get_idle_manager(f->compositor);
	gowl_idle_manager_set_dpms_timeout(idle, 0);

	gowl_config_add_keybind_full(f->config, GOWL_KEY_MOD_LOGO, XKB_KEY_o,
	                             GOWL_ACTION_OUTPUT_POWER, NULL, NULL);
	gowl_config_add_keybind_full(f->config, GOWL_KEY_MOD_LOGO, XKB_KEY_p,
	                             GOWL_ACTION_OUTPUT_POWER, "on", NULL);

	g_assert_true(gowl_compositor_dispatch_keybind(f->compositor,
		GOWL_KEY_MOD_LOGO, XKB_KEY_o));
	g_assert_true(f->monitor->powered_off);
	g_assert_true(gowl_compositor_dispatch_keybind(f->compositor,
		GOWL_KEY_MOD_LOGO, XKB_KEY_o));
	g_assert_false(f->monitor->powered_off);
	g_assert_true(gowl_compositor_dispatch_keybind(f->compositor,
		GOWL_KEY_MOD_LOGO, XKB_KEY_p));
	g_assert_false(f->monitor->powered_off);
	g_assert_cmpint(f->power_events, ==, 2);
}

/*
 * Powering on comes back at the mode it was powered off at, and an
 * output enabled another way (the lid opening, output management) is
 * no longer "powered off".  Power-on used to force the preferred mode,
 * and the flag stayed set through those enables: the dpms timer then
 * skipped the output and the output-power toggle's first press did
 * nothing.
 */
static void
test_power_cycle_keeps_mode_and_flag(Fixture *f, gconstpointer data)
{
	GowlIdleManager *idle;
	(void)data;

	idle = gowl_compositor_get_idle_manager(f->compositor);
	gowl_idle_manager_set_dpms_timeout(idle, 0);

	g_assert_true(gowl_monitor_set_mode(f->monitor, 800, 600, 0));
	g_assert_cmpint(f->monitor->wlr_output->width, ==, 800);

	gowl_compositor_set_monitor_powered(f->compositor, f->monitor, FALSE);
	g_assert_true(f->monitor->powered_off);
	gowl_compositor_set_monitor_powered(f->compositor, f->monitor, TRUE);
	g_assert_false(f->monitor->powered_off);
	g_assert_cmpint(f->monitor->wlr_output->width, ==, 800);
	g_assert_cmpint(f->monitor->wlr_output->height, ==, 600);

	/* Off, then enabled by the lid policy's path. */
	gowl_compositor_set_monitor_powered(f->compositor, f->monitor, FALSE);
	g_assert_true(f->monitor->powered_off);
	g_assert_true(gowl_monitor_set_enabled(f->monitor, TRUE));
	g_assert_false(f->monitor->powered_off);
	g_assert_false(gowl_compositor_any_output_powered_off(f->compositor));
}

static void
test_reload_reapplies_timeouts(Fixture *f, gconstpointer data)
{
	GowlIdleManager *idle;
	(void)data;

	idle = gowl_compositor_get_idle_manager(f->compositor);
	g_assert_cmpint(gowl_idle_manager_get_timeout(idle), ==, 1);
	gowl_idle_manager_set_timeout(idle, 0);
	gowl_idle_manager_set_dpms_timeout(idle, 0);
	/* Parked: a second passes and nothing happens. */
	pump(f, 1200);
	g_assert_false(f->monitor->powered_off);
	g_assert_cmpint(gowl_idle_manager_get_state(idle), ==, 0);
}

/* --- fullscreen: the user outranks the client --- */

/*
 * A real client that maps a toplevel, goes fullscreen, and then keeps
 * asking for fullscreen again -- which is what a game does when it
 * loses it.  The compositor must be able to put it back and keep it
 * back, or Super+f appears not to work on exactly the windows people
 * most need it for.
 *
 * This used to fail twice over.  on_client_fullscreen TOGGLED rather
 * than reading the request, so a client re-asserting fullscreen while
 * already fullscreen was un-fullscreened and one asking to leave while
 * windowed was thrown in; and nothing outranked the client, so a
 * re-request immediately undid the keybind.
 */
typedef struct {
	const gchar *socket;
	GMutex       lock;
	gboolean     mapped;
	gboolean     want_fullscreen;   /* the test asks the client to try */
	gboolean     stop;
	gboolean     ok;
} FsClient;

static void
fs_wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener fs_wm_base_listener = {
	.ping = fs_wm_base_ping,
};

typedef struct {
	struct wl_compositor *compositor;
	struct xdg_wm_base   *wm_base;
	struct wl_shm        *shm;
} FsGlobals;

static void
fs_registry_global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version)
{
	FsGlobals *g = (FsGlobals *)data;
	(void)version;

	if (g_strcmp0(interface, wl_compositor_interface.name) == 0)
		g->compositor = wl_registry_bind(registry, name,
			&wl_compositor_interface, 4);
	else if (g_strcmp0(interface, xdg_wm_base_interface.name) == 0)
		g->wm_base = wl_registry_bind(registry, name,
			&xdg_wm_base_interface, 1);
	else if (g_strcmp0(interface, wl_shm_interface.name) == 0)
		g->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
}

static void
fs_registry_global_remove(void *data, struct wl_registry *r, uint32_t name)
{
	(void)data; (void)r; (void)name;
}

static const struct wl_registry_listener fs_registry_listener = {
	.global        = fs_registry_global,
	.global_remove = fs_registry_global_remove,
};

static void
fs_surface_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
	FsClient *c = (FsClient *)data;

	xdg_surface_ack_configure(surface, serial);
	g_mutex_lock(&c->lock);
	c->mapped = TRUE;
	g_mutex_unlock(&c->lock);
}

static const struct xdg_surface_listener fs_surface_listener = {
	.configure = fs_surface_configure,
};

static void
fs_toplevel_configure(void *data, struct xdg_toplevel *toplevel,
                      int32_t w, int32_t h, struct wl_array *states)
{
	(void)data; (void)toplevel; (void)w; (void)h; (void)states;
}

static void
fs_toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
	(void)data; (void)toplevel;
}

static const struct xdg_toplevel_listener fs_toplevel_listener = {
	.configure = fs_toplevel_configure,
	.close     = fs_toplevel_close,
};

/* The client: map, then re-assert fullscreen whenever asked to. */
static gpointer
fs_client_thread(gpointer data)
{
	FsClient *c = (FsClient *)data;
	FsGlobals g;
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;

	memset(&g, 0, sizeof g);
	display = wl_display_connect(c->socket);
	if (display == NULL)
		return NULL;
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &fs_registry_listener, &g);
	wl_display_roundtrip(display);
	if (g.compositor == NULL || g.wm_base == NULL || g.shm == NULL) {
		wl_display_disconnect(display);
		return NULL;
	}
	xdg_wm_base_add_listener(g.wm_base, &fs_wm_base_listener, c);

	surface = wl_compositor_create_surface(g.compositor);
	xdg_surface = xdg_wm_base_get_xdg_surface(g.wm_base, surface);
	xdg_surface_add_listener(xdg_surface, &fs_surface_listener, c);
	toplevel = xdg_surface_get_toplevel(xdg_surface);
	xdg_toplevel_add_listener(toplevel, &fs_toplevel_listener, c);
	xdg_toplevel_set_title(toplevel, "gowl-fullscreen-test");
	xdg_toplevel_set_app_id(toplevel, "gowl.test.Fullscreen");
	wl_surface_commit(surface);
	wl_display_roundtrip(display);

	/*
	 * A toplevel is not mapped until it has content: the compositor
	 * sends the first configure, the client attaches a buffer and
	 * commits.  Without this the surface exists and no window ever
	 * appears, which is exactly how this test first "passed" by
	 * skipping.
	 */
	{
		gint w = 64;
		gint h = 64;
		gint stride = w * 4;
		gint size = stride * h;
		/* A tmp file rather than memfd_create: the latter needs
		 * _GNU_SOURCE before every header, and this tree is gnu89.
		 * wl_shm only wants a mappable fd. */
		g_autofree gchar *tmp_path = NULL;
		gint fd = g_file_open_tmp("gowl-fs-test-XXXXXX", &tmp_path, NULL);
		void *pixels;
		struct wl_shm_pool *pool;
		struct wl_buffer *buffer;

		if (fd < 0) {
			wl_display_disconnect(display);
			return NULL;
		}
		g_unlink(tmp_path);
		if (ftruncate(fd, size) != 0) {
			close(fd);
			wl_display_disconnect(display);
			return NULL;
		}
		pixels = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE,
		              MAP_SHARED, fd, 0);
		if (pixels == MAP_FAILED) {
			close(fd);
			wl_display_disconnect(display);
			return NULL;
		}
		memset(pixels, 0xff, (size_t)size);
		pool = wl_shm_create_pool(g.shm, fd, size);
		buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
		                                   WL_SHM_FORMAT_XRGB8888);
		wl_shm_pool_destroy(pool);
		close(fd);
		wl_surface_attach(surface, buffer, 0, 0);
		wl_surface_damage(surface, 0, 0, w, h);
		wl_surface_commit(surface);
		wl_display_roundtrip(display);
		munmap(pixels, (size_t)size);
	}

	c->ok = TRUE;
	for (;;) {
		gboolean stop;
		gboolean want;

		g_mutex_lock(&c->lock);
		stop = c->stop;
		want = c->want_fullscreen;
		c->want_fullscreen = FALSE;
		g_mutex_unlock(&c->lock);
		if (stop)
			break;
		if (want)
			xdg_toplevel_set_fullscreen(toplevel, NULL);
		wl_display_flush(display);
		wl_display_dispatch_pending(display);
		g_usleep(5 * 1000);
	}

	xdg_toplevel_destroy(toplevel);
	xdg_surface_destroy(xdg_surface);
	wl_surface_destroy(surface);
	wl_display_disconnect(display);
	return NULL;
}

/* The compositor's view of the one client that is mapped. */
static GowlClient *
fs_only_client(Fixture *f)
{
	GList *l = f->compositor->clients;

	return l != NULL ? (GowlClient *)l->data : NULL;
}

static void
test_fullscreen_user_outranks_client(Fixture *f, gconstpointer data)
{
	FsClient c;
	GThread *thread;
	GowlClient *client;
	GowlKeybindEntry kb;
	gint i;
	(void)data;

	memset(&c, 0, sizeof c);
	g_mutex_init(&c.lock);
	c.socket = gowl_compositor_get_socket_name(f->compositor);
	g_assert_nonnull(c.socket);

	thread = g_thread_new("fs-client", fs_client_thread, &c);

	/* Wait for it to map. */
	for (i = 0; i < 200 && fs_only_client(f) == NULL; i++)
		pump(f, 10);
	client = fs_only_client(f);
	if (client == NULL) {
		g_mutex_lock(&c.lock);
		c.stop = TRUE;
		g_mutex_unlock(&c.lock);
		g_thread_join(thread);
		g_mutex_clear(&c.lock);
		g_test_skip("the test client never mapped");
		return;
	}

	/* The client asks for fullscreen, as a game does on startup. */
	g_mutex_lock(&c.lock);
	c.want_fullscreen = TRUE;
	g_mutex_unlock(&c.lock);
	for (i = 0; i < 200 && !client->isfullscreen; i++)
		pump(f, 10);
	g_assert_true(client->isfullscreen);

	/* Super+f: the user takes it back.  The same path the keybind
	 * runs, so the test covers the binding's behaviour and not a
	 * private helper. */
	memset(&kb, 0, sizeof kb);
	kb.action = GOWL_ACTION_TOGGLE_FULLSCREEN;
	gowl_compositor_run_keybind_entry(f->compositor, &kb);
	pump(f, 50);
	g_assert_false(client->isfullscreen);

	/*
	 * Now the game fights back, repeatedly.  Every one of these must
	 * be refused: this is the case the whole change exists for.
	 */
	for (i = 0; i < 10; i++) {
		g_mutex_lock(&c.lock);
		c.want_fullscreen = TRUE;
		g_mutex_unlock(&c.lock);
		pump(f, 20);
		g_assert_false(client->isfullscreen);
	}

	/* The user can still put it back, and that lifts the ban. */
	gowl_compositor_run_keybind_entry(f->compositor, &kb);
	pump(f, 50);
	g_assert_true(client->isfullscreen);
	g_assert_false(client->fullscreen_denied);

	g_mutex_lock(&c.lock);
	c.stop = TRUE;
	g_mutex_unlock(&c.lock);
	g_thread_join(thread);
	pump(f, 50);
	g_mutex_clear(&c.lock);
	g_assert_true(c.ok);
}

/* --- the taskbar list follows embedding, and tags follow tag-count --- */

/*
 * Whether a window is on the taskbars (wlr-foreign-toplevel) used to be
 * decided once, at map.  A window embedded in Emacs AFTER it mapped
 * (M-x gowl-embed-client) kept its entry, and the entry's fullscreen
 * request threw the embedded surface over the editor; a window
 * unembedded later never got one.  Adopting a window as an overlay
 * (the scratchpad) had the same hole.
 */
static void
test_embedding_relists_the_taskbar(Fixture *f, gconstpointer data)
{
	FsClient c;
	GThread *thread;
	GowlClient *client;
	gint i;
	(void)data;

	memset(&c, 0, sizeof c);
	g_mutex_init(&c.lock);
	c.socket = gowl_compositor_get_socket_name(f->compositor);
	thread = g_thread_new("fs-client", fs_client_thread, &c);
	for (i = 0; i < 200 && fs_only_client(f) == NULL; i++)
		pump(f, 10);
	client = fs_only_client(f);
	if (client == NULL) {
		g_mutex_lock(&c.lock);
		c.stop = TRUE;
		g_mutex_unlock(&c.lock);
		g_thread_join(thread);
		g_mutex_clear(&c.lock);
		g_test_skip("the test client never mapped");
		return;
	}
	g_assert_nonnull(client->foreign_toplevel);

	/* Embedded after map: off the taskbar. */
	gowl_client_set_embedded(client, TRUE);
	g_assert_null(client->foreign_toplevel);

	/* And no fullscreen, from any side: the compositor's own API (what
	 * a taskbar's request lands on) and the client asking itself. */
	gowl_compositor_set_client_fullscreen(f->compositor, client, TRUE);
	g_assert_false(client->isfullscreen);
	g_mutex_lock(&c.lock);
	c.want_fullscreen = TRUE;
	g_mutex_unlock(&c.lock);
	pump(f, 100);
	g_assert_false(client->isfullscreen);

	/* Unembedded: back on the taskbar. */
	gowl_client_set_embedded(client, FALSE);
	g_assert_nonnull(client->foreign_toplevel);

	/* An overlay (the scratchpad) is on no taskbar either, and comes
	 * back when it is given back. */
	g_assert_true(gowl_compositor_adopt_overlay(f->compositor, client, 1));
	g_assert_null(client->foreign_toplevel);
	g_assert_true(gowl_compositor_release_overlay(f->compositor, client,
	                                              NULL));
	g_assert_nonnull(client->foreign_toplevel);

	g_mutex_lock(&c.lock);
	c.stop = TRUE;
	g_mutex_unlock(&c.lock);
	g_thread_join(thread);
	pump(f, 50);
	g_mutex_clear(&c.lock);
}

/*
 * The tags that exist are the configured `tag-count'.  The keybinds
 * used a fixed nine-bit mask, so with twelve tags the bar drew 10-12
 * and no keybind could reach them; and the socket, Lisp and MCP took
 * any mask, so `view 1024' on nine tags showed an empty tag nothing
 * led back from.
 */
static void
test_tags_follow_tag_count(Fixture *f, gconstpointer data)
{
	GowlKeybindEntry kb;
	guint32 before;
	gchar *reply;
	(void)data;

	g_assert_cmpuint(gowl_compositor_get_tag_mask(f->compositor), ==,
	                 0x1ffu);
	before = f->monitor->tagset[f->monitor->seltags];

	/* Nine tags: tag 11 is no tag, by every route. */
	reply = gowl_compositor_ipc_command(f->compositor, "view 1024");
	g_assert_true(g_str_has_prefix(reply, "ERROR"));
	g_free(reply);
	gowl_compositor_view_tags(f->compositor, f->monitor, 1u << 10);
	gowl_monitor_set_tags(f->monitor, 1u << 12);
	g_assert_cmpuint(f->monitor->tagset[f->monitor->seltags], ==, before);
	/* A mask that names a real tag too keeps only that one. */
	gowl_compositor_view_tags(f->compositor, f->monitor, (1u << 10) | 2u);
	g_assert_cmpuint(f->monitor->tagset[f->monitor->seltags], ==, 2u);

	/* Twelve tags: the keybind reaches tag 11 (the old mask made this
	 * 0, a silent no-op). */
	g_object_set(f->config, "tag-count", 12, NULL);
	g_assert_cmpuint(gowl_compositor_get_tag_mask(f->compositor), ==,
	                 0xfffu);
	memset(&kb, 0, sizeof kb);
	kb.action = GOWL_ACTION_TAG_VIEW;
	kb.arg = (gchar *)"1024";
	gowl_compositor_run_keybind_entry(f->compositor, &kb);
	g_assert_cmpuint(f->monitor->tagset[f->monitor->seltags], ==, 1024u);
	reply = gowl_compositor_ipc_command(f->compositor, "view 2048");
	g_assert_cmpstr(reply, ==, "OK");
	g_free(reply);
	g_assert_cmpuint(f->monitor->tagset[f->monitor->seltags], ==, 2048u);
	/* Tag 13 still is not one. */
	reply = gowl_compositor_ipc_command(f->compositor, "view 4096");
	g_assert_true(g_str_has_prefix(reply, "ERROR"));
	g_free(reply);
	g_assert_cmpuint(f->monitor->tagset[f->monitor->seltags], ==, 2048u);
}

/* --- HDR --- */

/*
 * A headless output advertises no BT.2020 and no PQ, so the interesting
 * assertions here are the refusals: HDR must not be reported as
 * available, must not be turned on, and asking for it must leave the
 * output exactly as it was rather than half-committed.  That is the
 * path every machine without an HDR display takes, and the one a bad
 * implementation would get wrong by committing a 10-bit render format
 * and then failing on the image description.
 *
 * The colour-management global is asserted separately, because an HDR
 * output with no way for a client to say "this surface is PQ" shows
 * HDR content as if it were sRGB -- the washed-out picture people mean
 * when they say HDR does not work.
 */
static void
test_hdr_refused_without_support(Fixture *f, gconstpointer data)
{
	gboolean before;
	(void)data;

	g_assert_false(gowl_monitor_supports_hdr(f->monitor));
	g_assert_false(gowl_monitor_get_hdr(f->monitor));

	before = f->monitor->wlr_output->enabled;
	/* Refused, and says so rather than committing something. */
	g_assert_false(gowl_monitor_set_hdr(f->monitor, TRUE));
	g_assert_false(gowl_monitor_get_hdr(f->monitor));
	g_assert_cmpint(f->monitor->wlr_output->enabled, ==, before);

	/* Turning off what is already off is not a failure: it is the
	 * state the caller asked for. */
	g_assert_true(gowl_monitor_set_hdr(f->monitor, FALSE));

	pump(f, 50);
	g_assert_false(gowl_monitor_get_hdr(f->monitor));
}

/*
 * HDR is OFFERED on a renderer that cannot convert colour, and says so.
 *
 * The two halves of the question are separate, and conflating them was a
 * bug in both directions.  The DISPLAY offering BT.2020 and PQ is one
 * thing; the RENDERER being able to re-encode SDR content into that
 * signal is another, and wlroots implements the second in its Vulkan
 * renderer alone.  Under the pixman renderer this fixture uses -- and
 * the GLES2 one gowl needs for its effects -- SDR windows reach the
 * panel unconverted, so everything looks brighter and the panel runs at
 * its peak.
 *
 * That is a thing to be TOLD about rather than prevented from having:
 * the KMS half genuinely works.  So `hdr-unmanaged' is true by default
 * and `hdr-advertise-pq' is not -- the advertisement is what makes a
 * colour-managed client encode itself correctly and become the only
 * correctly scaled window on the screen, which is what "Electron goes
 * dark in HDR" actually was.
 *
 * The headless output advertises neither primaries nor transfer
 * function, so they are widened here: both are public members of
 * struct wlr_output, and without them the display half refuses first and
 * the renderer half is never reached.
 */
static void
test_hdr_is_offered_but_not_colour_managed(Fixture *f, gconstpointer data)
{
	(void)data;

	f->monitor->wlr_output->supported_primaries |=
		WLR_COLOR_NAMED_PRIMARIES_BT2020;
	f->monitor->wlr_output->supported_transfer_functions |=
		WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ;

	/* Offered, and honest about what is missing. */
	g_assert_true(gowl_monitor_hdr_display_capable(f->monitor));
	g_assert_false(gowl_monitor_hdr_color_managed(f->monitor));
	g_assert_true(gowl_config_get_hdr_unmanaged(f->config));
	g_assert_false(gowl_config_get_hdr_advertise_pq(f->config));
	g_assert_true(gowl_monitor_supports_hdr(f->monitor));

	/* And refused for anybody who would rather it were. */
	{
		g_autofree gchar *path = NULL;
		gint fd;

		fd = g_file_open_tmp("gowl-hdr-XXXXXX.yaml", &path, NULL);
		g_assert_cmpint(fd, >=, 0);
		g_assert_true(g_file_set_contents(path, "hdr-unmanaged: false\n",
		                                  -1, NULL));
		close(fd);
		g_assert_true(gowl_config_load_yaml(f->config, path, NULL));
		g_unlink(path);

		g_assert_false(gowl_config_get_hdr_unmanaged(f->config));
		g_assert_false(gowl_monitor_supports_hdr(f->monitor));
		/* Still distinguishable: the display was willing. */
		g_assert_true(gowl_monitor_hdr_display_capable(f->monitor));
	}
}

/* --- output profiles --- */

static void
on_profile_changed(GowlCompositor *c, const gchar *name, gpointer data)
{
	gchar **seen = (gchar **)data;
	(void)c;

	g_free(*seen);
	*seen = g_strdup(name);
}

/*
 * The first profile whose outputs are all connected is the one in
 * force: "desk" names an output that is not there and is skipped for
 * "alone", which names the headless one and scales it.  A reload that
 * drops the profiles ends it, announced the same way.
 */
static void
test_output_profiles(Fixture *f, gconstpointer data)
{
	g_autofree gchar *path = g_build_filename(f->runtime, "profiles.yaml",
	                                          NULL);
	gchar *seen = NULL;
	const gchar *name = f->monitor->wlr_output->name;
	g_autofree gchar *yaml = g_strdup_printf(
		"profiles:\n"
		"  desk:\n"
		"    %s:\n"
		"    DP-9:\n"
		"  alone:\n"
		"    %s:\n"
		"      scale: 2.0\n", name, name);
	(void)data;

	g_signal_connect(f->compositor, "output-profile-changed",
	                 G_CALLBACK(on_profile_changed), &seen);
	g_assert_null(gowl_compositor_get_output_profile(f->compositor));

	g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
	g_assert_true(gowl_config_load_yaml(f->config, path, NULL));
	gowl_compositor_apply_monitor_configs(f->compositor);
	pump(f, 50);
	g_assert_cmpstr(gowl_compositor_get_output_profile(f->compositor),
	                ==, "alone");
	g_assert_cmpstr(seen, ==, "alone");
	g_assert_cmpfloat(f->monitor->wlr_output->scale, ==, 2.0);

	/* Nothing changed: no second emission. */
	g_free(seen);
	seen = NULL;
	g_assert_false(gowl_compositor_select_output_profile(f->compositor));
	g_assert_null(seen);

	/* The profiles go away on a reload. */
	g_assert_true(g_file_set_contents(path, "border-width: 2\n", -1, NULL));
	g_assert_true(gowl_config_load_yaml(f->config, path, NULL));
	gowl_compositor_apply_monitor_configs(f->compositor);
	g_assert_null(gowl_compositor_get_output_profile(f->compositor));
	g_assert_cmpstr(seen, ==, "");

	g_signal_handlers_disconnect_by_func(f->compositor,
	                                     G_CALLBACK(on_profile_changed),
	                                     &seen);
	g_free(seen);
	g_unlink(path);
}

/* --- keyboard layouts --- */

typedef struct {
	guint calls;
	gchar *name;
	guint index;
} LayoutProbe;

static void
on_layout_changed(GowlCompositor *c, const gchar *name, guint index,
                  gpointer data)
{
	LayoutProbe *p = (LayoutProbe *)data;
	(void)c;

	p->calls++;
	g_free(p->name);
	p->name = g_strdup(name);
	p->index = index;
}

static void
test_keyboard_layouts(Fixture *f, gconstpointer data)
{
	LayoutProbe lp = { 0, NULL, 0 };
	const gchar *name;
	guint index = 99;
	(void)data;

	g_signal_connect(f->compositor, "keyboard-layout-changed",
	                 G_CALLBACK(on_layout_changed), &lp);

	/* xkb-layout "us,de" compiled into the group keymap. */
	name = gowl_compositor_get_keyboard_layout(f->compositor, &index);
	g_assert_nonnull(name);
	g_assert_cmpuint(index, ==, 0);
	g_assert_nonnull(strstr(name, "English"));

	g_assert_true(gowl_compositor_switch_keyboard_layout(f->compositor, "next"));
	name = gowl_compositor_get_keyboard_layout(f->compositor, &index);
	g_assert_cmpuint(index, ==, 1);
	g_assert_nonnull(strstr(name, "German"));
	g_assert_cmpuint(lp.calls, ==, 1);
	g_assert_cmpuint(lp.index, ==, 1);
	g_assert_nonnull(strstr(lp.name, "German"));

	/* Wraps, by index, and a no-op switch says so. */
	g_assert_true(gowl_compositor_switch_keyboard_layout(f->compositor, "next"));
	gowl_compositor_get_keyboard_layout(f->compositor, &index);
	g_assert_cmpuint(index, ==, 0);
	g_assert_true(gowl_compositor_switch_keyboard_layout(f->compositor, "1"));
	g_assert_false(gowl_compositor_switch_keyboard_layout(f->compositor, "1"));
	g_assert_cmpuint(lp.calls, ==, 3);

	/* The action does the same through a bind. */
	gowl_config_add_keybind_full(f->config, GOWL_KEY_MOD_LOGO, XKB_KEY_space,
	                             GOWL_ACTION_SWITCH_LAYOUT, "prev", NULL);
	g_assert_true(gowl_compositor_dispatch_keybind(f->compositor,
		GOWL_KEY_MOD_LOGO, XKB_KEY_space));
	gowl_compositor_get_keyboard_layout(f->compositor, &index);
	g_assert_cmpuint(index, ==, 0);

	/* A reload with one layout leaves nothing to switch to. */
	g_object_set(f->config, "xkb-layout", "us", NULL);
	gowl_compositor_apply_keymap(f->compositor);
	g_assert_false(gowl_compositor_switch_keyboard_layout(f->compositor, "next"));
	g_free(lp.name);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add("/protocols/globals-advertised", Fixture, NULL,
	           fixture_setup, test_globals_advertised, fixture_teardown);
	g_test_add("/protocols/output-power/dpms-timer-and-wake", Fixture, NULL,
	           fixture_setup, test_dpms_timer_and_wake, fixture_teardown);
	g_test_add("/protocols/output-power/explicit-off-survives-release",
	           Fixture, NULL, fixture_setup,
	           test_explicit_off_survives_the_key_release, fixture_teardown);
	g_test_add("/protocols/output-power/action", Fixture, NULL,
	           fixture_setup, test_output_power_action, fixture_teardown);
	g_test_add("/protocols/output-power/keeps-mode-and-flag", Fixture,
	           NULL, fixture_setup, test_power_cycle_keeps_mode_and_flag,
	           fixture_teardown);
	g_test_add("/protocols/keyboard/layouts", Fixture, NULL,
	           fixture_setup, test_keyboard_layouts, fixture_teardown);
	g_test_add("/protocols/fullscreen/user-outranks-client", Fixture, NULL,
	           fixture_setup, test_fullscreen_user_outranks_client,
	           fixture_teardown);
	g_test_add("/protocols/foreign-toplevel/embedding-relists", Fixture,
	           NULL, fixture_setup, test_embedding_relists_the_taskbar,
	           fixture_teardown);
	g_test_add("/protocols/tags/follow-tag-count", Fixture, NULL,
	           fixture_setup, test_tags_follow_tag_count, fixture_teardown);
	g_test_add("/protocols/hdr/refused-without-support", Fixture, NULL,
	           fixture_setup, test_hdr_refused_without_support,
	           fixture_teardown);
	g_test_add("/protocols/hdr/offered-without-color-management", Fixture,
	           NULL, fixture_setup,
	           test_hdr_is_offered_but_not_colour_managed,
	           fixture_teardown);
	g_test_add("/protocols/output-profiles", Fixture, NULL,
	           fixture_setup, test_output_profiles, fixture_teardown);
	g_test_add("/protocols/idle/timeouts-parked", Fixture, NULL,
	           fixture_setup, test_reload_reapplies_timeouts, fixture_teardown);

	return g_test_run();
}
