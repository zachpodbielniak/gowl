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

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <glib-unix.h>
#include <unistd.h>
#include <string.h>

/**
 * GowlSeat:
 *
 * Represents the Wayland seat (input device group).  Holds a reference
 * to the focused client, the keyboard group, and cursor state.
 * The struct definition lives in gowl-core-private.h.
 */

G_DEFINE_FINAL_TYPE(GowlSeat, gowl_seat, G_TYPE_OBJECT)

/* Signal identifiers */
enum {
	SIGNAL_FOCUS_CHANGED,
	SIGNAL_CLIPBOARD_CHANGED,
	SIGNAL_PRIMARY_SELECTION_CHANGED,
	SIGNAL_FOCUS_REDIRECTED,
	SIGNAL_FOCUS_RESTORED,
	N_SIGNALS
};

static guint seat_signals[N_SIGNALS] = { 0, };

/* --- GObject lifecycle --- */

static void
gowl_seat_dispose(GObject *object)
{
	GowlSeat *self;

	self = GOWL_SEAT(object);

	self->focused_client  = NULL;
	self->keyboard_group  = NULL;
	self->cursor          = NULL;

	G_OBJECT_CLASS(gowl_seat_parent_class)->dispose(object);
}

static void
gowl_seat_finalize(GObject *object)
{
	G_OBJECT_CLASS(gowl_seat_parent_class)->finalize(object);
}

/* --- class / instance init --- */

