/* test-security-context.c -- a sandboxed client cannot see the desktop's
 * privileged globals
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every Wayland client used to see every global gowl serves, so a
 * Flatpak application could bind gowl's input-capture protocol (inject
 * keys and clicks anywhere, or capture every key typed), a virtual
 * keyboard, the clipboard of every other program, the pixels of every
 * window, the session lock.  gowl now serves wp_security_context_v1 and
 * filters globals: a client that came in through a sandbox's
 * security-context socket does not see the privileged ones and cannot
 * bind them by name; any other client sees everything, as before.
 *
 * Two real clients against a headless compositor, each on a thread of
 * its own: a plain one, and one that does what Flatpak does -- makes a
 * listening socket, hands it to the compositor through the security
 * context manager, commits a context and connects through it.  The two
 * registries are compared.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-server-core.h>

#include "security-context-v1-client-protocol.h"

#include "gowl.h"
#include "core/gowl-core-private.h"

/* ── The registries ──────────────────────────────────────────────── */

typedef struct {
	GMutex      lock;
	GHashTable *names;      /* interface -> GUINT_TO_POINTER(global name) */
	struct wp_security_context_manager_v1 *sc_mgr;
	guint32     sc_mgr_name;
} Registry;

static void
on_global(void *data, struct wl_registry *reg, uint32_t name,
          const char *iface, uint32_t version)
{
	Registry *r = data;

	(void)version;
	g_mutex_lock(&r->lock);
	g_hash_table_insert(r->names, g_strdup(iface), GUINT_TO_POINTER(name));
	g_mutex_unlock(&r->lock);
	if (g_strcmp0(iface, wp_security_context_manager_v1_interface.name) == 0)
		r->sc_mgr = wl_registry_bind(reg, name,
			&wp_security_context_manager_v1_interface, 1);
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

/* gowl's input-capture manager, by name only: enough to ask for it by
 * its global name with the interface the server expects (a mismatch
 * would be a protocol error of its own, and prove nothing). */
static const struct wl_interface input_capture_by_name = {
	"zgowl_input_capture_manager_v1", 1, 0, NULL, 0, NULL
};

/* ── The clients ─────────────────────────────────────────────────── */

typedef struct {
	const gchar *socket;      /* the compositor's display name */
	const gchar *runtime;     /* where to put the sandbox's socket */
	gboolean     sandboxed;

	Registry     plain;       /* what the first connection saw */
	Registry     inside;      /* what the sandboxed connection saw */
	guint32      forbidden;   /* a privileged global's name, to bind */
	gint         bind_error;  /* the display error binding it gave */

	gint         done;
	gint         failed;
} Job;

static void
registry_init(Registry *r)
{
	g_mutex_init(&r->lock);
	r->names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                 NULL);
}

static void
registry_clear(Registry *r)
{
	g_hash_table_unref(r->names);
	g_mutex_clear(&r->lock);
}

static gint
listen_on(const gchar *path)
{
	struct sockaddr_un addr;
	gint fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&addr, 0, sizeof addr);
	addr.sun_family = AF_UNIX;
	g_strlcpy(addr.sun_path, path, sizeof addr.sun_path);
	if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0
	    || listen(fd, 4) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static gint
connect_to(const gchar *path)
{
	struct sockaddr_un addr;
	gint fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&addr, 0, sizeof addr);
	addr.sun_family = AF_UNIX;
	g_strlcpy(addr.sun_path, path, sizeof addr.sun_path);
	if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static gpointer
client_thread(gpointer data)
{
	Job *job = data;
	struct wl_display *display, *inner;
	struct wl_registry *registry, *inner_registry;
	struct wp_security_context_v1 *ctx;
	g_autofree gchar *path = NULL;
	gint listen_fd, close_fds[2], fd;
	gpointer proxy;

	display = wl_display_connect(job->socket);
	if (display == NULL)
		goto fail;
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, &job->plain);
	wl_display_roundtrip(display);

	if (!job->sandboxed)
		goto out;

	/* What Flatpak does: a listening socket, handed over through the
	 * manager with the read end of a pipe whose write end says how
	 * long the sandbox lives. */
	if (job->plain.sc_mgr == NULL)
		goto fail;
	path = g_build_filename(job->runtime, "sandbox.sock", NULL);
	listen_fd = listen_on(path);
	if (listen_fd < 0 || pipe(close_fds) != 0)
		goto fail;
	ctx = wp_security_context_manager_v1_create_listener(
		job->plain.sc_mgr, listen_fd, close_fds[0]);
	wp_security_context_v1_set_sandbox_engine(ctx, "org.gowl.test");
	wp_security_context_v1_set_app_id(ctx, "org.gowl.Test");
	wp_security_context_v1_commit(ctx);
	wl_display_roundtrip(display);
	close(listen_fd);
	close(close_fds[0]);

	fd = connect_to(path);
	if (fd < 0)
		goto fail;
	inner = wl_display_connect_to_fd(fd);
	if (inner == NULL)
		goto fail;
	inner_registry = wl_display_get_registry(inner);
	wl_registry_add_listener(inner_registry, &registry_listener,
	                         &job->inside);
	wl_display_roundtrip(inner);

	/* Not shown is not enough: a hidden global's name, which the
	 * plain client was told, must not be bindable either. */
	proxy = wl_registry_bind(inner_registry, job->forbidden,
	                         &input_capture_by_name, 1);
	(void)proxy;
	wl_display_roundtrip(inner);
	job->bind_error = wl_display_get_error(inner);
	wl_display_disconnect(inner);

	close(close_fds[1]);
	wp_security_context_v1_destroy(ctx);
	wl_display_roundtrip(display);

