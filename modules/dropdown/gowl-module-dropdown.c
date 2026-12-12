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

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-dropdown"

#include <glib-object.h>
#include <gmodule.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "module/gowl-module.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-keybind-handler.h"
#include "interfaces/gowl-dropdown-provider.h"
#include "config/gowl-config.h"
#include "config/gowl-keybind.h"
#include "core/gowl-compositor.h"
#include "core/gowl-client.h"
#include "core/gowl-monitor.h"
#include "core/gowl-overlay-layout.h"
#include "gowl-enums.h"

/**
 * GowlModuleDropdown:
 *
 * Guake-style dropdown window module.  Reads a list of named
 * dropdown entries from the gowl config `dropdowns:` section.
 * Each entry is lazy-spawned on first keybind press, captured
 * via the compositor's prefloat-hint mechanism, and thereafter
 * toggled between a visible overlay position and a hidden stash
 * through the compositor overlay API and optional scene effects.
 *
 * Dropdowns always anchor to the currently focused output at
 * toggle-on, so they follow the user's focus across monitors.
 *
 * Keybinds come from the entry's own `keybind` field (per-entry);
 * the module implements GowlKeybindHandler to consume matching
 * key events and call @dropdown_entry_toggle().
 */

#define GOWL_TYPE_MODULE_DROPDOWN (gowl_module_dropdown_get_type())
G_DECLARE_FINAL_TYPE(GowlModuleDropdown, gowl_module_dropdown,
                     GOWL, MODULE_DROPDOWN, GowlModule)

/**
 * DropdownState:
 * @name: entry name (copied)
 * @spawn_cmd: command to spawn (copied)
 * @modifiers: parsed keybind modifier bitmask
 * @keysym: parsed keybind XKB keysym
 * @width_pct: fractional width (if absolute is 0)
 * @height_pct: fractional height (if absolute is 0)
 * @width_abs: absolute width in pixels (takes precedence)
 * @height_abs: absolute height in pixels (takes precedence)
 * @anchor: 0=top, 1=bottom, 2=left, 3=right
 * @visible: %TRUE if currently shown
 * @pid: process ID of the spawned child (0 = not spawned)
 * @client: captured #GowlClient after first map
 * @destroy_handler_id: connected destroy signal handler id on @client
 * @module: back-reference to the module
 *
 * One runtime dropdown instance built from a config entry.
 */
typedef struct {
	gchar    *name;
	gchar    *spawn_cmd;
	guint     modifiers;
	guint     keysym;
	gdouble   width_pct;
	gdouble   height_pct;
	gint      width_abs;
	gint      height_abs;
	gint      anchor;

	gboolean  visible;
	GPid      pid;
	gint      pidfd;
	guint     poll_ms;
	struct wl_event_source *child_watch;
	GowlClient *client;
	gulong    destroy_handler_id;

	gpointer  module; /* GowlModuleDropdown * */
} DropdownState;

struct _GowlModuleDropdown {
	GowlModule      parent_instance;
	GowlCompositor *compositor;
	gulong focus_handler;
	struct wl_listener display_destroy;
	GPtrArray      *entries; /* DropdownState* owned */
};

static void dd_startup_init(GowlStartupHandlerInterface *iface);
static void dd_keybind_init(GowlKeybindHandlerInterface *iface);
static void dd_provider_init(GowlDropdownProviderInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleDropdown, gowl_module_dropdown,
	GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER,
		dd_startup_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_KEYBIND_HANDLER,
		dd_keybind_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_DROPDOWN_PROVIDER,
		dd_provider_init))

/* Forward declarations */
static void dd_entry_toggle(GowlModuleDropdown *self, DropdownState *s);
static void dd_on_client_mapped(GowlCompositor *compositor,
                                 GowlClient     *c,
                                 gpointer        user_data);
static void dd_on_client_destroy(GowlClient *c, gpointer user_data);
static void dd_state_free(gpointer data);
static void dd_present(GowlModuleDropdown *self, DropdownState *s, gboolean visible);
static void dd_child_watch_stop(DropdownState *s);
static void dd_reap_detached(DropdownState *s);

