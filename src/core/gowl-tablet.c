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
 * gowl-tablet.c -- graphics tablets (tablet-v2)
 *
 * Before this, gowl's new-input handler knew about keyboards, pointers
 * and switches, and everything else fell into `default: break;'.  A pen
 * therefore did nothing at all: not a stroke, not a click, not even
 * cursor motion.
 *
 * Two audiences, and both have to be served from the same events:
 *
 *   - clients that speak tablet-v2 (GTK3 and GTK4 both do) get real
 *     tool events, with pressure, tilt, distance and rotation.  That is
 *     what makes a pen a pen -- cmacs's org-ex ink already reads
 *     GDK_AXIS_PRESSURE and scales stroke width by it, and has simply
 *     never received a non-1.0 value under gowl.
 *   - everything else gets pointer emulation, because a pen that cannot
 *     click a GTK2 dialog or an X11 app is not much better than a pen
 *     that does nothing.
 *
 * Which one a given event takes is decided per motion, by asking
 * whether the surface under the tool accepts tablet-v2.  A tool can
 * therefore cross from an inking buffer onto a menu and keep working.
 *
 * Except while it is pressed.  A press is routed once, and everything
 * until its release follows it: a stroke begun as a mouse drag stays a
 * mouse drag over an inking canvas, a stroke begun as ink stays ink
 * over a plain widget, and the release goes the way the press went.
 * Deciding the release by what was under the pen at the time is how a
 * press sent as BTN_LEFT ended as a tool up, leaving the seat holding
 * BTN_LEFT for good -- after which every click, from any device, was
 * dropped as a repeat.  The emulated button goes through the
 * compositor's whole button path (gowl_compositor_handle_pointer_button),
 * not straight to the seat, so focus on click, the bar, modules and the
 * end of a window drag work with a pen as they do with a mouse.
 */

#include "gowl-tablet.h"
#include "gowl-core-private.h"
#include "gowl-compositor.h"
#include "gowl-seat.h"

#include <math.h>
#include <linux/input-event-codes.h>

#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_tablet_pad.h>
#include <wlr/types/wlr_tablet_tool.h>
#include <wlr/types/wlr_tablet_v2.h>
#include <wlr/types/wlr_input_device.h>

/* ── Helpers ─────────────────────────────────────────────────────── */

/* A timestamp for a release no device sent (CLOCK_MONOTONIC, ms). */
static guint32
tablet_now_msec(void)
{
	return (guint32)(g_get_monotonic_time() / 1000);
}

/*
 * The surface under the tool, and whether it speaks tablet-v2.
 *
 * Note this asks about the surface under the CURSOR, which the caller
 * has already warped for this event.  Doing it in that order is what
 * lets a tool decide per-event: the answer changes the moment the pen
 * crosses from an inking canvas onto a plain widget.
 */
static struct wlr_surface *
tablet_surface_under(GowlCompositor *self, gdouble *sx, gdouble *sy)
{
	struct wlr_surface *surface = NULL;

	gowl_compositor_surface_at(self, self->wlr_cursor->x,
	                            self->wlr_cursor->y, &surface, sx, sy);
	return surface;
}

/*
 * Map a stylus button onto a pointer button for the emulation path.
 * The tip is handled separately; these are the barrel buttons.
 */
static guint32
tablet_button_to_pointer(guint32 button)
{
	switch (button) {
	case BTN_STYLUS:  return BTN_RIGHT;
	case BTN_STYLUS2: return BTN_MIDDLE;
	case BTN_STYLUS3: return BTN_SIDE;
	default:          return BTN_LEFT;
	}
}

/* The barrel buttons button_route is indexed by. */
static const guint32 barrel_buttons[GOWL_TABLET_BARREL_BUTTONS] = {
	BTN_STYLUS, BTN_STYLUS2, BTN_STYLUS3
};

/* The slot in button_route for a barrel button, or -1 for one gowl
 * does not track (an unusual tool; its release is decided as before). */
static gint
tablet_button_slot(guint32 button)
{
	gint i;

	for (i = 0; i < GOWL_TABLET_BARREL_BUTTONS; i++)
		if (barrel_buttons[i] == button)
			return i;
	return -1;
}

/*
 * Ends a stroke: the release for the tip, sent the way its press went.
 * Called by the tip coming up and by the pen leaving proximity with the
 * tip still down, which nothing else would ever end.
 */
static void
tablet_tip_release(GowlTabletTool *tool, guint32 time_msec)
{
	switch (tool->tip_route) {
	case GOWL_TABLET_ROUTE_TABLET:
		wlr_tablet_v2_tablet_tool_notify_up(tool->tool_v2);
		/* A move or resize the window started on this stroke ends
		 * with it, as a mouse's ends with its button. */
		gowl_compositor_end_tool_grab(tool->compositor, tool,
		                              time_msec);
		break;
	case GOWL_TABLET_ROUTE_POINTER:
		gowl_compositor_handle_pointer_button(
			tool->compositor, BTN_LEFT,
			WL_POINTER_BUTTON_STATE_RELEASED, time_msec);
		break;
	case GOWL_TABLET_ROUTE_NONE:
	default:
		break;
	}
	tool->tip_route = GOWL_TABLET_ROUTE_NONE;
	tool->tip_down = FALSE;
}

static void on_tool_destroy    (struct wl_listener *listener, void *data);
static void on_tool_set_cursor (struct wl_listener *listener, void *data);

/*
 * Find or create the per-tool state.  libinput reports a tool the
 * first time it is seen and again after it leaves and returns, so the
 * lookup is lazy and cached on the wlroots object rather than searched
 * for on every event.
 */
static GowlTabletTool *
tablet_tool_get(GowlCompositor         *self,
                 struct wlr_tablet_tool *wlr_tool)
{
	GowlTabletTool *tool;

	if (wlr_tool->data != NULL)
		return (GowlTabletTool *)wlr_tool->data;

	tool = g_new0(GowlTabletTool, 1);
	tool->compositor = self;
	tool->wlr_tool = wlr_tool;
	/* Our destroy listener goes on BEFORE wlr_tablet_tool_create()
	 * adds wlroots' own: listeners run in the order they were added,
	 * so on_tool_destroy() still has a live tool_v2 -- to end a stroke
	 * through it and to take our set_cursor listener off its signal,
	 * which would otherwise be unlinked from freed memory. */
	tool->destroy.notify = on_tool_destroy;
	wl_signal_add(&wlr_tool->events.destroy, &tool->destroy);
	tool->tool_v2 = wlr_tablet_tool_create(self->tablet_manager,
	                                        self->wlr_seat, wlr_tool);
	if (tool->tool_v2 == NULL) {
		g_warning("gowl_tablet: could not create tablet tool");
		wl_list_remove(&tool->destroy.link);
		g_free(tool);
		return NULL;
	}

	wlr_tool->data = tool;
	tool->set_cursor.notify = on_tool_set_cursor;
	wl_signal_add(&tool->tool_v2->events.set_cursor, &tool->set_cursor);
	wl_list_insert(&self->tablet_tools, &tool->link);

	g_debug("gowl_tablet: tool added (pressure=%s tilt=%s)",
	        wlr_tool->pressure ? "yes" : "no",
	        wlr_tool->tilt ? "yes" : "no");
	return tool;
}

/*
 * The release of barrel button @button, sent the way its press went;
 * nothing for a button that is not down.
 */
static void
tablet_button_release(GowlTabletTool *tool, guint32 button,
                      guint32 time_msec)
{
	gint slot = tablet_button_slot(button);

	if (slot < 0)
		return;
	switch (tool->button_route[slot]) {
	case GOWL_TABLET_ROUTE_TABLET:
		/* The tool notifier takes the PAD button-state enum --
		 * that is wlroots' own signature, not a mistake here. */
		wlr_tablet_v2_tablet_tool_notify_button(
			tool->tool_v2, button,
			ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED);
		break;
	case GOWL_TABLET_ROUTE_POINTER:
		gowl_compositor_handle_pointer_button(
			tool->compositor, tablet_button_to_pointer(button),
			WL_POINTER_BUTTON_STATE_RELEASED, time_msec);
		break;
	case GOWL_TABLET_ROUTE_NONE:
	default:
		break;
	}
	tool->button_route[slot] = GOWL_TABLET_ROUTE_NONE;
}

/* ── Event handlers ──────────────────────────────────────────────── */

/*
 * Axis: the pen moved, or changed pressure/tilt/rotation without
 * moving.  Only the axes flagged in updated_axes carry new values --
 * passing a stale one back to the client would jitter the stroke, and
 * NAN is how wlr_cursor spells "this axis did not change".
 */
static void
on_tablet_axis(struct wl_listener *listener, void *data)
{
	GowlTablet *tablet = wl_container_of(listener, tablet, axis);
	struct wlr_tablet_tool_axis_event *ev = data;
	GowlCompositor *self = tablet->compositor;
	GowlTabletTool *tool;
	struct wlr_surface *surface;
	gdouble sx = 0, sy = 0;

	tool = tablet_tool_get(self, ev->tool);
	if (tool == NULL)
		return;
	/* A pen in use is the user at the machine: idle, dpms, the
	 * screenlock's auto-lock (gowl_compositor_note_input_activity). */
	gowl_compositor_note_input_activity(self);

	/* Through the same gate as every pointer: a client's lock or a
	 * compositor confinement holds the pen's cursor too. */
	if (ev->updated_axes & (WLR_TABLET_TOOL_AXIS_X | WLR_TABLET_TOOL_AXIS_Y)) {
		gowl_compositor_warp_absolute_constrained(
			self, &tablet->wlr_tablet->base,
			(ev->updated_axes & WLR_TABLET_TOOL_AXIS_X) ? ev->x : NAN,
			(ev->updated_axes & WLR_TABLET_TOOL_AXIS_Y) ? ev->y : NAN);
	}

	/* A window being moved or resized on this pen's stroke follows
	 * the pen: the compositor's motion path drives the grab.  The
	 * stroke's tool events would only tell the window about a drag it
	 * already handed over. */
	if (self->grab_tool == (gpointer)tool
	    && (self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	        || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE)) {
		gowl_compositor_motionnotify(self, ev->time_msec);
		return;
	}

	surface = tablet_surface_under(self, &sx, &sy);

	/* A stroke keeps the route its press took (see the top of the
	 * file): a mouse drag stays one over an inking canvas, and ink
	 * stays ink, measured from where its surface was, past a plain
	 * widget.  Only a pen that is not pressed is routed per motion. */
	if (tool->tip_route == GOWL_TABLET_ROUTE_TABLET
	    || (tool->tip_route != GOWL_TABLET_ROUTE_POINTER
	        && surface != NULL
	        && wlr_surface_accepts_tablet_v2(surface,
	                                         tablet->tablet_v2))) {
		if (tool->tip_route == GOWL_TABLET_ROUTE_TABLET) {
			sx = self->wlr_cursor->x - tool->tip_origin_x;
			sy = self->wlr_cursor->y - tool->tip_origin_y;
		} else {
			wlr_tablet_v2_tablet_tool_notify_proximity_in(
				tool->tool_v2, tablet->tablet_v2, surface);
		}
		wlr_tablet_v2_tablet_tool_notify_motion(tool->tool_v2, sx, sy);

		if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_PRESSURE)
			wlr_tablet_v2_tablet_tool_notify_pressure(
				tool->tool_v2, ev->pressure);
		if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_DISTANCE)
			wlr_tablet_v2_tablet_tool_notify_distance(
				tool->tool_v2, ev->distance);
		if (ev->updated_axes & (WLR_TABLET_TOOL_AXIS_TILT_X
		                        | WLR_TABLET_TOOL_AXIS_TILT_Y))
			wlr_tablet_v2_tablet_tool_notify_tilt(
				tool->tool_v2, ev->tilt_x, ev->tilt_y);
		if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_ROTATION)
			wlr_tablet_v2_tablet_tool_notify_rotation(
				tool->tool_v2, ev->rotation);
		if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_SLIDER)
			wlr_tablet_v2_tablet_tool_notify_slider(
				tool->tool_v2, ev->slider);
		if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_WHEEL)
			wlr_tablet_v2_tablet_tool_notify_wheel(
				tool->tool_v2, ev->wheel_delta, 0);
		return;
	}

	/* Not a tablet-aware surface: the pen is a mouse.  The full
	 * motionnotify path, so sloppy focus, pointer enter/leave and the
	 * cursor image all behave exactly as they do for a real pointer. */
	wlr_tablet_v2_tablet_tool_notify_proximity_out(tool->tool_v2);
	gowl_compositor_motionnotify(self, ev->time_msec);
}

/*
 * Proximity: the pen entered or left the tablet's hover range.  This is
 * what bounds a stroke session -- a client that never sees proximity_out
 * keeps drawing a cursor for a pen that is in a drawer.
 */
static void
on_tablet_proximity(struct wl_listener *listener, void *data)
{
	GowlTablet *tablet = wl_container_of(listener, tablet, proximity);
	struct wlr_tablet_tool_proximity_event *ev = data;
	GowlCompositor *self = tablet->compositor;
	GowlTabletTool *tool;

	tool = tablet_tool_get(self, ev->tool);
	if (tool == NULL)
		return;
	gowl_compositor_note_input_activity(self);

	if (ev->state == WLR_TABLET_TOOL_PROXIMITY_OUT) {
		gint i;

		/* A pen lifted mid-stroke must not leave the client believing
		 * the tip is still down; nothing else will ever tell it.
		 * Nor a barrel button held as it left. */
		if (tool->tip_route != GOWL_TABLET_ROUTE_NONE)
			tablet_tip_release(tool, ev->time_msec);
		for (i = 0; i < GOWL_TABLET_BARREL_BUTTONS; i++)
			tablet_button_release(tool, barrel_buttons[i],
			                      ev->time_msec);
		wlr_tablet_v2_tablet_tool_notify_proximity_out(tool->tool_v2);
		return;
	}

	gowl_compositor_warp_absolute_constrained(
		self, &tablet->wlr_tablet->base, ev->x, ev->y);
	gowl_compositor_motionnotify(self, ev->time_msec);
}

/*
 * Tip: the pen touched down or lifted.  On a tablet-aware surface this
 * is a tool down/up; everywhere else it is a left click, which is what
 * makes the pen usable as a pointing device.
 */
static void
on_tablet_tip(struct wl_listener *listener, void *data)
{
	GowlTablet *tablet = wl_container_of(listener, tablet, tip);
	struct wlr_tablet_tool_tip_event *ev = data;
	GowlCompositor *self = tablet->compositor;
	GowlTabletTool *tool;
	struct wlr_surface *surface;
	gdouble sx = 0, sy = 0;

	tool = tablet_tool_get(self, ev->tool);
	if (tool == NULL)
		return;
	gowl_compositor_note_input_activity(self);

	/* Up: the way it went down, whatever is under the pen now. */
	if (ev->state != WLR_TABLET_TOOL_TIP_DOWN) {
		tablet_tip_release(tool, ev->time_msec);
		return;
	}
	/* A second down without an up between (a device that lost one)
	 * ends the first stroke before beginning the next. */
	if (tool->tip_route != GOWL_TABLET_ROUTE_NONE)
		tablet_tip_release(tool, ev->time_msec);

	surface = tablet_surface_under(self, &sx, &sy);
	tool->tip_down = TRUE;

	if (surface != NULL
	    && wlr_surface_accepts_tablet_v2(surface, tablet->tablet_v2)) {
		/* Proximity in first: a tip can come down on a surface the
		 * last motion did not reach (the pen moved onto it in the
		 * same frame), and a down for no surface goes nowhere. */
		wlr_tablet_v2_tablet_tool_notify_proximity_in(
			tool->tool_v2, tablet->tablet_v2, surface);
		wlr_tablet_v2_tablet_tool_notify_down(tool->tool_v2);
		/* wlroots' implicit tool grab keeps the stroke on this
		 * surface until the up, wherever the pen goes. */
		wlr_tablet_tool_v2_start_implicit_grab(tool->tool_v2);
		tool->tip_route = GOWL_TABLET_ROUTE_TABLET;
		tool->tip_origin_x = self->wlr_cursor->x - sx;
		tool->tip_origin_y = self->wlr_cursor->y - sy;
		return;
	}

	tool->tip_route = GOWL_TABLET_ROUTE_POINTER;
	gowl_compositor_handle_pointer_button(self, BTN_LEFT,
		WL_POINTER_BUTTON_STATE_PRESSED, ev->time_msec);
}

/* Barrel buttons, routed the same way as the tip. */
static void
on_tablet_button(struct wl_listener *listener, void *data)
{
	GowlTablet *tablet = wl_container_of(listener, tablet, button);
	struct wlr_tablet_tool_button_event *ev = data;
	GowlCompositor *self = tablet->compositor;
	GowlTabletTool *tool;
	struct wlr_surface *surface;
	GowlTabletRoute route;
	gdouble sx = 0, sy = 0;
	gint slot;

	tool = tablet_tool_get(self, ev->tool);
	if (tool == NULL)
		return;
	gowl_compositor_note_input_activity(self);

	slot = tablet_button_slot(ev->button);

	/* A tracked button comes up the way it went down. */
	if (ev->state != WLR_BUTTON_PRESSED && slot >= 0) {
		tablet_button_release(tool, ev->button, ev->time_msec);
		return;
	}

	/* A stroke in progress decides for the buttons pressed during
	 * it; otherwise the surface under the pen does. */
	if (tool->tip_route == GOWL_TABLET_ROUTE_TABLET)
		route = GOWL_TABLET_ROUTE_TABLET;
	else if (tool->tip_route == GOWL_TABLET_ROUTE_POINTER)
		route = GOWL_TABLET_ROUTE_POINTER;
	else {
		surface = tablet_surface_under(self, &sx, &sy);
		route = (surface != NULL
		         && wlr_surface_accepts_tablet_v2(surface,
		                                          tablet->tablet_v2))
			? GOWL_TABLET_ROUTE_TABLET : GOWL_TABLET_ROUTE_POINTER;
	}
	if (slot >= 0)
		tool->button_route[slot] = route;

	if (route == GOWL_TABLET_ROUTE_TABLET) {
		/* The tool notifier takes the PAD button-state enum -- that
		 * is wlroots' own signature, not a mistake here. */
		wlr_tablet_v2_tablet_tool_notify_button(
			tool->tool_v2, ev->button,
			ev->state == WLR_BUTTON_PRESSED
			? ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED
			: ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED);
		return;
	}

	gowl_compositor_handle_pointer_button(
		self, tablet_button_to_pointer(ev->button),
		ev->state == WLR_BUTTON_PRESSED
		? WL_POINTER_BUTTON_STATE_PRESSED
		: WL_POINTER_BUTTON_STATE_RELEASED,
		ev->time_msec);
}

/* ── Lifetime ────────────────────────────────────────────────────── */

/* Frees a tool's state; no events are sent. */
static void
tool_free(GowlTabletTool *tool)
{
	gowl_compositor_end_tool_grab(tool->compositor, tool, 0);
	wl_list_remove(&tool->destroy.link);
	wl_list_remove(&tool->set_cursor.link);
	wl_list_remove(&tool->link);
	if (tool->wlr_tool != NULL)
		tool->wlr_tool->data = NULL;
	g_free(tool);
}

/*
 * The tool is going away -- in practice with its tablet: unplugged, a
 * Bluetooth tablet gone to sleep, a USB reset.  No tip-up and no
 * proximity-out come first, so nothing else would ever end a stroke in
 * progress.  One sent as a MOUSE button was the bad case: the seat kept
 * BTN_LEFT, every later left press from any device was dropped as a
 * repeat, and the implicit grab pinned the pointer to the window the
 * pen pressed in.  Every press is released here the way it went down,
 * exactly as a proximity-out would; tool_v2 is still alive (see
 * tablet_tool_get() for the listener order).
 */
static void
on_tool_destroy(struct wl_listener *listener, void *data)
{
	GowlTabletTool *tool = wl_container_of(listener, tool, destroy);
	gint i;

	(void)data;
	if (tool->tip_route != GOWL_TABLET_ROUTE_NONE)
		tablet_tip_release(tool, tablet_now_msec());
	for (i = 0; i < GOWL_TABLET_BARREL_BUTTONS; i++)
		tablet_button_release(tool, barrel_buttons[i],
		                      tablet_now_msec());
	tool_free(tool);
}

/*
 * tablet-v2 tool.set_cursor: the cursor a tablet-aware client wants
 * for the pen over it.  Nothing listened, so a pen over a GTK4 or
 * Krita canvas showed whatever the mouse had last left there -- often
 * an I-beam, or nothing at all when a client had hidden it.  Same
 * rules as the pointer's: only the client the pen is over, and never
 * while a move or resize owns the cursor image.
 */
static void
on_tool_set_cursor(struct wl_listener *listener, void *data)
{
	GowlTabletTool *tool = wl_container_of(listener, tool, set_cursor);
	struct wlr_tablet_v2_event_cursor *ev = data;
	GowlCompositor *self = tool->compositor;

	if (ev == NULL || ev->seat_client == NULL || self->wlr_cursor == NULL)
		return;
	if (self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	    || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE)
		return;
	if (!gowl_tablet_tool_owns_cursor(tool->tool_v2,
	                                  ev->seat_client->client))
		return;
	wlr_cursor_set_surface(self->wlr_cursor, ev->surface,
	                       ev->hotspot_x, ev->hotspot_y);
}

gboolean
gowl_tablet_tool_owns_cursor(
	struct wlr_tablet_v2_tablet_tool *tool_v2,
	struct wl_client                 *client
){
	if (tool_v2 == NULL || client == NULL
	    || tool_v2->focused_surface == NULL
	    || tool_v2->focused_surface->resource == NULL)
		return FALSE;
	return wl_resource_get_client(tool_v2->focused_surface->resource)
	       == client;
}

void
gowl_tablet_end_strokes(GowlCompositor *self, guint32 time_msec)
{
	GowlTabletTool *tool;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->tablet_tools.next == NULL)   /* never initialised */
		return;
	if (time_msec == 0)
		time_msec = tablet_now_msec();
	wl_list_for_each(tool, &self->tablet_tools, link) {
		gint i;

		if (tool->tip_route != GOWL_TABLET_ROUTE_NONE)
			tablet_tip_release(tool, time_msec);
		for (i = 0; i < GOWL_TABLET_BARREL_BUTTONS; i++)
			tablet_button_release(tool, barrel_buttons[i],
			                      time_msec);
		/* Out of the window it was over, so the next motion is
		 * routed afresh -- to the lock surface, the only thing the
		 * hit test finds while locked. */
		if (tool->tool_v2 != NULL)
			wlr_tablet_v2_tablet_tool_notify_proximity_out(
				tool->tool_v2);
	}
}

/**
 * gowl_tablet_tool_for_grab:
 * @self: the compositor
 * @root: (nullable): the root surface of the window asking to be moved
 * @serial: the serial its move or resize request names
 *
 * The pen whose stroke a window's xdg_toplevel.move / .resize answers:
 * its tip is down, as a tablet stroke (a tablet-aware window was given
 * a tool down, not a click), on @root's surface tree, and @serial is
 * that down's serial.  A tablet-aware toolkit (GTK 4 on a pen) starts a
 * title-bar drag with the tool's serial, which the pointer check in
 * client_may_start_grab() rightly refused -- so a pen could not move
 * such a window by its title bar.
 *
 * Returns: (transfer none) (nullable): the tool (a #GowlTabletTool),
 *   or %NULL when no pen's stroke matches
 */
gpointer
gowl_tablet_tool_for_grab(
	GowlCompositor     *self,
	struct wlr_surface *root,
	guint32             serial
){
	GowlTabletTool *tool;

	if (self == NULL || root == NULL || self->tablet_tools.next == NULL)
		return NULL;
	wl_list_for_each(tool, &self->tablet_tools, link) {
		struct wlr_tablet_v2_tablet_tool *t = tool->tool_v2;

		if (tool->tip_route != GOWL_TABLET_ROUTE_TABLET || t == NULL
		    || !t->is_down || t->down_serial != serial
		    || t->focused_surface == NULL)
			continue;
		if (wlr_surface_get_root_surface(t->focused_surface) == root)
			return tool;
	}
	return NULL;
}

static void
on_tablet_destroy(struct wl_listener *listener, void *data)
{
	GowlTablet *tablet = wl_container_of(listener, tablet, destroy);

	(void)data;
	wl_list_remove(&tablet->axis.link);
	wl_list_remove(&tablet->proximity.link);
	wl_list_remove(&tablet->tip.link);
	wl_list_remove(&tablet->button.link);
	wl_list_remove(&tablet->destroy.link);
	wl_list_remove(&tablet->link);
	g_free(tablet);
}

static void
on_pad_destroy(struct wl_listener *listener, void *data)
{
	GowlTabletPad *pad = wl_container_of(listener, pad, destroy);

	(void)data;
	wl_list_remove(&pad->destroy.link);
	wl_list_remove(&pad->link);
	g_free(pad);
}

/* ── Public API ──────────────────────────────────────────────────── */

void
gowl_tablet_manager_init(GowlCompositor *self)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	wl_list_init(&self->tablets);
	wl_list_init(&self->tablet_tools);
	wl_list_init(&self->tablet_pads);

	self->tablet_manager = wlr_tablet_v2_create(self->wl_display);
	if (self->tablet_manager == NULL)
		g_warning("gowl_tablet: tablet-v2 global not created; "
		          "pens will not work");
}

gboolean
gowl_tablet_new_device(GowlCompositor *self, struct wlr_input_device *device)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(device != NULL, FALSE);

	if (self->tablet_manager == NULL)
		return FALSE;

	if (device->type == WLR_INPUT_DEVICE_TABLET) {
		GowlTablet *tablet = g_new0(GowlTablet, 1);

		tablet->compositor = self;
		tablet->wlr_tablet = wlr_tablet_from_input_device(device);
		tablet->tablet_v2 = wlr_tablet_create(self->tablet_manager,
		                                       self->wlr_seat, device);
		if (tablet->tablet_v2 == NULL) {
			g_warning("gowl_tablet: could not create tablet for '%s'",
			          device->name ? device->name : "(unnamed)");
			g_free(tablet);
			return FALSE;
		}

		/* Attached to the cursor so wlroots maps the tablet's absolute
		 * 0..1 coordinates onto the output layout for us -- including
		 * any per-device output mapping libinput reports. */
		wlr_cursor_attach_input_device(self->wlr_cursor, device);

		tablet->axis.notify = on_tablet_axis;
		wl_signal_add(&tablet->wlr_tablet->events.axis, &tablet->axis);
		tablet->proximity.notify = on_tablet_proximity;
		wl_signal_add(&tablet->wlr_tablet->events.proximity,
		              &tablet->proximity);
		tablet->tip.notify = on_tablet_tip;
		wl_signal_add(&tablet->wlr_tablet->events.tip, &tablet->tip);
		tablet->button.notify = on_tablet_button;
		wl_signal_add(&tablet->wlr_tablet->events.button, &tablet->button);
		tablet->destroy.notify = on_tablet_destroy;
		wl_signal_add(&device->events.destroy, &tablet->destroy);

		wl_list_insert(&self->tablets, &tablet->link);
		/* The `input:' section reaches tablets as it does mice and
		 * keyboards (class `tablet', or the device's name): a
		 * left-handed pen user's `left-handed'/`rotation', or
		 * `enabled: false', did nothing before. */
		gowl_input_config_track_device(self, device);

		g_message("gowl: tablet '%s' attached (%.0fx%.0f mm)",
		          device->name ? device->name : "(unnamed)",
		          tablet->wlr_tablet->width_mm,
		          tablet->wlr_tablet->height_mm);
		return TRUE;
	}

	if (device->type == WLR_INPUT_DEVICE_TABLET_PAD) {
		GowlTabletPad *pad = g_new0(GowlTabletPad, 1);

		pad->compositor = self;
		pad->pad_v2 = wlr_tablet_pad_create(self->tablet_manager,
		                                     self->wlr_seat, device);
		if (pad->pad_v2 == NULL) {
			g_free(pad);
			return FALSE;
		}

		/* Presented to clients, but gowl binds nothing to the pad's own
		 * buttons: what they should do is a user decision, and the
		 * keybind table is where user decisions live. */
		pad->destroy.notify = on_pad_destroy;
		wl_signal_add(&device->events.destroy, &pad->destroy);
		wl_list_insert(&self->tablet_pads, &pad->link);
		gowl_input_config_track_device(self, device);

		g_debug("gowl_tablet: pad '%s' attached",
		        device->name ? device->name : "(unnamed)");
		return TRUE;
	}

	return FALSE;
}

void
gowl_tablet_finish(GowlCompositor *self)
{
	GowlTablet *tablet, *tablet_tmp;
	GowlTabletTool *tool, *tool_tmp;
	GowlTabletPad *pad, *pad_tmp;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->tablets.next == NULL)   /* never initialised */
		return;

	wl_list_for_each_safe(tablet, tablet_tmp, &self->tablets, link)
		on_tablet_destroy(&tablet->destroy, NULL);
	wl_list_for_each_safe(tool, tool_tmp, &self->tablet_tools, link)
		tool_free(tool);
	wl_list_for_each_safe(pad, pad_tmp, &self->tablet_pads, link)
		on_pad_destroy(&pad->destroy, NULL);
}

gboolean
gowl_tablet_has_devices(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	if (self->tablets.next == NULL)
		return FALSE;
	return !wl_list_empty(&self->tablets);
}
