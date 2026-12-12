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
 * The dropdown module, against the real .so and a compositor that never
 * started (a bare wl_display stands in for the event loop the module
 * watches its child on).
 *
 * The window is captured the way the compositor hands it over: the
 * module spawns its command and registers a prefloat hint; this test
 * reads the hint back and calls its on_mapped with a fabricated window,
 * which is what on_client_map() does when the spawned process maps.
 * The hint record is private to gowl-compositor.c, so it is mirrored
 * here -- and the array's element size is checked against the mirror
 * first, so a change to the record fails this test loudly instead of
 * reading garbage.
 */

#include <gmodule.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "module/gowl-module.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-dropdown-provider.h"

/* GowlPrefloatHintEntry, in src/core/gowl-compositor.c. */
typedef struct {
	pid_t                  pid;
	struct wlr_box         geom;
	gint                   layer;
	GowlPrefloatMappedFunc on_mapped;
	gpointer               user_data;
} HintMirror;

static GType
dropdown_type(void)
{
	static GType type = 0;
	g_autofree gchar *exe = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *so = NULL;
	GModule *module;
	gpointer symbol;

	if (type != 0)
		return type;
	exe = g_file_read_link("/proc/self/exe", NULL);
	dir = exe != NULL ? g_path_get_dirname(exe) : g_strdup("build/release");
	so = g_build_filename(dir, "modules", "dropdown.so", NULL);
	module = g_module_open(so, G_MODULE_BIND_LAZY);
	if (module == NULL)
		return 0;
	g_module_make_resident(module);
	if (!g_module_symbol(module, "gowl_module_register", &symbol))
		return 0;
	type = ((GType (*)(void))symbol)();
	return type;
}

typedef struct {
	GowlModule        *module;
	GowlCompositor    *comp;
	GowlConfig        *config;
	GowlMonitor       *mon;
	struct wl_display *display;
	GowlClient        *term;
	pid_t              pid;
} Fixture;

static void
fixture_setup(Fixture *f, gconstpointer data)
{
	GType type;

	(void)data;
	memset(f, 0, sizeof(*f));
	type = dropdown_type();
	if (type == 0) {
		g_test_skip("dropdown.so did not load");
		return;
	}
	f->display = wl_display_create();
	f->config = gowl_config_new();
	gowl_config_add_dropdown(f->config, "term", "sleep 60", NULL,
	                         1.0, 0.5, 0, 0, 0);
	f->comp = gowl_compositor_new();
	f->comp->config = f->config;
	f->comp->wl_display = f->display;
	f->comp->event_loop = wl_display_get_event_loop(f->display);
	f->mon = g_object_new(GOWL_TYPE_MONITOR, NULL);
	f->mon->tagset[f->mon->seltags] = 1;
	f->mon->w.width = 1000;
	f->mon->w.height = 800;
	f->comp->selmon = f->mon;
	f->comp->monitors = g_list_append(NULL, f->mon);

	f->module = (GowlModule *)g_object_new(type, NULL);
	g_assert_true(gowl_module_activate(f->module));
	gowl_startup_handler_on_startup(GOWL_STARTUP_HANDLER(f->module),
	                                f->comp);
}

static void
fixture_teardown(Fixture *f, gconstpointer data)
{
	gint status;

	(void)data;
	if (f->comp == NULL)
		return;
	g_clear_object(&f->module);
	if (f->pid > 0) {
		kill(f->pid, SIGKILL);
		waitpid(f->pid, &status, 0);
	}
	g_clear_pointer(&f->comp->clients, g_list_free);
	g_clear_pointer(&f->comp->monitors, g_list_free);
	f->comp->selmon = NULL;
	f->comp->config = NULL;
	f->comp->wl_display = NULL;
	f->comp->event_loop = NULL;
	if (f->term != NULL) {
		f->term->mon = NULL;
		g_object_unref(f->term);
	}
	g_object_unref(f->comp);
	g_object_unref(f->mon);
	g_object_unref(f->config);
	wl_display_destroy(f->display);
}

/* Press the dropdown's key, and map what it started as a hidden overlay
 * -- the state a dropdown is in after it has been shown and toggled
 * away. */
static void
capture_hidden(Fixture *f)
{
	HintMirror *hint;

	g_assert_true(gowl_dropdown_provider_toggle_by_name(
		GOWL_DROPDOWN_PROVIDER(f->module), "term"));
	g_assert_nonnull(f->comp->prefloat_hints);
	g_assert_cmpuint(g_array_get_element_size(f->comp->prefloat_hints), ==,
	                 sizeof(HintMirror));
	g_assert_cmpuint(f->comp->prefloat_hints->len, ==, 1);
	hint = &g_array_index(f->comp->prefloat_hints, HintMirror, 0);
	g_assert_nonnull(hint->on_mapped);
	f->pid = hint->pid;

	f->term = gowl_client_new();
	f->term->mon = f->mon;
	f->comp->clients = g_list_append(f->comp->clients, f->term);
	hint->on_mapped(f->comp, f->term, hint->user_data);

	/* With no scene the compositor cannot show it, so put it where
	 * showing and hiding leaves a dropdown: an overlay on no tag. */
	f->term->isoverlay = TRUE;
	f->term->overlay_visible = FALSE;
	f->term->isfloating = TRUE;
	f->term->tags = 0;
}

/* Switched off, the module gives its window back.  It used to hide it:
 * an overlay on no tag, unfocusable, with nothing left to show it. */