/**
 * dd_compute_geometry:
 * @s: the state
 * @mon: the focused monitor
 * @out: (out): computed target rectangle
 *
 * Computes the target (x, y, width, height) rectangle for the
 * dropdown on its current monitor, honoring the entry's anchor
 * edge and width/height spec.
 */
static void
dd_compute_geometry(
	DropdownState *s,
	GowlMonitor   *mon,
	gint          *out_x,
	gint          *out_y,
	gint          *out_w,
	gint          *out_h
){
	gint mx, my, mw, mh;

	/* The panel math lives in gowl_overlay_panel_box(), shared with the
	 * scratchpad: one function is what keeps the two the same size. */
	gowl_monitor_get_window_area(mon, &mx, &my, &mw, &mh);
	gowl_overlay_panel_box(mx, my, mw, mh,
	                       s->width_pct, s->height_pct,
	                       s->width_abs, s->height_abs, s->anchor,
	                       out_x, out_y, out_w, out_h);
}

/**
 * dd_state_free:
 * @data: a #DropdownState pointer
 *
 * Free function for DropdownState entries in the GPtrArray.
 * Disconnects the destroy handler if the client is still alive,
 * then frees all strings.
 */
static void
dd_state_free(gpointer data)
{
	DropdownState *s;

	s = (DropdownState *)data;
	if (s == NULL)
		return;

	if (s->client != NULL && s->destroy_handler_id != 0) {
		g_signal_handler_disconnect(s->client, s->destroy_handler_id);
		s->destroy_handler_id = 0;
	}
	if (s->module != NULL && ((GowlModuleDropdown *)s->module)->compositor != NULL)
		gowl_compositor_cancel_prefloat_hint(((GowlModuleDropdown *)s->module)->compositor, s->pid);
	dd_child_watch_stop(s);
	dd_reap_detached(s);
	g_free(s->name);
	g_free(s->spawn_cmd);
	g_free(s);
}

/**
 * dd_find_by_name:
 * @self: the module
 * @name: entry name to locate
 *
 * Returns: the matching state, or %NULL if no entry has that name
 */
static DropdownState *
dd_find_by_name(GowlModuleDropdown *self, const gchar *name)
{
	guint i;

	if (name == NULL || self->entries == NULL)
		return NULL;
	for (i = 0; i < self->entries->len; i++) {
		DropdownState *s;
		s = (DropdownState *)g_ptr_array_index(self->entries, i);
		if (g_strcmp0(s->name, name) == 0)
			return s;
	}
	return NULL;
}

/**
 * dd_find_by_key:
 * @self: the module
 * @modifiers: modifier bitmask
 * @keysym: XKB keysym
 *
 * Returns: the matching state, or %NULL if no entry has that key
 */
static DropdownState *
dd_find_by_key(
	GowlModuleDropdown *self,
	guint               modifiers,
	guint               keysym
){
	guint i;

	if (self->entries == NULL)
		return NULL;
	for (i = 0; i < self->entries->len; i++) {
		DropdownState *s;
		s = (DropdownState *)g_ptr_array_index(self->entries, i);
		if (s->keysym != 0 &&
		    s->modifiers == modifiers &&
		    s->keysym == keysym)
			return s;
		if (s->keysym == XKB_KEY_grave
		    && (keysym == XKB_KEY_asciitilde || keysym == XKB_KEY_grave)
		    && modifiers == (s->modifiers | GOWL_KEY_MOD_SHIFT))
			return s;
	}
	return NULL;
}

/**
 * dd_on_client_mapped:
 * @compositor: the compositor
 * @c: the mapped client
 * @user_data: the DropdownState * we registered with the hint
 *
 * Callback fired by the compositor after it matches a prefloat
 * hint's pid.  Stores the client pointer, connects a destroy
 * listener, and marks the entry visible.
 */
