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
 * Asynchronous clipboard reads (gowl_seat_read_clipboard_start()):
 * bounded in size and in time, and cancellable.
 *
 * No compositor: a bare wl_display, a wlr_seat on it and a selection
 * source written here, whose send() does whatever the case needs --
 * answer, answer too much, or keep the pipe and never answer.  Before
 * the limits, a source offering a gigabyte grew a buffer on the
 * compositor thread, one that never closed its end kept its reader
 * waiting forever, and nothing could take a read back from a module
 * being switched off.
 */

#include <glib-unix.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_seat.h>

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "core/gowl-seat.h"

typedef enum {
	SEND_TEXT,      /* write the payload, close */
	SEND_NOTHING,   /* keep the pipe open, write nothing */
	SEND_STREAM,    /* from a thread: `size' bytes, as fast as read */
	SEND_DRIP       /* from a thread: a byte every 100 ms, for 8 s */
} SendMode;

typedef struct {
	struct wlr_data_source base;
	SendMode               mode;
	gsize                  size;    /* SEND_TEXT: bytes of 'x', or 0 */
	gint                   held_fd; /* SEND_NOTHING: kept here */
	GThread               *writer;  /* SEND_STREAM, SEND_DRIP */
	gint                   writer_fd;
	gint                   stop;
} TestSource;

/* The writing end of a source that writes on its own time: a client
   that streams a lot, or one that never quite finishes.  Stops at
   EPIPE -- the reader gave up -- or when told to. */
static gpointer
source_writer(gpointer data)
{
	TestSource *src = data;
	gchar chunk[65536];
	gsize sent = 0;
	gint64 end = g_get_monotonic_time() + 8 * G_USEC_PER_SEC;

	memset(chunk, 'x', sizeof chunk);
	while (!g_atomic_int_get(&src->stop)) {
		gssize n;

		if (src->mode == SEND_STREAM) {
			if (sent >= src->size)
				break;
			n = write(src->writer_fd, chunk,
			          MIN(sizeof chunk, src->size - sent));
		} else {
			if (g_get_monotonic_time() >= end)
				break;
			n = write(src->writer_fd, chunk, 1);
			g_usleep(100 * 1000);
		}
		if (n < 0)
			break;
		sent += (gsize)n;
	}
	close(src->writer_fd);
	return NULL;
}

typedef struct {
	struct wl_display *display;
	struct wlr_seat   *wlr_seat;
	GowlSeat          *seat;
	TestSource        *source;
	gint               calls;
	gchar             *text;
} Bench;

static void
source_send(struct wlr_data_source *base, const char *mime, int fd)
{
	TestSource *src = wl_container_of(base, src, base);

	(void)mime;
	if (src->mode == SEND_NOTHING) {
		src->held_fd = fd;
		return;
	}
	if (src->mode == SEND_STREAM || src->mode == SEND_DRIP) {
		src->writer_fd = fd;
		src->writer = g_thread_new("source-writer", source_writer, src);
		return;
	}
	if (src->size == 0) {
		g_assert_cmpint(write(fd, "hello", 5), ==, 5);
	} else {
		gchar *buf = g_malloc(src->size);

		memset(buf, 'x', src->size);
		g_assert_cmpint(write(fd, buf, src->size), ==, (gssize)src->size);
		g_free(buf);
	}
	close(fd);
}

static void
source_destroy(struct wlr_data_source *base)
{
	TestSource *src = wl_container_of(base, src, base);

	if (src->held_fd >= 0)
		close(src->held_fd);
	if (src->writer != NULL) {
		g_atomic_int_set(&src->stop, 1);
		g_thread_join(src->writer);
	}
	g_free(src);
}

static const struct wlr_data_source_impl source_impl = {
	.send = source_send,
	.destroy = source_destroy,
};

