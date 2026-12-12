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

/**
 * GowlModuleRecording:
 *
 * A compositor module that records screen content to video files
 * by piping raw frames to an ffmpeg subprocess.  Supports the same
 * four selection modes as the screenshot module:
 *
 *   - desktop:  record the current (or named) monitor
 *   - window:   record a specific client surface
 *   - area:     record a fixed rectangular region
 *   - all:      record all monitors stitched
 *
 * For area mode, the region coordinates must be supplied by the
 * caller (typically obtained from the screenshot module's
 * interactive area selection).
 *
 * Configuration (YAML):
 *   modules:
 *     recording:
 *       enabled: false
 *       save-directory: ~/Videos/Recordings
 *       framerate: 30
 *       codec: libx264
 *       crf: 23
 *       container: mp4
 *
 * NOTHING HERE WAITS ON FFMPEG.  Frames are captured on the compositor
 * thread (that is where the renderer is) and handed to a writer thread
 * through a small bounded queue; when ffmpeg falls behind -- a 4K
 * stream, a full disk, a stopped process -- the queue fills and frames
 * are DROPPED (counted, and reported when the recording stops) rather
 * than the desktop freezing in write().  See RecWriter.
 *
 * ffmpeg's stderr goes to $XDG_STATE_HOME/gowl/recording.log (or
 * $XDG_RUNTIME_DIR/gowl/recording.log), opened O_NOFOLLOW: never a
 * fixed name in the shared /tmp, where anyone could plant a symlink.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-recording"

#include <glib-object.h>
#include <gio/gio.h>
#include <gmodule.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

#include "gowl-enums.h"
#include "module/gowl-module.h"
#include "module/gowl-module-manager.h"
#include "interfaces/gowl-recording-provider.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-shutdown-handler.h"
#include "core/gowl-compositor.h"
#include "core/gowl-client.h"
#include "core/gowl-monitor.h"

/* ----------------------------------------------------------------
 * Module type declaration
 * ---------------------------------------------------------------- */

#define GOWL_TYPE_MODULE_RECORDING (gowl_module_recording_get_type())

G_DECLARE_FINAL_TYPE(GowlModuleRecording, gowl_module_recording,
                     GOWL, MODULE_RECORDING, GowlModule)

struct _GowlModuleRecording {
	GowlModule  parent_instance;

	/* Borrowed references */
	GowlCompositor *compositor;

	/* Recording state */
	gboolean    recording;
	GPid        ffmpeg_pid;
	GPid        ffmpeg_pid_to_reap;   /* pid handed off to finalize */
	gint64      stopped_us;           /* when do_stop() ran, 0 never */
	struct _RecWriter *writer;     /* owns ffmpeg's stdin; see RecWriter */
	guint64     frames_dropped;    /* this recording's, for the stop line */
	gulong      frame_rendered_id; /* signal handler id */
	gulong      client_removed_id; /* window mode: the window going away */
	gulong      monitor_removed_id; /* desktop mode: the output going away */
	gint        frame_w;           /* the size ffmpeg was told, fixed */
	gint        frame_h;
	gint64      last_frame_us;     /* for FPS throttling */
	gint64      frame_interval_us;

	/* Capture parameters (fixed for duration of recording) */
	GowlCaptureMode mode;
	gchar      *output_name;     /* for desktop mode */
	GowlClient *target_client;   /* window mode: a WEAK pointer */
	gint        region_x;        /* for area mode */
	gint        region_y;
	gint        region_w;
	gint        region_h;

	/* Output */
	gchar      *output_path;
	gint64      start_time_us;  /* g_get_real_time() microseconds */

	/* Configuration */
	gchar      *save_directory;
	gchar      *filename_format;
	gint        framerate;
	gchar      *codec;
	gint        crf;
	gchar      *container;
	gchar      *ffmpeg_path;
	gchar      *pixel_format;
};

/* Signal IDs */
enum {
	SIGNAL_RECORDING_STARTED,
	SIGNAL_RECORDING_STOPPED,
	SIGNAL_RECORDING_ERROR,
	SIGNAL_FRAME_DROPPED,
	N_SIGNALS
};

static guint recording_signals[N_SIGNALS] = { 0, };

/* ----------------------------------------------------------------
 * Interface forward declarations
 * ---------------------------------------------------------------- */

static void recording_provider_init  (GowlRecordingProviderInterface *iface);
static void recording_startup_init   (GowlStartupHandlerInterface *iface);
static void recording_shutdown_init  (GowlShutdownHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleRecording, gowl_module_recording,
    GOWL_TYPE_MODULE,
    G_IMPLEMENT_INTERFACE(GOWL_TYPE_RECORDING_PROVIDER, recording_provider_init)
    G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER, recording_startup_init)
    G_IMPLEMENT_INTERFACE(GOWL_TYPE_SHUTDOWN_HANDLER, recording_shutdown_init))

/* ----------------------------------------------------------------
 * Helpers
 * ---------------------------------------------------------------- */

/*
 * expand_path:
 *
 * A leading "~" or "~/" becomes the home directory; nothing else in
 * @path is touched.  This was wordexp(), which field-splits: a path
 * with a space in it ("~/My Videos/a.mp4") came back as its first word
 * ("~/My") and the recording went there, and a path that expanded to
 * no words at all handed ffmpeg a NULL in the middle of its argv.  A
 * file name is not a shell word.
 */
static gchar *
expand_path(const gchar *path)
{
	if (path == NULL)
		return g_strdup("");
	if (path[0] == '~' && (path[1] == '\0' || path[1] == '/'))
		return g_build_filename(g_get_home_dir(), path + 1, NULL);
	return g_strdup(path);
}

static gchar *
generate_filename(GowlModuleRecording *self)
{
	g_autofree gchar *dir = NULL;
	gchar timebuf[64];
	time_t t;
	struct tm tm;

	dir = expand_path(self->save_directory);
	g_mkdir_with_parents(dir, 0755);

	t = time(NULL);
	localtime_r(&t, &tm);
	strftime(timebuf, sizeof(timebuf), self->filename_format, &tm);

	return g_strdup_printf("%s/%s.%s", dir, timebuf, self->container);
}

/* ----------------------------------------------------------------
 * The writer: ffmpeg's stdin, off the compositor thread
 * ---------------------------------------------------------------- */

/**
 * GOWL_RECORDING_QUEUE_MAX_BYTES:
 *
 * How much captured video may wait for ffmpeg.  A frame that would take
 * the queue past this is dropped -- except into an empty queue, so a
 * frame bigger than the whole budget (several 4K outputs stitched) is
 * still written, one at a time.
 */
#define GOWL_RECORDING_QUEUE_MAX_BYTES ((gsize)96 * 1024 * 1024)