static void
dd_on_client_mapped(
	GowlCompositor *compositor,
	GowlClient     *c,
	gpointer        user_data
){
	DropdownState *s;

	(void)compositor;
	s = (DropdownState *)user_data;
	s->client = c;

	s->destroy_handler_id = g_signal_connect(
		c, "destroy",
		G_CALLBACK(dd_on_client_destroy), s);

	/* Spawned before the module was switched off and mapping only now:
	 * it is the user's window, not a dropdown nobody will toggle.  Shown
	 * and released at once, it ends up an ordinary window -- the hint
	 * alone would leave it floating on the overlay layer, above
	 * everything. */
	if (!gowl_module_get_is_active(GOWL_MODULE(s->module))) {
		dd_present((GowlModuleDropdown *)s->module, s, TRUE);
		s->visible = FALSE;
		if (((GowlModuleDropdown *)s->module)->compositor != NULL)
			gowl_compositor_release_overlay(
				((GowlModuleDropdown *)s->module)->compositor, c, NULL);
		return;
	}
	dd_present((GowlModuleDropdown *)s->module, s, s->visible);
	g_debug("dropdown: captured client for '%s'", s->name);
}

/**
 * dd_on_client_destroy:
 * @c: the client that was destroyed
 * @user_data: the DropdownState *
 *
 * Clears the entry's client/pid when the underlying process
 * exits so the next toggle re-spawns a fresh instance.
 */
static void
dd_on_client_destroy(
	GowlClient *c,
	gpointer    user_data
){
	DropdownState *s;

	(void)c;
	s = (DropdownState *)user_data;
	s->client = NULL;
	s->visible = FALSE;
	s->destroy_handler_id = 0;
	g_debug("dropdown: '%s' client destroyed, ready to re-spawn", s->name);
}

static void
dd_present(GowlModuleDropdown *self, DropdownState *s, gboolean visible)
{
	GowlMonitor *mon;
	gint x = 0, y = 0, w = 0, h = 0;

	s->visible = visible;
	if (s->client == NULL || self->compositor == NULL)
		return;
	mon = gowl_compositor_get_selected_monitor(self->compositor);
	if (visible) {
		if (mon == NULL) {
			s->visible = FALSE;
			return;
		}
		dd_compute_geometry(s, mon, &x, &y, &w, &h);
	}
	gowl_compositor_present_overlay(self->compositor, s->client, mon,
		x, y, w, h, s->anchor, visible);
}

/* How long the fallback poll waits at first and at most.  It is only
 * used where pidfd_open() is not available (a kernel before 5.3, or not
 * Linux); it backs off because a dropdown terminal lives for the whole
 * session, and a fixed 50 ms poll woke the compositor thread twenty
 * times a second for all of it. */
#define DD_POLL_MIN_MS (50)
#define DD_POLL_MAX_MS (2000)

/*
 * dd_pidfd_open:
 * @pid: a child of ours, not yet reaped
 *
 * A pidfd turns readable when the process exits, so the compositor loop
 * can sleep until then instead of polling.  The kernel sets O_CLOEXEC on
 * it, so Emacs's subprocesses do not inherit it.
 *
 * Returns: the descriptor, or -1 when the call is not available
 */
static gint
dd_pidfd_open(GPid pid)
{
#ifdef SYS_pidfd_open
	return (gint)syscall(SYS_pidfd_open, (pid_t)pid, 0);
#else
	(void)pid;
	errno = ENOSYS;
	return -1;
#endif
}

/*
 * dd_child_watch_stop:
 * @s: the entry
 *
 * Removes the exit watch and closes its pidfd.  The pid itself is left
 * alone: the caller either has reaped it or hands it to
 * dd_reap_detached().
 */
static void
dd_child_watch_stop(DropdownState *s)
{
	if (s->child_watch != NULL) {
		wl_event_source_remove(s->child_watch);
		s->child_watch = NULL;
	}
	if (s->pidfd >= 0) {
		close(s->pidfd);
		s->pidfd = -1;
	}
}

/*
 * dd_reaper_thread:
 * @data: the pid, as a pointer
 *
 * Blocks in waitpid() until the child exits and collects it.  See
 * dd_reap_detached() for why a thread.
 */
static gpointer
dd_reaper_thread(gpointer data)
{
	pid_t pid = (pid_t)GPOINTER_TO_INT(data);

	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
		;
	g_spawn_close_pid((GPid)pid);
	return NULL;
}