static void
test_switching_off_gives_the_window_back(Fixture *f, gconstpointer data)
{
	(void)data;
	if (f->module == NULL)
		return;
	capture_hidden(f);

	gowl_module_deactivate(f->module);
	g_assert_false(f->term->isoverlay);
	g_assert_false(f->term->overlay_visible);
	g_assert_cmpuint(f->term->tags, ==, 1);
	g_assert_true(f->term->mon == f->mon);

	/* Nothing is listening any more. */
	g_signal_emit_by_name(f->comp, "focus-changed", NULL);
	g_assert_false(f->term->isoverlay);
}

/* A terminal that maps after the module was switched off is an
 * ordinary window too, not one left floating on the overlay layer. */
static void
test_late_map_after_switching_off(Fixture *f, gconstpointer data)
{
	HintMirror *hint;

	(void)data;
	if (f->module == NULL)
		return;
	g_assert_true(gowl_dropdown_provider_toggle_by_name(
		GOWL_DROPDOWN_PROVIDER(f->module), "term"));
	g_assert_cmpuint(f->comp->prefloat_hints->len, ==, 1);
	hint = &g_array_index(f->comp->prefloat_hints, HintMirror, 0);
	f->pid = hint->pid;

	gowl_module_deactivate(f->module);

	f->term = gowl_client_new();
	f->term->mon = f->mon;
	f->term->isoverlay = TRUE;     /* as if the show had happened */
	f->comp->clients = g_list_append(f->comp->clients, f->term);
	hint->on_mapped(f->comp, f->term, hint->user_data);
	g_assert_false(f->term->isoverlay);
	g_assert_cmpuint(f->term->tags, ==, 1);
}

/* The terminal's exit is watched without a timer.  It used to be polled
 * with waitpid() every 50 ms for as long as the terminal ran -- the
 * whole session, for a dropdown -- so the compositor thread woke twenty
 * times a second forever.  With a pidfd the loop sleeps until the exit:
 * a dispatch with nothing to do waits out its whole timeout. */
static void
test_child_watch_does_not_poll(Fixture *f, gconstpointer data)
{
	struct wl_event_loop *loop;
	gint64 start;
	gint64 elapsed;
	gint   i;

	(void)data;
	if (f->module == NULL)
		return;
	g_assert_true(gowl_dropdown_provider_toggle_by_name(
		GOWL_DROPDOWN_PROVIDER(f->module), "term"));
	f->pid = g_array_index(f->comp->prefloat_hints, HintMirror, 0).pid;
	loop = wl_display_get_event_loop(f->display);

	/* A kernel without pidfd_open() gets the fallback poll. */
	{
#ifdef SYS_pidfd_open
		gint probe = (gint)syscall(SYS_pidfd_open, f->pid, 0);

		if (probe < 0) {
			g_test_skip("no pidfd_open(): the fallback poll is in use");
			return;
		}
		close(probe);
#else
		g_test_skip("no pidfd_open(): the fallback poll is in use");
		return;
#endif
	}

	start = g_get_monotonic_time();
	wl_event_loop_dispatch(loop, 300);
	elapsed = g_get_monotonic_time() - start;
	g_assert_cmpint(elapsed, >=, 250 * 1000);

	/* And the exit is still seen: the hint is cancelled once it goes. */
	kill(f->pid, SIGKILL);
	for (i = 0; i < 50 && f->comp->prefloat_hints->len > 0; i++)
		wl_event_loop_dispatch(loop, 100);
	g_assert_cmpuint(f->comp->prefloat_hints->len, ==, 0);
	/* Reaped by the module, so nothing is left for teardown to wait on. */
	g_assert_cmpint(waitpid(f->pid, NULL, WNOHANG), ==, -1);
	f->pid = 0;
}

/* Process state letter from /proc/PID/stat, or 0 when it is gone. */
static gchar
proc_state(pid_t pid)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	const gchar *paren;

	path = g_strdup_printf("/proc/%d/stat", (gint)pid);
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return 0;
	paren = strrchr(text, ')');
	if (paren == NULL || paren[1] == '\0' || paren[2] == '\0')
		return 0;
	return paren[2];
}

/* The module going away while its terminal runs leaves nobody to wait
 * on the terminal: it was spawned G_SPAWN_DO_NOT_REAP_CHILD.  It used to
 * stay a zombie for the life of the compositor. */
static void
test_freed_entry_reaps_its_child(Fixture *f, gconstpointer data)
{
	gint i;

	(void)data;
	if (f->module == NULL)
		return;
	g_assert_true(gowl_dropdown_provider_toggle_by_name(
		GOWL_DROPDOWN_PROVIDER(f->module), "term"));
	f->pid = g_array_index(f->comp->prefloat_hints, HintMirror, 0).pid;
	g_clear_object(&f->module);

	kill(f->pid, SIGKILL);
	for (i = 0; i < 100 && proc_state(f->pid) != 0; i++)
		g_usleep(20 * 1000);
	g_assert_cmpint(proc_state(f->pid), ==, 0);
	f->pid = 0;
}

#define ADD(path, fn) \
	g_test_add("/dropdown-module/" path, Fixture, NULL, \
	           fixture_setup, fn, fixture_teardown)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	ADD("switching-off-gives-the-window-back",
	    test_switching_off_gives_the_window_back);
	ADD("late-map-after-switching-off", test_late_map_after_switching_off);
	ADD("child-watch-does-not-poll", test_child_watch_does_not_poll);
	ADD("freed-entry-reaps-its-child", test_freed_entry_reaps_its_child);

	return g_test_run();
}
