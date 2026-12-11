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
 * A WINDOW recording whose window closes, with the real recording.so,
 * a real client (tests/macro-test-client.h) and a stand-in for ffmpeg.
 *
 * The module borrowed the recorded window with no reference and no
 * weak pointer: the window closed, and the next frame-rendered
 * screenshotted a freed client.  Now the window's removal ends the
 * recording (and says so, as an error: nobody asked for it to stop),
 * the module forgets the window, frames keep being rendered with
 * nothing captured, and the stand-in ffmpeg is reaped on the event
 * loop rather than left a zombie.  Built without ASan, so the case
 * asserts the recording's state and runs frames after the close; run
 * it under valgrind to see the memory.
 *
 * test-recording-module.c covers the rest of the module without a
 * client: blocking writes, ffmpeg going away, the log's location, and
 * the non-blocking finalize the bar uses.
 */

#include <glib/gstdio.h>
#include <errno.h>
#include <sys/wait.h>

#include "macro-test-client.h"
#include "module/gowl-module.h"
#include "module/gowl-module-manager.h"
#include "interfaces/gowl-recording-provider.h"

static gchar *scratch;

typedef struct {
	guint  errors;
	gchar *last_error;
} Seen;

static void
on_error(GObject *module, const gchar *message, gpointer data)
{
	Seen *s = data;

	(void)module;
	s->errors++;
	g_free(s->last_error);
	s->last_error = g_strdup(message);
}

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

/* Is any child of this process a zombie nobody reaped?  Reaps it to
 * find out, so ask once. */
static gboolean
zombie_left(void)
{
	gint status;
	pid_t got;

	got = waitpid(-1, &status, WNOHANG);
	return got > 0;
}

static void
test_window_closes_mid_recording(void)
{
	static const gchar *const titles[] = { "recorded", "bystander", NULL };
	static const gchar *const modules[] = {
		GOWL_TEST_MODULE_DIR "/recording.so", NULL
	};
	g_autofree gchar *ffmpeg = NULL;
	g_autofree gchar *out = NULL;
	g_autoptr(GHashTable) settings = NULL;
	GowlRecordingProvider *prov;
	GowlModule *module;
	GError *error = NULL;
	Seen seen = { 0, NULL };
	Rig r;
	gint i;

	/* An ffmpeg that takes every frame and exits when its input ends. */
	ffmpeg = g_build_filename(scratch, "ffmpeg", NULL);
	g_assert_true(g_file_set_contents(ffmpeg,
		"#!/bin/sh\nexec cat >/dev/null\n", -1, NULL));
	g_assert_cmpint(g_chmod(ffmpeg, 0755), ==, 0);
	out = g_build_filename(scratch, "window.mp4", NULL);

	g_atomic_int_set(&rig_destroy_on_close, 1);
	if (!rig_up(&r, titles, NULL, modules)) {
		rig_down(&r);
		return;
	}
	module = gowl_module_manager_find_module(r.modules, "recording");
	g_assert_nonnull(module);
	settings = g_hash_table_new(g_str_hash, g_str_equal);
	g_hash_table_insert(settings, (gpointer)"ffmpeg-path", ffmpeg);
	g_hash_table_insert(settings, (gpointer)"framerate", (gpointer)"60");
	gowl_module_configure(module, settings);
	g_signal_connect(module, "recording-error", G_CALLBACK(on_error),
	                 &seen);
	prov = GOWL_RECORDING_PROVIDER(module);

	if (!gowl_recording_provider_start(prov, GOWL_CAPTURE_MODE_WINDOW,
	                                   NULL, r.win[0], 0, 0, 0, 0, out,
	                                   &error))
		g_error("start: %s", error->message);
	pump(&r, 300);
	g_assert_true(gowl_recording_provider_is_recording(prov));
	g_assert_cmpuint(seen.errors, ==, 0);

	/* The recorded window closes, the way an application's does. */
	gowl_client_close(r.win[0]);
	for (i = 0; i < 300 && gowl_recording_provider_is_recording(prov); i++)
		pump(&r, 10);
	g_assert_false(gowl_recording_provider_is_recording(prov));
	g_assert_null(client_titled(&r, "recorded"));
	g_assert_cmpuint(seen.errors, ==, 1);
	g_assert_nonnull(strstr(seen.last_error, "closed"));

	/* Frames go on being rendered, with nothing left to capture, and
	 * the stand-in ffmpeg is reaped without anyone finalizing. */
	pump(&r, 400);
	g_assert_false(zombie_left());
	g_assert_nonnull(client_titled(&r, "bystander"));

	/* A new recording afterwards is an ordinary one. */
	if (!gowl_recording_provider_start(prov, GOWL_CAPTURE_MODE_WINDOW,
	                                   NULL, r.win[1], 0, 0, 0, 0, out,
	                                   &error))
		g_error("restart: %s", error->message);
	pump(&r, 200);
	g_assert_true(gowl_recording_provider_is_recording(prov));
	g_assert_true(gowl_recording_provider_stop(prov, NULL, NULL));
	gowl_recording_provider_finalize(prov);
	g_assert_cmpuint(seen.errors, ==, 1);

	g_signal_handlers_disconnect_by_data(module, &seen);
	g_free(seen.last_error);
	g_atomic_int_set(&rig_destroy_on_close, 0);
	rig_down(&r);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *state = NULL;
	gint status;

	g_test_init(&argc, &argv, NULL);
	alarm(120);

	scratch = g_dir_make_tmp("gowl-recording-window-XXXXXX", NULL);
	g_assert_nonnull(scratch);
	/* ffmpeg's log goes under the state directory: keep it here. */
	state = g_build_filename(scratch, "state", NULL);
	g_setenv("XDG_STATE_HOME", state, TRUE);

	g_test_add_func("/recording-window/window-closes-mid-recording",
	                test_window_closes_mid_recording);

	status = g_test_run();
	rm_rf(scratch);
	g_free(scratch);
	return status;
}