out:
	wl_display_disconnect(display);
	g_atomic_int_set(&job->done, 1);
	return NULL;

fail:
	g_atomic_int_set(&job->failed, 1);
	g_atomic_int_set(&job->done, 1);
	return NULL;
}

/* ── The rig ─────────────────────────────────────────────────────── */

typedef struct {
	gchar             *runtime;
	GowlConfig        *config;
	GowlModuleManager *modules;
	GowlCompositor    *compositor;
} Rig;

static gboolean
rig_up(Rig *r)
{
	GError *error = NULL;

	memset(r, 0, sizeof(*r));
	r->runtime = g_build_filename(g_get_tmp_dir(), "gowl-sc-XXXXXX", NULL);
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
		g_test_message("no compositor: %s",
		               error != NULL ? error->message : "?");
		g_clear_error(&error);
		g_clear_object(&r->compositor);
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
	(void)g_rmdir(r->runtime);
	g_free(r->runtime);
}

/* Runs @job's client against the compositor until it is done. */
static void
run_client(Rig *r, Job *job)
{
	GThread *thread;
	gint64 deadline;

	job->socket = gowl_compositor_get_socket_name(r->compositor);
	job->runtime = r->runtime;
	thread = g_thread_new("client", client_thread, job);
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (!g_atomic_int_get(&job->done)
	       && g_get_monotonic_time() < deadline) {
		wl_event_loop_dispatch(
			wl_display_get_event_loop(r->compositor->wl_display), 5);
		wl_display_flush_clients(r->compositor->wl_display);
	}
	g_assert_true(g_atomic_int_get(&job->done));
	g_thread_join(thread);
	g_assert_false(g_atomic_int_get(&job->failed));
}

/* The globals the review named, which an ordinary client must still see. */
static const gchar *const privileged_served[] = {
	"zgowl_input_capture_manager_v1",
	"zwp_virtual_keyboard_manager_v1",
	"zwlr_virtual_pointer_manager_v1",
	"zwlr_data_control_manager_v1",
	"zwlr_export_dmabuf_manager_v1",
	"zwlr_screencopy_manager_v1",
	"ext_image_copy_capture_manager_v1",
	"zwlr_output_manager_v1",
	"zwlr_output_power_manager_v1",
	"ext_session_lock_manager_v1",
	"zwp_input_method_manager_v2",
	"zwlr_foreign_toplevel_manager_v1",
	"zwlr_gamma_control_manager_v1",
	"wp_security_context_manager_v1",
	/* A keyboard-interactive overlay takes every key typed. */
	"zwlr_layer_shell_v1",
	NULL
};

/* And the ones a sandboxed application needs to be an application. */
static const gchar *const ordinary[] = {
	"wl_compositor",
	"wl_shm",
	"wl_seat",
	"xdg_wm_base",
	"wl_data_device_manager",
	NULL
};

/*
 * A plain client sees everything it saw before.  Not every name is
 * served in every build (gamma control needs a renderer that does it),
 * so a privileged name the compositor did not create is skipped.
 */
static void
test_plain_client_sees_everything(void)
{
	Rig r;
	Job job;
	guint i;

	if (!rig_up(&r)) {
		g_test_skip("no headless compositor here");
		rig_down(&r);
		return;
	}
	memset(&job, 0, sizeof job);
	registry_init(&job.plain);
	registry_init(&job.inside);
	run_client(&r, &job);

	for (i = 0; ordinary[i] != NULL; i++)
		g_assert_true(g_hash_table_contains(job.plain.names,
		                                    ordinary[i]));
	g_assert_true(g_hash_table_contains(job.plain.names,
	                                    "zwlr_screencopy_manager_v1"));
	g_assert_true(g_hash_table_contains(job.plain.names,
	                                    "wp_security_context_manager_v1"));
	/* xwayland_shell_v1 is the Xwayland server's alone. */
	g_assert_false(g_hash_table_contains(job.plain.names,
	                                     "xwayland_shell_v1"));

	registry_clear(&job.plain);
	registry_clear(&job.inside);
	rig_down(&r);
}