static void
bench_up(Bench *b, SendMode mode, gsize size)
{
	char **slot;

	memset(b, 0, sizeof *b);
	b->display = wl_display_create();
	b->wlr_seat = wlr_seat_create(b->display, "seat0");
	b->seat = gowl_seat_new();
	b->seat->wlr_seat = b->wlr_seat;

	b->source = g_new0(TestSource, 1);
	b->source->mode = mode;
	b->source->size = size;
	b->source->held_fd = -1;
	wlr_data_source_init(&b->source->base, &source_impl);
	slot = wl_array_add(&b->source->base.mime_types, sizeof(char *));
	*slot = g_strdup("text/plain");
	wlr_seat_set_selection(b->wlr_seat, &b->source->base,
	                       wl_display_next_serial(b->display));
}

static void
bench_down(Bench *b)
{
	b->seat->wlr_seat = NULL;
	g_object_unref(b->seat);
	wlr_seat_destroy(b->wlr_seat);
	wl_display_destroy(b->display);
	g_free(b->text);
}

static void
on_read(gchar *text, gpointer data)
{
	Bench *b = data;

	b->calls++;
	b->text = text;
}

/* Runs the loop until the callback came or @ms passed. */
static void
pump(Bench *b, guint ms)
{
	struct wl_event_loop *loop = wl_display_get_event_loop(b->display);
	gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;

	while (b->calls == 0 && g_get_monotonic_time() < end)
		wl_event_loop_dispatch(loop, 10);
}

static GowlSeatClipboardRead *
start(Bench *b, gsize max_bytes, guint timeout_ms)
{
	return gowl_seat_read_clipboard_start(b->seat,
		wl_display_get_event_loop(b->display), max_bytes, timeout_ms,
		on_read, b);
}

static void
test_reads(void)
{
	Bench b;

	bench_up(&b, SEND_TEXT, 0);
	g_assert_nonnull(start(&b, 0, 0));
	g_assert_cmpint(b.calls, ==, 0);   /* never from inside the call */
	pump(&b, 2000);
	g_assert_cmpint(b.calls, ==, 1);
	g_assert_cmpstr(b.text, ==, "hello");
	bench_down(&b);

	/* The old entry point is the same read with the default limits. */
	bench_up(&b, SEND_TEXT, 0);
	g_assert_true(gowl_seat_read_clipboard_async(b.seat,
		wl_display_get_event_loop(b.display), on_read, &b));
	pump(&b, 2000);
	g_assert_cmpstr(b.text, ==, "hello");
	bench_down(&b);
}

/* More than the limit fails the read instead of growing without end. */
static void
test_size_cap(void)
{
	Bench b;

	bench_up(&b, SEND_TEXT, 5000);
	g_assert_nonnull(start(&b, 1000, 0));
	pump(&b, 2000);
	g_assert_cmpint(b.calls, ==, 1);
	g_assert_null(b.text);
	bench_down(&b);

	/* At the limit is fine. */
	bench_up(&b, SEND_TEXT, 1000);
	g_assert_nonnull(start(&b, 1000, 0));
	pump(&b, 2000);
	g_assert_cmpint(b.calls, ==, 1);
	g_assert_cmpuint(strlen(b.text), ==, 1000);
	bench_down(&b);
}

/* A source that never finishes fails the read at the deadline. */
static void
test_timeout(void)
{
	Bench b;
	gint64 t0;

	bench_up(&b, SEND_NOTHING, 0);
	t0 = g_get_monotonic_time();
	g_assert_nonnull(start(&b, 0, 150));
	pump(&b, 3000);
	g_assert_cmpint(b.calls, ==, 1);
	g_assert_null(b.text);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 2 * G_USEC_PER_SEC);
	bench_down(&b);
}

/* Cancelled, the callback never runs -- not when the source answers
 * after, and not at the deadline. */