/**
 * GOWL_RECORDING_QUEUE_MAX_FRAMES:
 *
 * And at most this many frames, whatever their size: latency, not just
 * memory.
 */
#define GOWL_RECORDING_QUEUE_MAX_FRAMES (8)

/*
 * RecWriter:
 *
 * The one thing that writes to ffmpeg.  The compositor thread captures
 * a frame and calls rec_writer_push(), which never blocks: the frame is
 * queued, or -- the queue being full because ffmpeg is not keeping up
 * -- dropped and counted.  The writer thread pops frames and writes
 * them with ordinary blocking writes, which is where a slow ffmpeg is
 * now allowed to make something wait.
 *
 * This replaced a blocking write() loop on the compositor thread, under
 * cmacs's gowl lock: a stalled ffmpeg (a 4K stream at 30 fps, a full
 * disk, a SIGSTOP) froze the whole desktop until it caught up, or for
 * good.
 *
 * Reference counted, because each side lets go on its own schedule:
 * the module drops its reference when the recording stops, without
 * waiting for the thread (which may be inside a write() that only
 * ffmpeg's exit will end); the thread drops its own when it has written
 * what was queued, closed the pipe -- that close is ffmpeg's end of
 * input -- and finished.
 */
typedef struct _RecWriter {
	gint      ref_count;     /* atomic */
	GMutex    lock;
	GCond     cond;
	GQueue    frames;        /* GBytes*, under lock */
	gsize     queued_bytes;  /* under lock */
	gboolean  closing;       /* under lock: no more frames are coming */
	gboolean  dead;          /* under lock: a write failed, refuse frames */
	gint      fd;            /* the writer thread's alone once started */
	gint      error;         /* errno of the failed write, 0; atomic */
} RecWriter;

typedef enum {
	REC_PUSH_QUEUED,
	REC_PUSH_DROPPED,
	REC_PUSH_FAILED
} RecPushResult;

static RecWriter *
rec_writer_ref(RecWriter *w)
{
	g_atomic_int_inc(&w->ref_count);
	return w;
}

static void
rec_writer_unref(RecWriter *w)
{
	if (w == NULL || !g_atomic_int_dec_and_test(&w->ref_count))
		return;
	g_queue_clear_full(&w->frames, (GDestroyNotify)g_bytes_unref);
	g_mutex_clear(&w->lock);
	g_cond_clear(&w->cond);
	if (w->fd >= 0)
		close(w->fd);
	g_free(w);
}

