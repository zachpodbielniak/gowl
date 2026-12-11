/* test-save-png.c -- the screenshot writer never waits on a reader
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * gowl_compositor_save_png() runs on the compositor thread: the IPC
 * window.screenshot / monitor.screenshot methods, the screenshot module
 * and the MCP grab all call it there.  It used to open its path with
 * cairo's fopen(), so a FIFO with nobody reading it blocked the open --
 * and with it every window, every key and the cursor -- for good, a
 * FIFO with a reader handed the picture to whoever was reading, and a
 * symlink wrote wherever it pointed.
 *
 * Each case runs the writer on a thread of its own with a deadline, so
 * the old behaviour fails the test instead of hanging it: past the
 * deadline the test opens the FIFO itself to let the writer go, and
 * then fails.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gowl.h"

typedef struct {
	gchar   *path;
	gboolean ok;
	gint     done;
} Job;

static gpointer
save_thread(gpointer data)
{
	Job *job = data;
	g_autoptr(GBytes) pixels = NULL;
	g_autoptr(GError) error = NULL;
	guint8 *buf;

	buf = g_malloc0(16 * 16 * 4);
	pixels = g_bytes_new_take(buf, 16 * 16 * 4);
	job->ok = gowl_compositor_save_png(pixels, 16, 16, job->path, &error);
	if (!job->ok)
		g_test_message("save_png refused %s: %s", job->path,
		               error != NULL ? error->message : "?");
	g_atomic_int_set(&job->done, 1);
	return NULL;
}

/*
 * Runs the writer on @path.  Returns whether it finished within two
 * seconds; @ok is what it answered.  A writer still stuck is let go by
 * opening the FIFO for reading, so the thread can be joined.
 */
static gboolean
save_with_deadline(const gchar *path, gboolean *ok)
{
	Job      job;
	GThread *thread;
	gint64   deadline;
	gboolean finished;

	memset(&job, 0, sizeof job);
	job.path = (gchar *)path;
	thread = g_thread_new("save-png", save_thread, &job);
	deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
	while (!g_atomic_int_get(&job.done)
	       && g_get_monotonic_time() < deadline)
		g_usleep(10 * 1000);
	finished = g_atomic_int_get(&job.done);
	if (!finished) {
		gint rfd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		gchar sink[4096];

		/* Drain until the writer is done with it. */
		while (!g_atomic_int_get(&job.done)) {
			if (rfd >= 0)
				(void)read(rfd, sink, sizeof sink);
			g_usleep(1000);
		}
		if (rfd >= 0)
			close(rfd);
	}
	g_thread_join(thread);
	*ok = job.ok;
	return finished;
}

static gchar *
scratch_dir(void)
{
	gchar *dir = g_build_filename(g_get_tmp_dir(), "gowl-png-XXXXXX",
	                              NULL);

	g_assert_nonnull(g_mkdtemp_full(dir, 0700));
	return dir;
}

/* The ordinary case still works: a PNG in a regular file. */
static void
test_regular_file(void)
{
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "shot.png", NULL);
	g_autofree gchar *data = NULL;
	gsize len = 0;
	gboolean ok = FALSE;

	/* Something longer there first: the new picture replaces it. */
	g_assert_true(g_file_set_contents(path,
		"0123456789012345678901234567890123456789"
		"0123456789012345678901234567890123456789"
		"0123456789012345678901234567890123456789", -1, NULL));
	g_assert_true(save_with_deadline(path, &ok));
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(path, &data, &len, NULL));
	g_assert_cmpuint(len, >, 8);
	g_assert_cmpint(memcmp(data, "\x89PNG\r\n\x1a\n", 8), ==, 0);

	g_unlink(path);
	g_rmdir(dir);
}

/* A FIFO nobody reads: refused at once, not waited on. */
static void
test_fifo_without_reader(void)
{
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "fifo.png", NULL);
	gboolean ok = TRUE;

	g_assert_cmpint(mkfifo(path, 0600), ==, 0);
	g_assert_true(save_with_deadline(path, &ok));
	g_assert_false(ok);

	g_unlink(path);
	g_rmdir(dir);
}

/* A FIFO somebody reads: refused too -- not a regular file. */
static void
test_fifo_with_reader(void)
{
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "fifo.png", NULL);
	gboolean ok = TRUE;
	gchar buf[16];
	gint rfd;

	g_assert_cmpint(mkfifo(path, 0600), ==, 0);
	rfd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	g_assert_cmpint(rfd, >=, 0);
	g_assert_true(save_with_deadline(path, &ok));
	g_assert_false(ok);
	/* And nothing was handed to the reader. */
	g_assert_cmpint(read(rfd, buf, sizeof buf), <=, 0);
	close(rfd);

	g_unlink(path);
	g_rmdir(dir);
}

/* A symlink at the path: refused, and its target left alone. */
static void
test_symlink(void)
{
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "link.png", NULL);
	g_autofree gchar *target = g_build_filename(dir, "victim", NULL);
	g_autofree gchar *data = NULL;
	gboolean ok = TRUE;

	g_assert_true(g_file_set_contents(target, "keep me", -1, NULL));
	g_assert_cmpint(symlink(target, path), ==, 0);
	g_assert_true(save_with_deadline(path, &ok));
	g_assert_false(ok);
	g_assert_true(g_file_get_contents(target, &data, NULL, NULL));
	g_assert_cmpstr(data, ==, "keep me");

	g_unlink(path);
	g_unlink(target);
	g_rmdir(dir);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/save-png/regular-file", test_regular_file);
	g_test_add_func("/save-png/fifo-without-reader",
	                test_fifo_without_reader);
	g_test_add_func("/save-png/fifo-with-reader", test_fifo_with_reader);
	g_test_add_func("/save-png/symlink", test_symlink);

	return g_test_run();
}