static void
test_cancel(void)
{
	GowlSeatClipboardRead *read;
	Bench b;

	bench_up(&b, SEND_NOTHING, 0);
	read = start(&b, 0, 100);
	g_assert_nonnull(read);
	pump(&b, 20);
	gowl_seat_clipboard_read_cancel(read);
	/* The reader's end is closed: the late answer goes nowhere. */
	g_assert_cmpint(write(b.source->held_fd, "late", 4), <, 0);
	pump(&b, 400);
	g_assert_cmpint(b.calls, ==, 0);
	bench_down(&b);
}

/* ── gowl's own text, longer than a pipe holds ──────────────────── */

/* Longer than a pipe takes at once (64 KiB), and not one repeated
   byte, so a dropped or duplicated chunk shows. */
#define LONG_TEXT_LEN ((gsize)200000)

static gchar *
long_text(void)
{
	gchar *t = g_malloc(LONG_TEXT_LEN + 1);
	gsize  i;

	for (i = 0; i < LONG_TEXT_LEN; i++)
		t[i] = (gchar)('a' + (i * 7 + i / 977) % 26);
	t[LONG_TEXT_LEN] = '\0';
	return t;
}

/* A seat with no selection; the cases put gowl's own text on it. */
static void
bench_up_bare(Bench *b)
{
	memset(b, 0, sizeof *b);
	b->display = wl_display_create();
	b->wlr_seat = wlr_seat_create(b->display, "seat0");
	b->seat = gowl_seat_new();
	b->seat->wlr_seat = b->wlr_seat;
}

typedef struct {
	gint   fd;
	gchar *text;
	gint   done;
} PipeReader;

static gpointer
pipe_reader(gpointer data)
{
	PipeReader *r = data;

	r->text = gowl_seat_read_selection_fd(r->fd);
	g_atomic_int_set(&r->done, 1);
	return NULL;
}

/*
 * Reads @fd on another thread -- as cmacs does, from Emacs's thread --
 * while this one runs the compositor's loop, which is where the rest
 * of a long payload is written from.
 */
static gchar *
read_across_threads(Bench *b, gint fd)
{
	struct wl_event_loop *loop = wl_display_get_event_loop(b->display);
	PipeReader r = { fd, NULL, 0 };
	GThread   *t;
	gint64     end = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	g_assert_cmpint(fd, >=, 0);
	t = g_thread_new("reader", pipe_reader, &r);
	while (!g_atomic_int_get(&r.done) && g_get_monotonic_time() < end)
		wl_event_loop_dispatch(loop, 10);
	g_thread_join(t);
	return r.text;
}

/*
 * gowl_seat_set_clipboard() of a long string reads back whole.  The
 * text source wrote it in the send callback and gave up at the first
 * short write: a 100,000-character gowl-clipboard-set came back as
 * 8192 characters (or, on a blocking pipe, held the thread until the
 * reader caught up).
 */
static void
test_own_text_whole(void)
{
	Bench  b;
	gchar *text = long_text();
	gchar *got;

	bench_up_bare(&b);
	gowl_seat_set_clipboard(b.seat, text);

	got = read_across_threads(&b, gowl_seat_open_clipboard(b.seat));
	g_assert_nonnull(got);
	g_assert_cmpuint(strlen(got), ==, LONG_TEXT_LEN);
	g_assert_cmpstr(got, ==, text);
	g_free(got);

	/* In process: the getter hands the text over with no pipe. */
	got = gowl_seat_get_clipboard(b.seat);
	g_assert_cmpstr(got, ==, text);
	g_free(got);

	g_free(text);
	bench_down(&b);
}

/* The same for the primary selection, whose text source wrote the same way. */
static void
test_own_primary_whole(void)
{
	Bench  b;
	gchar *text = long_text();
	gchar *got;

	bench_up_bare(&b);
	gowl_seat_set_primary_selection(b.seat, text);

	got = read_across_threads(&b,
		gowl_seat_open_primary_selection(b.seat));
	g_assert_nonnull(got);
	g_assert_cmpuint(strlen(got), ==, LONG_TEXT_LEN);
	g_assert_cmpstr(got, ==, text);
	g_free(got);

	got = gowl_seat_get_primary_selection(b.seat);
	g_assert_cmpstr(got, ==, text);
	g_free(got);

	g_free(text);
	bench_down(&b);
}