static void
gowl_seat_class_init(GowlSeatClass *klass)
{
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);

	object_class->dispose  = gowl_seat_dispose;
	object_class->finalize = gowl_seat_finalize;

	/**
	 * GowlSeat::focus-changed:
	 * @seat: the #GowlSeat that emitted the signal
	 *
	 * Emitted when the focused client changes.
	 */
	seat_signals[SIGNAL_FOCUS_CHANGED] =
		g_signal_new("focus-changed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlSeat::clipboard-changed:
	 * @seat: the #GowlSeat that emitted the signal
	 *
	 * Emitted when the clipboard selection changes: a Wayland client
	 * copied, or the compositor set it itself with
	 * gowl_seat_set_clipboard() or gowl_seat_set_clipboard_bytes()
	 * (emitted synchronously from inside those).  Listeners read the
	 * new content asynchronously, e.g. gowl_seat_read_clipboard_async().
	 */
	seat_signals[SIGNAL_CLIPBOARD_CHANGED] =
		g_signal_new("clipboard-changed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlSeat::primary-selection-changed:
	 * @seat: the #GowlSeat that emitted the signal
	 *
	 * Emitted when a Wayland client changes the primary selection.
	 * Listeners can call gowl_seat_get_primary_selection() to read
	 * the new content.
	 */
	seat_signals[SIGNAL_PRIMARY_SELECTION_CHANGED] =
		g_signal_new("primary-selection-changed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlSeat::focus-redirected:
	 * @seat: the #GowlSeat that emitted the signal
	 * @from: (nullable): the client that lost focus (a
	 *   #GowlClient, passed as a bare pointer)
	 * @to: (nullable): the client that received focus
	 * @reason: why the redirect was initiated
	 *
	 * Emitted inside #gowl_seat_push_focus_redirect immediately
	 * after the new focus target takes effect.  Integration layers
	 * (e.g. cmacs `--gowl`) observe this signal to record the
	 * active token and decide when to pop.
	 */
	seat_signals[SIGNAL_FOCUS_REDIRECTED] =
		g_signal_new("focus-redirected",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             3,
		             G_TYPE_POINTER,
		             G_TYPE_POINTER,
		             GOWL_TYPE_FOCUS_REASON);

	/**
	 * GowlSeat::focus-restored:
	 * @seat: the #GowlSeat that emitted the signal
	 * @reason: the #GowlFocusReason that was recorded on push
	 *
	 * Emitted inside #gowl_seat_pop_focus_redirect after the saved
	 * focus has been re-applied.
	 */
	seat_signals[SIGNAL_FOCUS_RESTORED] =
		g_signal_new("focus-restored",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             GOWL_TYPE_FOCUS_REASON);
}

static void
gowl_seat_init(GowlSeat *self)
{
	self->wlr_seat        = NULL;
	self->focused_client  = NULL;
	self->keyboard_group  = NULL;
	self->cursor          = NULL;
}

/* --- Public API --- */

/**
 * gowl_seat_new:
 *
 * Creates a new #GowlSeat.
 *
 * Returns: (transfer full): a newly allocated #GowlSeat
 */
GowlSeat *
gowl_seat_new(void)
{
	return (GowlSeat *)g_object_new(GOWL_TYPE_SEAT, NULL);
}

/**
 * gowl_seat_get_focused_client:
 * @self: a #GowlSeat
 *
 * Returns the client that currently holds keyboard focus.
 *
 * Returns: (transfer none) (nullable): the focused #GowlClient, or %NULL
 */
gpointer
gowl_seat_get_focused_client(GowlSeat *self)
{
	g_return_val_if_fail(GOWL_IS_SEAT(self), NULL);

	return self->focused_client;
}

/**
 * gowl_seat_set_focused_client:
 * @self: a #GowlSeat
 * @client: (nullable): the #GowlClient to focus, or %NULL to unfocus
 *
 * Sets the focused client and emits "focus-changed" if it changed.
 */
void
gowl_seat_set_focused_client(
	GowlSeat *self,
	gpointer  client
){
	g_return_if_fail(GOWL_IS_SEAT(self));

	if (self->focused_client != client) {
		self->focused_client = client;
		g_signal_emit(self, seat_signals[SIGNAL_FOCUS_CHANGED], 0);
	}
}

/* --- Input injection --- */

/*
 * The keyboard the injection calls speak for: the group's, whose keymap
 * the keycodes are looked up in.  The seat may be pointing at another
 * one -- a virtual keyboard (wtype) with a keymap of its own -- and a
 * key sent there would be read in that keymap, so the seat is pointed
 * back at the group first (which also sends the group's keymap to the
 * focused client, when it was not the current one).
 */
static struct wlr_keyboard *
seat_group_keyboard(GowlSeat *self)
{
	GowlKeyboardGroup *kb;
	struct wlr_keyboard_group *grp;
	struct wlr_seat *seat;

	seat = (struct wlr_seat *)self->wlr_seat;
	kb = (GowlKeyboardGroup *)self->keyboard_group;
	if (seat == NULL || kb == NULL)
		return NULL;
	grp = (struct wlr_keyboard_group *)kb->wlr_group;
	if (grp == NULL || grp->keyboard.keymap == NULL)
		return NULL;
	if (wlr_seat_get_keyboard(seat) != &grp->keyboard)
		wlr_seat_set_keyboard(seat, &grp->keyboard);
	return &grp->keyboard;
}

/**
 * gowl_seat_send_key:
 * @self: a #GowlSeat
 * @keycode: the XKB keycode to inject (evdev + 8: 9 is Escape)
 * @pressed: %TRUE for key press, %FALSE for key release
 *
 * Injects a synthetic key event to the focused surface.
 *
 * The keycode is XKB's, as documented, and wl_keyboard.key carries an
 * evdev code: 8 is taken off here.  It was passed through unchanged, so
 * cmacs's Escape (XKB 9) arrived as evdev 9, the `8' key -- with Ctrl
 * still held from C-ESC, Ctrl+8.  Below 8 there is no evdev code; such
 * a keycode is ignored rather than wrapped round.
 */
void
gowl_seat_send_key(
	GowlSeat *self,
	guint32   keycode,
	gboolean  pressed
){
	struct wlr_seat *seat;

	g_return_if_fail(GOWL_IS_SEAT(self));

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return;
	if (keycode < 8) {
		g_message("gowl_seat_send_key: %u is not an XKB keycode "
		          "(they start at 8); ignored", keycode);
		return;
	}

	(void)seat_group_keyboard(self);
	wlr_seat_keyboard_notify_key(seat,
		(guint32)(g_get_monotonic_time() / 1000),
		keycode - 8,
		pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
		        : WL_KEYBOARD_KEY_STATE_RELEASED);
}

/*
 * The modifier mask that selects @level of @keycode in @layout, or
 * FALSE when none does.  A mask without Lock is preferred: Caps Lock is
 * taken off for the key, so a level reached only through it would come
 * out wrong.
 */
static gboolean
seat_mask_for_level(
	struct xkb_keymap  *keymap,
	xkb_keycode_t       keycode,
	xkb_layout_index_t  layout,
	xkb_level_index_t   level,
	xkb_mod_mask_t      lock_mask,
	xkb_mod_mask_t     *out_mask
){
	xkb_mod_mask_t masks[16];
	gsize n;
	gsize i;

	n = xkb_keymap_key_get_mods_for_level(keymap, keycode, layout, level,
	                                      masks, G_N_ELEMENTS(masks));
	for (i = 0; i < n; i++) {
		if ((masks[i] & lock_mask) == 0) {
			*out_mask = masks[i];
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * gowl_seat_send_text:
 * @self: a #GowlSeat
 * @text: UTF-8 string to type
 *
 * Injects synthetic key events to type @text character by character
 * on the focused surface.  For each character, looks up a key, layout
 * and level that produce it in the keyboard group's keymap, and sends
 * the key with a wl_keyboard.modifiers of its own: the mask for that
 * level, the layout as the group, Caps Lock off.  The keyboard's real
 * modifiers are sent again at the end.  Characters that cannot be
 * mapped are silently skipped.
 *
 * Clients read modifiers from wl_keyboard.modifiers alone.  This used
 * to press and release KEY_LEFTSHIFT around a shifted character and
 * send no modifiers event, so "Hello!" arrived as "hello1"; and a
 * character found in a second layout was sent with the first layout's
 * symbol, because the layout never reached the client either.
 */
void
gowl_seat_send_text(
	GowlSeat    *self,
	const gchar *text
){
	struct wlr_seat *seat;
	struct wlr_keyboard *kb;
	struct xkb_keymap *keymap;
	xkb_keycode_t min_kc, max_kc;
	xkb_mod_index_t lock_idx;
	xkb_mod_mask_t lock_mask;
	gboolean sent_any;
	const gchar *p;

	g_return_if_fail(GOWL_IS_SEAT(self));
	g_return_if_fail(text != NULL);

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return;
	kb = seat_group_keyboard(self);
	if (kb == NULL)
		return;
	keymap = kb->keymap;

	lock_idx = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_CAPS);
	lock_mask = lock_idx != XKB_MOD_INVALID
		? (xkb_mod_mask_t)1 << lock_idx : 0;
	min_kc = xkb_keymap_min_keycode(keymap);
	max_kc = xkb_keymap_max_keycode(keymap);
	sent_any = FALSE;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p)) {
		gunichar ch = g_utf8_get_char(p);
		xkb_keycode_t kc;
		xkb_keycode_t found_kc = 0;
		xkb_layout_index_t found_layout = 0;
		xkb_mod_mask_t found_mask = 0;
		struct wlr_keyboard_modifiers m;
		guint32 ts;

		/*
		 * Scan for a key that produces this character.  Level by
		 * level across the whole keymap, lowest level first, so `a'
		 * is the plain `a' key and not the shifted level of some
		 * other key; then the next layout.
		 */
		{
			xkb_layout_index_t layout, n_layouts;
			xkb_level_index_t level;

			n_layouts = xkb_keymap_num_layouts(keymap);
			for (layout = 0; layout < n_layouts && found_kc == 0;
			     layout++) {
				for (level = 0; level < 8 && found_kc == 0;
				     level++) {
					for (kc = min_kc; kc <= max_kc
					     && found_kc == 0; kc++) {
						const xkb_keysym_t *syms;
						int nsyms, s;

						if (layout >= xkb_keymap_num_layouts_for_key(keymap, kc)
						    || level >= xkb_keymap_num_levels_for_key(keymap, kc, layout))
							continue;
						nsyms = xkb_keymap_key_get_syms_by_level(
							keymap, kc, layout, level, &syms);
						for (s = 0; s < nsyms; s++) {
							if (xkb_keysym_to_utf32(syms[s]) != ch)
								continue;
							if (!seat_mask_for_level(keymap, kc,
							        layout, level, lock_mask,
							        &found_mask))
								break;
							found_kc = kc;
							found_layout = layout;
							break;
						}
					}
				}
			}
		}
		if (found_kc == 0)
			continue;

		/* The key's own modifiers, and the layout it was found in:
		   locked modifiers other than Caps Lock (Num Lock) stay as
		   the keyboard has them. */
		m = kb->modifiers;
		m.depressed = found_mask;
		m.latched = 0;
		m.locked &= ~lock_mask;
		m.group = found_layout;
		wlr_seat_keyboard_notify_modifiers(seat, &m);
		sent_any = TRUE;

		/* XKB keycodes are evdev + 8. */
		ts = (guint32)(g_get_monotonic_time() / 1000);
		wlr_seat_keyboard_notify_key(seat, ts, found_kc - 8,
			WL_KEYBOARD_KEY_STATE_PRESSED);
		ts = (guint32)(g_get_monotonic_time() / 1000);
		wlr_seat_keyboard_notify_key(seat, ts, found_kc - 8,
			WL_KEYBOARD_KEY_STATE_RELEASED);
	}

	/* The real keyboard's modifiers again, so nothing typed later
	   inherits the last character's Shift. */
	if (sent_any)
		wlr_seat_keyboard_notify_modifiers(seat, &kb->modifiers);
}

/**
 * gowl_seat_send_mouse_move:
 */
void
gowl_seat_send_mouse_move(
	GowlSeat *self,
	gdouble   x,
	gdouble   y
){
	g_return_if_fail(GOWL_IS_SEAT(self));

	/* Cursor movement requires the wlr_cursor, not the seat.
	 * This is dispatched through the GowlCursor wrapper. */
	if (self->cursor != NULL) {
		GowlCursor *cur = GOWL_CURSOR(self->cursor);
		struct wlr_cursor *wlr_cur;

		wlr_cur = (struct wlr_cursor *)cur->wlr_cursor;
		/* warp_closest, in layout pixels: warp_absolute takes 0..1
		 * device coordinates, so this sent every point past (1, 1)
		 * to the bottom-right corner. */
		if (wlr_cur != NULL)
			wlr_cursor_warp_closest(wlr_cur, NULL, x, y);
	}
}

/**
 * gowl_seat_send_mouse_button:
 */
void
gowl_seat_send_mouse_button(
	GowlSeat *self,
	guint32   button,
	gboolean  pressed
){
	struct wlr_seat *seat;

	g_return_if_fail(GOWL_IS_SEAT(self));

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return;

	wlr_seat_pointer_notify_button(seat,
		(guint32)(g_get_monotonic_time() / 1000),
		button,
		pressed ? WL_POINTER_BUTTON_STATE_PRESSED
		        : WL_POINTER_BUTTON_STATE_RELEASED);
}

/**
 * gowl_seat_send_scroll:
 */
void
gowl_seat_send_scroll(
	GowlSeat *self,
	gdouble   dx,
	gdouble   dy
){
	struct wlr_seat *seat;

	g_return_if_fail(GOWL_IS_SEAT(self));

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return;

	if (dy != 0.0)
		wlr_seat_pointer_notify_axis(seat,
			(guint32)(g_get_monotonic_time() / 1000),
			WL_POINTER_AXIS_VERTICAL_SCROLL,
			dy, (gint32)(dy * 120),
			WL_POINTER_AXIS_SOURCE_WHEEL,
			WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
	if (dx != 0.0)
		wlr_seat_pointer_notify_axis(seat,
			(guint32)(g_get_monotonic_time() / 1000),
			WL_POINTER_AXIS_HORIZONTAL_SCROLL,
			dx, (gint32)(dx * 120),
			WL_POINTER_AXIS_SOURCE_WHEEL,
			WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
}

/* --- Clipboard --- */

/*
 * The transient marker.  KDE's convention, which clipboard managers
 * (Klipper, CopyQ, cliphist's wl-paste wrappers, gowl's own history)
 * read as "do not keep this": a source that also offers
 * GOWL_SEAT_TRANSIENT_MIME is on the clipboard only to be pasted once.
 * KeePassXC marks a copied password this way; gowl marks what it puts
 * there only to paste it (gabbrev's expansions, put-backs).  Asked for
 * that type, a source answers "secret".
 */
static gboolean
gowl_seat_send_transient_hint(
	const char *mime_type,
	int32_t     fd
){
	static const gchar answer[] = "secret";
	ssize_t n;

	if (mime_type == NULL || strcmp(mime_type, GOWL_SEAT_TRANSIENT_MIME) != 0)
		return FALSE;
	do
		n = write(fd, answer, sizeof answer - 1);
	while (n < 0 && errno == EINTR);
	close(fd);
	return TRUE;
}

static void
gowl_seat_offer_transient_hint(struct wlr_data_source *source)
{
	char **slot;

	slot = wl_array_add(&source->mime_types, sizeof(char *));
	*slot = g_strdup(GOWL_SEAT_TRANSIENT_MIME);
}

static void gowl_text_source_write (struct wl_event_loop *loop,
                                    const gchar          *text,
                                    int32_t               fd);
static void gowl_seat_ignore_sigpipe (void);

/*
 * Custom wlr_data_source that serves a text string.
 * Used by gowl_seat_set_clipboard().
 */
struct gowl_text_source {
	struct wlr_data_source base;
	gchar *text;
	/* the compositor's event loop, where whatever the pipe will not
	   take at once is written from (gowl_text_source_write) */
	struct wl_event_loop *loop;
};

static void
gowl_text_source_send(
	struct wlr_data_source *source,
	const char             *mime_type,
	int32_t                 fd
){
	struct gowl_text_source *ts;

	ts = wl_container_of(source, ts, base);
	if (gowl_seat_send_transient_hint(mime_type, fd))
		return;
	gowl_text_source_write(ts->loop, ts->text, fd);
}

static void
gowl_text_source_destroy(struct wlr_data_source *source)
{
	struct gowl_text_source *ts;

	ts = wl_container_of(source, ts, base);
	g_free(ts->text);
	g_free(ts);
}

static const struct wlr_data_source_impl gowl_text_source_impl = {
	.send    = gowl_text_source_send,
	.destroy = gowl_text_source_destroy,
};

/*
 * A data source serving arbitrary bytes under one MIME type.
 *
 * Deliberately NOT the text source with a different mime string.  The
 * text source writes its whole payload inside the send callback, which
 * runs on the compositor thread; that is fine for a line of text (it
 * fits in the pipe buffer) and is a desktop freeze for a screenshot,
 * because a client that reads a megabyte slowly holds the compositor
 * for exactly as long as it takes.  Here the fd goes non-blocking and
 * the main loop writes what the pipe will take, whenever it will take
 * it.
 */
struct gowl_bytes_source {
	struct wlr_data_source base;
	GBytes *data;
	/* MIME type -> GBytes, for a source offering several forms of one
	   thing (a sticker as WebP, as PNG and as a file URI); NULL when
	   there is one form, which is @data */
	GHashTable *offers;
	/* the compositor's event loop, where the payload is written from */
	struct wl_event_loop *loop;
};

typedef struct {
	GBytes                 *data;
	gsize                   offset;
	gint                    fd;
	struct wl_event_source *source;
	struct wl_event_source *timer;   /* the whole write's deadline */
} GowlClipboardWrite;

/* How long one paste may take to drain, all of it: see
   gowl_clipboard_write_start().  A variable so a test can shorten it. */
static guint clipboard_write_timeout_ms = GOWL_SEAT_CLIPBOARD_WRITE_TIMEOUT_MS;

/*
 * gowl_seat_set_clipboard_write_timeout_ms:
 * @ms: the new limit; 0 for %GOWL_SEAT_CLIPBOARD_WRITE_TIMEOUT_MS
 *
 * For tests, which cannot wait half a minute for a writer to give up.
 * Applies to writes started afterwards.
 *
 * Returns: the limit it replaces
 */
guint
gowl_seat_set_clipboard_write_timeout_ms(guint ms)
{
	guint was = clipboard_write_timeout_ms;

	clipboard_write_timeout_ms = ms != 0 ? ms
	                             : GOWL_SEAT_CLIPBOARD_WRITE_TIMEOUT_MS;
	return was;
}

static void
gowl_clipboard_write_free(GowlClipboardWrite *w)
{
	/* The source owns the fd: the requesting client is waiting on EOF
	   to know the paste is complete, so this close IS the terminator. */
	if (w->source != NULL)
		wl_event_source_remove(w->source);
	if (w->timer != NULL)
		wl_event_source_remove(w->timer);
	if (w->fd >= 0)
		close(w->fd);
	g_bytes_unref(w->data);
	g_free(w);
}

/*
 * gowl_clipboard_write_cb:
 *
 * Writes as much of the payload as the pipe takes, from the compositor's
 * wl_event_loop.  It used to run on GLib's default main context, which
 * under cmacs is EMACS'S thread -- and Emacs reads the clipboard with a
 * blocking read on that same thread (gowl-clipboard-get, behind every
 * yank).  With a gowl-owned source on the clipboard (a screenshot, an
 * entry put back from the history) the writer could then never run and
 * Emacs hung.  The dispatch thread is never the one blocked reading.
 */
static gint
gowl_clipboard_write_cb(gint fd, guint32 mask, gpointer user_data)
{
	GowlClipboardWrite *w = user_data;
	const guchar       *bytes;
	gsize               len;

	if ((mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) != 0) {
		gowl_clipboard_write_free(w);
		return 0;
	}

	bytes = g_bytes_get_data(w->data, &len);
	while (w->offset < len) {
		gsize   remaining = len - w->offset;
		ssize_t written;

		written = write(fd, bytes + w->offset,
		                MIN(remaining, (gsize)65536));
		if (written > 0) {
			w->offset += (gsize)written;
			continue;
		}
		if (written < 0 && errno == EINTR)
			continue;
		if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return 0;          /* the pipe is full: called again */
		/* EPIPE and friends: the reader gave up.  Nothing to
		   report -- a cancelled paste is not an error. */
		break;
	}
	gowl_clipboard_write_free(w);
	return 0;
}

/*
 * gowl_clipboard_write_timeout:
 *
 * The reader kept its end of the pipe open and stopped reading.  Without
 * this the write -- its fd watch, and a reference on the payload, which
 * may be a whole screenshot -- stayed for as long as that reader lived,
 * one more for every such paste.  Closing our end ends the paste for
 * the reader too: it sees EOF after what it did take.
 */
static gint
gowl_clipboard_write_timeout(gpointer user_data)
{
	GowlClipboardWrite *w = user_data;

	g_message("gowl-seat: clipboard reader took %" G_GSIZE_FORMAT " of "
	          "%" G_GSIZE_FORMAT " bytes in %u ms and stopped; paste "
	          "abandoned", w->offset, g_bytes_get_size(w->data),
	          clipboard_write_timeout_ms);
	gowl_clipboard_write_free(w);
	return 0;
}

/*
 * gowl_clipboard_write_start:
 * @loop: (nullable): the compositor's event loop
 * @data: the payload (a reference is taken)
 * @fd: the pipe to write it into; owned from here on
 *
 * Writes as much of @data as the pipe takes now, and leaves the rest to
 * the event loop (gowl_clipboard_write_cb).  The first pass is here,
 * not deferred, so a payload that fits the pipe -- nearly every paste
 * of text -- is complete before this returns, which is what a caller
 * reading back on the compositor's own thread relies on.
 *
 * Without @loop, whatever does not fit is dropped: there is nobody to
 * write it later, and blocking here would freeze the compositor.
 */
static void
gowl_clipboard_write_start(
	struct wl_event_loop *loop,
	GBytes               *data,
	int32_t               fd
){
	GowlClipboardWrite *w;
	const guchar       *bytes;
	gsize               len;

	if (!g_unix_set_fd_nonblocking(fd, TRUE, NULL)) {
		close(fd);
		return;
	}
	w = g_new0(GowlClipboardWrite, 1);
	w->data = g_bytes_ref(data);
	w->fd = fd;

	bytes = g_bytes_get_data(w->data, &len);
	while (w->offset < len) {
		ssize_t written;

		written = write(fd, bytes + w->offset,
		                MIN(len - w->offset, (gsize)65536));
		if (written > 0) {
			w->offset += (gsize)written;
			continue;
		}
		if (written < 0 && errno == EINTR)
			continue;
		if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)
		    && loop != NULL) {
			/* The pipe is full: the loop writes the rest as the
			   reader drains it. */
			w->source = wl_event_loop_add_fd(loop, fd,
			                                 WL_EVENT_WRITABLE,
			                                 gowl_clipboard_write_cb, w);
			/* ...within an overall limit, on the same loop (never
			   GLib's default context): a reader that never reads
			   must not keep this alive for good. */
			w->timer = wl_event_loop_add_timer(loop,
			                                   gowl_clipboard_write_timeout,
			                                   w);
			if (w->timer != NULL)
				wl_event_source_timer_update(w->timer,
					(int)clipboard_write_timeout_ms);
			if (w->source != NULL)
				return;
		}
		break;
	}
	gowl_clipboard_write_free(w);
}

/*
 * gowl_seat_ignore_sigpipe:
 *
 * A compositor must not die because a client stopped reading a paste
 * half way through.  Inside cmacs this is already the case (Emacs
 * ignores SIGPIPE outside batch mode), but standalone gowl would take
 * the default action and disappear, killing every window on the
 * desktop over an abandoned clipboard read.  Every source that writes
 * into a reader's pipe -- bytes and, now that they write as the pipe
 * drains, text -- asks for this first.
 */
static void
gowl_seat_ignore_sigpipe(void)
{
	static gsize sigpipe_once = 0;

	if (g_once_init_enter(&sigpipe_once)) {
		signal(SIGPIPE, SIG_IGN);
		g_once_init_leave(&sigpipe_once, 1);
	}
}

/*
 * gowl_text_source_write:
 * @loop: (nullable): the compositor's event loop
 * @text: (nullable): the text to send
 * @fd: the requesting reader's pipe; owned from here on
 *
 * The send of gowl's own text sources (clipboard and primary).  It used
 * to write the whole string in a blocking loop inside the send callback
 * and stop at the first short write, so anything longer than the pipe
 * took was cut off -- 8192 characters of a 100,000-character
 * gowl-clipboard-set came back -- or, on a blocking pipe, held the
 * compositor thread until the reader caught up.  Now the bytes go out
 * exactly as the bytes source's do.
 */
static void
gowl_text_source_write(
	struct wl_event_loop *loop,
	const gchar          *text,
	int32_t               fd
){
	GBytes *data;

	if (text == NULL) {
		close(fd);
		return;
	}
	/* A copy: the source may be replaced (and freed) before a slow
	   reader has taken everything. */
	data = g_bytes_new(text, strlen(text));
	gowl_clipboard_write_start(loop, data, fd);
	g_bytes_unref(data);
}

static void
gowl_bytes_source_send(
	struct wlr_data_source *source,
	const char             *mime_type,
	int32_t                 fd
){
	struct gowl_bytes_source *bs;

	bs = wl_container_of(source, bs, base);
	if (gowl_seat_send_transient_hint(mime_type, fd))
		return;

	{
		GBytes *offer;

		offer = (bs->offers != NULL && mime_type != NULL)
			? g_hash_table_lookup(bs->offers, mime_type) : NULL;
		if (offer == NULL)
			offer = bs->data;
		if (offer == NULL || bs->loop == NULL) {
			close(fd);
			return;
		}
		/* Write this form, not necessarily the first. */
		if (offer != bs->data) {
			gowl_clipboard_write_start(bs->loop, offer, fd);
			return;
		}
	}

	/* Non-blocking, or the very first write of a large payload fills
	   the pipe and blocks here -- which is the thing this source
	   exists to avoid. */
	gowl_clipboard_write_start(bs->loop, bs->data, fd);
}

static void
gowl_bytes_source_destroy(struct wlr_data_source *source)
{
	struct gowl_bytes_source *bs;

	bs = wl_container_of(source, bs, base);
	g_clear_pointer(&bs->data, g_bytes_unref);
	g_clear_pointer(&bs->offers, g_hash_table_unref);
	g_free(bs);
}

static const struct wlr_data_source_impl gowl_bytes_source_impl = {
	.send    = gowl_bytes_source_send,
	.destroy = gowl_bytes_source_destroy,
};

/*
 * Custom wlr_primary_selection_source that serves a text string.
 * Used by gowl_seat_set_primary_selection().
 */
struct gowl_primary_text_source {
	struct wlr_primary_selection_source base;
	gchar *text;
	/* as in struct gowl_text_source */
	struct wl_event_loop *loop;
};

static void
gowl_primary_text_source_send(
	struct wlr_primary_selection_source *source,
	const char                          *mime_type,
	int                                  fd
){
	struct gowl_primary_text_source *ts;

	ts = wl_container_of(source, ts, base);
	if (gowl_seat_send_transient_hint(mime_type, fd))
		return;
	gowl_text_source_write(ts->loop, ts->text, fd);
}

static void
gowl_primary_text_source_destroy(
	struct wlr_primary_selection_source *source
){
	struct gowl_primary_text_source *ts;

	ts = wl_container_of(source, ts, base);
	g_free(ts->text);
	g_free(ts);
}

static const struct wlr_primary_selection_source_impl
gowl_primary_text_source_impl = {
	.send    = gowl_primary_text_source_send,
	.destroy = gowl_primary_text_source_destroy,
};

/*
 * Helper: read text from a data source by requesting "text/plain;charset=utf-8"
 * (falling back to "text/plain") through a pipe.  The send callback writes
 * directly to the fd for compositor-owned sources.
 *
 * Bounded the way the asynchronous read is: at most
 * GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES, within
 * GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS of the start.  More, or later,
 * fails the read (NULL) -- a cut-off text is not what was copied.
 *
 * The deadline is fixed when the read starts.  It used to move on
 * after every chunk, and the buffer had no ceiling, so a source that
 * kept writing (a data-control tool fed from a stream, a buggy or
 * hostile client) held the caller as long as it liked and grew its
 * memory without end.  The caller is Emacs's main thread on every
 * yank, or -- through gowl_seat_get_clipboard() -- possibly the
 * compositor's.
 */
static GString *
read_bytes_from_source_pipe(int read_fd)
{
	GString *buf;
	gchar tmp[4096];
	ssize_t n;
	gint64 deadline;
	gboolean failed;
	gint ready;

	/*
	 * A deadline, so no read can wait forever.  The writer is a client
	 * (which may be stuck), or gowl's own image source, which writes
	 * from the compositor's event loop -- and a caller that blocks the
	 * thread that loop runs on would otherwise wait on itself.
	 */
	deadline = g_get_monotonic_time()
	           + (gint64)GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS * 1000;
	buf = g_string_new(NULL);
	failed = FALSE;
	for (;;) {
		GPollFD pfd;
		gint64 left = (deadline - g_get_monotonic_time()) / 1000;

		if (left <= 0) {
			g_message("gowl-seat: clipboard source was still "
			          "writing after %d ms; read abandoned",
			          GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS);
			failed = TRUE;
			break;
		}
		pfd.fd = read_fd;
		pfd.events = G_IO_IN | G_IO_HUP | G_IO_ERR;
		pfd.revents = 0;
		ready = g_poll(&pfd, 1, (gint)left);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			break;          /* poll failed: what arrived is all */
		}
		if (ready == 0)
			continue;       /* timed out: the check above ends it */
		n = read(read_fd, tmp, sizeof(tmp));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (buf->len + (gsize)n > GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES) {
			g_message("gowl-seat: clipboard source offered more "
			          "than %" G_GSIZE_FORMAT " bytes; read "
			          "abandoned", GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES);
			failed = TRUE;
			break;
		}
		g_string_append_len(buf, tmp, n);
	}
	close(read_fd);

	if (failed) {
		g_string_free(buf, TRUE);
		return NULL;
	}
	return buf;
}

/* The text form of the read above: an empty answer is no text. */
static gchar *
read_text_from_source_pipe(int read_fd)
{
	GString *buf = read_bytes_from_source_pipe(read_fd);

	if (buf == NULL)
		return NULL;
	if (buf->len == 0) {
		g_string_free(buf, TRUE);
		return NULL;
	}
	return g_string_free(buf, FALSE);
}

static gboolean
mime_array_contains(const struct wl_array *arr, const char *mime)
{
	char **p;

	wl_array_for_each(p, arr) {
		if (g_strcmp0(*p, mime) == 0)
			return TRUE;
	}
	return FALSE;
}

/**
 * gowl_seat_get_clipboard:
 * @self: a #GowlSeat
 *
 * Reads the current clipboard content as text.  Works for
 * compositor-owned sources (including those set via
 * gowl_seat_set_clipboard).  For client-owned sources, the
 * read is synchronous through a pipe — this works for local
 * Wayland clients but may block briefly.
 *
 * Returns: (transfer full) (nullable): clipboard text, or %NULL
 */
gint
gowl_seat_open_clipboard(GowlSeat *self)
{
	struct wlr_seat *seat;
	struct wlr_data_source *source;
	const char *mime;
	int fds[2];

	g_return_val_if_fail(GOWL_IS_SEAT(self), -1);

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return -1;

	source = seat->selection_source;
	if (source == NULL)
		return -1;

	/* Pick best MIME type. */
	if (mime_array_contains(&source->mime_types,
	                        "text/plain;charset=utf-8"))
		mime = "text/plain;charset=utf-8";
	else if (mime_array_contains(&source->mime_types,
	                             "text/plain"))
		mime = "text/plain";
	else if (mime_array_contains(&source->mime_types,
	                             "UTF8_STRING"))
		mime = "UTF8_STRING";
	else
		return -1;

	if (pipe(fds) != 0)
		return -1;

	wlr_data_source_send(source, mime, fds[1]);
	/* send callback closes fds[1] */

	/*
	 * The send event is queued on the owning client's connection and
	 * goes out on the next flush -- which, when the caller is not the
	 * dispatch thread, is whenever that thread next wakes.  Flushing
	 * here means the read that follows waits on the client, not on an
	 * unrelated event.
	 */
	if (seat->display != NULL)
		wl_display_flush_clients(seat->display);

	return fds[0];
}

gchar *
gowl_seat_read_selection_fd(gint fd)
{
	if (fd < 0)
		return NULL;
	return read_text_from_source_pipe(fd);
}

gchar *
gowl_seat_get_clipboard(GowlSeat *self)
{
	struct wlr_seat *seat;

	g_return_val_if_fail(GOWL_IS_SEAT(self), NULL);

	/*
	 * gowl's own text: handed over as it is, with no pipe.  Its send
	 * writes what the pipe takes and leaves the rest to the event
	 * loop, so a caller on the compositor's own thread -- a module, a
	 * test -- reading a long string back through a pipe would wait on
	 * a writer only its own loop can run, and get the first 64 KiB.
	 */
	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat != NULL && seat->selection_source != NULL
	    && seat->selection_source->impl == &gowl_text_source_impl) {
		struct gowl_text_source *ts;

		ts = wl_container_of(seat->selection_source, ts, base);
		return g_strdup(ts->text);
	}
	return gowl_seat_read_selection_fd(gowl_seat_open_clipboard(self));
}

/* The text source, offered as text, and marked transient when asked */
static void
gowl_seat_set_text_selection(
	GowlSeat    *self,
	const gchar *text,
	gboolean     transient
){
	struct wlr_seat *seat;
	struct gowl_text_source *ts;
	char *mime_plain, *mime_utf8, *mime_utf8_str;

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return;

	gowl_seat_ignore_sigpipe();
	ts = g_new0(struct gowl_text_source, 1);
	ts->text = g_strdup(text);
	ts->loop = wl_display_get_event_loop(seat->display);
	wlr_data_source_init(&ts->base, &gowl_text_source_impl);

	/* Offer MIME types. wl_array entries are char* pointers. */
	mime_plain = g_strdup("text/plain");
	mime_utf8  = g_strdup("text/plain;charset=utf-8");
	mime_utf8_str = g_strdup("UTF8_STRING");

	{
		char **slot;
		slot = wl_array_add(&ts->base.mime_types, sizeof(char *));
		*slot = mime_plain;
		slot = wl_array_add(&ts->base.mime_types, sizeof(char *));
		*slot = mime_utf8;
		slot = wl_array_add(&ts->base.mime_types, sizeof(char *));
		*slot = mime_utf8_str;
	}
	if (transient)
		gowl_seat_offer_transient_hint(&ts->base);

	wlr_seat_set_selection(seat, &ts->base,
	                       wl_display_next_serial(seat->display));

	/* Said aloud, as a client's copy is (on_request_set_sel): the
	   clipboard history and cmacs's kill-ring sync both listen for
	   this, and a set from inside the compositor -- OCR text, a
	   picked colour, cmacs's own kills -- is a clipboard change like
	   any other.  Synchronous, so a caller can mark its own write
	   (the history's `restoring') around the call.  A transient set
	   is announced too; listeners ask gowl_seat_clipboard_is_transient(). */
	g_signal_emit(self, seat_signals[SIGNAL_CLIPBOARD_CHANGED], 0);
}

/**
 * gowl_seat_set_clipboard:
 * @self: a #GowlSeat
 * @text: the text to place on the clipboard
 *
 * Set the clipboard content to @text.
 */
void
gowl_seat_set_clipboard(
	GowlSeat    *self,
	const gchar *text
){
	g_return_if_fail(GOWL_IS_SEAT(self));
	g_return_if_fail(text != NULL);

	gowl_seat_set_text_selection(self, text, FALSE);
}

/**
 * gowl_seat_set_clipboard_transient:
 * @self: a #GowlSeat
 * @text: the text to place on the clipboard
 *
 * gowl_seat_set_clipboard(), marked as not worth keeping: the source
 * also offers %GOWL_SEAT_TRANSIENT_MIME, which clipboard histories
 * (gowl's among them) skip.
 */
void
gowl_seat_set_clipboard_transient(
	GowlSeat    *self,
	const gchar *text
){
	g_return_if_fail(GOWL_IS_SEAT(self));
	g_return_if_fail(text != NULL);

	gowl_seat_set_text_selection(self, text, TRUE);
}

/**
 * gowl_seat_clipboard_is_transient:
 * @self: a #GowlSeat
 *
 * Whether what is on the clipboard now asks not to be kept: its source
 * offers %GOWL_SEAT_TRANSIENT_MIME -- gowl's transient sets, and any
 * client that marks a copy the KDE way (KeePassXC does, for passwords).
 *
 * Returns: %TRUE if a history should leave the clipboard alone
 */
gboolean
gowl_seat_clipboard_is_transient(GowlSeat *self)
{
	struct wlr_seat *seat;
	char **mime;

	g_return_val_if_fail(GOWL_IS_SEAT(self), FALSE);

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL || seat->selection_source == NULL)
		return FALSE;
	wl_array_for_each(mime, &seat->selection_source->mime_types)
		if (*mime != NULL && strcmp(*mime, GOWL_SEAT_TRANSIENT_MIME) == 0)
			return TRUE;
	return FALSE;
}