/* Writes all of @len bytes, retrying on EINTR.  Returns 0 or an errno. */
static gint
rec_write_all(gint fd, const guint8 *data, gsize len)
{
	gsize off = 0;
	ssize_t n;

	while (off < len) {
		n = write(fd, data + off, len - off);
		if (n > 0) {
			off += (gsize)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return n < 0 ? errno : EIO;
	}
	return 0;
}

static gpointer
rec_writer_thread(gpointer data)
{
	RecWriter *w = (RecWriter *)data;
	sigset_t pipe_set;
	GBytes *frame;
	gint err;

	/* A write to an ffmpeg that has exited raises SIGPIPE, directed at
	 * this thread.  Blocked here, the write fails with EPIPE instead of
	 * the signal killing a standalone gowl (which does not ignore it, as
	 * Emacs does). */
	sigemptyset(&pipe_set);
	sigaddset(&pipe_set, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &pipe_set, NULL);

	for (;;) {
		g_mutex_lock(&w->lock);
		while (g_queue_is_empty(&w->frames) && !w->closing)
			g_cond_wait(&w->cond, &w->lock);
		frame = g_queue_pop_head(&w->frames);
		if (frame != NULL)
			w->queued_bytes -= g_bytes_get_size(frame);
		g_mutex_unlock(&w->lock);
		if (frame == NULL)
			break;          /* closing, and everything written */

		{
			gsize size;
			const guint8 *pixels = g_bytes_get_data(frame, &size);

			err = rec_write_all(w->fd, pixels, size);
		}
		g_bytes_unref(frame);
		if (err != 0) {
			/* Told to the compositor thread through the atomic, on
			 * its next frame: it is the one that may stop a
			 * recording and emit signals. */
			g_mutex_lock(&w->lock);
			w->dead = TRUE;
			g_queue_clear_full(&w->frames,
			                   (GDestroyNotify)g_bytes_unref);
			w->queued_bytes = 0;
			g_mutex_unlock(&w->lock);
			g_atomic_int_set(&w->error, err);
			break;
		}
	}

	/* ffmpeg's end of input. */
	close(w->fd);
	w->fd = -1;
	rec_writer_unref(w);
	return NULL;
}

/*
 * rec_writer_new:
 * @fd: (transfer full): ffmpeg's stdin
 *
 * Starts the writer thread.  On failure @fd is closed.
 *
 * Returns: (transfer full) (nullable): the writer
 */
static RecWriter *
rec_writer_new(gint fd, GError **error)
{
	RecWriter *w;
	GThread *thread;

	w = g_new0(RecWriter, 1);
	w->ref_count = 1;
	g_mutex_init(&w->lock);
	g_cond_init(&w->cond);
	g_queue_init(&w->frames);
	w->fd = fd;

	thread = g_thread_try_new("gowl-recording", rec_writer_thread,
	                          rec_writer_ref(w), error);
	if (thread == NULL) {
		g_atomic_int_dec_and_test(&w->ref_count);  /* the thread's */
		rec_writer_unref(w);                       /* closes @fd */
		return NULL;
	}
	g_thread_unref(thread);  /* detached: it lets go of @w itself */
	return w;
}

/* Queues @frame (taking it) unless that would overfill the queue.
 * Never blocks: this runs on the compositor thread. */
static RecPushResult
rec_writer_push(RecWriter *w, GBytes *frame)
{
	gsize size = g_bytes_get_size(frame);
	RecPushResult result;

	g_mutex_lock(&w->lock);
	if (w->dead || w->closing) {
		result = REC_PUSH_FAILED;
	} else if (w->frames.length > 0
	           && (w->frames.length >= GOWL_RECORDING_QUEUE_MAX_FRAMES
	               || w->queued_bytes + size
	                  > GOWL_RECORDING_QUEUE_MAX_BYTES)) {
		result = REC_PUSH_DROPPED;
	} else {
		g_queue_push_tail(&w->frames, frame);
		w->queued_bytes += size;
		frame = NULL;
		g_cond_signal(&w->cond);
		result = REC_PUSH_QUEUED;
	}
	g_mutex_unlock(&w->lock);
	if (frame != NULL)
		g_bytes_unref(frame);
	return result;
}

/* No more frames: the thread writes what is queued, closes the pipe and
 * exits on its own.  Drops the caller's reference; never waits. */
static void
rec_writer_close(RecWriter *w)
{
	g_mutex_lock(&w->lock);
	w->closing = TRUE;
	g_cond_signal(&w->cond);
	g_mutex_unlock(&w->lock);
	rec_writer_unref(w);
}

/* ----------------------------------------------------------------
 * Reaping without the caller: an ffmpeg that stopped by itself
 * ---------------------------------------------------------------- */

/*
 * How a stopped ffmpeg is let finish.  A stop closes nothing but
 * ffmpeg's input: the writer thread writes every frame still queued,
 * then closes the pipe, and ffmpeg ends at that end of input, having
 * encoded all of it.  Only an ffmpeg that has not exited by
 * REC_EOF_GRACE_US is told to (SIGINT), then made to (SIGTERM at
 * REC_TERM_AFTER_US, SIGKILL at REC_KILL_AFTER_US, all from the stop).
 *
 * The stop used to send SIGINT at once, and ffmpeg quit with the frames
 * still in the queue and the pipe unread: the last seconds of every
 * recording whose encoder was behind (a 4K screen, a slow disk) were
 * lost.  The non-blocking reaper's TERM at half a second made it worse.
 */
#define REC_EOF_GRACE_US  (10 * G_USEC_PER_SEC)
#define REC_TERM_AFTER_US (12 * G_USEC_PER_SEC)
#define REC_KILL_AFTER_US (13 * G_USEC_PER_SEC)

/*
 * RecReaper:
 *
 * Normally the caller that stops a recording also calls the provider's
 * finalize, off the compositor's lock, which waits for ffmpeg (cmacs
 * does).  A recording that ends by itself -- the recorded window
 * closed, ffmpeg's pipe broke -- or one stopped from the compositor
 * thread (finalize_later) has no such caller, so its ffmpeg is reaped
 * here instead, on the compositor's event loop and without ever
 * waiting: poll every 50 ms, escalating on the schedule above.  The pid
 * is handed over whole (ffmpeg_pid_to_reap is cleared), so a later
 * finalize cannot wait on it twice.
 */
typedef struct {
	GPid                    pid;
	gint64                  started_us;
	guint                   stage;    /* 0 none, 1 INT, 2 TERM, 3 KILL */
	struct wl_event_source *timer;
	/* For ::recording-finished: who to tell (weak: the module may go
	 * first) and what. */
	GWeakRef                module;
	gchar                  *path;
	guint64                 dropped;
} RecReaper;

static int
rec_reaper_tick(void *data)
{
	RecReaper *r = (RecReaper *)data;
	gint64 waited_us;
	gint status;
	pid_t got;

	got = waitpid(r->pid, &status, WNOHANG);
	if (got == r->pid || (got < 0 && errno != EINTR)) {
		GObject *module;
		gboolean success;
		gint code;

		/* Reaped -- or not ours to reap (ECHILD: an embedder's SIGCHLD
		 * handler took it, and only the schedule says how it went). */
		if (got == r->pid && WIFEXITED(status))
			code = WEXITSTATUS(status);
		else if (got == r->pid && WIFSIGNALED(status))
			code = -WTERMSIG(status);
		else
			code = -1;
		success = r->stage == 0
		          && (got != r->pid || (WIFEXITED(status) && code == 0));
		wl_event_source_remove(r->timer);
		g_spawn_close_pid(r->pid);
		module = g_weak_ref_get(&r->module);
		if (module != NULL) {
			g_signal_emit_by_name(module, "recording-finished",
			                      r->path, success, code, r->dropped);
			g_object_unref(module);
		}
		g_weak_ref_clear(&r->module);
		g_free(r->path);
		g_free(r);
		return 0;
	}
	waited_us = g_get_monotonic_time() - r->started_us;
	if (r->stage == 0 && waited_us > REC_EOF_GRACE_US) {
		kill(r->pid, SIGINT);
		r->stage = 1;
	} else if (r->stage == 1 && waited_us > REC_TERM_AFTER_US) {
		kill(r->pid, SIGTERM);
		r->stage = 2;
	} else if (r->stage == 2 && waited_us > REC_KILL_AFTER_US) {
		kill(r->pid, SIGKILL);
		r->stage = 3;
	}
	wl_event_source_timer_update(r->timer, 50);
	return 0;
}

static void
rec_reap_later(GowlModuleRecording *self)
{
	struct wl_event_loop *loop;
	RecReaper *r;

	if (self->ffmpeg_pid_to_reap <= 0 || self->compositor == NULL)
		return;
	loop = gowl_compositor_get_event_loop(self->compositor);
	if (loop == NULL)
		return;
	r = g_new0(RecReaper, 1);
	g_weak_ref_init(&r->module, self);
	r->path = g_strdup(self->output_path);
	r->dropped = self->frames_dropped;
	r->pid = self->ffmpeg_pid_to_reap;
	/* From the stop, not from now: a finalize_later some time after
	 * the stop does not extend the grace. */
	r->started_us = self->stopped_us > 0 ? self->stopped_us
	                                     : g_get_monotonic_time();
	r->timer = wl_event_loop_add_timer(loop, rec_reaper_tick, r);
	if (r->timer == NULL) {
		g_weak_ref_clear(&r->module);
		g_free(r->path);
		g_free(r);
		return;
	}
	self->ffmpeg_pid_to_reap = 0;
	wl_event_source_timer_update(r->timer, 50);
}

/* ----------------------------------------------------------------
 * Frame capture: signal handler (runs on compositor dispatch thread)
 * ---------------------------------------------------------------- */

static gboolean do_stop(GowlModuleRecording *self, gchar **out_path,
                        GError **error);

/*
 * recording_end_early:
 * @self: the module
 * @why: what happened, for the log, the toast and #recording-error
 *
 * Stops a recording nobody asked to stop, and says so: in the log, as
 * a toast, and as #GowlModuleRecording::recording-error after the usual
 * #recording-stopped.  Its ffmpeg is reaped on the event loop, since no
 * caller will finalize it.
 */
static void
recording_end_early(GowlModuleRecording *self, const gchar *why)
{
	g_autofree gchar *toast = NULL;

	if (!self->recording)
		return;
	g_message("recording: %s; stopping the recording", why);
	do_stop(self, NULL, NULL);
	rec_reap_later(self);
	if (self->compositor != NULL) {
		toast = g_strdup_printf("Recording stopped: %s", why);
		g_signal_emit_by_name(self->compositor, "toast-requested",
		    gowl_compositor_get_selected_monitor(self->compositor),
		    toast);
	}
	g_signal_emit(self, recording_signals[SIGNAL_RECORDING_ERROR], 0, why);
}

/* Window mode: the recorded window is going away.  The pointer to it is
 * weak, so this only has to stop the recording -- which it must, or the
 * next frame would capture a window that is no longer there. */
static void
on_client_removed(GowlCompositor *compositor, GObject *client,
                  gpointer user_data)
{
	GowlModuleRecording *self = GOWL_MODULE_RECORDING(user_data);

	(void)compositor;
	if (self->mode == GOWL_CAPTURE_MODE_WINDOW
	    && client != NULL && client == (GObject *)self->target_client)
		recording_end_early(self, "the recorded window closed");
}

/* Desktop mode: the recorded output is going away.  Without this the
 * recording ran on with no frames at all (the capture of a gone output
 * is NULL, skipped in silence) and the indicator said it was still
 * recording until stopped by hand. */
static void
on_monitor_removed(GowlCompositor *compositor, GObject *monitor,
                   gpointer user_data)
{
	GowlModuleRecording *self = GOWL_MODULE_RECORDING(user_data);

	(void)compositor;
	if (self->mode == GOWL_CAPTURE_MODE_DESKTOP && monitor != NULL
	    && self->output_name != NULL
	    && g_strcmp0(gowl_monitor_get_name(GOWL_MONITOR(monitor)),
	                 self->output_name) == 0)
		recording_end_early(self, "the recorded output is gone");
}

/*
 * recording_fit_frame:
 *
 * ffmpeg is told the frame size once and reads raw bytes against it
 * for the rest of the stream, so a frame of any other size shears
 * every frame after it.  Sizes do change mid-recording -- a recorded
 * window re-tiled or resized, an output's mode, scale or rotation
 * changed, a monitor plugged in while recording all of them -- so a
 * frame of another size is cropped or padded (black) to the size
 * ffmpeg expects, anchored at its top-left corner.
 *
 * Returns: (transfer full): @frame itself when it already fits, else
 *   a new frame of the fixed size; @frame is consumed either way
 */
static GBytes *
recording_fit_frame(GowlModuleRecording *self, GBytes *frame,
                    gint w, gint h)
{
	const guint8 *src;
	guint8 *dst;
	gsize size, row;
	gint y, copy_w, copy_h;

	src = g_bytes_get_data(frame, &size);
	if (w == self->frame_w && h == self->frame_h
	    && size == (gsize)w * 4 * (gsize)h)
		return frame;

	row = (gsize)self->frame_w * 4;
	dst = g_malloc0(row * (gsize)self->frame_h);
	copy_w = MIN(w, self->frame_w);
	copy_h = MIN(h, self->frame_h);
	/* Frames are packed ARGB8888; one that is not (it would have to
	 * be smaller than it says) contributes nothing rather than an
	 * over-read. */
	if (copy_w > 0 && copy_h > 0 && size >= (gsize)w * 4 * (gsize)h)
		for (y = 0; y < copy_h; y++)
			memcpy(dst + (gsize)y * row,
			       src + (gsize)y * (gsize)w * 4,
			       (gsize)copy_w * 4);
	g_bytes_unref(frame);
	return g_bytes_new_take(dst, row * (gsize)self->frame_h);
}

/* Lets go of the recorded window and output: the window's weak pointer
 * and the handlers that watch either go away. */
static void
recording_forget_target(GowlModuleRecording *self)
{
	if (self->client_removed_id != 0 && self->compositor != NULL)
		g_signal_handler_disconnect(self->compositor,
		                            self->client_removed_id);
	self->client_removed_id = 0;
	if (self->monitor_removed_id != 0 && self->compositor != NULL)
		g_signal_handler_disconnect(self->compositor,
		                            self->monitor_removed_id);
	self->monitor_removed_id = 0;
	if (self->target_client != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->target_client),
		                             (gpointer *)&self->target_client);
	self->target_client = NULL;
}

