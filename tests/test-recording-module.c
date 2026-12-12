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
 * The recording module, against the real .so, a headless compositor
 * (pixman, a private runtime directory, systemd off) and a stand-in for
 * ffmpeg: a shell script that says something on stderr and then does
 * what the test needs -- never read its stdin, read all of it, or exit
 * at once.
 *
 * What it holds:
 *  - a recording never blocks the compositor thread.  With an ffmpeg
 *    that stops reading, frames are dropped and counted; the module
 *    used to write() them on the compositor thread and froze the
 *    desktop there for good (this file sets an alarm, so that old
 *    behaviour fails the run instead of hanging it);
 *  - an ffmpeg that goes away ends the recording, and says so;
 *  - ffmpeg's log is recording.log under $XDG_STATE_HOME/gowl, opened
 *    without following a symlink planted at that name, never the old
 *    /tmp/gowl-recording.log.
 *
 *  - the bar's way of stopping (stop, then the non-blocking
 *    finalize_later on the compositor thread) leaves no zombie ffmpeg.
 *
 * Not here: a WINDOW recording whose window closes, which needs a real
 * client -- tests/test-recording-window.c.
 */

#include <gmodule.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server-core.h>

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "module/gowl-module.h"
#include "interfaces/gowl-recording-provider.h"

static gchar *scratch;   /* the whole run's files */

typedef struct {
	GowlConfig        *config;
	GowlModuleManager *modules;
	GowlCompositor    *compositor;
	GowlModule        *recording;
	guint              dropped;
	guint              errors;
	gchar             *last_error;
} Rig;

static void
rm_rf(const gchar *path)
{
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *e;

	if (dir != NULL) {
		while ((e = g_dir_read_name(dir)) != NULL) {
			g_autofree gchar *p = g_build_filename(path, e, NULL);

			if (g_file_test(p, G_FILE_TEST_IS_DIR)
			    && !g_file_test(p, G_FILE_TEST_IS_SYMLINK))
				rm_rf(p);
			else
				g_unlink(p);
		}
	}
	g_rmdir(path);
}

static gchar *
module_path(const gchar *name)
{
	g_autofree gchar *exe = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *dir = NULL;
	g_autofree gchar *so = g_strdup_printf("%s.so", name);

	dir = exe != NULL ? g_path_get_dirname(exe) : g_strdup("build/release");
	return g_build_filename(dir, "modules", so, NULL);
}

static void
on_dropped(GObject *module, gpointer data)
{
	(void)module;
	((Rig *)data)->dropped++;
}

static void
on_error(GObject *module, const gchar *message, gpointer data)
{
	Rig *r = data;

	(void)module;
	r->errors++;
	g_free(r->last_error);
	r->last_error = g_strdup(message);
}

/* A script standing in for ffmpeg; returns its path. */
static gchar *
stub(const gchar *name, const gchar *body)
{
	gchar *path = g_build_filename(scratch, name, NULL);
	g_autofree gchar *text = g_strdup_printf(
		"#!/bin/sh\necho stub-stderr-%s >&2\n%s\n", name, body);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0755), ==, 0);
	return path;
}

static gboolean
rig_up(Rig *r, const gchar *ffmpeg)
{
	g_autofree gchar *so = module_path("recording");
	g_autoptr(GHashTable) settings = NULL;
	GError *error = NULL;

	memset(r, 0, sizeof *r);

	r->config = gowl_config_new();
	gowl_config_set_lock_command(r->config, "");
	r->modules = gowl_module_manager_new();
	if (!gowl_module_manager_load_module(r->modules, so, &error)) {
		g_test_skip(error->message);
		g_clear_error(&error);
		return FALSE;
	}
	r->recording = gowl_module_manager_find_module(r->modules, "recording");
	g_assert_nonnull(r->recording);
	settings = g_hash_table_new(g_str_hash, g_str_equal);
	g_hash_table_insert(settings, (gpointer)"ffmpeg-path", (gpointer)ffmpeg);
	g_hash_table_insert(settings, (gpointer)"framerate", (gpointer)"60");
	gowl_module_configure(r->recording, settings);
	g_signal_connect(r->recording, "frame-dropped",
	                 G_CALLBACK(on_dropped), r);
	g_signal_connect(r->recording, "recording-error",
	                 G_CALLBACK(on_error), r);
	gowl_module_manager_activate_all(r->modules);

	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	gowl_compositor_set_module_manager(r->compositor, r->modules);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_test_skip("no headless compositor here");
		g_clear_error(&error);
		return FALSE;
	}
	gowl_module_manager_dispatch_startup(r->modules, r->compositor);
	return TRUE;
}