/*
 * dd_reap_detached:
 * @s: the entry, its watch already stopped
 *
 * The entry is going (module unloaded) or the compositor loop is (display
 * destroyed) while its terminal may still run.  The child was spawned
 * G_SPAWN_DO_NOT_REAP_CHILD, so nobody else will wait on it -- Emacs's
 * SIGCHLD handler only waits on its own processes -- and it would stay a
 * zombie for the life of the process.  Collected now if it is already
 * gone; otherwise a detached thread waits for it, because no loop of ours
 * outlives this point to watch it from.
 */
static void
dd_reap_detached(DropdownState *s)
{
	pid_t    done;
	GThread *thread;

	if (s->pid == 0)
		return;
	done = waitpid((pid_t)s->pid, NULL, WNOHANG);
	if (done != 0) {
		/* Reaped, or ECHILD: something else already did. */
		g_spawn_close_pid(s->pid);
		s->pid = 0;
		return;
	}
	thread = g_thread_try_new("gowl-dropdown-reap", dd_reaper_thread,
	                          GINT_TO_POINTER((gint)s->pid), NULL);
	if (thread != NULL)
		g_thread_unref(thread);
	s->pid = 0;
}

/*
 * dd_child_check:
 * @s: the entry
 *
 * Collects the child if it has exited and forgets the pid.
 *
 * Returns: %TRUE if the child is gone (the watch has been stopped)
 */
static gboolean
dd_child_check(DropdownState *s)
{
	GowlModuleDropdown *self = s->module;
	gint status;
	pid_t result;

	result = waitpid(s->pid, &status, WNOHANG);
	/* ECHILD also covers an embedding application's SIGCHLD handler
	 * reaping it. */
	if (result == 0 || (result < 0 && errno != ECHILD))
		return FALSE;
	dd_child_watch_stop(s);
	if (self->compositor != NULL)
		gowl_compositor_cancel_prefloat_hint(self->compositor, s->pid);
	g_spawn_close_pid(s->pid);
	s->pid = 0;
	if (s->client == NULL)
		s->visible = FALSE;
	return TRUE;
}

static int dd_child_poll(void *data);

/* Use the compositor loop: standalone Gowl does not run a GLib loop, and
 * under cmacs GLib's default context is Emacs's thread. */
static int
dd_child_fd_ready(int fd, uint32_t mask, void *data)
{
	DropdownState *s = data;
	GowlModuleDropdown *self;
	struct wl_event_loop *loop;

	(void)fd;
	(void)mask;
	if (dd_child_check(s))
		return 0;

	/* Readable means exited, so this is a pidfd that woke for some
	 * other reason (an error).  The descriptor is level-triggered:
	 * staying on it would spin, so it goes -- and the child is watched
	 * by the backing-off poll instead.  Handing it to
	 * dd_reap_detached() here forgot the pid while the terminal may
	 * still have been starting: the next toggle saw no pid and no
	 * client and spawned a SECOND terminal, and the first one then
	 * mapped under its stale prefloat hint. */
	dd_child_watch_stop(s);
	self = s->module;
	loop = (self != NULL && self->compositor != NULL)
		? gowl_compositor_get_event_loop(self->compositor) : NULL;
	if (loop != NULL) {
		s->poll_ms = DD_POLL_MIN_MS;
		s->child_watch = wl_event_loop_add_timer(loop, dd_child_poll, s);
		if (s->child_watch != NULL) {
			wl_event_source_timer_update(s->child_watch,
			                             (int)s->poll_ms);
			return 0;
		}
	}

	/* No way left to watch it: let it go cleanly.  The hint goes with
	 * the pid, so a late map is an ordinary window rather than one
	 * placed for an entry that no longer knows about it, and an entry
	 * with no client is not visible. */
	if (self != NULL && self->compositor != NULL)
		gowl_compositor_cancel_prefloat_hint(self->compositor, s->pid);
	dd_reap_detached(s);
	if (s->client == NULL)
		s->visible = FALSE;
	return 0;
}

static int
dd_child_poll(void *data)
{
	DropdownState *s = data;

	if (dd_child_check(s))
		return 0;
	s->poll_ms = MIN(s->poll_ms * 2, DD_POLL_MAX_MS);
	wl_event_source_timer_update(s->child_watch, (int)s->poll_ms);
	return 0;
}