static void
on_frame_rendered(GowlCompositor *compositor, GObject *monitor,
                  gpointer user_data)
{
	GowlModuleRecording *self = GOWL_MODULE_RECORDING(user_data);
	GBytes *frame = NULL;
	gint w, h;
	gint err;
	gint64 now_us;
	struct wlr_output *output;

	(void)compositor;

	if (!self->recording || self->writer == NULL)
		return;

	/* The writer could not write: ffmpeg exited or its pipe broke. */
	err = g_atomic_int_get(&self->writer->error);
	if (err != 0) {
		g_autofree gchar *why = g_strdup_printf("writing to ffmpeg "
			"failed: %s", g_strerror(err));

		recording_end_early(self, why);
		return;
	}

	/* The compositor draws an output only when something on it changed,
	 * so an unchanging screen sends no frames -- and ffmpeg reads a
	 * fixed frame rate, so a stretch of it standing still would drop out
	 * of the video's timeline.  Ask for this output's next frame, before
	 * the throttle below: returning first would end the stream on the
	 * first frame it skips. */
	output = gowl_monitor_get_wlr_output(GOWL_MONITOR(monitor));
	if (output != NULL)
		wlr_output_schedule_frame(output);

	/* FPS throttle: skip if last capture was too recent */
	now_us = g_get_monotonic_time();
	if (self->last_frame_us > 0 &&
	    (now_us - self->last_frame_us) < self->frame_interval_us)
		return;
	self->last_frame_us = now_us;

	/* Capture frame based on mode */
	switch (self->mode) {
	case GOWL_CAPTURE_MODE_DESKTOP:
		frame = gowl_compositor_screenshot_output(self->compositor,
		            self->output_name, &w, &h, NULL);
		break;
	case GOWL_CAPTURE_MODE_WINDOW:
		/* Gone without an unmap we heard of: the weak pointer is all
		 * that is left to say so. */
		if (self->target_client == NULL) {
			recording_end_early(self, "the recorded window is gone");
			return;
		}
		frame = gowl_compositor_screenshot_client(self->compositor,
		            self->target_client, &w, &h, NULL);
		break;
	case GOWL_CAPTURE_MODE_AREA:
		frame = gowl_compositor_screenshot_region(self->compositor,
		            NULL,
		            self->region_x, self->region_y,
		            self->region_w, self->region_h,
		            &w, &h, NULL);
		break;
	case GOWL_CAPTURE_MODE_ALL:
		frame = gowl_compositor_screenshot_all(self->compositor,
		            &w, &h, NULL);
		break;
	}

	if (frame == NULL)
		return;
	frame = recording_fit_frame(self, frame, w, h);

	/* Into the writer's queue, never a write() here. */
	if (rec_writer_push(self->writer, frame) == REC_PUSH_DROPPED) {
		self->frames_dropped++;
		g_signal_emit(self, recording_signals[SIGNAL_FRAME_DROPPED], 0);
	}
}

