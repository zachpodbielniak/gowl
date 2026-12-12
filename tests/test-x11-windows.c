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
 * What an X11 window is owed by its window manager, checked against
 * gowl through a real Xwayland.
 *
 * Each case here is one thing dwl -- which gowl's X11 handling was
 * ported from -- does and gowl did not, found by reading the two side
 * by side after the menu-focus bug (tests/test-x11-popup-focus.c)
 * turned out to be a dropped guard from that port.  Every one of them
 * is a thing Steam, wine or Zoom does under gowl every day.
 */

#include <glib.h>

#ifdef GOWL_HAVE_XWAYLAND

#include "x11-rig.h"

/*
 * A dialog floats over the window it belongs to, on that window's
 * tags.
 *
 * Steam's "Add a Non-Steam Game", a wine file chooser, Zoom's settings:
 * every one sets WM_TRANSIENT_FOR on its parent.  gowl put them through
 * the tiling like any other toplevel -- a dialog the size of half the
 * screen, squeezing the window it was opened from -- and on whatever
 * tag happened to be selected, which is not necessarily the parent's.
 */
static void
a_transient_floats_on_its_parent(void)
{
	X11Rig r;
	GowlMonitor *m;
	xcb_window_t a_win, b_win;
	GowlClient *a, *b;

	if (!x11_rig_up(&r, "x11-transient"))
		return;
	m = gowl_compositor_get_selected_monitor(r.compositor);
	g_assert_nonnull(m);

	/* The parent, on tag 2. */
	gowl_monitor_set_tags(m, 1u << 1);
	a_win = x11_rig_create_toplevel(&r, "parent", 0, 0, 400, 300);
	a = x11_rig_map_managed(&r, a_win);
	g_assert_nonnull(a);
	g_assert_cmpuint(a->tags, ==, 1u << 1);

	/* Then the view moves on -- as it does while a dialog is opening
	 * from a window that was left on another tag. */
	gowl_monitor_set_tags(m, 1u << 0);
	x11_rig_pump(&r, 50);

	b_win = x11_rig_create_toplevel(&r, "dialog", 0, 0, 200, 120);
	xcb_change_property(r.conn, XCB_PROP_MODE_REPLACE, b_win,
	                    XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1,
	                    &a_win);
	b = x11_rig_map_managed(&r, b_win);
	g_assert_nonnull(b);

	g_assert_true(b->isfloating);
	g_assert_true(b->mon == a->mon);
	g_assert_cmpuint(b->tags, ==, a->tags);

	x11_rig_down(&r);
}

/*
 * A floating window that resizes itself is followed.
 *
 * A game switching resolution, a dialog growing for a longer message:
 * a ConfigureWindow from the client, which the redirect turns into a
 * request to the window manager.  gowl granted it verbatim and then
 * forgot it had -- c->geom, the frame, the border rects and the clip
 * all stayed at the old size, so the content was cut off or the border
 * hung in space, and the hit-test disagreed with the picture.
 */
static void
a_floating_window_that_configures_itself_is_followed(void)
{
	X11Rig r;
	xcb_window_t win;
	GowlClient *c;
	gint bw, gx = 0, gy = 0, gw = 0, gh = 0;

	if (!x11_rig_up(&r, "x11-configure"))
		return;

	win = x11_rig_create_toplevel(&r, "floater", 0, 0, 300, 200);
	c = x11_rig_map_managed(&r, win);
	g_assert_nonnull(c);
	gowl_compositor_set_floating(r.compositor, c, TRUE);
	x11_rig_pump(&r, 100);
	g_assert_true(c->isfloating);
	bw = (gint)c->bw;

	x11_rig_configure(&r, win, 100, 80, 400, 300);
	X11_RIG_AWAIT(&r, c->geom.width == 400 + 2 * bw, 3);

	/* The X server has the size the client asked for... */
	g_assert_true(x11_rig_geometry(&r, win, &gx, &gy, &gw, &gh));
	g_assert_cmpint(gw, ==, 400);
	g_assert_cmpint(gh, ==, 300);

	/* ...and so does gowl, frame and all. */
	g_assert_cmpint(c->geom.width, ==, 400 + 2 * bw);
	g_assert_cmpint(c->geom.height, ==, 300 + 2 * bw);
	g_assert_cmpint(c->geom.x, ==, 100 - bw);
	g_assert_cmpint(c->geom.y, ==, 80 - bw);
	g_assert_cmpint(c->scene->node.x, ==, 100 - bw);
	g_assert_cmpint(c->scene->node.y, ==, 80 - bw);

	x11_rig_down(&r);
}