static void
rig_down(Rig *r)
{
	if (r->compositor != NULL && r->modules != NULL)
		gowl_module_manager_dispatch_shutdown(r->modules, r->compositor);
	g_clear_object(&r->compositor);
	g_clear_object(&r->modules);
	g_clear_object(&r->config);
	g_free(r->last_error);
}

/* Runs the compositor's loop for @ms; returns the longest single
 * dispatch, in microseconds -- how long the desktop was unresponsive. */
static gint64
pump(Rig *r, guint ms)
{
	struct wl_event_loop *loop = gowl_compositor_get_event_loop(r->compositor);
	gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;
	gint64 longest = 0;

	while (g_get_monotonic_time() < end) {
		gint64 t0 = g_get_monotonic_time();
		gint64 took;

		wl_event_loop_dispatch(loop, 5);
		wl_display_flush_clients(r->compositor->wl_display);
		took = g_get_monotonic_time() - t0;
		if (took > longest)
			longest = took;
	}
	return longest;
}

static GowlRecordingProvider *
provider(Rig *r)
{
	return GOWL_RECORDING_PROVIDER(r->recording);
}

static void
start_desktop(Rig *r)
{
	g_autofree gchar *out = g_build_filename(scratch, "out.mp4", NULL);
	GError *error = NULL;

	if (!gowl_recording_provider_start(provider(r), GOWL_CAPTURE_MODE_DESKTOP,
	                                   NULL, NULL, 0, 0, 0, 0, out, &error))
		g_error("start: %s", error->message);
}

static void
stop(Rig *r)
{
	if (gowl_recording_provider_is_recording(provider(r)))
		g_assert_true(gowl_recording_provider_stop(provider(r), NULL, NULL));
	/* What cmacs does after releasing its lock: wait for ffmpeg. */
	gowl_recording_provider_finalize(provider(r));
}

/* An ffmpeg that never reads: the compositor keeps running, and what it
 * cannot hand over is dropped and counted. */
static void
test_never_blocks(void)
{
	g_autofree gchar *ffmpeg = stub("stuck", "exec sleep 60");
	Rig r;
	gint64 longest;

	if (!rig_up(&r, ffmpeg)) {
		rig_down(&r);
		return;
	}
	start_desktop(&r);
	longest = pump(&r, 2500);
	g_test_message("longest dispatch %" G_GINT64_FORMAT " us, %u dropped",
	               longest, r.dropped);
	g_assert_true(gowl_recording_provider_is_recording(provider(&r)));
	g_assert_cmpuint(r.dropped, >, 0);
	/* Capturing a frame takes a few ms on pixman; a blocked write()
	 * would be the whole run. */
	g_assert_cmpint(longest, <, 1000 * 1000);
	stop(&r);
	rig_down(&r);
}

/* An ffmpeg that exits at once: the next write fails on the writer
 * thread, and the compositor thread ends the recording and says why. */
static void
test_ffmpeg_gone(void)
{
	g_autofree gchar *ffmpeg = stub("gone", "exit 1");
	Rig r;
	gint i;

	if (!rig_up(&r, ffmpeg)) {
		rig_down(&r);
		return;
	}
	start_desktop(&r);
	for (i = 0; i < 300 && gowl_recording_provider_is_recording(provider(&r));
	     i++)
		pump(&r, 10);
	g_assert_false(gowl_recording_provider_is_recording(provider(&r)));
	g_assert_cmpuint(r.errors, ==, 1);
	g_assert_nonnull(strstr(r.last_error, "ffmpeg"));
	/* Reaped on the event loop: nothing for finalize to wait on. */
	pump(&r, 200);
	stop(&r);
	rig_down(&r);
}

/*
 * Stopped the way the bar's recorder widget stops it: stop(), then the
 * finalize that does not wait, since the widget runs on the compositor
 * thread.  The widget used to call stop() alone, and every ffmpeg it
 * stopped stayed a zombie for the life of the compositor; the module's
 * reaper takes it now, on the event loop.
 */
static void
test_finalize_later_reaps(void)
{
	g_autofree gchar *ffmpeg = stub("eater", "exec cat >/dev/null");
	Rig r;
	gint64 longest;
	gint status;

	if (!rig_up(&r, ffmpeg)) {
		rig_down(&r);
		return;
	}
	start_desktop(&r);
	pump(&r, 200);
	g_assert_true(gowl_recording_provider_stop(provider(&r), NULL, NULL));
	gowl_recording_provider_finalize_later(provider(&r));
	longest = pump(&r, 600);
	/* Nothing waited on the compositor thread ... */
	g_assert_cmpint(longest, <, 250 * 1000);
	/* ... and nothing is left for anyone to reap. */
	g_assert_cmpint(waitpid(-1, &status, WNOHANG), <=, 0);
	rig_down(&r);
}