/* ----------------------------------------------------------------
 * ffmpeg's log, and the child setup
 * ---------------------------------------------------------------- */

/*
 * recording_open_log:
 *
 * Opens (truncating) recording.log in $XDG_STATE_HOME/gowl, else in
 * $XDG_RUNTIME_DIR/gowl.  It used to be /tmp/gowl-recording.log, opened
 * with O_CREAT|O_TRUNC and following symlinks: in a shared /tmp anyone
 * could point that name at a file of yours and have each recording
 * truncate it (CWE-59).  The directories are the user's own (0700),
 * and O_NOFOLLOW refuses a symlink planted at the name anyway.  Opened
 * here, in the parent, O_CLOEXEC; the child only dup2()s it, which is
 * all a fork child may safely do before exec.
 *
 * Returns: the fd, or -1 (ffmpeg's stderr then goes where gowl's does)
 */
static gint
recording_open_log(void)
{
	const gchar *bases[2];
	guint i;

	bases[0] = g_get_user_state_dir();
	bases[1] = g_get_user_runtime_dir();
	for (i = 0; i < G_N_ELEMENTS(bases); i++) {
		g_autofree gchar *dir = NULL;
		g_autofree gchar *path = NULL;
		gint fd;

		if (bases[i] == NULL || bases[i][0] == '\0')
			continue;
		dir = g_build_filename(bases[i], "gowl", NULL);
		if (g_mkdir_with_parents(dir, 0700) != 0)
			continue;
		path = g_build_filename(dir, "recording.log", NULL);
		fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW
		          | O_CLOEXEC, 0600);
		if (fd >= 0)
			return fd;
		g_debug("recording: cannot open %s: %s", path,
		        g_strerror(errno));
	}
	return -1;
}

static void
recording_child_setup(gpointer user_data)
{
	gint log_fd = GPOINTER_TO_INT(user_data);

	/* Restore default signal dispositions so ffmpeg behaves normally.
	 * Emacs sets SIGPIPE to SIG_IGN and SIGCHLD to a handler; children
	 * inherit these.  ffmpeg needs the defaults. */
	signal(SIGPIPE, SIG_DFL);
	signal(SIGCHLD, SIG_DFL);
	signal(SIGINT,  SIG_DFL);
	signal(SIGQUIT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);

	/* stderr into the log the parent opened (dup2 clears CLOEXEC on
	 * the copy, so ffmpeg keeps it across exec). */
	if (log_fd >= 0)
		dup2(log_fd, STDERR_FILENO);
}

/* ----------------------------------------------------------------
 * Start / stop recording
 * ---------------------------------------------------------------- */

static gboolean
do_start(GowlModuleRecording *self,
         GowlCaptureMode      mode,
         const gchar         *output_name,
         gpointer             client,
         gint                 region_x,
         gint                 region_y,
         gint                 region_w,
         gint                 region_h,
         const gchar         *output_path,
         GError             **error)
{
	GBytes *probe;
	gint pw, ph;
	gchar size_str[32];
	gchar fps_str[16];
	gchar crf_str[16];
	gint stdin_fd;
	gint log_fd;
	gchar *argv[32];
	gint argc;
	gboolean ok;

	if (self->recording) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
		                    "A recording is already in progress");
		return FALSE;
	}

	if (self->compositor == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
		                    "Compositor not available");
		return FALSE;
	}

	/* Store capture params.  A desktop recording with no output named
	 * records the output focused NOW: the name is resolved once, here.
	 * Left NULL it meant "the focused monitor" at every frame, so the
	 * video jumped from screen to screen as focus moved (and sheared
	 * when the two differed in size). */
	self->mode = mode;
	g_free(self->output_name);
	if (mode == GOWL_CAPTURE_MODE_DESKTOP
	    && (output_name == NULL || output_name[0] == '\0')) {
		GowlMonitor *sel;

		sel = gowl_compositor_get_selected_monitor(self->compositor);
		output_name = sel != NULL ? gowl_monitor_get_name(sel) : NULL;
		if (output_name == NULL) {
			self->output_name = NULL;
			g_set_error_literal(error, G_IO_ERROR,
			                    G_IO_ERROR_NOT_FOUND,
			                    "No output to record");
			return FALSE;
		}
	}
	self->output_name = g_strdup(output_name);
	output_name = self->output_name;
	/* Weak: a window closing mid-recording clears it rather than
	 * leaving the next frame to capture freed memory. */
	recording_forget_target(self);
	self->target_client = client ? GOWL_CLIENT(client) : NULL;
	if (self->target_client != NULL)
		g_object_add_weak_pointer(G_OBJECT(self->target_client),
		                          (gpointer *)&self->target_client);
	self->region_x = region_x;
	self->region_y = region_y;
	self->region_w = region_w;
	self->region_h = region_h;

	/* Probe frame dimensions */
	switch (mode) {
	case GOWL_CAPTURE_MODE_DESKTOP:
		probe = gowl_compositor_screenshot_output(self->compositor,
		            output_name, &pw, &ph, error);
		break;
	case GOWL_CAPTURE_MODE_WINDOW:
		if (self->target_client != NULL) {
			probe = gowl_compositor_screenshot_client(
			            self->compositor,
			            self->target_client, &pw, &ph, error);
		} else {
			g_set_error_literal(error, G_IO_ERROR,
			    G_IO_ERROR_INVALID_ARGUMENT,
			    "No client specified for window recording");
			return FALSE;
		}
		break;
	case GOWL_CAPTURE_MODE_AREA:
		/*
		 * The selection is in layout coordinates and the frames
		 * come back in the monitor's device pixels, so on a scaled
		 * output a 400x300 drag is an 800x600 frame.  ffmpeg is
		 * told the size once, up front, and then reads raw bytes
		 * against it forever: guessing it from the selection tore
		 * every frame of the video diagonally.  So probe for real,
		 * exactly as the other modes do, and believe the answer.
		 */
		if (region_w <= 0 || region_h <= 0) {
			g_set_error_literal(error, G_IO_ERROR,
			    G_IO_ERROR_INVALID_ARGUMENT,
			    "Invalid region dimensions");
			recording_forget_target(self);
			return FALSE;
		}
		probe = gowl_compositor_screenshot_region(self->compositor,
		            NULL, region_x, region_y, region_w, region_h,
		            &pw, &ph, error);
		break;
	case GOWL_CAPTURE_MODE_ALL:
		probe = gowl_compositor_screenshot_all(self->compositor,
		            &pw, &ph, error);
		break;
	default:
		g_set_error_literal(error, G_IO_ERROR,
		    G_IO_ERROR_INVALID_ARGUMENT, "Unknown capture mode");
		recording_forget_target(self);
		return FALSE;
	}

	if (probe == NULL) {
		recording_forget_target(self);
		return FALSE;
	}
	g_bytes_unref(probe);
	self->frame_w = pw;
	self->frame_h = ph;

	/* Generate output path */
	if (output_path != NULL && output_path[0] != '\0') {
		g_free(self->output_path);
		self->output_path = expand_path(output_path);
		/* Ensure parent directory exists */
		{
			g_autofree gchar *dir = g_path_get_dirname(self->output_path);
			g_mkdir_with_parents(dir, 0755);
		}
	} else {
		g_free(self->output_path);
		self->output_path = generate_filename(self);
	}

	/* Build ffmpeg command line */
	g_snprintf(size_str, sizeof(size_str), "%dx%d", pw, ph);
	g_snprintf(fps_str, sizeof(fps_str), "%d", self->framerate);
	g_snprintf(crf_str, sizeof(crf_str), "%d", self->crf);

	argc = 0;
	argv[argc++] = self->ffmpeg_path;
	argv[argc++] = "-y";
	argv[argc++] = "-f";
	argv[argc++] = "rawvideo";
	argv[argc++] = "-pixel_format";
	argv[argc++] = "bgra";
	argv[argc++] = "-video_size";
	argv[argc++] = size_str;
	argv[argc++] = "-framerate";
	argv[argc++] = fps_str;
	argv[argc++] = "-i";
	argv[argc++] = "pipe:0";
	argv[argc++] = "-c:v";
	argv[argc++] = self->codec;
	/* ultrafast + zerolatency: libx264 outputs frames immediately
	 * (no lookahead, no B-frames), encoding is faster than realtime.
	 * Without these, libx264 buffers 40+ frames before outputting
	 * anything, so short recordings never flush any data. */
	argv[argc++] = "-preset";
	argv[argc++] = "ultrafast";
	argv[argc++] = "-tune";
	argv[argc++] = "zerolatency";
	/* Force keyframes every 1 second (30 frames at 30fps) so
	 * fragmented MP4 flushes a new fragment every second. */
	argv[argc++] = "-g";
	argv[argc++] = fps_str;  /* keyframe interval = framerate */
	argv[argc++] = "-crf";
	argv[argc++] = crf_str;
	argv[argc++] = "-pix_fmt";
	argv[argc++] = self->pixel_format;
	/* Fragmented MP4: write moov atom at start, each keyframe
	 * starts a new fragment (mdat/moof pair).  File is playable
	 * and current even if ffmpeg is killed abruptly. */
	argv[argc++] = "-movflags";
	argv[argc++] = "+frag_keyframe+empty_moov+default_base_moof";
	argv[argc++] = self->output_path;
	argv[argc] = NULL;

	/* Spawn ffmpeg, its stderr into recording.log (recording_open_log). */
	{
		g_autofree gchar *dup_argv_str = g_strjoinv(" ", argv);
		g_message("recording: spawn cmd: %s", dup_argv_str);
	}
	log_fd = recording_open_log();
	ok = g_spawn_async_with_pipes(
	         NULL, argv, NULL,
	         G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD
	             | G_SPAWN_STDOUT_TO_DEV_NULL,
	         recording_child_setup, GINT_TO_POINTER(log_fd),
	         &self->ffmpeg_pid,
	         &stdin_fd,
	         NULL, NULL,
	         error);
	if (log_fd >= 0)
		close(log_fd);

	if (!ok) {
		recording_forget_target(self);
		return FALSE;
	}

	/* The pipe stays blocking: only the writer thread writes to it, and
	 * that thread is allowed to wait.  A bigger pipe buffer still helps
	 * it ride out ffmpeg's hiccups without the queue filling.
	 * F_SETPIPE_SZ is Linux-only; FreeBSD pipes grow on demand
	 * (kern.ipc.maxpipekva), so there is nothing to ask for there. */