/*
 * A staged or embedded X11 window that configures itself keeps the
 * place the compositor gave it.  Both are floating, so the "follow a
 * floating window" branch above took them too: a staged program that
 * centred itself (Wine, Java restoring its geometry) moved off its
 * stage cell onto the person's screen, and an embedded one left the
 * area its host gave it.
 */
static void
a_staged_or_embedded_window_keeps_its_place(void)
{
	X11Rig r;
	xcb_window_t win;
	GowlClient *c;
	struct wlr_box before;
	gint pass;

	if (!x11_rig_up(&r, "x11-staged-configure"))
		return;

	win = x11_rig_create_toplevel(&r, "kept", 0, 0, 300, 200);
	c = x11_rig_map_managed(&r, win);
	g_assert_nonnull(c);

	for (pass = 0; pass < 2; pass++) {
		if (pass == 0) {
			if (!gowl_compositor_stage_client(r.compositor, c, 300,
			                                  200, NULL)) {
				g_test_message("staging unavailable; embedded only");
				continue;
			}
		} else {
			if (c->isstaged)
				g_assert_true(gowl_compositor_present_client(
					r.compositor, c, NULL));
			gowl_compositor_set_floating(r.compositor, c, TRUE);
			gowl_client_set_embedded(c, TRUE);
		}
		x11_rig_pump(&r, 100);
		g_assert_true(c->isfloating);
		before = c->geom;

		/* Somewhere on the real monitor, at another size. */
		x11_rig_configure(&r, win, 100, 80, 400, 300);
		x11_rig_pump(&r, 300);

		g_assert_cmpint(c->geom.x, ==, before.x);
		g_assert_cmpint(c->geom.y, ==, before.y);
		g_assert_cmpint(c->geom.width, ==, before.width);
		g_assert_cmpint(c->geom.height, ==, before.height);
		g_assert_cmpint(c->scene->node.x, ==, before.x);
		g_assert_cmpint(c->scene->node.y, ==, before.y);
	}

	x11_rig_down(&r);
}

/*
 * A menu that moves after it mapped is drawn where it went.
 *
 * A tooltip that follows the pointer, a submenu re-anchored to fit on
 * screen, a combo dropdown that flips upward: the client moves its
 * own override-redirect window with ConfigureWindow, which needs no
 * permission, and the X server tells the WM after the fact.  gowl read
 * the position once, at map, and never again -- so the picture stayed
 * at the first place while the client believed it had moved, and its
 * clicks landed on whatever was under the new place.
 */
static void
a_menu_that_moves_is_drawn_where_it_went(void)
{
	X11Rig r;
	xcb_window_t win;
	GowlClient *menu;
	struct wlr_surface *surface;

	if (!x11_rig_up(&r, "x11-menu-move"))
		return;

	win = x11_rig_create_override_redirect(&r, TRUE, XCB_WINDOW_NONE,
	                                       40, 40, 120, 80);
	menu = x11_rig_map_unmanaged(&r, win, 50, 50);
	g_assert_nonnull(menu);
	surface = gowl_client_get_wlr_surface(menu);
	g_assert_nonnull(surface);

	x11_rig_configure(&r, win, 300, 200, 120, 80);
	X11_RIG_AWAIT(&r, x11_rig_surface_at(&r, 310, 210) == surface, 3);

	g_assert_true(x11_rig_surface_at(&r, 310, 210) == surface);
	g_assert_true(x11_rig_surface_at(&r, 50, 50) != surface);
	g_assert_cmpint(menu->scene->node.x, ==, 300);
	g_assert_cmpint(menu->scene->node.y, ==, 200);

	x11_rig_down(&r);
}

/*
 * An urgency hint marks the window.
 *
 * "Your download finished", "someone messaged you", "the game is
 * ready": an X11 client that wants attention sets the UrgencyHint bit
 * in WM_HINTS.  Wayland clients reach the same flag through
 * xdg-activation and the bar shows their tag in the urgent colour; X11
 * clients set the hint and nothing happened, because gowl never
 * listened for it.
 */