/*
 * gowl_seat_set_offers_selection:
 *
 * The bytes source offering @n forms of one thing, @mime_types[i] as
 * @data[i], the first being the one a reader that names no type gets;
 * marked transient when asked.
 */
static void
gowl_seat_set_offers_selection(
	GowlSeat            *self,
	const gchar * const *mime_types,
	GBytes * const      *data,
	guint                n,
	gboolean             transient
){
	struct wlr_seat *seat;
	struct gowl_bytes_source *bs;
	guint i;

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL || n == 0)
		return;

	gowl_seat_ignore_sigpipe();

	bs = g_new0(struct gowl_bytes_source, 1);
	bs->data = g_bytes_ref(data[0]);
	bs->loop = wl_display_get_event_loop(seat->display);
	wlr_data_source_init(&bs->base, &gowl_bytes_source_impl);
	if (n > 1)
		bs->offers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		                                   (GDestroyNotify)g_bytes_unref);

	for (i = 0; i < n; i++) {
		char **slot;

		slot = wl_array_add(&bs->base.mime_types, sizeof(char *));
		*slot = g_strdup(mime_types[i]);
		if (bs->offers != NULL)
			g_hash_table_replace(bs->offers, g_strdup(mime_types[i]),
			                     g_bytes_ref(data[i]));
	}
	if (transient)
		gowl_seat_offer_transient_hint(&bs->base);

	wlr_seat_set_selection(seat, &bs->base,
	                       wl_display_next_serial(seat->display));

	/* See gowl_seat_set_text_selection(): a screenshot on the
	   clipboard is a clipboard change too. */
	g_signal_emit(self, seat_signals[SIGNAL_CLIPBOARD_CHANGED], 0);
}