#ifdef F_SETPIPE_SZ
	{
		gint desired_sizes[] = {
			16 * 1024 * 1024,
			 8 * 1024 * 1024,
			 4 * 1024 * 1024,
			 2 * 1024 * 1024,
			 1 * 1024 * 1024,
			 0
		};
		gint i;
		for (i = 0; desired_sizes[i] > 0; i++) {
			if (fcntl(stdin_fd, F_SETPIPE_SZ,
			          desired_sizes[i]) >= 0)
				break;
		}
	}
#endif

	self->writer = rec_writer_new(stdin_fd, error);
	if (self->writer == NULL) {
		/* No thread, no recording: ffmpeg gets EOF and is told to go. */
		kill(self->ffmpeg_pid, SIGINT);
		self->ffmpeg_pid_to_reap = self->ffmpeg_pid;
		self->ffmpeg_pid = 0;
		rec_reap_later(self);
		recording_forget_target(self);
		return FALSE;
	}

	self->frames_dropped = 0;
	self->recording = TRUE;
	self->start_time_us = g_get_real_time();
	self->last_frame_us = 0;
	self->frame_interval_us = (gint64)(1000000 / self->framerate);

	/* Connect to compositor's frame-rendered signal, which fires on
	 * the dispatch thread AFTER each monitor renders.  EGL context
	 * is free at that point, so screenshot_output() works correctly. */
	self->frame_rendered_id = g_signal_connect(
	    self->compositor, "frame-rendered",
	    G_CALLBACK(on_frame_rendered), self);
	if (self->target_client != NULL)
		self->client_removed_id = g_signal_connect(
		    self->compositor, "client-removed",
		    G_CALLBACK(on_client_removed), self);
	if (mode == GOWL_CAPTURE_MODE_DESKTOP)
		self->monitor_removed_id = g_signal_connect(
		    self->compositor, "monitor-removed",
		    G_CALLBACK(on_monitor_removed), self);

	/* And start the stream: an unchanging screen sends no frames until
	 * something asks for one, and on_frame_rendered() only asks once it
	 * has had one. */
	{
		GList *l;

		for (l = gowl_compositor_get_monitors(
		         GOWL_COMPOSITOR(self->compositor));
		     l != NULL; l = l->next) {
			struct wlr_output *output;

			output = gowl_monitor_get_wlr_output(
				GOWL_MONITOR(l->data));
			if (output != NULL)
				wlr_output_schedule_frame(output);
		}
	}

	g_signal_emit(self, recording_signals[SIGNAL_RECORDING_STARTED],
	              0, self->output_path);

	g_message("recording: started → %s (%s, %sfps, crf %d)",
	          self->output_path, size_str, fps_str, self->crf);

	return TRUE;
}