/*
 * dd_child_watch_start:
 * @self: the module
 * @s: the entry whose child was just spawned
 *
 * Watches for the child's exit on the compositor loop: a pidfd when the
 * kernel has them, so nothing wakes until it exits, else a poll that
 * backs off.
 */
static void
dd_child_watch_start(GowlModuleDropdown *self, DropdownState *s)
{
	struct wl_event_loop *loop;

	loop = gowl_compositor_get_event_loop(self->compositor);
	s->pidfd = dd_pidfd_open(s->pid);
	if (s->pidfd >= 0) {
		s->child_watch = wl_event_loop_add_fd(loop, s->pidfd,
			WL_EVENT_READABLE, dd_child_fd_ready, s);
		if (s->child_watch != NULL)
			return;
		close(s->pidfd);
		s->pidfd = -1;
	}
	s->poll_ms = DD_POLL_MIN_MS;
	s->child_watch = wl_event_loop_add_timer(loop, dd_child_poll, s);
	if (s->child_watch != NULL)
		wl_event_source_timer_update(s->child_watch, (int)s->poll_ms);
}

static void
dd_focus_changed(GowlCompositor *compositor, GObject *focused, gpointer data)
{
	GowlModuleDropdown *self = data;
	guint i;
	for (i = 0; i < self->entries->len; i++) {
		DropdownState *s = g_ptr_array_index(self->entries, i);
		if (s->visible && s->client != NULL && G_OBJECT(s->client) != focused)
			dd_present(self, s, FALSE);
	}
}

/**
 * dd_entry_toggle:
 * @self: the module
 * @s: the entry state to toggle
 *
 * First press: spawns the entry's command, registers a prefloat
 * hint so the new client is captured and placed at the computed
 * geometry on the currently focused output.
 *
 * Subsequent presses: toggles fixed overlay visibility, re-computing the geometry for the
 * currently focused output each time it becomes visible so that
 * the dropdown follows focus across monitors.
 */
static void
dd_entry_toggle(GowlModuleDropdown *self, DropdownState *s)
{
	GowlMonitor *mon;
	gint x, y, w, h;

	if (self->compositor == NULL)
		return;

	mon = gowl_compositor_get_selected_monitor(self->compositor);

	if (mon == NULL) {
		g_warning("dropdown: no monitor to place '%s'", s->name);
		return;
	}

	dd_compute_geometry(s, mon, &x, &y, &w, &h);

	if (s->client == NULL) {
		/* First press: spawn and register hint. */
		gchar **argv;
		GError *err;
		GPid    pid;
		gboolean ok;

		if (s->pid != 0) {
			/* Remember a second press while the terminal is starting. */
			s->visible = !s->visible;
			return;
		}

		argv = NULL;
		err = NULL;
		if (!g_shell_parse_argv(s->spawn_cmd, NULL, &argv, &err)) {
			g_warning("dropdown: parse '%s': %s",
			          s->spawn_cmd, err ? err->message : "?");
			g_clear_error(&err);
			return;
		}

		pid = 0;
		ok = g_spawn_async(NULL, argv, NULL,
		                    G_SPAWN_SEARCH_PATH |
		                    G_SPAWN_DO_NOT_REAP_CHILD,
		                    NULL, NULL, &pid, &err);
		g_strfreev(argv);
		if (!ok) {
			g_warning("dropdown: spawn '%s' failed: %s",
			          s->spawn_cmd,
			          err ? err->message : "?");
			g_clear_error(&err);
			return;
		}
		s->pid = pid;
		s->visible = TRUE;
		dd_child_watch_start(self, s);

		gowl_compositor_prefloat_pid_with_hint(
			self->compositor,
			(pid_t)pid,
			x, y, w, h,
			GOWL_SCENE_LAYER_OVERLAY,
			dd_on_client_mapped,
			s);

		g_debug("dropdown: spawned '%s' pid=%d at %d,%d %dx%d",
		        s->name, (gint)pid, x, y, w, h);
		return;
	}

	dd_present(self, s, !s->visible);
}