/*
 * The asynchronous read on the compositor's own loop -- what gabbrev
 * and the clipboard history use -- gets a long text whole too: the
 * writer and the reader both run from that loop now.
 */
static void
test_own_text_async_read(void)
{
	Bench  b;
	gchar *text = long_text();

	bench_up_bare(&b);
	gowl_seat_set_clipboard(b.seat, text);
	g_assert_nonnull(start(&b, 1024 * 1024, 5000));
	pump(&b, 5000);
	g_assert_cmpint(b.calls, ==, 1);
	g_assert_nonnull(b.text);
	g_assert_cmpuint(strlen(b.text), ==, LONG_TEXT_LEN);
	g_assert_cmpstr(b.text, ==, text);
	g_free(text);
	bench_down(&b);
}

/* ── the synchronous read: bounded too ───────────────────────────── */

/*
 * gowl_seat_read_selection_fd() -- what gowl-clipboard-get does on
 * Emacs's thread behind every yank -- refuses a source that offers more
 * than GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES.  It used to grow its buffer
 * for as long as the source wrote.
 */
static void
test_sync_size_cap(void)
{
	Bench  b;
	gchar *text;

	bench_up(&b, SEND_STREAM, GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES + 65536);
	text = gowl_seat_read_selection_fd(gowl_seat_open_clipboard(b.seat));
	g_assert_null(text);
	bench_down(&b);

	/* Under the limit it is all there. */
	bench_up(&b, SEND_STREAM, 300000);
	text = gowl_seat_read_selection_fd(gowl_seat_open_clipboard(b.seat));
	g_assert_nonnull(text);
	g_assert_cmpuint(strlen(text), ==, 300000);
	g_free(text);
	bench_down(&b);
}

/*
 * A source that keeps writing a little at a time is cut off at
 * GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS from the START of the read.  The
 * deadline used to move on after every chunk, so this one -- a byte
 * every 100 ms for eight seconds -- held the reader all eight.
 */
static void
test_sync_deadline_is_overall(void)
{
	Bench  b;
	gchar *text;
	gint64 t0;
	gint64 took;

	bench_up(&b, SEND_DRIP, 0);
	t0 = g_get_monotonic_time();
	text = gowl_seat_read_selection_fd(gowl_seat_open_clipboard(b.seat));
	took = g_get_monotonic_time() - t0;
	g_assert_null(text);
	g_assert_cmpint(took, >=,
	                (gint64)(GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS - 500) * 1000);
	g_assert_cmpint(took, <,
	                (gint64)(GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS + 1500) * 1000);
	bench_down(&b);
}

/* ── the primary selection is announced, as the clipboard is ──────── */

static void
count_signal(GowlSeat *seat, gpointer data)
{
	(void)seat;
	(*(gint *)data)++;
}

static void
test_primary_set_is_announced(void)
{
	Bench b;
	gint  primary = 0;
	gint  clipboard = 0;

	bench_up_bare(&b);
	g_signal_connect(b.seat, "primary-selection-changed",
	                 G_CALLBACK(count_signal), &primary);
	g_signal_connect(b.seat, "clipboard-changed",
	                 G_CALLBACK(count_signal), &clipboard);
	gowl_seat_set_primary_selection(b.seat, "selected");
	g_assert_cmpint(primary, ==, 1);
	g_assert_cmpint(clipboard, ==, 0);
	gowl_seat_set_clipboard(b.seat, "copied");
	g_assert_cmpint(clipboard, ==, 1);
	g_assert_cmpint(primary, ==, 1);
	bench_down(&b);
}