/*
 * The sandboxed connection sees every ordinary global, none of the
 * privileged ones, and is refused binding one by its name.
 */
static void
test_sandboxed_client_sees_no_privileged_global(void)
{
	Rig r;
	Job job;
	GHashTableIter it;
	gpointer key, value;
	guint i;

	if (!rig_up(&r)) {
		g_test_skip("no headless compositor here");
		rig_down(&r);
		return;
	}
	memset(&job, 0, sizeof job);
	registry_init(&job.plain);
	registry_init(&job.inside);
	job.sandboxed = TRUE;

	/* A first, plain look for the name to try binding. */
	{
		Job look;

		memset(&look, 0, sizeof look);
		registry_init(&look.plain);
		registry_init(&look.inside);
		run_client(&r, &look);
		job.forbidden = GPOINTER_TO_UINT(g_hash_table_lookup(
			look.plain.names, "zgowl_input_capture_manager_v1"));
		g_assert_cmpuint(job.forbidden, !=, 0);
		registry_clear(&look.plain);
		registry_clear(&look.inside);
	}

	run_client(&r, &job);

	for (i = 0; ordinary[i] != NULL; i++)
		g_assert_true(g_hash_table_contains(job.inside.names,
		                                    ordinary[i]));
	for (i = 0; privileged_served[i] != NULL; i++) {
		if (!g_hash_table_contains(job.plain.names,
		                           privileged_served[i]))
			continue;
		if (g_hash_table_contains(job.inside.names,
		                          privileged_served[i]))
			g_error("a sandboxed client was shown %s",
			        privileged_served[i]);
	}
	/* Everything it was not shown is on the list, and nothing on the
	 * list was shown. */
	g_hash_table_iter_init(&it, job.plain.names);
	while (g_hash_table_iter_next(&it, &key, &value)) {
		gboolean priv;

		(void)value;
		priv = gowl_security_context_interface_is_privileged(key);
		g_assert_cmpint(priv, ==,
		                !g_hash_table_contains(job.inside.names, key));
	}
	/* And binding a hidden global by name is a protocol error. */
	g_assert_cmpint(job.bind_error, !=, 0);

	registry_clear(&job.plain);
	registry_clear(&job.inside);
	rig_down(&r);
}

/*
 * `security-context: allow:' hands named privileged globals back to one
 * sandboxed application, by its app_id: the test's sandbox says it is
 * org.gowl.Test, and gets the virtual keyboard back -- the one Flatpak
 * Fcitx 5 needs -- and nothing else.  Another app_id gets nothing.
 */
static void
test_allow_list_hands_back_named_globals(void)
{
	static const gchar *const vk[] = {
		"zwp_virtual_keyboard_manager_v1", NULL
	};
	static const gchar *const other[] = {
		"zwlr_screencopy_manager_v1", NULL
	};
	Rig r;
	Job job;

	if (!rig_up(&r)) {
		g_test_skip("no headless compositor here");
		rig_down(&r);
		return;
	}
	gowl_config_set_security_context_allow(r.config, "org.gowl.Test", vk);
	gowl_config_set_security_context_allow(r.config, "org.gowl.Other",
	                                       other);
	memset(&job, 0, sizeof job);
	registry_init(&job.plain);
	registry_init(&job.inside);
	job.sandboxed = TRUE;
	run_client(&r, &job);

	g_assert_true(g_hash_table_contains(job.plain.names,
		"zwp_virtual_keyboard_manager_v1"));
	g_assert_true(g_hash_table_contains(job.inside.names,
		"zwp_virtual_keyboard_manager_v1"));
	g_assert_false(g_hash_table_contains(job.inside.names,
		"zwlr_screencopy_manager_v1"));
	g_assert_false(g_hash_table_contains(job.inside.names,
		"zgowl_input_capture_manager_v1"));

	registry_clear(&job.plain);
	registry_clear(&job.inside);
	rig_down(&r);
}

/* The list itself: the names the policy is documented to hide. */
static void
test_privileged_list(void)
{
	guint i;

	for (i = 0; privileged_served[i] != NULL; i++)
		g_assert_true(gowl_security_context_interface_is_privileged(
			privileged_served[i]));
	for (i = 0; ordinary[i] != NULL; i++)
		g_assert_false(gowl_security_context_interface_is_privileged(
			ordinary[i]));
	g_assert_false(gowl_security_context_interface_is_privileged(NULL));
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/security-context/privileged-list",
	                test_privileged_list);
	g_test_add_func("/security-context/plain-client-sees-everything",
	                test_plain_client_sees_everything);
	g_test_add_func("/security-context/sandboxed-sees-no-privileged",
	                test_sandboxed_client_sees_no_privileged_global);
	g_test_add_func("/security-context/allow-list",
	                test_allow_list_hands_back_named_globals);

	return g_test_run();
}
