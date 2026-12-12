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
	SEND_NOTHING    /* keep the pipe open, write nothing */
} SendMode;

typedef struct {
	struct wlr_data_source base;
	SendMode               mode;
	gsize                  size;    /* SEND_TEXT: bytes of 'x', or 0 */
	gint                   held_fd; /* SEND_NOTHING: kept here */
} TestSource;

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

	return g_test_run();
}