static gboolean
do_stop(GowlModuleRecording  *self,
        gchar               **out_path,
        GError              **error)
{
	if (!self->recording && self->frame_rendered_id == 0 &&
	    self->writer == NULL && self->ffmpeg_pid <= 0) {
		/* Already fully stopped and cleaned up */
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
		                    "No recording in progress");
		return FALSE;
	}

	self->recording = FALSE;

	/* Disconnect frame-rendered signal.  Any in-flight callback on
	 * the compositor dispatch thread is protected by cmacs_gowl_mutex
	 * which the caller holds; by the time this returns, no new
	 * callbacks will fire. */
	if (self->frame_rendered_id != 0 && self->compositor != NULL) {
		g_signal_handler_disconnect(self->compositor,
		                            self->frame_rendered_id);
		self->frame_rendered_id = 0;
	}

	recording_forget_target(self);

	/* No more frames.  The writer thread writes what is queued, then
	 * closes ffmpeg's stdin -- its end of input -- and exits; nothing
	 * here waits for it.  (The pipe's write end is CLOEXEC, so no other
	 * child of ours holds it open past that close.) */
	if (self->writer != NULL) {
		rec_writer_close(self->writer);
		self->writer = NULL;
	}

	/* No signal: ffmpeg finishes on the end of its input, after the
	 * writer has handed it every queued frame (see REC_EOF_GRACE_US).
	 * finalize() or the reaper only signals one that has not.  The
	 * fragmented MP4 output keeps the file playable even if it does
	 * come to SIGKILL.  The pid goes to ffmpeg_pid_to_reap so the
	 * caller can wait for ffmpeg after releasing its mutex. */
	self->stopped_us = g_get_monotonic_time();
	self->ffmpeg_pid_to_reap = self->ffmpeg_pid;
	self->ffmpeg_pid = 0;

	g_signal_emit(self, recording_signals[SIGNAL_RECORDING_STOPPED],
	              0, self->output_path);

	if (self->frames_dropped > 0)
		g_message("recording: stopped → %s (%" G_GUINT64_FORMAT
		          " frames dropped: ffmpeg did not keep up)",
		          self->output_path, self->frames_dropped);
	else
		g_message("recording: stopped → %s", self->output_path);

	if (out_path != NULL)
		*out_path = g_strdup(self->output_path);

	return TRUE;
}

/* ----------------------------------------------------------------
 * GowlRecordingProvider interface
 * ---------------------------------------------------------------- */

static gboolean
recording_start(GowlRecordingProvider *provider,
                GowlCaptureMode        mode,
                const gchar           *output_name,
                gpointer               client,
                gint                   region_x,
                gint                   region_y,
                gint                   region_w,
                gint                   region_h,
                const gchar           *output_path,
                GError               **error)
{
	return do_start(GOWL_MODULE_RECORDING(provider),
	                mode, output_name, client,
	                region_x, region_y, region_w, region_h,
	                output_path, error);
}

static gboolean
recording_stop(GowlRecordingProvider  *provider,
               gchar                 **output_path,
               GError                **error)
{
	return do_stop(GOWL_MODULE_RECORDING(provider), output_path, error);
}

static gboolean
recording_is_recording(GowlRecordingProvider *provider)
{
	return GOWL_MODULE_RECORDING(provider)->recording;
}

/*
 * recording_finalize_later:
 *
 * The finalize for a caller on the compositor thread, which must not
 * wait for ffmpeg: the pid stop() handed over goes to the same
 * event-loop reaper a recording that ended by itself uses.  The bar's
 * recorder widget stopped recordings and never finalized them, which
 * left every ffmpeg it stopped as a zombie until the compositor exited.
 */
static void
recording_finalize_later(GowlRecordingProvider *provider)
{
	rec_reap_later(GOWL_MODULE_RECORDING(provider));
}

static void
recording_finalize(GowlRecordingProvider *provider)
{
	GowlModuleRecording *self = GOWL_MODULE_RECORDING(provider);
	GPid pid;
	int status;
	pid_t r;

	/* MUST be called WITHOUT holding cmacs_gowl_mutex — this
	 * function blocks for up to ~13 seconds waiting for ffmpeg
	 * to finalize its output file.  Holding the compositor mutex
	 * during that time deadlocks the dispatch thread. */
	pid = self->ffmpeg_pid_to_reap;
	if (pid <= 0)
		return;
	self->ffmpeg_pid_to_reap = 0;

	/* Wait out the schedule above, from the stop: the end of input
	 * first, then SIGINT, SIGTERM and SIGKILL.  Blocking: this runs off
	 * the compositor's lock (cmacs calls it after releasing it). */
	{
		gint64 since = self->stopped_us > 0 ? self->stopped_us
		                                    : g_get_monotonic_time();
		guint  stage = 0;

		for (;;) {
			gint64 waited = g_get_monotonic_time() - since;

			r = waitpid(pid, &status, WNOHANG);
			if (r > 0)
				goto reaped;
			if (r < 0 && errno != EINTR) {
				g_warning("recording: waitpid failed: %s",
				          g_strerror(errno));
				goto reaped;
			}
			if (stage == 0 && waited > REC_EOF_GRACE_US) {
				kill(pid, SIGINT);
				stage = 1;
			} else if (stage == 1 && waited > REC_TERM_AFTER_US) {
				kill(pid, SIGTERM);
				stage = 2;
			} else if (stage == 2 && waited > REC_KILL_AFTER_US) {
				kill(pid, SIGKILL);
				do {
					r = waitpid(pid, &status, 0);
				} while (r < 0 && errno == EINTR);
				goto reaped;
			}
			g_usleep(50 * 1000);
		}
	}

reaped:
	if (r > 0) {
		if (WIFEXITED(status)) {
			int ec = WEXITSTATUS(status);
			if (ec != 0)
				g_warning("recording: ffmpeg exited with %d",
				          ec);
		} else if (WIFSIGNALED(status) && WTERMSIG(status) == SIGINT) {
			/* Told to, past the grace: still an orderly end. */
			g_debug("recording: ffmpeg stopped by SIGINT");
		} else if (WIFSIGNALED(status)) {
			g_warning("recording: ffmpeg killed by signal %d",
			          WTERMSIG(status));
		}
	}

	g_spawn_close_pid(pid);
}

static void
recording_provider_init(GowlRecordingProviderInterface *iface)
{
	iface->start        = recording_start;
	iface->stop         = recording_stop;
	iface->is_recording = recording_is_recording;
	iface->finalize     = recording_finalize;
	iface->finalize_later = recording_finalize_later;
}

/* ----------------------------------------------------------------
 * GowlStartupHandler interface
 * ---------------------------------------------------------------- */

static void
recording_on_startup(GowlStartupHandler *handler, gpointer compositor)
{
	GowlModuleRecording *self = GOWL_MODULE_RECORDING(handler);

	self->compositor = GOWL_COMPOSITOR(compositor);
}

