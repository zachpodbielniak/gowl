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
 * The clipboard between X11 and Wayland windows, through a real
 * Xwayland, across a lazy restart of it.
 *
 * gowl starts Xwayland lazily: it comes up with the first X11 client
 * and exits ten seconds after the last one leaves.  When it exits,
 * wlroots' xwm_destroy() clears the wlr_xwayland's seat, so the window
 * manager of the NEXT Xwayland had no seat unless gowl handed it over
 * again -- and an xwm with no seat bridges no clipboard at all.  Every
 * X11 copy after a session's first idle spell then said "copied" and
 * pasted nothing in any Wayland window (Bitwarden's copy button, found
 * on a live session), with nothing logged anywhere.
 *
 * This test runs the whole restart, about fifteen seconds of it, and
 * then copies both ways.
 */

#include <glib.h>

#ifdef GOWL_HAVE_XWAYLAND

#include <errno.h>
#include <fcntl.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/xwayland.h>

#include "x11-rig.h"

#define TEST_X11_TEXT     "copied-in-x11"
#define TEST_WAYLAND_TEXT "copied-in-wayland"
#define TEST_UTF8_MIME    "text/plain;charset=utf-8"

typedef struct {
	xcb_atom_t clipboard;
	xcb_atom_t targets;
	xcb_atom_t utf8;
	xcb_atom_t prop;
} ClipAtoms;

typedef struct {
	X11Rig       *r;
	ClipAtoms     atoms;
	xcb_window_t  win;
	const gchar  *serve_text;     /* what this window owns, or NULL */
	gboolean      got_notify;     /* a SelectionNotify came back */
	xcb_atom_t    notify_property;
} ClipState;

static void
clip_atoms_init(
	X11Rig    *r,
	ClipAtoms *a
){
	a->clipboard = x11_rig_intern(r->conn, "CLIPBOARD");
	a->targets = x11_rig_intern(r->conn, "TARGETS");
	a->utf8 = x11_rig_intern(r->conn, "UTF8_STRING");
	a->prop = x11_rig_intern(r->conn, "GOWL_TEST_CLIPBOARD");
	g_assert_cmpuint(a->clipboard, !=, XCB_ATOM_NONE);
	g_assert_cmpuint(a->targets, !=, XCB_ATOM_NONE);
	g_assert_cmpuint(a->utf8, !=, XCB_ATOM_NONE);
	g_assert_cmpuint(a->prop, !=, XCB_ATOM_NONE);
}

/*
 * Answers one SelectionRequest the way an ordinary X11 owner does:
 * TARGETS as an ATOM list, UTF8_STRING as the text, anything else
 * refused.
 */
static void
clip_answer_request(
	ClipState                        *s,
	xcb_selection_request_event_t    *req
){
	xcb_selection_notify_event_t notify;
	xcb_atom_t property;

	property = req->property != XCB_ATOM_NONE ? req->property : req->target;
	if (s->serve_text == NULL || req->selection != s->atoms.clipboard) {
		property = XCB_ATOM_NONE;
	} else if (req->target == s->atoms.targets) {
		xcb_atom_t list[2];

		list[0] = s->atoms.targets;
		list[1] = s->atoms.utf8;
		xcb_change_property(s->r->conn, XCB_PROP_MODE_REPLACE,
		                    req->requestor, property, XCB_ATOM_ATOM,
		                    32, 2, list);
	} else if (req->target == s->atoms.utf8) {
		xcb_change_property(s->r->conn, XCB_PROP_MODE_REPLACE,
		                    req->requestor, property, s->atoms.utf8,
		                    8, (uint32_t)strlen(s->serve_text),
		                    s->serve_text);
	} else {
		property = XCB_ATOM_NONE;
	}

	memset(&notify, 0, sizeof notify);
	notify.response_type = XCB_SELECTION_NOTIFY;
	notify.time = req->time;
	notify.requestor = req->requestor;
	notify.selection = req->selection;
	notify.target = req->target;
	notify.property = property;
	xcb_send_event(s->r->conn, 0, req->requestor, XCB_EVENT_MASK_NO_EVENT,
	               (const char *)&notify);
	xcb_flush(s->r->conn);
}