static void
an_urgent_hint_marks_the_window(void)
{
	X11Rig r;
	xcb_window_t a_win, b_win;
	GowlClient *a, *b;

	if (!x11_rig_up(&r, "x11-urgent"))
		return;

	a_win = x11_rig_create_toplevel(&r, "focused", 0, 0, 300, 200);
	a = x11_rig_map_managed(&r, a_win);
	b_win = x11_rig_create_toplevel(&r, "other", 0, 0, 300, 200);
	b = x11_rig_map_managed(&r, b_win);
	g_assert_nonnull(a);
	g_assert_nonnull(b);

	gowl_compositor_focus_client(r.compositor, a, TRUE);
	x11_rig_pump(&r, 50);
	g_assert_true(x11_rig_keyboard_focus(&r)
	              == gowl_client_get_wlr_surface(a));

	/* The other window asks for attention. */
	x11_rig_set_urgent(&r, b_win, TRUE);
	X11_RIG_AWAIT(&r, gowl_client_get_urgent(b), 3);
	g_assert_true(gowl_client_get_urgent(b));

	/* And withdraws it. */
	x11_rig_set_urgent(&r, b_win, FALSE);
	X11_RIG_AWAIT(&r, !gowl_client_get_urgent(b), 3);
	g_assert_false(gowl_client_get_urgent(b));

	/* The focused window asking for attention is already looked at:
	 * dwl ignores it and so does gowl, or the window the user is
	 * typing into would turn red. */
	x11_rig_set_urgent(&r, a_win, TRUE);
	x11_rig_pump(&r, 300);
	g_assert_false(gowl_client_get_urgent(a));

	x11_rig_down(&r);
}

/*
 * A menu over a fullscreen window can be seen.
 *
 * Steam Big Picture, a wine game in fullscreen, Zoom sharing a screen
 * full-window: their own menus and tooltips are override-redirect
 * windows.  gowl drew unmanaged surfaces in the FLOAT layer, which sits
 * BELOW the FS layer -- and below the fullscreen backdrop rect that
 * lives there too -- so every menu a fullscreen X11 program opened was
 * drawn underneath it, invisible and unclickable.  dwl keeps a layer
 * for them above FS.
 */
static void
a_menu_over_a_fullscreen_window_is_seen(void)
{
	X11Rig r;
	xcb_window_t win, menu_win;
	GowlClient *c, *menu;

	if (!x11_rig_up(&r, "x11-fs-menu"))
		return;

	win = x11_rig_create_toplevel(&r, "game", 0, 0, 300, 200);
	c = x11_rig_map_managed(&r, win);
	g_assert_nonnull(c);
	gowl_compositor_set_client_fullscreen(r.compositor, c, TRUE);
	x11_rig_pump(&r, 200);
	g_assert_true(c->isfullscreen);
	g_assert_true(x11_rig_surface_at(&r, 50, 50)
	              == gowl_client_get_wlr_surface(c));

	menu_win = x11_rig_create_override_redirect(&r, TRUE, win,
	                                            40, 40, 120, 80);
	x11_rig_map(&r, menu_win);
	X11_RIG_AWAIT(&r, x11_rig_unmanaged_at(&r, 50, 50) != NULL, 3);

	menu = x11_rig_unmanaged_at(&r, 50, 50);
	g_assert_nonnull(menu);
	g_assert_cmpuint(menu->xwayland_surface->window_id, ==, menu_win);

	x11_rig_down(&r);
}

/*
 * Buttons an X11 window saw since @r was last drained: presses in
 * @presses, releases in @releases, and the window-local position of
 * the last press in @px/@py.
 */
static void
count_buttons(X11Rig *r, gint *presses, gint *releases, gint *px, gint *py)
{
	xcb_generic_event_t *ev;

	*presses = *releases = 0;
	x11_rig_pump(r, 100);
	while ((ev = xcb_poll_for_event(r->conn)) != NULL) {
		guint8 type = ev->response_type & 0x7f;

		if (type == XCB_BUTTON_PRESS) {
			xcb_button_press_event_t *b =
				(xcb_button_press_event_t *)ev;

			(*presses)++;
			*px = b->event_x;
			*py = b->event_y;
		} else if (type == XCB_BUTTON_RELEASE) {
			(*releases)++;
		}
		free(ev);
	}
}

static void
click_at(X11Rig *r, gdouble x, gdouble y)
{
	gowl_compositor_inject_pointer_warp(r->compositor, x, y);
	x11_rig_pump(r, 30);
	gowl_compositor_inject_button(r->compositor, BTN_LEFT, TRUE);
	x11_rig_pump(r, 30);
	gowl_compositor_inject_button(r->compositor, BTN_LEFT, FALSE);
}