/* ── a reader that never reads does not pin the writer ─────────────── */

/*
 * gowl's own long text, asked for and never read: the writer used to
 * keep its fd watch, its end of the pipe and a reference on the payload
 * for as long as the reader lived.  Now the pipe is closed at the
 * writer's overall limit, and the reader sees EOF after what fitted.
 */
static void
test_writer_gives_up_on_a_silent_reader(void)
{
	struct wl_event_loop *loop;
	Bench   b;
	gchar  *text = long_text();
	gchar   buf[65536];
	gssize  n;
	gsize   got = 0;
	guint   was;
	gint    fd;
	gint64  end;

	bench_up_bare(&b);
	loop = wl_display_get_event_loop(b.display);
	was = gowl_seat_set_clipboard_write_timeout_ms(200);
	gowl_seat_set_clipboard(b.seat, text);
	fd = gowl_seat_open_clipboard(b.seat);
	g_assert_cmpint(fd, >=, 0);

	/* The writer filled the pipe and waits on the loop for room. */
	end = g_get_monotonic_time() + 600 * 1000;
	while (g_get_monotonic_time() < end)
		wl_event_loop_dispatch(loop, 10);

	g_assert_true(g_unix_set_fd_nonblocking(fd, TRUE, NULL));
	for (;;) {
		n = read(fd, buf, sizeof buf);
		if (n <= 0)
			break;
		got += (gsize)n;
	}
	/* EOF, not EAGAIN: nobody holds the writing end any more */
	g_assert_cmpint(n, ==, 0);
	g_assert_cmpuint(got, >, 0);
	g_assert_cmpuint(got, <, LONG_TEXT_LEN);
	close(fd);

	gowl_seat_set_clipboard_write_timeout_ms(was);
	g_free(text);
	bench_down(&b);
}

/* ── snapshots: every form, kept, put back ──────────────────────── */

typedef struct {
	gint                       calls;
	GowlSeatClipboardSnapshot *snap;
} SnapWait;

static void
on_snapshot(GowlSeatClipboardSnapshot *snap, gpointer data)
{
	SnapWait *w = data;

	w->calls++;
	w->snap = snap;
}

static void
pump_snapshot(Bench *b, SnapWait *w, guint ms)
{
	struct wl_event_loop *loop = wl_display_get_event_loop(b->display);
	gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;

	while (w->calls == 0 && g_get_monotonic_time() < end)
		wl_event_loop_dispatch(loop, 10);
}

/* A PNG-ish payload with NUL bytes in it, which a text read stops at. */
static GBytes *
binary_payload(void)
{
	static const guint8 png[] = {
		0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n',
		0x00, 0x00, 0x00, 0x0d, 'I', 'H', 'D', 'R', 0x00, 0x01
	};

	return g_bytes_new_static(png, sizeof png);
}

static SnapWait
snapshot_now(Bench *b)
{
	SnapWait w = { 0, NULL };

	g_assert_nonnull(gowl_seat_snapshot_clipboard_start(b->seat,
		wl_display_get_event_loop(b->display), 0, 0, on_snapshot, &w));
	g_assert_cmpint(w.calls, ==, 0);   /* never from inside the call */
	pump_snapshot(b, &w, 3000);
	g_assert_cmpint(w.calls, ==, 1);
	return w;
}

/*
 * An image on the clipboard -- no text form at all -- is saved whole and
 * goes back whole.  gabbrev's "preserve clipboard" saved text only: an
 * image clipboard was "nothing to put back", and the person's copied
 * screenshot was replaced by the expansion for good.
 */
