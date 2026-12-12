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

#include "gowl-core-private.h"

/**
 * GowlCursor:
 *
 * Wraps the wlroots cursor and xcursor manager for the GObject side:
 * the ::motion, ::button and ::axis signals and the read-only #GowlCursor:mode
 * property.  The interaction mode itself is the compositor's (it is
 * what move and resize run on); this object reads it, it does not keep
 * a copy.  The struct definition lives in gowl-core-private.h.
 *
 * Until 2026-12 nothing emitted the signals and nothing wrote the
 * mode, so a handler connected to ::motion never ran and the mode read
 * 0 (normal) in the middle of a drag.
 */

G_DEFINE_FINAL_TYPE(GowlCursor, gowl_cursor, G_TYPE_OBJECT)

/* Signal identifiers */
enum {
	SIGNAL_MOTION,
	SIGNAL_BUTTON,
	SIGNAL_AXIS,
	N_SIGNALS
};

enum {
	PROP_0,
	PROP_MODE,
	N_PROPS
};

static guint cursor_signals[N_SIGNALS] = { 0, };

/* --- GObject lifecycle --- */

static void
gowl_cursor_dispose(GObject *object)
{
	GowlCursor *self;

	self = GOWL_CURSOR(object);
	self->grabbed_client = NULL;

	G_OBJECT_CLASS(gowl_cursor_parent_class)->dispose(object);
}

static void
gowl_cursor_finalize(GObject *object)
{
	G_OBJECT_CLASS(gowl_cursor_parent_class)->finalize(object);
}

/* --- class / instance init --- */