/* The bytes source, under @mime_type, and marked transient when asked */
static void
gowl_seat_set_bytes_selection(
	GowlSeat    *self,
	GBytes      *data,
	const gchar *mime_type,
	gboolean     transient
){
	const gchar *types[1];
	GBytes *datas[1];

	types[0] = mime_type;
	datas[0] = data;
	gowl_seat_set_offers_selection(self, types, datas, 1, transient);
}

/**
 * gowl_seat_set_clipboard_offers:
 * @self: a #GowlSeat
 * @mime_types: (array length=n): the MIME types to advertise
 * @data: (array length=n): the bytes for each type, in the same order
 * @n: how many forms
 * @transient: also offer %GOWL_SEAT_TRANSIENT_MIME, so clipboard
 *   histories leave it out
 *
 * Offer one thing in several forms: a reader picks the type it wants
 * and gets that form.  A sticker goes up as its own bytes (say
 * image/webp), as image/png for the many applications that accept
 * nothing else, and as text/uri-list naming the file.  Written from the
 * compositor's loop like gowl_seat_set_clipboard_bytes(), whatever the
 * size.  Emits #GowlSeat::clipboard-changed before returning.
 */
void
gowl_seat_set_clipboard_offers(
	GowlSeat            *self,
	const gchar * const *mime_types,
	GBytes * const      *data,
	guint                n,
	gboolean             transient
){
	guint i;

	g_return_if_fail(GOWL_IS_SEAT(self));
	g_return_if_fail(n > 0);
	g_return_if_fail(mime_types != NULL && data != NULL);
	for (i = 0; i < n; i++)
		g_return_if_fail(mime_types[i] != NULL && data[i] != NULL);

	gowl_seat_set_offers_selection(self, mime_types, data, n, transient);
}