static void
test_snapshot_image_only(void)
{
	Bench b;
	SnapWait w;
	g_autoptr(GBytes) png = binary_payload();
	const gchar *types[1] = { "image/png" };
	GBytes *datas[1];
	GBytes *got;

	datas[0] = png;
	bench_up_bare(&b);
	gowl_seat_set_clipboard_offers(b.seat, types, datas, 1, FALSE);
	w = snapshot_now(&b);
	g_assert_nonnull(w.snap);
	g_assert_false(gowl_seat_clipboard_snapshot_is_transient(w.snap));
	g_assert_cmpuint(gowl_seat_clipboard_snapshot_get_n_forms(w.snap), ==, 1);
	g_assert_cmpstr(gowl_seat_clipboard_snapshot_get_mime_type(w.snap, 0),
	                ==, "image/png");
	g_assert_true(g_bytes_equal(
		gowl_seat_clipboard_snapshot_get_data(w.snap, 0), png));

	/* Something else on the clipboard, then the snapshot back */
	gowl_seat_set_clipboard(b.seat, "an expansion");
	gowl_seat_set_clipboard_snapshot(b.seat, w.snap, FALSE);
	g_assert_false(gowl_seat_clipboard_is_transient(b.seat));
	/* Small enough that gowl's bytes source writes it all from its
	   send, so a read on this thread gets it whole */
	got = gowl_seat_read_selection_fd_bytes(
		gowl_seat_open_clipboard_mime(b.seat, "image/png"));
	g_assert_nonnull(got);
	g_assert_true(g_bytes_equal(got, png));
	g_bytes_unref(got);
	gowl_seat_clipboard_snapshot_free(w.snap);
	/* And a second snapshot reads the same bytes back */
	w = snapshot_now(&b);
	g_assert_nonnull(w.snap);
	g_assert_cmpuint(gowl_seat_clipboard_snapshot_get_n_forms(w.snap), ==, 1);
	g_assert_true(g_bytes_equal(
		gowl_seat_clipboard_snapshot_get_data(w.snap, 0), png));
	gowl_seat_clipboard_snapshot_free(w.snap);
	bench_down(&b);
}

/*
 * A rich copy keeps every form, in its order; and a transient one (a
 * password manager's) is remembered as transient and put back marked
 * so even when the caller would put it back as an ordinary copy -- it
 * used to come back as one, into the history on disk and the kill ring.
 */
static void
test_snapshot_forms_and_transient(void)
{
	Bench b;
	SnapWait w;
	g_autoptr(GBytes) html = g_bytes_new_static("<b>hi</b>", 9);
	g_autoptr(GBytes) text = g_bytes_new_static("hi", 2);
	const gchar *types[2] = { "text/html", "text/plain;charset=utf-8" };
	GBytes *datas[2];
	g_auto(GStrv) now = NULL;
	gboolean transient = FALSE;

	datas[0] = html;
	datas[1] = text;
	bench_up_bare(&b);
	gowl_seat_set_clipboard_offers(b.seat, types, datas, 2, TRUE);
	w = snapshot_now(&b);
	g_assert_nonnull(w.snap);
	g_assert_true(gowl_seat_clipboard_snapshot_is_transient(w.snap));
	/* The hint is a flag, not a form */
	g_assert_cmpuint(gowl_seat_clipboard_snapshot_get_n_forms(w.snap), ==, 2);
	g_assert_cmpstr(gowl_seat_clipboard_snapshot_get_mime_type(w.snap, 0),
	                ==, "text/html");
	g_assert_true(g_bytes_equal(
		gowl_seat_clipboard_snapshot_get_data(w.snap, 0), html));
	g_assert_true(g_bytes_equal(
		gowl_seat_clipboard_snapshot_get_data(w.snap, 1), text));

	gowl_seat_set_clipboard(b.seat, "an expansion");
	g_assert_false(gowl_seat_clipboard_is_transient(b.seat));
	/* transient FALSE: the caller would keep it; the snapshot says no */
	gowl_seat_set_clipboard_snapshot(b.seat, w.snap, FALSE);
	g_assert_true(gowl_seat_clipboard_is_transient(b.seat));
	now = gowl_seat_get_clipboard_mime_types(b.seat, &transient);
	g_assert_true(transient);
	g_assert_cmpuint(g_strv_length(now), ==, 2);
	g_assert_cmpstr(now[0], ==, "text/html");
	gowl_seat_clipboard_snapshot_free(w.snap);
	bench_down(&b);
}