/* --- GowlModule virtual methods --- */

static gboolean
dd_activate(GowlModule *mod)
{
	GowlModuleDropdown *self = GOWL_MODULE_DROPDOWN(mod);

	/* Switched back on after dd_deactivate(): hiding on focus loss is
	 * connected again here, because startup is dispatched only once. */
	if (self->compositor != NULL && self->focus_handler == 0)
		self->focus_handler = g_signal_connect(self->compositor,
			"focus-changed", G_CALLBACK(dd_focus_changed), self);
	return TRUE;
}

/*
 * dd_deactivate:
 * @mod: the module
 *
 * Switched off, the module gives every window back, as the scratchpad
 * does (sp_release_all()).  It used to HIDE them instead: a hidden
 * overlay is on no tag, unfocusable and drawn nowhere, and with the
 * module off nothing would ever show it again -- the terminal was still
 * running, out of reach until it was killed.  Released, it is an
 * ordinary window on the tags the output is showing.
 *
 * The entry keeps its window (and the destroy handler that forgets it),
 * so switching the module back on and pressing the key takes the same
 * terminal back as a dropdown rather than starting a second one.  A
 * terminal still starting is given back as it maps: see
 * dd_on_client_mapped().
 */
static void
dd_deactivate(GowlModule *mod)
{
	GowlModuleDropdown *self = GOWL_MODULE_DROPDOWN(mod);
	guint i;

	if (self->compositor != NULL && self->focus_handler != 0)
		g_signal_handler_disconnect(self->compositor, self->focus_handler);
	self->focus_handler = 0;
	if (self->entries == NULL)
		return;
	for (i = 0; i < self->entries->len; i++) {
		DropdownState *s = g_ptr_array_index(self->entries, i);

		s->visible = FALSE;
		if (s->client != NULL && self->compositor != NULL)
			gowl_compositor_release_overlay(self->compositor, s->client,
			                                NULL);
	}
}

static const gchar *
dd_get_name(GowlModule *mod)
{
	(void)mod;
	return "dropdown";
}

static const gchar *
dd_get_description(GowlModule *mod)
{
	(void)mod;
	return "Guake-style dropdown windows toggled by keybind";
}

static const gchar *
dd_get_version(GowlModule *mod)
{
	(void)mod;
	return "0.1.0";
}

/* --- GowlStartupHandler --- */

/**
 * dd_populate_entries_from_config:
 * @self: the module
 *
 * Walks the gowl config's dropdowns array and materialises a
 * #DropdownState for each entry.  Parses the keybind string via
 * gowl_keybind_parse() and logs a warning on parse failures.
 */
static void
dd_populate_entries_from_config(GowlModuleDropdown *self)
{
	GowlConfig *cfg;
	GPtrArray  *arr;
	guint       i;

	cfg = gowl_compositor_get_config(self->compositor);
	if (cfg == NULL)
		return;
	arr = gowl_config_get_dropdowns(cfg);
	if (arr == NULL || arr->len == 0) {
		g_debug("dropdown: no dropdowns in config");
		return;
	}

	for (i = 0; i < arr->len; i++) {
		GowlDropdownEntry *e;
		DropdownState     *s;

		e = (GowlDropdownEntry *)g_ptr_array_index(arr, i);
		if (e->name == NULL || e->spawn_cmd == NULL || dd_find_by_name(self, e->name) != NULL)
			continue;

		s = g_new0(DropdownState, 1);
		s->name       = g_strdup(e->name);
		s->spawn_cmd  = g_strdup(e->spawn_cmd);
		s->width_pct  = e->width_pct;
		s->height_pct = e->height_pct;
		s->width_abs  = e->width_abs;
		s->height_abs = e->height_abs;
		s->anchor     = e->anchor;
		s->module     = self;
		s->pidfd      = -1;

		if (e->keybind != NULL) {
			if (!gowl_keybind_parse(e->keybind,
			                         &s->modifiers,
			                         &s->keysym)) {
				g_warning("dropdown: could not parse keybind '%s' for '%s'",
				          e->keybind, e->name);
				s->modifiers = 0;
				s->keysym = 0;
			}
		}

		g_ptr_array_add(self->entries, s);
		g_debug("dropdown: registered entry '%s'", e->name);
	}
}