static void
gowl_cursor_get_property(GObject    *object,
                         guint       prop_id,
                         GValue     *value,
                         GParamSpec *pspec)
{
	GowlCursor *self = GOWL_CURSOR(object);

	switch (prop_id) {
	case PROP_MODE:
		g_value_set_int(value, gowl_cursor_get_mode(self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
gowl_cursor_class_init(GowlCursorClass *klass)
{
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);

	object_class->dispose      = gowl_cursor_dispose;
	object_class->finalize     = gowl_cursor_finalize;
	object_class->get_property = gowl_cursor_get_property;

	/**
	 * GowlCursor:mode:
	 *
	 * The interaction mode the compositor is in: 0 normal, 1 pressed
	 * (a button held over a window), 2 move, 3 resize -- see
	 * #GowlCursorMode.  Read-only.
	 */
	g_object_class_install_property(object_class, PROP_MODE,
		g_param_spec_int("mode", "Mode",
		                 "The compositor's pointer interaction mode",
		                 0, G_MAXINT, 0,
		                 G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

	/**
	 * GowlCursor::motion:
	 * @cursor: the #GowlCursor that emitted the signal
	 * @x: the absolute x coordinate
	 * @y: the absolute y coordinate
	 *
	 * Emitted when the cursor moves -- a mouse's or a pen's motion.  Not
	 * while the session is locked, and not for motion a program injected
	 * (gowl_compositor_inject_pointer_motion() and friends): a handler
	 * could not tell that apart from the person's.
	 */
	cursor_signals[SIGNAL_MOTION] =
		g_signal_new("motion",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             2,
		             G_TYPE_DOUBLE,
		             G_TYPE_DOUBLE);

	/**
	 * GowlCursor::button:
	 * @cursor: the #GowlCursor that emitted the signal
	 * @button: the button code
	 * @state: the button state (pressed / released)
	 *
	 * Emitted when a physical mouse button is pressed or released.  Not
	 * while the session is locked, and not for an injected button.
	 */
	cursor_signals[SIGNAL_BUTTON] =
		g_signal_new("button",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             2,
		             G_TYPE_UINT,
		             G_TYPE_UINT);

	/**
	 * GowlCursor::axis:
	 * @cursor: the #GowlCursor that emitted the signal
	 * @orientation: the scroll axis (vertical / horizontal)
	 * @delta: the scroll amount
	 *
	 * Emitted when a scroll / axis event occurs (a real wheel or a
	 * remapped stick; injected scroll goes straight to the client).  Not
	 * while the session is locked.
	 */
	cursor_signals[SIGNAL_AXIS] =
		g_signal_new("axis",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             2,
		             G_TYPE_UINT,
		             G_TYPE_DOUBLE);
}

static void
gowl_cursor_init(GowlCursor *self)
{
	self->wlr_cursor       = NULL;
	self->xcursor_manager  = NULL;
	self->mode             = 0;
	self->grabbed_client   = NULL;
	self->grab_x           = 0.0;
	self->grab_y           = 0.0;
	self->grab_width       = 0;
	self->grab_height      = 0;
}

/* --- Public API --- */

/**
 * gowl_cursor_new:
 *
 * Creates a new #GowlCursor with default state.
 *
 * Returns: (transfer full): a newly allocated #GowlCursor
 */
GowlCursor *
gowl_cursor_new(void)
{
	return (GowlCursor *)g_object_new(GOWL_TYPE_CURSOR, NULL);
}

/**
 * gowl_cursor_get_mode:
 * @self: a #GowlCursor
 *
 * The compositor's current pointer interaction mode (#GowlCursorMode:
 * normal, pressed, move, resize).
 *
 * Returns: the mode value
 */
gint
gowl_cursor_get_mode(GowlCursor *self)
{
	GowlCompositor *comp;
	gint            mode;

	g_return_val_if_fail(GOWL_IS_CURSOR(self), 0);

	/* compositor is NULLed by the compositor's finalize, so a cursor
	 * someone kept a reference to answers from its own field after. */
	comp = (GowlCompositor *)self->compositor;
	if (comp == NULL)
		return self->mode;
	mode = comp->cursor_mode;
	/* A set_mode(NORMAL) not yet acted on (it waits for the next
	 * pointer event on the compositor's thread) has already ended the
	 * drag as far as the caller is concerned. */
	if (g_atomic_int_get(&comp->cursor_abandon_request) != 0
	    && (mode == GOWL_CURSOR_MODE_MOVE
	        || mode == GOWL_CURSOR_MODE_RESIZE))
		return GOWL_CURSOR_MODE_NORMAL;
	return mode;
}

/**
 * gowl_cursor_set_mode:
 * @self: a #GowlCursor
 * @mode: %GOWL_CURSOR_MODE_NORMAL
 *
 * Ends a window move or resize in progress where it is, as letting go
 * of the button would not (the window stays where it was dragged; the
 * buttons still down come up normally).  The only mode that can be set:
 * a move or resize needs a window and a button that starts it (a
 * mousebind, the window's own request), and the pressed mode belongs to
 * a button that is actually down.  Any other @mode is ignored with a
 * warning.
 *
 * Safe from any thread, with or without an embedder's lock: it only
 * records the request, and the compositor's own thread ends the drag
 * at the next pointer motion or button -- before that event could move
 * the window any further, so the window stays where it is.  From then
 * on gowl_cursor_get_mode() reports normal.  A no-op once the
 * compositor is gone.
 */
void
gowl_cursor_set_mode(
	GowlCursor *self,
	gint        mode
){
	GowlCompositor *comp;

	g_return_if_fail(GOWL_IS_CURSOR(self));

	if (mode != GOWL_CURSOR_MODE_NORMAL) {
		g_warning("gowl_cursor_set_mode: only GOWL_CURSOR_MODE_NORMAL "
		          "can be set (ends a move or resize); %d ignored",
		          mode);
		return;
	}
	comp = (GowlCompositor *)self->compositor;
	if (comp == NULL)
		return;
	/* Not gowl_compositor_abandon_interactive() here: this is reachable
	 * through GI from a thread that holds no lock on the compositor,
	 * and the drag is the dispatch thread's state.  It picks the
	 * request up in gowl_compositor_service_cursor_request(). */
	g_atomic_int_set(&comp->cursor_abandon_request, 1);
}

/*
 * The emitters, called by the compositor's input funnels.  Plain
 * g_signal_emit: with nothing connected it costs a lookup, which is
 * why motion can afford it.  Handlers run on the compositor's thread.
 */
void
gowl_cursor_emit_motion(GowlCursor *self, gdouble x, gdouble y)
{
	g_return_if_fail(GOWL_IS_CURSOR(self));

	/* motionnotify also runs to re-resolve focus with the cursor
	 * where it was; ::motion means the cursor moved. */
	if (self->have_last && self->last_x == x && self->last_y == y)
		return;
	self->have_last = TRUE;
	self->last_x = x;
	self->last_y = y;
	g_signal_emit(self, cursor_signals[SIGNAL_MOTION], 0, x, y);
}

void
gowl_cursor_emit_button(GowlCursor *self, guint button, guint state)
{
	g_return_if_fail(GOWL_IS_CURSOR(self));

	g_signal_emit(self, cursor_signals[SIGNAL_BUTTON], 0, button, state);
}

void
gowl_cursor_emit_axis(GowlCursor *self, guint orientation, gdouble delta)
{
	g_return_if_fail(GOWL_IS_CURSOR(self));

	g_signal_emit(self, cursor_signals[SIGNAL_AXIS], 0,
	              orientation, delta);
}