/* No clipboard: no read, and the callback is not called. */
static void
test_snapshot_empty(void)
{
	Bench b;
	SnapWait w = { 0, NULL };

	bench_up_bare(&b);
	g_assert_null(gowl_seat_snapshot_clipboard_start(b.seat,
		wl_display_get_event_loop(b.display), 0, 0, on_snapshot, &w));
	g_assert_null(gowl_seat_get_clipboard_mime_types(b.seat, NULL));
	g_assert_cmpint(gowl_seat_open_clipboard_mime(b.seat, "text/plain"),
	                ==, -1);
	bench_down(&b);
}

/* A form that never arrives is left out at the deadline; cancelled, the
   callback never runs. */
static void
test_snapshot_timeout_and_cancel(void)
{
	Bench b;
	SnapWait w = { 0, NULL };
	GowlSeatClipboardSnapshotRead *read;

	bench_up(&b, SEND_NOTHING, 0);
	g_assert_nonnull(gowl_seat_snapshot_clipboard_start(b.seat,
		wl_display_get_event_loop(b.display), 0, 150, on_snapshot, &w));
	pump_snapshot(&b, &w, 3000);
	g_assert_cmpint(w.calls, ==, 1);
	g_assert_null(w.snap);    /* not one form could be read */
	bench_down(&b);

	memset(&w, 0, sizeof w);
	bench_up(&b, SEND_NOTHING, 0);
	read = gowl_seat_snapshot_clipboard_start(b.seat,
		wl_display_get_event_loop(b.display), 0, 100, on_snapshot, &w);
	g_assert_nonnull(read);
	pump_snapshot(&b, &w, 30);
	gowl_seat_clipboard_snapshot_read_cancel(read);
	pump_snapshot(&b, &w, 400);
	g_assert_cmpint(w.calls, ==, 0);
	bench_down(&b);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	/* A write into a cancelled read's pipe must fail, not kill us. */
	signal(SIGPIPE, SIG_IGN);

	g_test_add_func("/seat/clipboard-read/reads", test_reads);
	g_test_add_func("/seat/clipboard-read/size-cap", test_size_cap);
	g_test_add_func("/seat/clipboard-read/timeout", test_timeout);
	g_test_add_func("/seat/clipboard-read/cancel", test_cancel);
	g_test_add_func("/seat/clipboard-read/own-text-whole",
	                test_own_text_whole);
	g_test_add_func("/seat/clipboard-read/own-primary-whole",
	                test_own_primary_whole);
	g_test_add_func("/seat/clipboard-read/own-text-async-read",
	                test_own_text_async_read);
	g_test_add_func("/seat/clipboard-read/sync-size-cap",
	                test_sync_size_cap);
	g_test_add_func("/seat/clipboard-read/sync-deadline-is-overall",
	                test_sync_deadline_is_overall);
	g_test_add_func("/seat/clipboard-read/primary-set-is-announced",
	                test_primary_set_is_announced);
	g_test_add_func("/seat/clipboard-read/writer-gives-up-on-a-silent-reader",
	                test_writer_gives_up_on_a_silent_reader);
	g_test_add_func("/seat/clipboard-snapshot/image-only",
	                test_snapshot_image_only);
	g_test_add_func("/seat/clipboard-snapshot/forms-and-transient",
	                test_snapshot_forms_and_transient);
	g_test_add_func("/seat/clipboard-snapshot/empty", test_snapshot_empty);
	g_test_add_func("/seat/clipboard-snapshot/timeout-and-cancel",
	                test_snapshot_timeout_and_cancel);

	return g_test_run();
}