/*
 * Stopped while ffmpeg is behind, every frame queued still reaches it.
 * The stand-in reads nothing for a second -- an encoder that has
 * fallen behind -- then counts what it is given until the end of its
 * input.  The stop used to SIGINT ffmpeg at once, and the queued tail
 * was lost: here the stand-in died in its sleep and counted nothing.
 * Now the stop only closes its input once the queue is written, and it
 * finishes on that end of input, with no signal.
 */
static void
test_stop_lets_ffmpeg_drain(void)
{
	g_autofree gchar *count = g_build_filename(scratch, "count", NULL);
	g_autofree gchar *body = g_strdup_printf(
		"trap 'echo killed > %s.sig; exit 1' INT TERM\n"
		"sleep 1\n"
		"wc -c > %s", count, count);
	g_autofree gchar *ffmpeg = stub("slow", body);
	g_autofree gchar *sig = g_strdup_printf("%s.sig", count);
	g_autofree gchar *text = NULL;
	Rig r;
	gint i;

	if (!rig_up(&r, ffmpeg)) {
		rig_down(&r);
		return;
	}
	start_desktop(&r);
	pump(&r, 300);
	g_assert_true(gowl_recording_provider_stop(provider(&r), NULL, NULL));
	gowl_recording_provider_finalize_later(provider(&r));
	for (i = 0; i < 400 && !g_file_test(count, G_FILE_TEST_EXISTS); i++)
		pump(&r, 10);
	pump(&r, 100);
	g_assert_false(g_file_test(sig, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_get_contents(count, &text, NULL, NULL));
	/* Frames arrived, and whole ones: nothing was cut short. */
	g_assert_cmpuint(g_ascii_strtoull(text, NULL, 10), >, 0);
	g_assert_cmpuint(g_ascii_strtoull(text, NULL, 10) % 4, ==, 0);
	g_unlink(count);
	rig_down(&r);
}

typedef struct {
	gint     count;
	gchar   *path;
	gboolean success;
	gint     status;
	guint64  dropped;
} Finished;

static void
on_finished(GObject *provider, const gchar *path, gboolean success,
            gint status, guint64 dropped, gpointer data)
{
	Finished *f = data;

	(void)provider;
	f->count++;
	g_free(f->path);
	f->path = g_strdup(path);
	f->success = success;
	f->status = status;
	f->dropped = dropped;
}

/*
 * ::recording-finished: stop, then the non-blocking finalize returns at
 * once, and the signal says -- on the compositor's loop -- when the
 * file is done, where, and that it went well.  cmacs's gowl-record-stop
 * waits for it instead of blocking Emacs in finalize().
 */
static void
test_finished_signal(void)
{
	g_autofree gchar *ffmpeg = stub("eater2", "exec cat >/dev/null");
	g_autofree gchar *out = g_build_filename(scratch, "out.mp4", NULL);
	Finished fin = { 0, NULL, FALSE, 0, 0 };
	Rig r;
	gint64 t0;
	gint i;

	if (!rig_up(&r, ffmpeg)) {
		rig_down(&r);
		return;
	}
	g_signal_connect(r.recording, "recording-finished",
	                 G_CALLBACK(on_finished), &fin);
	start_desktop(&r);
	pump(&r, 200);
	g_assert_true(gowl_recording_provider_stop(provider(&r), NULL, NULL));
	t0 = g_get_monotonic_time();
	gowl_recording_provider_finalize_later(provider(&r));
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 50 * 1000);
	g_assert_cmpint(fin.count, ==, 0);
	for (i = 0; i < 300 && fin.count == 0; i++)
		pump(&r, 10);
	g_assert_cmpint(fin.count, ==, 1);
	g_assert_cmpstr(fin.path, ==, out);
	g_assert_true(fin.success);
	g_assert_cmpint(fin.status, ==, 0);
	g_signal_handlers_disconnect_by_data(r.recording, &fin);
	g_free(fin.path);
	rig_down(&r);
}

/* An encoder that ignores the end of its input and every polite signal:
 * the signal comes after the escalation, and says it failed. */