/* One pass: the compositor, then every X event waiting for this test. */
static void
clip_pump(ClipState *s)
{
	xcb_generic_event_t *ev;

	x11_rig_pump(s->r, 5);
	while ((ev = xcb_poll_for_event(s->r->conn)) != NULL) {
		switch (ev->response_type & 0x7f) {
		case XCB_SELECTION_REQUEST:
			clip_answer_request(s,
				(xcb_selection_request_event_t *)ev);
			break;
		case XCB_SELECTION_NOTIFY: {
			xcb_selection_notify_event_t *n =
				(xcb_selection_notify_event_t *)ev;

			if (n->requestor == s->win) {
				s->got_notify = TRUE;
				s->notify_property = n->property;
			}
			break;
		}
		default:
			break;
		}
		free(ev);
	}
}

/* Pumps until @cond holds or @seconds pass. */
#define CLIP_AWAIT(s, cond, seconds) \
	G_STMT_START { \
		gint64 deadline__ = g_get_monotonic_time() \
		                    + (seconds) * G_USEC_PER_SEC; \
		while (!(cond) && g_get_monotonic_time() < deadline__) \
			clip_pump(s); \
	} G_STMT_END

static gboolean
source_offers(
	struct wlr_data_source *source,
	const gchar            *mime
){
	char **p;

	if (source == NULL)
		return FALSE;
	wl_array_for_each(p, &source->mime_types) {
		if (g_strcmp0(*p, mime) == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * The text a Wayland paste of the seat's clipboard gets, read through
 * the source as a client's wl_data_offer.receive would be, with the X
 * owner answering meanwhile.
 */
static gchar *
clip_wayland_paste(ClipState *s)
{
	struct wlr_data_source *source;
	GString *out;
	gint fds[2];
	gint64 deadline;

	source = s->r->compositor->wlr_seat->selection_source;
	if (source == NULL)
		return NULL;
	g_assert_cmpint(pipe(fds), ==, 0);
	g_assert_cmpint(fcntl(fds[0], F_SETFD, FD_CLOEXEC), ==, 0);
	g_assert_cmpint(fcntl(fds[1], F_SETFD, FD_CLOEXEC), ==, 0);
	g_assert_cmpint(fcntl(fds[0], F_SETFL, O_NONBLOCK), ==, 0);
	/* The source takes ownership of the write end. */
	wlr_data_source_send(source, TEST_UTF8_MIME, fds[1]);

	out = g_string_new(NULL);
	deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline) {
		gchar buf[256];
		gssize n;

		clip_pump(s);
		n = read(fds[0], buf, sizeof buf);
		if (n > 0) {
			g_string_append_len(out, buf, n);
		} else if (n == 0) {
			break;
		} else if (errno != EAGAIN && errno != EINTR) {
			break;
		}
	}
	close(fds[0]);
	return g_string_free(out, FALSE);
}

/*
 * The text an X11 paste of CLIPBOARD gets: ConvertSelection to UTF8_STRING
 * into a property of this window, then read the property.
 */
static gchar *
clip_x11_paste(ClipState *s)
{
	xcb_get_property_reply_t *reply;
	gchar *text;

	s->got_notify = FALSE;
	s->notify_property = XCB_ATOM_NONE;
	xcb_convert_selection(s->r->conn, s->win, s->atoms.clipboard,
	                      s->atoms.utf8, s->atoms.prop, XCB_CURRENT_TIME);
	xcb_flush(s->r->conn);
	CLIP_AWAIT(s, s->got_notify, 5);
	if (!s->got_notify || s->notify_property == XCB_ATOM_NONE)
		return NULL;

	reply = x11_rig_reply(s->r, xcb_get_property(s->r->conn, 1, s->win,
	                                            s->atoms.prop,
	                                            XCB_GET_PROPERTY_TYPE_ANY,
	                                            0, 4096).sequence);
	if (reply == NULL)
		return NULL;
	text = g_strndup((const gchar *)xcb_get_property_value(reply),
	                 (gsize)xcb_get_property_value_length(reply));
	free(reply);
	return text;
}

/* A mapped, focused toplevel to copy from and paste into. */
static xcb_window_t
clip_focused_window(
	X11Rig      *r,
	const gchar *title
){
	xcb_window_t win;
	GowlClient *c;

	win = x11_rig_create_toplevel(r, title, 0, 0, 300, 200);
	c = x11_rig_map_managed(r, win);
	if (c == NULL)
		g_error("the X11 window \"%s\" never mapped as a gowl client",
		        title);
	gowl_compositor_focus_client(r->compositor, c, TRUE);
	/* wlroots bridges the clipboard only while an X11 window has the
	 * keyboard, so the window must hold the X input focus. */
	g_assert_true(x11_rig_await_input_focus(r, win));
	return win;
}

/* Copies both ways through the Xwayland that is up now. */
static void
clip_both_ways(
	X11Rig      *r,
	const gchar *title
){
	ClipState s;
	g_autofree gchar *wayland_got = NULL;
	g_autofree gchar *x11_got = NULL;

	memset(&s, 0, sizeof s);
	s.r = r;
	clip_atoms_init(r, &s.atoms);
	s.win = clip_focused_window(r, title);

	/* X11 -> Wayland: an X11 window takes CLIPBOARD, and the seat's
	 * clipboard becomes a source pasting what that window serves. */
	wlr_seat_set_selection(r->compositor->wlr_seat, NULL,
	                       wl_display_next_serial(r->compositor->wl_display));
	s.serve_text = TEST_X11_TEXT;
	xcb_set_selection_owner(r->conn, s.win, s.atoms.clipboard,
	                        XCB_CURRENT_TIME);
	xcb_flush(r->conn);
	CLIP_AWAIT(&s, source_offers(r->compositor->wlr_seat->selection_source,
	                             TEST_UTF8_MIME), 5);
	g_assert_true(source_offers(r->compositor->wlr_seat->selection_source,
	                            TEST_UTF8_MIME));
	wayland_got = clip_wayland_paste(&s);
	g_assert_cmpstr(wayland_got, ==, TEST_X11_TEXT);

	/* Wayland -> X11: gowl sets the seat's clipboard, the xwm takes
	 * CLIPBOARD on the X side, and an X11 paste gets the text. */
	s.serve_text = NULL;
	gowl_seat_set_clipboard(r->compositor->seat, TEST_WAYLAND_TEXT);
	x11_rig_pump(r, 100);
	x11_got = clip_x11_paste(&s);
	g_assert_cmpstr(x11_got, ==, TEST_WAYLAND_TEXT);
}

/*
 * Both directions work on the first Xwayland and, after it has exited
 * for want of clients and come back for a new one, on the second.
 */
static void
the_clipboard_survives_a_lazy_xwayland_restart(void)
{
	X11Rig r;
	GThread *thread;

	if (!x11_rig_up(&r, "x11-clipboard"))
		return;
	g_assert_true(r.compositor->xwayland->seat == r.compositor->wlr_seat);
	clip_both_ways(&r, "first");

	/* The last X11 client leaves; lazy Xwayland exits ten seconds
	 * later and wlroots destroys its window manager. */
	xcb_disconnect(r.conn);
	r.conn = NULL;
	X11_RIG_AWAIT(&r, r.compositor->xwayland->xwm == NULL, 25);
	g_assert_null(r.compositor->xwayland->xwm);

	/* A new X11 client brings a new Xwayland and a new xwm, which must
	 * have the seat again. */
	g_atomic_int_set(&r.connected, 0);
	thread = g_thread_new("x11-clipboard-reconnect",
	                      x11_rig_connect_thread, &r);
	x11_rig_await(&r, &r.connected, 15);
	g_thread_join(thread);
	g_assert_cmpint(g_atomic_int_get(&r.connected), ==, 1);
	g_assert_nonnull(r.compositor->xwayland->xwm);
	g_assert_true(r.compositor->xwayland->seat == r.compositor->wlr_seat);
	clip_both_ways(&r, "second");

	x11_rig_down(&r);
}

#else /* !GOWL_HAVE_XWAYLAND */

static void
the_clipboard_survives_a_lazy_xwayland_restart(void)
{
	g_test_skip("built without Xwayland");
}

#endif

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/x11/clipboard/survives-a-lazy-xwayland-restart",
	                the_clipboard_survives_a_lazy_xwayland_restart);

	return g_test_run();
}