/**
 * gowl_seat_set_clipboard_bytes:
 * @self: a #GowlSeat
 * @data: (transfer none): the bytes to offer
 * @mime_type: the MIME type to advertise, e.g. "image/png"
 *
 * Offer @data on the clipboard as @mime_type.  See the header for why
 * this is not gowl_seat_set_clipboard() with a different MIME string.
 */
void
gowl_seat_set_clipboard_bytes(
	GowlSeat    *self,
	GBytes      *data,
	const gchar *mime_type
){
	g_return_if_fail(GOWL_IS_SEAT(self));
	g_return_if_fail(data != NULL);
	g_return_if_fail(mime_type != NULL);

	gowl_seat_set_bytes_selection(self, data, mime_type, FALSE);
}

/**
 * gowl_seat_set_clipboard_bytes_transient:
 * @self: a #GowlSeat
 * @data: (transfer none): the bytes to offer
 * @mime_type: the MIME type to advertise
 *
 * gowl_seat_set_clipboard_bytes(), marked as not worth keeping (see
 * gowl_seat_set_clipboard_transient()).
 */
void
gowl_seat_set_clipboard_bytes_transient(
	GowlSeat    *self,
	GBytes      *data,
	const gchar *mime_type
){
	g_return_if_fail(GOWL_IS_SEAT(self));
	g_return_if_fail(data != NULL);
	g_return_if_fail(mime_type != NULL);

	gowl_seat_set_bytes_selection(self, data, mime_type, TRUE);
}

/**
 * gowl_seat_get_primary_selection:
 * @self: a #GowlSeat
 *
 * Reads the current primary selection content as text.
 *
 * Returns: (transfer full) (nullable): selection text, or %NULL
 */
gint
gowl_seat_open_primary_selection(GowlSeat *self)
{
	struct wlr_seat *seat;
	struct wlr_primary_selection_source *source;
	const char *mime;
	int fds[2];

	g_return_val_if_fail(GOWL_IS_SEAT(self), -1);

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return -1;

	source = seat->primary_selection_source;
	if (source == NULL)
		return -1;

	if (mime_array_contains(&source->mime_types,
	                        "text/plain;charset=utf-8"))
		mime = "text/plain;charset=utf-8";
	else if (mime_array_contains(&source->mime_types,
	                             "text/plain"))
		mime = "text/plain";
	else if (mime_array_contains(&source->mime_types,
	                             "UTF8_STRING"))
		mime = "UTF8_STRING";
	else
		return -1;

	if (pipe(fds) != 0)
		return -1;

	wlr_primary_selection_source_send(source, mime, fds[1]);

	/* As in gowl_seat_open_clipboard(): the request leaves now, not
	 * when the dispatch thread next happens to wake. */
	if (seat->display != NULL)
		wl_display_flush_clients(seat->display);

	return fds[0];
}

gchar *
gowl_seat_get_primary_selection(GowlSeat *self)
{
	struct wlr_seat *seat;

	g_return_val_if_fail(GOWL_IS_SEAT(self), NULL);

	/* gowl's own text, without a pipe: see gowl_seat_get_clipboard(). */
	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat != NULL && seat->primary_selection_source != NULL
	    && seat->primary_selection_source->impl
	       == &gowl_primary_text_source_impl) {
		struct gowl_primary_text_source *ts;

		ts = wl_container_of(seat->primary_selection_source, ts, base);
		return g_strdup(ts->text);
	}
	return gowl_seat_read_selection_fd(
		gowl_seat_open_primary_selection(self));
}

/**
 * gowl_seat_set_primary_selection:
 * @self: a #GowlSeat
 * @text: the UTF-8 text to place in the primary selection
 *
 * Sets the primary selection to @text.
 */
void
gowl_seat_set_primary_selection(
	GowlSeat    *self,
	const gchar *text
){
	struct wlr_seat *seat;
	struct gowl_primary_text_source *ts;
	char *mime_plain, *mime_utf8, *mime_utf8_str;

	g_return_if_fail(GOWL_IS_SEAT(self));
	g_return_if_fail(text != NULL);

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return;

	gowl_seat_ignore_sigpipe();
	ts = g_new0(struct gowl_primary_text_source, 1);
	ts->text = g_strdup(text);
	ts->loop = wl_display_get_event_loop(seat->display);
	wlr_primary_selection_source_init(&ts->base,
	                                  &gowl_primary_text_source_impl);

	mime_plain = g_strdup("text/plain");
	mime_utf8  = g_strdup("text/plain;charset=utf-8");
	mime_utf8_str = g_strdup("UTF8_STRING");

	{
		char **slot;
		slot = wl_array_add(&ts->base.mime_types, sizeof(char *));
		*slot = mime_plain;
		slot = wl_array_add(&ts->base.mime_types, sizeof(char *));
		*slot = mime_utf8;
		slot = wl_array_add(&ts->base.mime_types, sizeof(char *));
		*slot = mime_utf8_str;
	}

	wlr_seat_set_primary_selection(seat, &ts->base,
	                               wl_display_next_serial(seat->display));

	/* Said aloud, as the clipboard's twin does
	   (gowl_seat_set_text_selection()) and as a client's set is
	   (on_request_set_psel): a primary listener otherwise never hears
	   of a primary the compositor set itself. */
	g_signal_emit(self, seat_signals[SIGNAL_PRIMARY_SELECTION_CHANGED], 0);
}

/* ------------------------------------------------------------------
 * Async clipboard/primary-selection reads
 *
 * Synchronous pipe reads deadlock when the current source is
 * client-owned and the handler runs inside the wl dispatch loop:
 * wlr_data_source_send() queues an event in the client's output
 * buffer which isn't flushed until the dispatch cycle returns, but
 * we'd be blocking in read() before that happens.  The async variant
 * registers an fd watch via wl_event_loop_add_fd() and returns
 * immediately, so the dispatch loop flushes events to the client,
 * the client writes to the pipe, and our POLLIN callback later
 * drains the data.
 * ------------------------------------------------------------------ */

/* The internal form of a read's completion that keeps the length:
   what a snapshot of non-text forms (an image, a file list) needs, where
   a C string would stop at the first NUL.  @bytes is %NULL on failure
   and may be empty on success. */
typedef void (*GowlSeatBytesReadFn) (GBytes *bytes, gpointer user_data);

struct _GowlSeatClipboardRead {
	int                           read_fd;
	GString                      *buf;
	gsize                         max_bytes;
	struct wl_event_source       *source;
	struct wl_event_source       *deadline;
	GowlSeatClipboardReadCallback callback;
	GowlSeatBytesReadFn           bytes_callback; /* instead of callback */
	gpointer                      user_data;
};

/* Lets go of everything but the callback; returns the text read so
 * far, or NULL. */
static gchar *
gowl_seat_async_read_release(GowlSeatClipboardRead *ctx, gboolean keep_text)
{
	gchar *text = NULL;

	if (ctx->source != NULL)
		wl_event_source_remove(ctx->source);
	ctx->source = NULL;
	if (ctx->deadline != NULL)
		wl_event_source_remove(ctx->deadline);
	ctx->deadline = NULL;
	if (ctx->read_fd >= 0)
		close(ctx->read_fd);
	ctx->read_fd = -1;

	if (ctx->buf != NULL && keep_text && ctx->buf->len > 0)
		text = g_string_free(ctx->buf, FALSE);
	else if (ctx->buf != NULL)
		g_string_free(ctx->buf, TRUE);
	ctx->buf = NULL;
	return text;
}

/* Ends the read: the text (or NULL when @ok is FALSE) to the callback,
 * then the record is freed. */
static void
gowl_seat_async_read_finish(GowlSeatClipboardRead *ctx, gboolean ok)
{
	gchar *text;

	/* A bytes read: the whole buffer, its length kept, an empty one
	   included (an empty form is still a form) */
	if (ctx->bytes_callback != NULL) {
		GBytes *bytes = NULL;

		if (ok && ctx->buf != NULL)
			bytes = g_bytes_new(ctx->buf->str, ctx->buf->len);
		(void)gowl_seat_async_read_release(ctx, FALSE);
		ctx->bytes_callback(bytes, ctx->user_data);
		g_free(ctx);
		return;
	}

	text = gowl_seat_async_read_release(ctx, ok);
	ctx->callback(text, ctx->user_data);
	g_free(ctx);
}