static void
dd_display_destroyed(struct wl_listener *listener, void *data)
{
	GowlModuleDropdown *self = wl_container_of(listener, self, display_destroy);
	guint i;
	for (i = 0; i < self->entries->len; i++) {
		DropdownState *s = g_ptr_array_index(self->entries, i);

		/* The loop the watch is on is going; a terminal still running
		 * is collected off it (dd_reap_detached()). */
		dd_child_watch_stop(s);
		dd_reap_detached(s);
	}
	wl_list_remove(&self->display_destroy.link);
	wl_list_init(&self->display_destroy.link);
}

static void
dd_on_startup(GowlStartupHandler *handler, gpointer compositor)
{
	GowlModuleDropdown *self;

	self = GOWL_MODULE_DROPDOWN(handler);
	if (self->compositor == NULL) {
		self->compositor = GOWL_COMPOSITOR(compositor);
		g_object_add_weak_pointer(G_OBJECT(compositor), (gpointer *)&self->compositor);
		self->display_destroy.notify = dd_display_destroyed;
		wl_display_add_destroy_listener(gowl_compositor_get_wl_display(self->compositor),
			&self->display_destroy);
	}
	if (self->focus_handler == 0)
		self->focus_handler = g_signal_connect(compositor, "focus-changed",
			G_CALLBACK(dd_focus_changed), self);
	dd_populate_entries_from_config(self);
	g_debug("dropdown: startup, %u entries", self->entries->len);
}

static void
dd_startup_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = dd_on_startup;
}

/* --- GowlKeybindHandler --- */

static gboolean
dd_handle_key(
	GowlKeybindHandler *handler,
	guint               modifiers,
	guint               keysym,
	gboolean            pressed
){
	GowlModuleDropdown *self;
	DropdownState      *s;

	if (!pressed)
		return FALSE;

	self = GOWL_MODULE_DROPDOWN(handler);
	s = dd_find_by_key(self, modifiers, keysym);
	if (s == NULL)
		return FALSE;

	dd_entry_toggle(self, s);
	return TRUE;
}

static void
dd_keybind_init(GowlKeybindHandlerInterface *iface)
{
	iface->handle_key = dd_handle_key;
}

/* --- Public C API (used by cmacs DEFUNs) --- */

/**
 * dd_adopt_config_entry:
 * @self: the module
 * @name: entry name to look up in the compositor's config
 *
 * Fallback lookup used by gowl_module_dropdown_toggle_by_name()
 * when a user adds a dropdown at runtime (post-startup) via the
 * elisp API and then tries to toggle it before a refresh.  Scans
 * gowl_config_get_dropdowns() for a matching name, materialises
 * a new #DropdownState in the module's cache, and returns it.
 *
 * Returns: (nullable): the newly adopted state, or %NULL if no
 *          matching config entry exists.
 */
static DropdownState *
dd_adopt_config_entry(GowlModuleDropdown *self, const gchar *name)
{
	GowlConfig *cfg;
	GPtrArray  *arr;
	guint       i;

	if (self->compositor == NULL || name == NULL)
		return NULL;
	cfg = gowl_compositor_get_config(self->compositor);
	if (cfg == NULL)
		return NULL;
	arr = gowl_config_get_dropdowns(cfg);
	if (arr == NULL)
		return NULL;

	for (i = 0; i < arr->len; i++) {
		GowlDropdownEntry *e;
		DropdownState     *s;

		e = (GowlDropdownEntry *)g_ptr_array_index(arr, i);
		if (e->name == NULL || g_strcmp0(e->name, name) != 0)
			continue;

		s = g_new0(DropdownState, 1);
		s->name       = g_strdup(e->name);
		s->spawn_cmd  = g_strdup(e->spawn_cmd);
		s->width_pct  = e->width_pct;
		s->height_pct = e->height_pct;
		s->width_abs  = e->width_abs;
		s->height_abs = e->height_abs;
		s->anchor     = e->anchor;
		s->module     = self;
		s->pidfd      = -1;

		if (e->keybind != NULL)
			gowl_keybind_parse(e->keybind,
			                    &s->modifiers, &s->keysym);

		g_ptr_array_add(self->entries, s);
		return s;
	}
	return NULL;
}