/*
 * A window that started its own move still takes clicks where it went.
 *
 * Steam, Electron and wine title bars, and GTK header bars on Wayland,
 * take the PRESS and then ask the window manager to move them
 * (_NET_WM_MOVERESIZE, xdg_toplevel.move).  Ending that grab swallowed
 * the release, so the seat counted the button as held for good; wlroots
 * forwards only the first press of a held button, and every later click
 * on the moved window went nowhere -- the window was drawn at its new
 * place and answered none of its buttons there.
 */
static void
a_window_that_moved_itself_takes_clicks_where_it_went(void)
{
	X11Rig r;
	xcb_window_t win;
	GowlClient *c;
	gint i, presses, releases, px = -1, py = -1;
	uint32_t mask = XCB_EVENT_MASK_BUTTON_PRESS
	                | XCB_EVENT_MASK_BUTTON_RELEASE;

	if (!x11_rig_up(&r, "x11-self-move"))
		return;
	win = x11_rig_create_toplevel(&r, "mover", 0, 0, 300, 200);
	xcb_change_window_attributes(r.conn, win, XCB_CW_EVENT_MASK, &mask);
	xcb_flush(r.conn);
	c = x11_rig_map_managed(&r, win);
	g_assert_nonnull(c);
	gowl_compositor_set_floating(r.compositor, c, TRUE);
	gowl_compositor_resize_client(r.compositor, c, 100, 100, 400, 300);
	x11_rig_pump(&r, 200);
	count_buttons(&r, &presses, &releases, &px, &py);

	/* The press lands in the window, which then asks to be moved. */
	gowl_compositor_inject_pointer_warp(r.compositor, 200, 150);
	x11_rig_pump(&r, 20);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	x11_rig_pump(&r, 30);
	g_assert_true(gowl_compositor_begin_move(r.compositor, c));
	for (i = 1; i <= 60; i++) {
		gowl_compositor_inject_pointer_warp(r.compositor,
		                                    200 + i * 10, 150 + i * 5);
		x11_rig_pump(&r, 2);
	}
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	count_buttons(&r, &presses, &releases, &px, &py);
	g_assert_cmpint(c->geom.x, ==, 700);
	g_assert_cmpint(c->geom.y, ==, 400);

	/* The window saw its press end, and the seat holds nothing. */
	g_assert_cmpint(presses, ==, 1);
	g_assert_cmpint(releases, ==, 1);
	g_assert_cmpuint(r.compositor->wlr_seat->pointer_state.button_count,
	                 ==, 0);

	/* A click where the window went reaches it, at the right spot. */
	click_at(&r, 800, 450);
	count_buttons(&r, &presses, &releases, &px, &py);
	g_assert_cmpint(presses, ==, 1);
	g_assert_cmpint(releases, ==, 1);
	g_assert_cmpint(px, ==, 800 - 700 - (gint)c->bw);
	g_assert_cmpint(py, ==, 450 - 400 - (gint)c->bw);

	/* And one where it was reaches nothing. */
	click_at(&r, 200, 150);
	count_buttons(&r, &presses, &releases, &px, &py);
	g_assert_cmpint(presses, ==, 0);

	x11_rig_down(&r);
}

/*
 * A menu cannot be dragged, and no window's grab outlives it.
 *
 * An override-redirect window (a menu, a tooltip, a drag image) is not
 * managed: nothing places it and its unmap takes a path of its own.
 * _NET_WM_MOVERESIZE from one started a move grab all the same, and
 * that unmap never cleared grabbed_client -- the next pointer motion
 * moved freed memory (found under ASan with a real Xwayland).  Now the
 * grab is refused, whether the window asks or the compositor is asked,
 * and a managed window's grab is dropped with the window.
 */