/* Appends @n bytes; FALSE when that would pass the read's limit. */
static gboolean
gowl_seat_async_read_take(GowlSeatClipboardRead *ctx, const gchar *data,
                          gssize n)
{
	if ((gsize)n > ctx->max_bytes - ctx->buf->len) {
		g_message("gowl-seat: clipboard source offered more than %"
		          G_GSIZE_FORMAT " bytes; read abandoned", ctx->max_bytes);
		return FALSE;
	}
	g_string_append_len(ctx->buf, data, n);
	return TRUE;
}

/* The source never finished writing. */
static int
gowl_seat_async_read_timeout_cb(void *data)
{
	GowlSeatClipboardRead *ctx = (GowlSeatClipboardRead *)data;

	g_message("gowl-seat: clipboard source did not finish writing in "
	          "time; read abandoned");
	gowl_seat_async_read_finish(ctx, FALSE);
	return 0;
}

static int
gowl_seat_async_read_fd_cb(int fd, uint32_t mask, void *data)
{
	GowlSeatClipboardRead *ctx = (GowlSeatClipboardRead *)data;
	gchar tmp[4096];
	ssize_t n;

	(void)fd;

	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		/* Still drain whatever data is readable before closing. */
		while ((n = read(ctx->read_fd, tmp, sizeof(tmp))) > 0) {
			if (!gowl_seat_async_read_take(ctx, tmp, n)) {
				gowl_seat_async_read_finish(ctx, FALSE);
				return 0;
			}
		}
		gowl_seat_async_read_finish(ctx, TRUE);
		return 0;
	}

	if (mask & WL_EVENT_READABLE) {
		for (;;) {
			n = read(ctx->read_fd, tmp, sizeof(tmp));
			if (n > 0) {
				if (!gowl_seat_async_read_take(ctx, tmp, n)) {
					gowl_seat_async_read_finish(ctx, FALSE);
					return 0;
				}
				continue;
			}
			if (n == 0) {
				/* EOF -- client finished writing. */
				gowl_seat_async_read_finish(ctx, TRUE);
				return 0;
			}
			if (errno == EAGAIN || errno == EINTR) {
				/* More may come later; keep watching. */
				return 0;
			}
			/* Hard error */
			gowl_seat_async_read_finish(ctx, FALSE);
			return 0;
		}
	}

	return 0;
}

void
gowl_seat_clipboard_read_cancel(GowlSeatClipboardRead *read)
{
	if (read == NULL)
		return;
	(void)gowl_seat_async_read_release(read, FALSE);
	g_free(read);
}

/* Pick best MIME for plain-text from a wl_array of char* entries. */
static const char *
pick_text_mime(const struct wl_array *mimes)
{
	if (mime_array_contains(mimes, "text/plain;charset=utf-8"))
		return "text/plain;charset=utf-8";
	if (mime_array_contains(mimes, "text/plain"))
		return "text/plain";
	if (mime_array_contains(mimes, "UTF8_STRING"))
		return "UTF8_STRING";
	return NULL;
}

/*
 * gowl_seat_start_async_read:
 *
 * Watches @read_fd (taken) on @loop until end of file, an error, more
 * than @max_bytes, or @timeout_ms.  Before the limits, a source that
 * offered a gigabyte grew the buffer on the compositor thread until it
 * was done, and one that never closed its end kept the watch, the
 * buffer and the caller -- gabbrev's job, say -- waiting forever.
 */
static GowlSeatClipboardRead *
gowl_seat_start_async_read(struct wl_event_loop          *loop,
                           int                            read_fd,
                           gsize                          max_bytes,
                           guint                          timeout_ms,
                           GowlSeatClipboardReadCallback  cb,
                           GowlSeatBytesReadFn            bytes_cb,
                           gpointer                       user_data)
{
	GowlSeatClipboardRead *ctx;

	/* Make the read end non-blocking so our fd-watch callback can
	   drain-in-a-loop without risk of stalling the dispatch thread. */
	{
		int flags = fcntl(read_fd, F_GETFL, 0);
		if (flags >= 0)
			fcntl(read_fd, F_SETFL, flags | O_NONBLOCK);
		fcntl(read_fd, F_SETFD, FD_CLOEXEC);
	}

	ctx = g_new0(GowlSeatClipboardRead, 1);
	ctx->read_fd   = read_fd;
	ctx->buf       = g_string_new(NULL);
	ctx->max_bytes = max_bytes > 0 ? max_bytes
	                 : GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES;
	ctx->callback  = cb;
	ctx->bytes_callback = bytes_cb;
	ctx->user_data = user_data;

	ctx->source = wl_event_loop_add_fd(loop, read_fd,
	                                   WL_EVENT_READABLE,
	                                   gowl_seat_async_read_fd_cb, ctx);
	ctx->deadline = wl_event_loop_add_timer(loop,
	                                        gowl_seat_async_read_timeout_cb,
	                                        ctx);
	if (ctx->source == NULL || ctx->deadline == NULL) {
		gowl_seat_clipboard_read_cancel(ctx);
		return NULL;
	}
	wl_event_source_timer_update(ctx->deadline,
		(int)(timeout_ms > 0 ? timeout_ms
		      : GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS));

	return ctx;
}

GowlSeatClipboardRead *
gowl_seat_read_clipboard_start(
	GowlSeat                      *self,
	struct wl_event_loop          *loop,
	gsize                          max_bytes,
	guint                          timeout_ms,
	GowlSeatClipboardReadCallback  callback,
	gpointer                       user_data)
{
	struct wlr_seat *seat;
	struct wlr_data_source *source;
	const char *mime;
	int fds[2];

	g_return_val_if_fail(GOWL_IS_SEAT(self), NULL);
	g_return_val_if_fail(loop != NULL, NULL);
	g_return_val_if_fail(callback != NULL, NULL);

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return NULL;

	source = seat->selection_source;
	if (source == NULL)
		return NULL;

	mime = pick_text_mime(&source->mime_types);
	if (mime == NULL)
		return NULL;

	if (pipe(fds) != 0)
		return NULL;

	/* wlr's client-source .send impl closes fds[1] after queuing the
	   wl_data_source.send event; for compositor-owned sources the
	   impl writes and closes synchronously.  Either way we never
	   touch fds[1] again. */
	wlr_data_source_send(source, mime, fds[1]);

	return gowl_seat_start_async_read(loop, fds[0], max_bytes, timeout_ms,
	                                  callback, NULL, user_data);
}

GowlSeatClipboardRead *
gowl_seat_read_primary_selection_start(
	GowlSeat                      *self,
	struct wl_event_loop          *loop,
	gsize                          max_bytes,
	guint                          timeout_ms,
	GowlSeatClipboardReadCallback  callback,
	gpointer                       user_data)
{
	struct wlr_seat *seat;
	struct wlr_primary_selection_source *source;
	const char *mime;
	int fds[2];

	g_return_val_if_fail(GOWL_IS_SEAT(self), NULL);
	g_return_val_if_fail(loop != NULL, NULL);
	g_return_val_if_fail(callback != NULL, NULL);

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return NULL;

	source = seat->primary_selection_source;
	if (source == NULL)
		return NULL;

	mime = pick_text_mime(&source->mime_types);
	if (mime == NULL)
		return NULL;

	if (pipe(fds) != 0)
		return NULL;

	wlr_primary_selection_source_send(source, mime, fds[1]);

	return gowl_seat_start_async_read(loop, fds[0], max_bytes, timeout_ms,
	                                  callback, NULL, user_data);
}

gboolean
gowl_seat_read_clipboard_async(
	GowlSeat                      *self,
	struct wl_event_loop          *loop,
	GowlSeatClipboardReadCallback  callback,
	gpointer                       user_data)
{
	return gowl_seat_read_clipboard_start(self, loop, 0, 0, callback,
	                                      user_data) != NULL;
}

gboolean
gowl_seat_read_primary_selection_async(
	GowlSeat                      *self,
	struct wl_event_loop          *loop,
	GowlSeatClipboardReadCallback  callback,
	gpointer                       user_data)
{
	return gowl_seat_read_primary_selection_start(self, loop, 0, 0,
	                                              callback,
	                                              user_data) != NULL;
}

/* ------------------------------------------------------------------
 * Clipboard snapshots: every form of the clipboard, to put back later
 *
 * Something that borrows the clipboard -- gabbrev pasting an
 * expansion, cmacs's edit field pasting a field's new text -- has to
 * put the person's own clipboard back afterwards.  Saving it as text
 * lost everything that was not text: a copied screenshot or file came
 * back as nothing at all, and a rich copy came back flattened.  A
 * snapshot reads every MIME type the source offers, as bytes, and
 * remembers whether the source asked not to be kept
 * (GOWL_SEAT_TRANSIENT_MIME), so a password manager's copy goes back
 * marked the same way instead of as an ordinary copy the history keeps.
 * ------------------------------------------------------------------ */

struct _GowlSeatClipboardSnapshot {
	GPtrArray *mime_types;   /* gchar*, offered order */
	GPtrArray *data;         /* GBytes*, same order */
	gboolean   transient;
};

static GowlSeatClipboardSnapshot *
gowl_seat_clipboard_snapshot_new(gboolean transient)
{
	GowlSeatClipboardSnapshot *snap;

	snap = g_new0(GowlSeatClipboardSnapshot, 1);
	snap->mime_types = g_ptr_array_new_with_free_func(g_free);
	snap->data = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_bytes_unref);
	snap->transient = transient;
	return snap;
}

/* Takes @bytes. */
static void
gowl_seat_clipboard_snapshot_add(GowlSeatClipboardSnapshot *snap,
                                 const gchar *mime, GBytes *bytes)
{
	g_ptr_array_add(snap->mime_types, g_strdup(mime));
	g_ptr_array_add(snap->data, bytes);
}

void
gowl_seat_clipboard_snapshot_free(GowlSeatClipboardSnapshot *snap)
{
	if (snap == NULL)
		return;
	g_ptr_array_unref(snap->mime_types);
	g_ptr_array_unref(snap->data);
	g_free(snap);
}