/* --- GowlDropdownProvider --- */

/**
 * dd_provider_toggle_by_name:
 *
 * Interface method dispatched from
 * gowl_dropdown_provider_toggle_by_name() — the entry point
 * used by the cmacs DEFUN bridge.  Looks up @name in the
 * module's own entries array first; on miss, falls back to
 * scanning the compositor config so entries added at runtime
 * via `gowl-add-dropdown' work without a manual refresh.
 */
static gboolean
dd_provider_toggle_by_name(
	GowlDropdownProvider *self_iface,
	const gchar          *name
){
	GowlModuleDropdown *self;
	DropdownState      *s;

	self = GOWL_MODULE_DROPDOWN(self_iface);
	s = dd_find_by_name(self, name);
	if (s == NULL)
		s = dd_adopt_config_entry(self, name);
	if (s == NULL)
		return FALSE;
	dd_entry_toggle(self, s);
	return TRUE;
}

/**
 * dd_provider_refresh:
 *
 * Interface method that scans the compositor config's dropdowns
 * array and adopts every entry not already cached in the module.
 * Used by cmacs-gowl-mode to push defcustom-driven dropdowns
 * into the running module after startup.  Returns the count of
 * newly-adopted entries.
 */
static guint
dd_provider_refresh(GowlDropdownProvider *self_iface)
{
	GowlModuleDropdown *self;
	GowlConfig         *cfg;
	GPtrArray          *arr;
	guint               i;
	guint               adopted;

	self = GOWL_MODULE_DROPDOWN(self_iface);
	if (self->compositor == NULL)
		return 0;
	cfg = gowl_compositor_get_config(self->compositor);
	if (cfg == NULL)
		return 0;
	arr = gowl_config_get_dropdowns(cfg);
	if (arr == NULL)
		return 0;

	adopted = 0;
	for (i = 0; i < arr->len; i++) {
		GowlDropdownEntry *e;

		e = (GowlDropdownEntry *)g_ptr_array_index(arr, i);
		if (e->name == NULL)
			continue;
		if (dd_find_by_name(self, e->name) != NULL)
			continue;
		if (dd_adopt_config_entry(self, e->name) != NULL)
			adopted++;
	}
	return adopted;
}

static void
dd_provider_init(GowlDropdownProviderInterface *iface)
{
	iface->toggle_by_name = dd_provider_toggle_by_name;
	iface->refresh        = dd_provider_refresh;
}

/* --- GObject lifecycle --- */

static void
gowl_module_dropdown_finalize(GObject *object)
{
	GowlModuleDropdown *self;

	self = GOWL_MODULE_DROPDOWN(object);
	wl_list_remove(&self->display_destroy.link);
	dd_deactivate(GOWL_MODULE(self));
	g_clear_pointer(&self->entries, g_ptr_array_unref);
	if (self->compositor != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->compositor), (gpointer *)&self->compositor);

	G_OBJECT_CLASS(gowl_module_dropdown_parent_class)->finalize(object);
}

static void
gowl_module_dropdown_class_init(GowlModuleDropdownClass *klass)
{
	GObjectClass    *object_class;
	GowlModuleClass *mod_class;

	object_class = G_OBJECT_CLASS(klass);
	mod_class = GOWL_MODULE_CLASS(klass);

	object_class->finalize = gowl_module_dropdown_finalize;

	mod_class->activate        = dd_activate;
	mod_class->deactivate      = dd_deactivate;
	mod_class->get_name        = dd_get_name;
	mod_class->get_description = dd_get_description;
	mod_class->get_version     = dd_get_version;
}

static void
gowl_module_dropdown_init(GowlModuleDropdown *self)
{
	wl_list_init(&self->display_destroy.link);
	self->compositor = NULL;
	self->entries = g_ptr_array_new_with_free_func(dd_state_free);
}

/* --- Shared-object entry point --- */

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_DROPDOWN;
}