static void
recording_startup_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = recording_on_startup;
}

/* ----------------------------------------------------------------
 * GowlShutdownHandler interface
 * ---------------------------------------------------------------- */

static void
recording_on_shutdown(GowlShutdownHandler *handler, gpointer compositor)
{
	GowlModuleRecording *self = GOWL_MODULE_RECORDING(handler);

	(void)compositor;

	if (self->recording)
		do_stop(self, NULL, NULL);

	self->compositor = NULL;
}

static void
recording_shutdown_init(GowlShutdownHandlerInterface *iface)
{
	iface->on_shutdown = recording_on_shutdown;
}

/* ----------------------------------------------------------------
 * GowlModule virtual methods
 * ---------------------------------------------------------------- */

static gboolean
recording_activate(GowlModule *mod)
{
	(void)mod;
	return TRUE;
}

static void
recording_deactivate(GowlModule *mod)
{
	GowlModuleRecording *self = GOWL_MODULE_RECORDING(mod);

	if (self->recording)
		do_stop(self, NULL, NULL);
}

static const gchar *
recording_get_name(GowlModule *mod)
{
	(void)mod;
	return "recording";
}

static const gchar *
recording_get_description(GowlModule *mod)
{
	(void)mod;
	return "Screen recording via ffmpeg subprocess";
}

static const gchar *
recording_get_version(GowlModule *mod)
{
	(void)mod;
	return "0.1.0";
}

static void
recording_configure(GowlModule *mod, gpointer config)
{
	GowlModuleRecording *self = GOWL_MODULE_RECORDING(mod);
	GHashTable *settings;
	const gchar *val;

	if (config == NULL)
		return;

	settings = (GHashTable *)config;

	val = g_hash_table_lookup(settings, "save-directory");
	if (val != NULL) {
		g_free(self->save_directory);
		self->save_directory = g_strdup(val);
	}

	val = g_hash_table_lookup(settings, "filename-format");
	if (val != NULL) {
		g_free(self->filename_format);
		self->filename_format = g_strdup(val);
	}

	val = g_hash_table_lookup(settings, "framerate");
	if (val != NULL) {
		gint fps = atoi(val);
		if (fps > 0 && fps <= 120)
			self->framerate = fps;
	}

	val = g_hash_table_lookup(settings, "codec");
	if (val != NULL) {
		g_free(self->codec);
		self->codec = g_strdup(val);
	}

	val = g_hash_table_lookup(settings, "crf");
	if (val != NULL) {
		gint c = atoi(val);
		if (c >= 0 && c <= 51)
			self->crf = c;
	}

	val = g_hash_table_lookup(settings, "container");
	if (val != NULL) {
		g_free(self->container);
		self->container = g_strdup(val);
	}

	val = g_hash_table_lookup(settings, "ffmpeg-path");
	if (val != NULL) {
		g_free(self->ffmpeg_path);
		self->ffmpeg_path = g_strdup(val);
	}

	val = g_hash_table_lookup(settings, "pixel-format");
	if (val != NULL) {
		g_free(self->pixel_format);
		self->pixel_format = g_strdup(val);
	}
}

/* ----------------------------------------------------------------
 * GObject lifecycle
 * ---------------------------------------------------------------- */

static void
gowl_module_recording_finalize(GObject *object)
{
	GowlModuleRecording *self = GOWL_MODULE_RECORDING(object);

	if (self->recording)
		do_stop(self, NULL, NULL);

	g_free(self->save_directory);
	g_free(self->filename_format);
	g_free(self->codec);
	g_free(self->container);
	g_free(self->ffmpeg_path);
	g_free(self->pixel_format);
	g_free(self->output_name);
	g_free(self->output_path);

	G_OBJECT_CLASS(gowl_module_recording_parent_class)->finalize(object);
}

static void
gowl_module_recording_class_init(GowlModuleRecordingClass *klass)
{
	GObjectClass    *object_class = G_OBJECT_CLASS(klass);
	GowlModuleClass *module_class = GOWL_MODULE_CLASS(klass);

	object_class->finalize = gowl_module_recording_finalize;

	module_class->activate       = recording_activate;
	module_class->deactivate     = recording_deactivate;
	module_class->get_name       = recording_get_name;
	module_class->get_description = recording_get_description;
	module_class->get_version    = recording_get_version;
	module_class->configure      = recording_configure;

	/**
	 * GowlModuleRecording::recording-started:
	 * @self: the recording module
	 * @path: the output file path
	 *
	 * Emitted when recording begins.
	 */
	recording_signals[SIGNAL_RECORDING_STARTED] =
		g_signal_new("recording-started",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * GowlModuleRecording::recording-stopped:
	 * @self: the recording module
	 * @path: the output file path
	 *
	 * Emitted when recording stops.
	 */
	recording_signals[SIGNAL_RECORDING_STOPPED] =
		g_signal_new("recording-stopped",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * GowlModuleRecording::recording-error:
	 * @self: the recording module
	 * @message: error description
	 *
	 * Emitted when a recording error occurs.
	 */
	recording_signals[SIGNAL_RECORDING_ERROR] =
		g_signal_new("recording-error",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * GowlModuleRecording::frame-dropped:
	 * @self: the recording module
	 *
	 * Emitted, on the compositor thread, when a captured frame is
	 * dropped because ffmpeg is not keeping up (the writer's queue is
	 * full).  The count is reported when the recording stops.
	 */
	recording_signals[SIGNAL_FRAME_DROPPED] =
		g_signal_new("frame-dropped",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL,
		             G_TYPE_NONE, 0);
}

static void
gowl_module_recording_init(GowlModuleRecording *self)
{
	self->compositor       = NULL;
	self->recording        = FALSE;
	self->ffmpeg_pid       = 0;
	self->ffmpeg_pid_to_reap = 0;
	self->writer           = NULL;
	self->frames_dropped   = 0;
	self->client_removed_id = 0;
	self->monitor_removed_id = 0;
	self->frame_rendered_id = 0;
	self->last_frame_us    = 0;
	self->frame_interval_us = 0;
	self->output_name      = NULL;
	self->target_client    = NULL;
	self->output_path      = NULL;
	self->save_directory   = g_strdup("~/Videos/Recordings");
	self->filename_format  = g_strdup("recording_%Y%m%d_%H%M%S");
	self->framerate        = 30;
	self->codec            = g_strdup("libx264");
	self->crf              = 23;
	self->container        = g_strdup("mp4");
	self->ffmpeg_path      = g_strdup("ffmpeg");
	self->pixel_format     = g_strdup("yuv420p");
}

/* ----------------------------------------------------------------
 * Module entry point
 * ---------------------------------------------------------------- */

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_RECORDING;
}