gboolean
gowl_seat_clipboard_snapshot_is_transient(
	const GowlSeatClipboardSnapshot *snap)
{
	g_return_val_if_fail(snap != NULL, FALSE);
	return snap->transient;
}

guint
gowl_seat_clipboard_snapshot_get_n_forms(
	const GowlSeatClipboardSnapshot *snap)
{
	g_return_val_if_fail(snap != NULL, 0);
	return snap->mime_types->len;
}

const gchar *
gowl_seat_clipboard_snapshot_get_mime_type(
	const GowlSeatClipboardSnapshot *snap,
	guint                            i)
{
	g_return_val_if_fail(snap != NULL, NULL);
	g_return_val_if_fail(i < snap->mime_types->len, NULL);
	return g_ptr_array_index(snap->mime_types, i);
}

GBytes *
gowl_seat_clipboard_snapshot_get_data(
	const GowlSeatClipboardSnapshot *snap,
	guint                            i)
{
	g_return_val_if_fail(snap != NULL, NULL);
	g_return_val_if_fail(i < snap->data->len, NULL);
	return g_ptr_array_index(snap->data, i);
}

void
gowl_seat_set_clipboard_snapshot(
	GowlSeat                        *self,
	const GowlSeatClipboardSnapshot *snap,
	gboolean                         transient
){
	g_return_if_fail(GOWL_IS_SEAT(self));
	g_return_if_fail(snap != NULL);

	if (snap->mime_types->len == 0)
		return;
	/* A copy that asked not to be kept goes back asking the same,
	   whatever the caller would otherwise do */
	gowl_seat_set_offers_selection(self,
		(const gchar * const *)snap->mime_types->pdata,
		(GBytes * const *)snap->data->pdata,
		snap->mime_types->len, transient || snap->transient);
}

/* The source's MIME types worth saving, in its order: all of them but
   the transient hint (which is a flag, recorded in @out_transient), at
   most GOWL_SEAT_CLIPBOARD_SNAPSHOT_MAX_FORMS. */
static gchar **
source_snapshot_types(struct wlr_data_source *source, gboolean *out_transient)
{
	GPtrArray *types;
	char **mime;

	*out_transient = FALSE;
	types = g_ptr_array_new();
	wl_array_for_each(mime, &source->mime_types) {
		if (*mime == NULL || **mime == '\0')
			continue;
		if (strcmp(*mime, GOWL_SEAT_TRANSIENT_MIME) == 0) {
			*out_transient = TRUE;
			continue;
		}
		if (types->len >= GOWL_SEAT_CLIPBOARD_SNAPSHOT_MAX_FORMS)
			continue;
		g_ptr_array_add(types, g_strdup(*mime));
	}
	g_ptr_array_add(types, NULL);
	return (gchar **)g_ptr_array_free(types, FALSE);
}

gchar **
gowl_seat_get_clipboard_mime_types(GowlSeat *self, gboolean *out_transient)
{
	struct wlr_seat *seat;
	gboolean transient = FALSE;
	gchar **types = NULL;

	g_return_val_if_fail(GOWL_IS_SEAT(self), NULL);

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat != NULL && seat->selection_source != NULL)
		types = source_snapshot_types(seat->selection_source, &transient);
	if (out_transient != NULL)
		*out_transient = transient;
	return types;
}

gint
gowl_seat_open_clipboard_mime(GowlSeat *self, const gchar *mime)
{
	struct wlr_seat *seat;
	struct wlr_data_source *source;
	int fds[2];

	g_return_val_if_fail(GOWL_IS_SEAT(self), -1);
	g_return_val_if_fail(mime != NULL, -1);

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL || seat->selection_source == NULL)
		return -1;
	source = seat->selection_source;
	if (!mime_array_contains(&source->mime_types, mime))
		return -1;
	if (pipe(fds) != 0)
		return -1;
	wlr_data_source_send(source, mime, fds[1]);
	/* As gowl_seat_open_clipboard(): the request leaves now */
	if (seat->display != NULL)
		wl_display_flush_clients(seat->display);
	return fds[0];
}

GBytes *
gowl_seat_read_selection_fd_bytes(gint fd)
{
	GString *buf;
	gsize len;

	if (fd < 0)
		return NULL;
	buf = read_bytes_from_source_pipe(fd);
	if (buf == NULL)
		return NULL;
	len = buf->len;
	return g_bytes_new_take(g_string_free(buf, FALSE), len);
}

void
gowl_seat_clear_clipboard(GowlSeat *self)
{
	struct wlr_seat *seat;

	g_return_if_fail(GOWL_IS_SEAT(self));

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL || seat->selection_source == NULL)
		return;
	/* Announced by the compositor's set_selection listener, which
	   announces every clear (on_seat_set_sel) */
	wlr_seat_set_selection(seat, NULL, wl_display_next_serial(seat->display));
}

struct _GowlSeatClipboardSnapshotRead {
	GowlSeat                           *seat;      /* a reference */
	struct wl_event_loop               *loop;
	struct wlr_data_source             *source;    /* NULL once gone */
	struct wl_listener                  source_destroy;
	gchar                             **types;
	guint                               next;
	GowlSeatClipboardSnapshot          *snap;
	GowlSeatClipboardRead              *current;
	struct wl_event_source             *kick;
	gsize                               budget;
	gint64                              deadline_us;
	GowlSeatClipboardSnapshotCallback   callback;
	gpointer                            user_data;
};

/* Lets go of everything but the snapshot, which is returned. */
static GowlSeatClipboardSnapshot *
snapshot_read_release(GowlSeatClipboardSnapshotRead *ctx)
{
	GowlSeatClipboardSnapshot *snap;

	if (ctx->current != NULL)
		gowl_seat_clipboard_read_cancel(ctx->current);
	ctx->current = NULL;
	if (ctx->kick != NULL)
		wl_event_source_remove(ctx->kick);
	ctx->kick = NULL;
	if (ctx->source != NULL)
		wl_list_remove(&ctx->source_destroy.link);
	ctx->source = NULL;
	g_strfreev(ctx->types);
	ctx->types = NULL;
	g_clear_object(&ctx->seat);
	snap = ctx->snap;
	ctx->snap = NULL;
	return snap;
}

/* The snapshot is as complete as it will get: to the caller, and the
   record freed BEFORE the callback, so a callback that drops its handle
   (or starts another snapshot) touches nothing of this one. */
static void
snapshot_read_finish(GowlSeatClipboardSnapshotRead *ctx)
{
	GowlSeatClipboardSnapshotCallback callback = ctx->callback;
	gpointer user_data = ctx->user_data;
	GowlSeatClipboardSnapshot *snap;

	snap = snapshot_read_release(ctx);
	g_free(ctx);
	if (snap != NULL && snap->mime_types->len == 0) {
		g_message("gowl-seat: no form of the clipboard could be read; "
		          "nothing saved");
		gowl_seat_clipboard_snapshot_free(snap);
		snap = NULL;
	}
	callback(snap, user_data);
}

static void snapshot_read_next(GowlSeatClipboardSnapshotRead *ctx);

/* The clipboard's source went away mid-snapshot: what was read is all
   there will be (a later source is another clipboard). */
static void
snapshot_on_source_destroy(struct wl_listener *listener, void *data)
{
	GowlSeatClipboardSnapshotRead *ctx;

	(void)data;
	ctx = wl_container_of(listener, ctx, source_destroy);
	wl_list_remove(&ctx->source_destroy.link);
	ctx->source = NULL;
}

static void
snapshot_on_form(GBytes *bytes, gpointer user_data)
{
	GowlSeatClipboardSnapshotRead *ctx = user_data;
	const gchar *mime = ctx->types[ctx->next];

	ctx->current = NULL;
	if (bytes != NULL) {
		gsize size = g_bytes_get_size(bytes);

		ctx->budget = size < ctx->budget ? ctx->budget - size : 0;
		gowl_seat_clipboard_snapshot_add(ctx->snap, mime, bytes);
	} else {
		/* Too big, too slow, or refused: that form is left out and
		   the others still go back */
		g_message("gowl-seat: clipboard form %s could not be saved; "
		          "left out", mime);
	}
	ctx->next++;
	snapshot_read_next(ctx);
}

/* Starts the read of the next form, or finishes. */
static void
snapshot_read_next(GowlSeatClipboardSnapshotRead *ctx)
{
	while (ctx->types[ctx->next] != NULL) {
		struct wlr_seat *seat = (struct wlr_seat *)ctx->seat->wlr_seat;
		gint64 left_ms;
		int fds[2];

		/* The clipboard changed or its owner went: stop here */
		if (ctx->source == NULL || seat == NULL
		    || seat->selection_source != ctx->source)
			break;
		left_ms = (ctx->deadline_us - g_get_monotonic_time()) / 1000;
		if (left_ms <= 0) {
			g_message("gowl-seat: clipboard snapshot ran out of "
			          "time; %u form(s) left out",
			          g_strv_length(ctx->types + ctx->next));
			break;
		}
		if (ctx->budget == 0)
			break;
		if (pipe(fds) != 0) {
			ctx->next++;
			continue;
		}
		wlr_data_source_send(ctx->source, ctx->types[ctx->next], fds[1]);
		ctx->current = gowl_seat_start_async_read(ctx->loop, fds[0],
			MIN(ctx->budget, GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES),
			(guint)left_ms, NULL, snapshot_on_form, ctx);
		if (ctx->current != NULL)
			return;
		ctx->next++;
	}
	snapshot_read_finish(ctx);
}

/* The first read starts from the loop, so the callback is never run
   from inside gowl_seat_snapshot_clipboard_start(). */
static void
snapshot_on_kick(void *data)
{
	GowlSeatClipboardSnapshotRead *ctx = data;

	/* An idle source is gone once it has run */
	ctx->kick = NULL;
	snapshot_read_next(ctx);
}