static void
test_finished_signal_stalled(void)
{
	g_autofree gchar *ffmpeg = stub("stalled",
		"trap '' INT TERM\nexec sleep 60");
	Finished fin = { 0, NULL, FALSE, 0, 0 };
	Rig r;
	gint i;

	if (!rig_up(&r, ffmpeg)) {
		rig_down(&r);
		return;
	}
	g_signal_connect(r.recording, "recording-finished",
	                 G_CALLBACK(on_finished), &fin);
	start_desktop(&r);
	pump(&r, 100);
	g_assert_true(gowl_recording_provider_stop(provider(&r), NULL, NULL));
	gowl_recording_provider_finalize_later(provider(&r));
	pump(&r, 2000);
	g_assert_cmpint(fin.count, ==, 0);   /* still in its grace */
	for (i = 0; i < 1600 && fin.count == 0; i++)
		pump(&r, 10);
	g_assert_cmpint(fin.count, ==, 1);
	g_assert_false(fin.success);
	g_assert_cmpint(fin.status, ==, -SIGKILL);
	g_signal_handlers_disconnect_by_data(r.recording, &fin);
	g_free(fin.path);
	rig_down(&r);
}

/* Waits for @path to hold @needle. */
static gboolean
file_says(const gchar *path, const gchar *needle, Rig *r)
{
	gint i;

	for (i = 0; i < 200; i++) {
		g_autofree gchar *text = NULL;

		if (g_file_get_contents(path, &text, NULL, NULL)
		    && strstr(text, needle) != NULL)
			return TRUE;
		pump(r, 10);
	}
	return FALSE;
}

/* ffmpeg's stderr goes to recording.log in the state directory, and a
 * symlink planted there is not followed: the log moves to the runtime
 * directory instead and the file the link names is left alone. */
static void
test_log_location(void)
{
	g_autofree gchar *ffmpeg = stub("talker", "exec cat >/dev/null");
	g_autofree gchar *state_dir = g_build_filename(g_get_user_state_dir(),
	                                               "gowl", NULL);
	g_autofree gchar *state_log = g_build_filename(state_dir,
	                                               "recording.log", NULL);
	g_autofree gchar *victim = g_build_filename(scratch, "victim", NULL);
	g_autofree gchar *victim_text = NULL;
	g_autofree gchar *runtime_log = NULL;
	Rig r;

	if (!rig_up(&r, ffmpeg)) {
		rig_down(&r);
		return;
	}

	/* The ordinary case. */
	start_desktop(&r);
	g_assert_true(file_says(state_log, "stub-stderr-talker", &r));
	stop(&r);

	/* A link at the log's name, aimed at something precious. */
	g_assert_true(g_file_set_contents(victim, "precious", -1, NULL));
	g_unlink(state_log);
	g_assert_cmpint(symlink(victim, state_log), ==, 0);
	start_desktop(&r);
	runtime_log = g_build_filename(g_get_user_runtime_dir(), "gowl",
	                               "recording.log", NULL);
	g_assert_true(file_says(runtime_log, "stub-stderr-talker", &r));
	stop(&r);
	g_assert_true(g_file_get_contents(victim, &victim_text, NULL, NULL));
	g_assert_cmpstr(victim_text, ==, "precious");

	g_unlink(state_log);
	g_unlink(runtime_log);
	{
		g_autofree gchar *runtime_gowl = g_path_get_dirname(runtime_log);

		g_rmdir(runtime_gowl);
	}
	rig_down(&r);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *state = NULL;
	g_autofree gchar *runtime = NULL;
	gint status;

	g_test_init(&argc, &argv, NULL);

	/* A run that hangs is the bug test_never_blocks is about: let the
	 * alarm turn it into a failure. */
	alarm(120);

	/* Everything under one scratch directory, set before GLib caches
	 * any of the XDG locations. */
	scratch = g_dir_make_tmp("gowl-recording-XXXXXX", NULL);
	g_assert_nonnull(scratch);
	state = g_build_filename(scratch, "state", NULL);
	g_setenv("XDG_STATE_HOME", state, TRUE);
	/* One runtime directory for the run (the compositor's socket and
	 * the log's fallback), set once: setenv() after the compositor's
	 * threads exist is not safe. */
	runtime = g_build_filename(scratch, "run", NULL);
	g_assert_cmpint(g_mkdir(runtime, 0700), ==, 0);
	g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);

	g_test_add_func("/recording-module/never-blocks", test_never_blocks);
	g_test_add_func("/recording-module/ffmpeg-gone", test_ffmpeg_gone);
	g_test_add_func("/recording-module/log-location", test_log_location);
	g_test_add_func("/recording-module/finalize-later-reaps",
	                test_finalize_later_reaps);
	g_test_add_func("/recording-module/stop-lets-ffmpeg-drain",
	                test_stop_lets_ffmpeg_drain);
	g_test_add_func("/recording-module/finished-signal",
	                test_finished_signal);
	g_test_add_func("/recording-module/finished-signal-stalled",
	                test_finished_signal_stalled);

	status = g_test_run();

	rm_rf(scratch);
	g_free(scratch);
	return status;
}