static void
a_menu_cannot_be_dragged(void)
{
	X11Rig r;
	xcb_window_t menu_win, win;
	GowlClient *menu, *c;
	xcb_client_message_event_t ev;
	xcb_atom_t moveresize;

	if (!x11_rig_up(&r, "x11-menu-drag"))
		return;
	moveresize = x11_rig_intern(r.conn, "_NET_WM_MOVERESIZE");
	menu_win = x11_rig_create_override_redirect(&r, FALSE, XCB_WINDOW_NONE,
	                                            100, 100, 200, 150);
	menu = x11_rig_map_unmanaged(&r, menu_win, 150, 150);
	g_assert_nonnull(menu);

	/* Asked directly. */
	g_assert_false(gowl_compositor_begin_move(r.compositor, menu));
	g_assert_null(r.compositor->grabbed_client);

	/* Asked by the window, with a button down on it as a real drag
	 * has. */
	gowl_compositor_inject_pointer_warp(r.compositor, 150, 150);
	x11_rig_pump(&r, 20);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	x11_rig_pump(&r, 30);
	memset(&ev, 0, sizeof ev);
	ev.response_type = XCB_CLIENT_MESSAGE;
	ev.format = 32;
	ev.window = menu_win;
	ev.type = moveresize;
	ev.data.data32[0] = 150;
	ev.data.data32[1] = 150;
	ev.data.data32[2] = 8;   /* _NET_WM_MOVERESIZE_MOVE */
	ev.data.data32[3] = 1;
	ev.data.data32[4] = 1;
	xcb_send_event(r.conn, 0, r.screen->root,
	               XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT
	               | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
	               (const char *)&ev);
	xcb_flush(r.conn);
	x11_rig_pump(&r, 200);
	g_assert_null(r.compositor->grabbed_client);
	g_assert_cmpint(r.compositor->cursor_mode, !=, GOWL_CURSOR_MODE_MOVE);

	xcb_destroy_window(r.conn, menu_win);
	xcb_flush(r.conn);
	x11_rig_pump(&r, 100);
	gowl_compositor_inject_pointer_warp(r.compositor, 300, 300);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	x11_rig_pump(&r, 30);

	/* A managed window destroyed in the middle of its own move takes
	 * the grab with it. */
	win = x11_rig_create_toplevel(&r, "dragged", 0, 0, 300, 200);
	c = x11_rig_map_managed(&r, win);
	g_assert_nonnull(c);
	gowl_compositor_inject_pointer_warp(r.compositor, 200, 150);
	x11_rig_pump(&r, 20);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, TRUE);
	x11_rig_pump(&r, 30);
	g_assert_true(gowl_compositor_begin_move(r.compositor, c));
	g_assert_true(r.compositor->grabbed_client == c);
	xcb_destroy_window(r.conn, win);
	xcb_flush(r.conn);
	X11_RIG_AWAIT(&r, r.compositor->grabbed_client == NULL, 3);
	g_assert_null(r.compositor->grabbed_client);
	g_assert_cmpint(r.compositor->cursor_mode, ==, GOWL_CURSOR_MODE_NORMAL);
	gowl_compositor_inject_pointer_warp(r.compositor, 400, 300);
	gowl_compositor_inject_button(r.compositor, BTN_LEFT, FALSE);
	x11_rig_pump(&r, 30);
	g_assert_cmpuint(r.compositor->wlr_seat->pointer_state.button_count,
	                 ==, 0);

	x11_rig_down(&r);
}

#else /* !GOWL_HAVE_XWAYLAND */

static void skip(void) { g_test_skip("built without Xwayland"); }
static void a_transient_floats_on_its_parent(void) { skip(); }
static void a_floating_window_that_configures_itself_is_followed(void) { skip(); }
static void a_staged_or_embedded_window_keeps_its_place(void) { skip(); }
static void a_menu_that_moves_is_drawn_where_it_went(void) { skip(); }
static void an_urgent_hint_marks_the_window(void) { skip(); }
static void a_menu_over_a_fullscreen_window_is_seen(void) { skip(); }
static void a_window_that_moved_itself_takes_clicks_where_it_went(void) { skip(); }
static void a_menu_cannot_be_dragged(void) { skip(); }

#endif

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/x11/a-transient-floats-on-its-parent",
	                a_transient_floats_on_its_parent);
	g_test_add_func("/x11/a-floating-window-that-configures-itself-is-followed",
	                a_floating_window_that_configures_itself_is_followed);
	g_test_add_func("/x11/a-staged-or-embedded-window-keeps-its-place",
	                a_staged_or_embedded_window_keeps_its_place);
	g_test_add_func("/x11/a-menu-that-moves-is-drawn-where-it-went",
	                a_menu_that_moves_is_drawn_where_it_went);
	g_test_add_func("/x11/an-urgent-hint-marks-the-window",
	                an_urgent_hint_marks_the_window);
	g_test_add_func("/x11/a-menu-over-a-fullscreen-window-is-seen",
	                a_menu_over_a_fullscreen_window_is_seen);
	g_test_add_func("/x11/a-window-that-moved-itself-takes-clicks-where-it-went",
	                a_window_that_moved_itself_takes_clicks_where_it_went);
	g_test_add_func("/x11/a-menu-cannot-be-dragged",
	                a_menu_cannot_be_dragged);

	return g_test_run();
}