GowlSeatClipboardSnapshotRead *
gowl_seat_snapshot_clipboard_start(
	GowlSeat                           *self,
	struct wl_event_loop               *loop,
	gsize                               max_bytes,
	guint                               timeout_ms,
	GowlSeatClipboardSnapshotCallback   callback,
	gpointer                            user_data)
{
	GowlSeatClipboardSnapshotRead *ctx;
	struct wlr_seat *seat;
	gboolean transient;

	g_return_val_if_fail(GOWL_IS_SEAT(self), NULL);
	g_return_val_if_fail(loop != NULL, NULL);
	g_return_val_if_fail(callback != NULL, NULL);

	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL || seat->selection_source == NULL)
		return NULL;

	ctx = g_new0(GowlSeatClipboardSnapshotRead, 1);
	ctx->seat = g_object_ref(self);
	ctx->loop = loop;
	ctx->source = seat->selection_source;
	ctx->source_destroy.notify = snapshot_on_source_destroy;
	wl_signal_add(&ctx->source->events.destroy, &ctx->source_destroy);
	ctx->types = source_snapshot_types(ctx->source, &transient);
	ctx->snap = gowl_seat_clipboard_snapshot_new(transient);
	ctx->budget = max_bytes > 0 ? max_bytes
	              : GOWL_SEAT_CLIPBOARD_SNAPSHOT_MAX_BYTES;
	ctx->deadline_us = g_get_monotonic_time() + (gint64)(timeout_ms > 0
		? timeout_ms : GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS) * 1000;
	ctx->callback = callback;
	ctx->user_data = user_data;
	ctx->kick = wl_event_loop_add_idle(loop, snapshot_on_kick, ctx);
	if (ctx->kick == NULL) {
		gowl_seat_clipboard_snapshot_free(snapshot_read_release(ctx));
		g_free(ctx);
		return NULL;
	}
	return ctx;
}

void
gowl_seat_clipboard_snapshot_read_cancel(GowlSeatClipboardSnapshotRead *read)
{
	if (read == NULL)
		return;
	gowl_seat_clipboard_snapshot_free(snapshot_read_release(read));
	g_free(read);
}

void
gowl_seat_emit_clipboard_changed(GowlSeat *self)
{
	g_return_if_fail(GOWL_IS_SEAT(self));
	g_signal_emit(self, seat_signals[SIGNAL_CLIPBOARD_CHANGED], 0);
}

void
gowl_seat_emit_primary_selection_changed(GowlSeat *self)
{
	g_return_if_fail(GOWL_IS_SEAT(self));
	g_signal_emit(self, seat_signals[SIGNAL_PRIMARY_SELECTION_CHANGED], 0);
}

/**
 * gowl_seat_push_focus_redirect:
 *
 * Saves the current focused client into a new #GowlFocusToken,
 * then transfers focus to @target.  The push/pop flow is
 * deliberately stack-free on the seat side — tokens are plain
 * boxed values owned by the caller, so nested redirects (two
 * simultaneous prefix sequences, for instance) are safe as long
 * as the consumer maintains matching token lifetimes.
 *
 * Emits `focus-redirected (from, to, reason)` after the focus
 * change takes effect.
 */
GowlFocusToken *
gowl_seat_push_focus_redirect(GowlSeat         *self,
                               gpointer          target,
                               GowlFocusReason   reason)
{
	gpointer        saved;
	GowlFocusToken *token;

	g_return_val_if_fail(GOWL_IS_SEAT(self), NULL);

	saved = self->focused_client;
	token = gowl_focus_token_new(saved, reason);

	gowl_seat_set_focused_client(self, target);

	g_signal_emit(self, seat_signals[SIGNAL_FOCUS_REDIRECTED], 0,
	              saved, target, reason);

	return token;
}

/**
 * gowl_seat_pop_focus_redirect:
 *
 * Restores the focused client from @token.  Frees the token.
 * Emits `focus-restored (reason)` afterwards.
 *
 * Calling with a %NULL token is a no-op (returns silently) so
 * callers that track "am I in a redirect?" with a single Option-
 * style pointer do not need separate guards.
 */
void
gowl_seat_pop_focus_redirect(GowlSeat        *self,
                              GowlFocusToken  *token)
{
	gpointer        saved;
	GowlFocusReason reason;

	g_return_if_fail(GOWL_IS_SEAT(self));

	if (token == NULL)
		return;

	saved  = gowl_focus_token_get_saved_client(token);
	reason = gowl_focus_token_get_reason(token);

	gowl_seat_set_focused_client(self, saved);

	g_signal_emit(self, seat_signals[SIGNAL_FOCUS_RESTORED], 0,
	              reason);

	gowl_focus_token_free(token);
}

/* --- Selection owners --- */

/*
 * The owner of a selection source.  wlroots keeps no link from a
 * wlr_data_source to the client that offered it, but a client's source
 * is the user data of the resource the client created for it: for
 * wl_data_source and zwp_primary_selection_source_v1 the wlroots
 * structure begins with the wlr source, so the user data IS the source
 * pointer.  Walk every client's resources of that interface for it.
 * On demand only: a few hundred resources at most, no state kept.
 */
typedef struct {
	const gchar *iface;
	gconstpointer source;
	gboolean found;
} OwnerSearch;

static enum wl_iterator_result
owner_resource(struct wl_resource *resource, void *data)
{
	OwnerSearch *os = data;

	if (g_strcmp0(wl_resource_get_class(resource), os->iface) == 0
	    && wl_resource_get_user_data(resource) == os->source) {
		os->found = TRUE;
		return WL_ITERATOR_STOP;
	}
	return WL_ITERATOR_CONTINUE;
}

/* The client whose @iface resource has @source as its user data. */
static struct wl_client *
selection_owner_client(
	struct wlr_seat *seat,
	gconstpointer    source,
	const gchar     *iface
){
	struct wl_list *clients;
	struct wl_client *client;

	if (seat == NULL || source == NULL || seat->display == NULL)
		return NULL;
	clients = wl_display_get_client_list(seat->display);
	wl_client_for_each(client, clients) {
		OwnerSearch os = { iface, source, FALSE };

		wl_client_for_each_resource(client, owner_resource, &os);
		if (os.found)
			return client;
	}
	return NULL;
}

/* Any client holding a resource of one of @ifaces at all. */
typedef struct {
	const gchar * const *ifaces;
	gboolean found;
} AnySearch;

static enum wl_iterator_result
any_resource(struct wl_resource *resource, void *data)
{
	AnySearch *as = data;

	if (g_strv_contains(as->ifaces, wl_resource_get_class(resource))) {
		as->found = TRUE;
		return WL_ITERATOR_STOP;
	}
	return WL_ITERATOR_CONTINUE;
}

static gboolean
any_client_holds(struct wlr_seat *seat, const gchar * const *ifaces)
{
	struct wl_list *clients;
	struct wl_client *client;

	if (seat == NULL || seat->display == NULL)
		return FALSE;
	clients = wl_display_get_client_list(seat->display);
	wl_client_for_each(client, clients) {
		AnySearch as = { ifaces, FALSE };

		wl_client_for_each_resource(client, any_resource, &as);
		if (as.found)
			return TRUE;
	}
	return FALSE;
}

static const gchar *const data_control_source_ifaces[] = {
	"zwlr_data_control_source_v1", "ext_data_control_source_v1", NULL
};

/*
 * selection_owner:
 *
 * The kind of owner of @source (and the pid of a client's own):
 * nobody, a client (its resource of @iface carries the source), gowl
 * (@own_impl tells its sources), a data-control client (some client
 * holds a data-control source, and the source is neither of the
 * former), or something else.  wlroots ties a data-control source to
 * its client only in private structures, so that kind has no pid.
 */
static GowlSelectionOwnerKind
selection_owner(
	struct wlr_seat     *seat,
	gconstpointer        source,
	gboolean             own_impl,
	const gchar         *iface,
	pid_t               *out_pid
){
	struct wl_client *client;
	pid_t pid = -1;

	if (out_pid != NULL)
		*out_pid = -1;
	if (source == NULL)
		return GOWL_SELECTION_OWNER_NONE;
	if (own_impl)
		return GOWL_SELECTION_OWNER_COMPOSITOR;
	client = selection_owner_client(seat, source, iface);
	if (client != NULL) {
		wl_client_get_credentials(client, &pid, NULL, NULL);
		if (out_pid != NULL)
			*out_pid = pid > 0 ? pid : -1;
		return GOWL_SELECTION_OWNER_CLIENT;
	}
	if (any_client_holds(seat, data_control_source_ifaces))
		return GOWL_SELECTION_OWNER_DATA_CONTROL;
	return GOWL_SELECTION_OWNER_OTHER;
}

GowlSelectionOwnerKind
gowl_seat_get_clipboard_owner(GowlSeat *self, pid_t *out_pid)
{
	struct wlr_seat *seat;
	struct wlr_data_source *src;

	if (out_pid != NULL)
		*out_pid = -1;
	g_return_val_if_fail(GOWL_IS_SEAT(self), GOWL_SELECTION_OWNER_NONE);
	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return GOWL_SELECTION_OWNER_NONE;
	src = seat->selection_source;
	return selection_owner(seat, src,
		src != NULL && (src->impl == &gowl_text_source_impl
		                || src->impl == &gowl_bytes_source_impl),
		"wl_data_source", out_pid);
}

GowlSelectionOwnerKind
gowl_seat_get_primary_owner(GowlSeat *self, pid_t *out_pid)
{
	struct wlr_seat *seat;
	struct wlr_primary_selection_source *src;

	if (out_pid != NULL)
		*out_pid = -1;
	g_return_val_if_fail(GOWL_IS_SEAT(self), GOWL_SELECTION_OWNER_NONE);
	seat = (struct wlr_seat *)self->wlr_seat;
	if (seat == NULL)
		return GOWL_SELECTION_OWNER_NONE;
	src = seat->primary_selection_source;
	return selection_owner(seat, src,
		src != NULL && src->impl == &gowl_primary_text_source_impl,
		"zwp_primary_selection_source_v1", out_pid);
}

pid_t
gowl_seat_get_clipboard_owner_pid(GowlSeat *self)
{
	pid_t pid;

	return gowl_seat_get_clipboard_owner(self, &pid)
	       == GOWL_SELECTION_OWNER_CLIENT ? pid : -1;
}

pid_t
gowl_seat_get_primary_owner_pid(GowlSeat *self)
{
	pid_t pid;

	return gowl_seat_get_primary_owner(self, &pid)
	       == GOWL_SELECTION_OWNER_CLIENT ? pid : -1;
}

