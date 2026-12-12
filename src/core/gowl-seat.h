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

#ifndef GOWL_SEAT_H
#define GOWL_SEAT_H

#include <glib-object.h>
#include <sys/types.h>

#include "../gowl-enums.h"
#include "../boxed/gowl-focus-token.h"

struct wl_event_loop;

G_BEGIN_DECLS

#define GOWL_TYPE_SEAT (gowl_seat_get_type())

G_DECLARE_FINAL_TYPE(GowlSeat, gowl_seat, GOWL, SEAT, GObject)

/**
 * gowl_seat_new:
 *
 * Creates a new #GowlSeat.
 *
 * Returns: (transfer full): a newly created #GowlSeat
 */
GowlSeat *gowl_seat_new                (void);

/**
 * gowl_seat_get_focused_client:
 * @self: a #GowlSeat
 *
 * Returns the currently focused client.
 *
 * Returns: (transfer none) (nullable): the focused #GowlClient, or %NULL
 */
gpointer  gowl_seat_get_focused_client (GowlSeat *self);

/**
 * gowl_seat_get_clipboard_owner_pid:
 * @self: a #GowlSeat
 *
 * The process of the Wayland client whose wl_data_device source is the
 * clipboard selection now -- for "is the clipboard our own?" without
 * asking a toolkit.  -1 when there is no selection, when gowl set it
 * itself (gowl_seat_set_clipboard()), when a clipboard manager set it
 * through data-control (its source is not one a client owns as a
 * wl_data_source), or when the owner's credentials cannot be read.
 *
 * Returns: the owning client's pid, or -1
 */
pid_t     gowl_seat_get_clipboard_owner_pid (GowlSeat *self);

/**
 * gowl_seat_get_clipboard_owner:
 * @self: a #GowlSeat
 * @out_pid: (out) (optional): the owner's pid, or -1 when it is not a
 *   client whose pid is known (anything but
 *   %GOWL_SELECTION_OWNER_CLIENT)
 *
 * Who owns the clipboard: nobody, a client (and which), gowl itself, a
 * data-control client (a clipboard manager), or something else.  See
 * #GowlSelectionOwnerKind for how each is told.
 *
 * Returns: the #GowlSelectionOwnerKind
 */
GowlSelectionOwnerKind gowl_seat_get_clipboard_owner (GowlSeat *self,
                                                      pid_t    *out_pid);

/**
 * gowl_seat_get_primary_owner:
 * @self: a #GowlSeat
 * @out_pid: (out) (optional): the owner's pid, or -1
 *
 * gowl_seat_get_clipboard_owner() for the primary selection.
 *
 * Returns: the #GowlSelectionOwnerKind
 */
GowlSelectionOwnerKind gowl_seat_get_primary_owner   (GowlSeat *self,
                                                      pid_t    *out_pid);

/**
 * gowl_seat_get_primary_owner_pid:
 * @self: a #GowlSeat
 *
 * gowl_seat_get_clipboard_owner_pid() for the primary selection
 * (zwp_primary_selection_source_v1).
 *
 * Returns: the owning client's pid, or -1
 */
pid_t     gowl_seat_get_primary_owner_pid   (GowlSeat *self);

/**
 * gowl_seat_set_focused_client:
 * @self: a #GowlSeat
 * @client: (nullable): the #GowlClient to focus, or %NULL to clear
 *
 * Sets the focused client and emits "focus-changed".
 */
void      gowl_seat_set_focused_client (GowlSeat *self,
                                        gpointer  client);

/**
 * gowl_seat_send_key:
 * @self: a #GowlSeat
 * @keycode: the XKB keycode to inject (evdev + 8: 9 is Escape)
 * @pressed: %TRUE for press, %FALSE for release
 *
 * Inject a synthetic key event to the focused surface, in the keyboard
 * group's keymap.  A keycode below 8 has no evdev code and is ignored.
 */
void      gowl_seat_send_key            (GowlSeat     *self,
                                          guint32       keycode,
                                          gboolean      pressed);

/**
 * gowl_seat_send_text:
 * @self: a #GowlSeat
 * @text: UTF-8 text to type
 *
 * Inject synthetic key events to type @text character-by-character
 * on the focused surface.  Each key goes with the modifiers and the
 * layout that produce its character (a wl_keyboard.modifiers of its
 * own), never with a locked Caps Lock; the real modifiers are put back
 * afterwards.
 */
void      gowl_seat_send_text           (GowlSeat     *self,
                                          const gchar  *text);

/**
 * gowl_seat_send_mouse_move:
 * @self: a #GowlSeat
 * @x: layout x, in pixels
 * @y: layout y, in pixels
 *
 * Warps the cursor to a point in output-layout coordinates (clamped
 * onto the layout).  A bare warp: pointer focus is not resolved again
 * and no constraint applies -- gowl_compositor_inject_pointer_warp() is
 * the call that behaves like a real pointer moving.
 */
void      gowl_seat_send_mouse_move     (GowlSeat     *self,
                                          gdouble       x,
                                          gdouble       y);

/**
 * gowl_seat_send_mouse_button:
 * @self: a #GowlSeat
 * @button: the button code (e.g. BTN_LEFT)
 * @pressed: %TRUE for press, %FALSE for release
 *
 * Inject a synthetic mouse button event.
 */
void      gowl_seat_send_mouse_button   (GowlSeat     *self,
                                          guint32       button,
                                          gboolean      pressed);

/**
 * gowl_seat_send_scroll:
 * @self: a #GowlSeat
 * @dx: horizontal scroll delta
 * @dy: vertical scroll delta
 *
 * Inject a synthetic scroll event.
 */
void      gowl_seat_send_scroll         (GowlSeat     *self,
                                          gdouble       dx,
                                          gdouble       dy);

/**
 * gowl_seat_get_clipboard:
 * @self: a #GowlSeat
 *
 * Get the current clipboard text content.  Blocks until the owning
 * client has written it: gowl_seat_open_clipboard() followed by
 * gowl_seat_read_selection_fd().  From any thread but the one that
 * dispatches the compositor, take the compositor's lock around the
 * open and NOT around the read -- the client can only answer while
 * that thread is free to run.
 *
 * Returns: (transfer full) (nullable): the clipboard text, or %NULL
 */
gchar    *gowl_seat_get_clipboard       (GowlSeat     *self);

/**
 * gowl_seat_open_clipboard:
 * @self: a #GowlSeat
 *
 * Asks the clipboard's owner for its text and flushes the request.
 * This half touches the seat and the client's connection; the read
 * that follows touches neither.
 *
 * Returns: a file descriptor the text arrives on, to be handed to
 *   gowl_seat_read_selection_fd(); -1 when there is no text selection
 */
gint      gowl_seat_open_clipboard      (GowlSeat     *self);

/**
 * gowl_seat_open_primary_selection:
 * @self: a #GowlSeat
 *
 * As gowl_seat_open_clipboard(), for the primary selection.
 *
 * Returns: a file descriptor, or -1
 */
gint      gowl_seat_open_primary_selection (GowlSeat  *self);

/**
 * gowl_seat_read_selection_fd:
 * @fd: a descriptor from gowl_seat_open_clipboard() or
 *   gowl_seat_open_primary_selection(); -1 is accepted and answers %NULL
 *
 * Reads to end of stream and closes @fd.  Touches no compositor
 * state, so it needs no lock and should be called without one.
 *
 * Bounded: a source that offers more than
 * %GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES, or is still writing
 * %GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS after the read began, fails it.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL if empty,
 *   too large or too slow
 */
gchar    *gowl_seat_read_selection_fd   (gint          fd);

/**
 * gowl_seat_set_clipboard:
 * @self: a #GowlSeat
 * @text: the text to place on the clipboard
 *
 * Set the clipboard content to @text.  Emits #GowlSeat::clipboard-changed
 * before returning, as a client's copy does, so the clipboard history
 * and cmacs's kill-ring sync see it.
 */
void      gowl_seat_set_clipboard       (GowlSeat     *self,
                                          const gchar  *text);

/**
 * gowl_seat_set_clipboard_bytes:
 * @self: a #GowlSeat
 * @data: (transfer none): the bytes to offer
 * @mime_type: the MIME type to advertise them as, e.g. "image/png"
 *
 * Place arbitrary bytes on the clipboard under a single MIME type.
 *
 * This is the non-text sibling of gowl_seat_set_clipboard(), and the
 * reason it exists separately: a paste of an image is megabytes, and
 * the text source writes the whole payload from the send callback --
 * which runs on the compositor thread.  A client that reads slowly
 * would therefore block the compositor for as long as it felt like.
 * This one hands the payload to the compositor's wl_event_loop and
 * dribbles it out as the pipe accepts it, so a slow or dead reader
 * costs nothing -- and, being the compositor's loop rather than GLib's
 * default context, it is never the thread a reader blocks (under cmacs
 * that context is Emacs's, which reads the clipboard synchronously).
 * Emits #GowlSeat::clipboard-changed before returning.
 */
void      gowl_seat_set_clipboard_bytes (GowlSeat     *self,
                                          GBytes       *data,
                                          const gchar  *mime_type);

/**
 * GOWL_SEAT_TRANSIENT_MIME:
 *
 * The MIME type a clipboard source offers to say "paste me, do not
 * keep me" -- KDE's password-manager hint, which clipboard histories
 * already honour.  Its content is the string "secret".
 */
#define GOWL_SEAT_TRANSIENT_MIME "x-kde-passwordManagerHint"

/**
 * gowl_seat_set_clipboard_transient:
 * @self: a #GowlSeat
 * @text: the text to place on the clipboard
 *
 * gowl_seat_set_clipboard(), with the source also offering
 * %GOWL_SEAT_TRANSIENT_MIME so clipboard histories leave it out.  For
 * text that is on the clipboard only to be pasted once -- a text
 * expansion, the user's own clipboard put back afterwards.  Emits
 * #GowlSeat::clipboard-changed like the plain setter; a listener that
 * keeps history asks gowl_seat_clipboard_is_transient().
 */
void      gowl_seat_set_clipboard_transient (GowlSeat     *self,
                                          const gchar  *text);

/**
 * gowl_seat_set_clipboard_bytes_transient:
 * @self: a #GowlSeat
 * @data: (transfer none): the bytes to offer
 * @mime_type: the MIME type to advertise them as
 *
 * gowl_seat_set_clipboard_bytes(), marked transient the same way.
 */
void      gowl_seat_set_clipboard_bytes_transient (GowlSeat     *self,
                                          GBytes       *data,
                                          const gchar  *mime_type);

/**
 * gowl_seat_set_clipboard_offers:
 * @self: a #GowlSeat
 * @mime_types: (array length=n): the MIME types to advertise
 * @data: (array length=n): the bytes for each type, in the same order
 * @n: how many forms
 * @transient: also offer %GOWL_SEAT_TRANSIENT_MIME
 *
 * One thing in several forms, each written from the compositor's loop
 * like gowl_seat_set_clipboard_bytes().  The stickers paste this way.
 */
void      gowl_seat_set_clipboard_offers (GowlSeat            *self,
                                          const gchar * const *mime_types,
                                          GBytes * const      *data,
                                          guint                n,
                                          gboolean             transient);

/**
 * gowl_seat_clipboard_is_transient:
 * @self: a #GowlSeat
 *
 * Whether the current clipboard source offers %GOWL_SEAT_TRANSIENT_MIME:
 * set transiently by gowl, or marked by its client (KeePassXC marks a
 * copied password).  A clipboard history should not keep it.
 *
 * Returns: %TRUE when the clipboard asks not to be kept
 */
gboolean  gowl_seat_clipboard_is_transient (GowlSeat     *self);

/**
 * gowl_seat_get_primary_selection:
 * @self: a #GowlSeat
 *
 * Get the current primary selection text.
 *
 * Returns: (transfer full) (nullable): the selection text, or %NULL
 */
gchar    *gowl_seat_get_primary_selection  (GowlSeat   *self);

/**
 * gowl_seat_set_primary_selection:
 * @self: a #GowlSeat
 * @text: the text to place in the primary selection
 *
 * Set the primary selection content to @text.
 */
void      gowl_seat_set_primary_selection  (GowlSeat   *self,
                                            const gchar *text);

/**
 * gowl_seat_emit_clipboard_changed:
 * @self: a #GowlSeat
 *
 * Emits the "clipboard-changed" signal.  Called by the compositor
 * after a client sets the clipboard selection.
 */
void      gowl_seat_emit_clipboard_changed          (GowlSeat *self);

/**
 * gowl_seat_emit_primary_selection_changed:
 * @self: a #GowlSeat
 *
 * Emits the "primary-selection-changed" signal.  Called by the
 * compositor after a client sets the primary selection.
 */
void      gowl_seat_emit_primary_selection_changed   (GowlSeat *self);

/**
 * GowlSeatClipboardReadCallback:
 * @text: (transfer full) (nullable): the clipboard/selection text, or
 *        %NULL if the read failed or the source was empty
 * @user_data: caller-provided opaque pointer
 *
 * Called when an async clipboard/primary-selection read finishes.
 * The callback owns @text and must g_free() it.  Runs on the
 * compositor dispatch thread (the same thread wl_event_loop_dispatch
 * runs on).
 */
typedef void (*GowlSeatClipboardReadCallback) (gchar    *text,
                                                gpointer  user_data);

/**
 * gowl_seat_read_clipboard_async:
 * @self: a #GowlSeat
 * @loop: the wl_event_loop to attach the fd watch to
 * @callback: called with the text when the read completes
 * @user_data: opaque pointer passed to @callback
 *
 * Starts an asynchronous read of the current clipboard content.
 * Unlike gowl_seat_get_clipboard(), this is safe to call from inside
 * a signal handler on the dispatch thread: it registers an fd watch
 * on the pipe and returns immediately, so the dispatch loop can
 * flush events to the owning client before the read fires.  The
 * callback is invoked once EOF is reached on the pipe -- or with %NULL
 * once %GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS pass or the source offers
 * more than %GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES.  It cannot be
 * cancelled: a caller whose @user_data may go away first uses
 * gowl_seat_read_clipboard_start().
 *
 * Returns: %TRUE if the async read was scheduled, %FALSE if there
 * is no current selection source or the pipe could not be created.
 * If %FALSE is returned, @callback is NOT invoked.
 */
gboolean  gowl_seat_read_clipboard_async (
	GowlSeat                       *self,
	struct wl_event_loop           *loop,
	GowlSeatClipboardReadCallback   callback,
	gpointer                        user_data);

/**
 * gowl_seat_read_primary_selection_async:
 * @self: a #GowlSeat
 * @loop: the wl_event_loop to attach the fd watch to
 * @callback: called with the text when the read completes
 * @user_data: opaque pointer passed to @callback
 *
 * Like gowl_seat_read_clipboard_async() but reads the primary
 * selection instead of the clipboard.
 *
 * Returns: %TRUE if the async read was scheduled, %FALSE otherwise.
 */
gboolean  gowl_seat_read_primary_selection_async (
	GowlSeat                       *self,
	struct wl_event_loop           *loop,
	GowlSeatClipboardReadCallback   callback,
	gpointer                        user_data);

/**
 * GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES:
 *
 * The most an asynchronous clipboard read takes in when the caller
 * passes 0: 16 MiB.  A source that offers more fails the read (the
 * callback gets %NULL) rather than growing a buffer without end on the
 * compositor thread.
 */
#define GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES ((gsize)16 * 1024 * 1024)

/**
 * GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS:
 *
 * How long an asynchronous clipboard read waits for the source to
 * finish writing when the caller passes 0: 5 seconds.  A source that
 * never closes its end (a hung client) fails the read with %NULL
 * instead of keeping the watch, the buffer and the caller waiting.
 */
#define GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS (5000)

/**
 * GOWL_SEAT_CLIPBOARD_WRITE_TIMEOUT_MS:
 *
 * How long gowl gives a reader to take all of one of gowl's own
 * clipboard or primary-selection payloads: 30 seconds.  A reader that
 * keeps the pipe open and stops reading has it closed under it then,
 * rather than pinning the write (and its payload) for good.  The
 * synchronous read (gowl_seat_read_selection_fd()) is bounded by
 * %GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS and
 * %GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES, like the asynchronous one.
 */
#define GOWL_SEAT_CLIPBOARD_WRITE_TIMEOUT_MS (30000)

/**
 * GowlSeatClipboardRead:
 *
 * An asynchronous clipboard or primary-selection read in flight, from
 * gowl_seat_read_clipboard_start() or
 * gowl_seat_read_primary_selection_start().  Opaque.  Valid until its
 * callback has been called (it is freed right after) or until
 * gowl_seat_clipboard_read_cancel(): a caller that keeps the handle
 * clears it in the callback.
 */
typedef struct _GowlSeatClipboardRead GowlSeatClipboardRead;

/**
 * gowl_seat_read_clipboard_start:
 * @self: a #GowlSeat
 * @loop: the wl_event_loop to watch the pipe and the deadline on
 * @max_bytes: the most to accept, 0 for
 *   %GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES; more fails the read
 * @timeout_ms: how long to wait for the source, 0 for
 *   %GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS; longer fails the read
 * @callback: called once with the text, or %NULL on failure, timeout
 *   or an oversized source; never from inside this call
 * @user_data: passed to @callback
 *
 * gowl_seat_read_clipboard_async() with limits and a handle to cancel
 * it.  A caller whose @user_data can go away before the read finishes
 * (a module being switched off) must cancel the read first.
 *
 * Returns: (transfer none) (nullable): the read, or %NULL when there is
 *   nothing to read (and @callback is not called)
 */
GowlSeatClipboardRead *gowl_seat_read_clipboard_start (
	GowlSeat                       *self,
	struct wl_event_loop           *loop,
	gsize                           max_bytes,
	guint                           timeout_ms,
	GowlSeatClipboardReadCallback   callback,
	gpointer                        user_data);

/**
 * gowl_seat_read_primary_selection_start:
 * @self: a #GowlSeat
 * @loop: the wl_event_loop to watch the pipe and the deadline on
 * @max_bytes: as for gowl_seat_read_clipboard_start()
 * @timeout_ms: as for gowl_seat_read_clipboard_start()
 * @callback: as for gowl_seat_read_clipboard_start()
 * @user_data: passed to @callback
 *
 * The primary selection's gowl_seat_read_clipboard_start().
 *
 * Returns: (transfer none) (nullable): the read, or %NULL
 */
GowlSeatClipboardRead *gowl_seat_read_primary_selection_start (
	GowlSeat                       *self,
	struct wl_event_loop           *loop,
	gsize                           max_bytes,
	guint                           timeout_ms,
	GowlSeatClipboardReadCallback   callback,
	gpointer                        user_data);

/**
 * gowl_seat_clipboard_read_cancel:
 * @read: (transfer full): a read whose callback has not run yet
 *
 * Stops @read: its pipe is closed, its watch and deadline removed, and
 * its callback is never called.  Call it on the event loop's thread.
 */
void gowl_seat_clipboard_read_cancel (GowlSeatClipboardRead *read);

/**
 * GOWL_SEAT_CLIPBOARD_SNAPSHOT_MAX_FORMS:
 *
 * The most MIME types a clipboard snapshot keeps: 32.  A source offering
 * more (a browser offers a dozen) has the rest left out.
 */
#define GOWL_SEAT_CLIPBOARD_SNAPSHOT_MAX_FORMS (32)

/**
 * GOWL_SEAT_CLIPBOARD_SNAPSHOT_MAX_BYTES:
 *
 * The most a clipboard snapshot takes in, over all its forms, when the
 * caller passes 0: 32 MiB.  A form that would pass it is left out; one
 * form alone is still capped at %GOWL_SEAT_CLIPBOARD_READ_MAX_BYTES.
 */
#define GOWL_SEAT_CLIPBOARD_SNAPSHOT_MAX_BYTES ((gsize)32 * 1024 * 1024)

/**
 * GowlSeatClipboardSnapshot:
 *
 * Every form of a clipboard -- each MIME type its source offered, as
 * bytes -- and whether it asked not to be kept
 * (%GOWL_SEAT_TRANSIENT_MIME).  For putting a clipboard back after
 * borrowing it: a text-only save loses a copied image or file entirely,
 * and turns a password manager's copy into an ordinary one.  Opaque;
 * free with gowl_seat_clipboard_snapshot_free().
 */
typedef struct _GowlSeatClipboardSnapshot GowlSeatClipboardSnapshot;

/**
 * gowl_seat_clipboard_snapshot_free:
 * @snap: (nullable) (transfer full): a snapshot
 */
void      gowl_seat_clipboard_snapshot_free (GowlSeatClipboardSnapshot *snap);

/**
 * gowl_seat_clipboard_snapshot_is_transient:
 * @snap: a snapshot
 *
 * Returns: %TRUE when the saved clipboard offered %GOWL_SEAT_TRANSIENT_MIME
 */
gboolean  gowl_seat_clipboard_snapshot_is_transient (
	const GowlSeatClipboardSnapshot *snap);

/**
 * gowl_seat_clipboard_snapshot_get_n_forms:
 * @snap: a snapshot
 *
 * Returns: how many forms (MIME types) were saved
 */
guint     gowl_seat_clipboard_snapshot_get_n_forms (
	const GowlSeatClipboardSnapshot *snap);

/**
 * gowl_seat_clipboard_snapshot_get_mime_type:
 * @snap: a snapshot
 * @i: a form, below gowl_seat_clipboard_snapshot_get_n_forms()
 *
 * Returns: (transfer none): the form's MIME type
 */
const gchar *gowl_seat_clipboard_snapshot_get_mime_type (
	const GowlSeatClipboardSnapshot *snap,
	guint                            i);

/**
 * gowl_seat_clipboard_snapshot_get_data:
 * @snap: a snapshot
 * @i: a form, below gowl_seat_clipboard_snapshot_get_n_forms()
 *
 * Returns: (transfer none): the form's bytes (possibly empty)
 */
GBytes   *gowl_seat_clipboard_snapshot_get_data (
	const GowlSeatClipboardSnapshot *snap,
	guint                            i);

/**
 * gowl_seat_set_clipboard_snapshot:
 * @self: a #GowlSeat
 * @snap: the snapshot to put back
 * @transient: mark it transient even when the saved clipboard was not
 *
 * Puts @snap back on the clipboard, every form as it was saved, through
 * gowl_seat_set_clipboard_offers().  A snapshot of a transient
 * clipboard always goes back transient, whatever @transient says.  A
 * snapshot with no forms does nothing.  Emits
 * #GowlSeat::clipboard-changed.
 */
void      gowl_seat_set_clipboard_snapshot (GowlSeat                        *self,
                                            const GowlSeatClipboardSnapshot *snap,
                                            gboolean                         transient);

/**
 * GowlSeatClipboardSnapshotCallback:
 * @snap: (transfer full) (nullable): the snapshot, or %NULL when not
 *   one form could be read
 * @user_data: caller-provided opaque pointer
 *
 * Called once when a snapshot read is done, on the event loop's thread.
 * A form that is too big, too slow or refused is left out; the read
 * stops early (keeping what it has) when the clipboard changes or its
 * owner goes, or at its overall deadline.
 */
typedef void (*GowlSeatClipboardSnapshotCallback) (
	GowlSeatClipboardSnapshot *snap,
	gpointer                   user_data);

/**
 * GowlSeatClipboardSnapshotRead:
 *
 * A snapshot read in flight.  Valid until its callback has been called
 * or until gowl_seat_clipboard_snapshot_read_cancel().
 */
typedef struct _GowlSeatClipboardSnapshotRead GowlSeatClipboardSnapshotRead;

/**
 * gowl_seat_snapshot_clipboard_start:
 * @self: a #GowlSeat
 * @loop: the wl_event_loop the reads run on
 * @max_bytes: the most to take over all forms, 0 for
 *   %GOWL_SEAT_CLIPBOARD_SNAPSHOT_MAX_BYTES
 * @timeout_ms: the overall deadline, 0 for
 *   %GOWL_SEAT_CLIPBOARD_READ_TIMEOUT_MS
 * @callback: called once with the snapshot; never from inside this call
 * @user_data: passed to @callback
 *
 * Reads every form of the clipboard, one after the other, on @loop.
 *
 * Returns: (transfer none) (nullable): the read, or %NULL when there
 *   is no clipboard (and @callback is not called)
 */
GowlSeatClipboardSnapshotRead *gowl_seat_snapshot_clipboard_start (
	GowlSeat                           *self,
	struct wl_event_loop               *loop,
	gsize                               max_bytes,
	guint                               timeout_ms,
	GowlSeatClipboardSnapshotCallback   callback,
	gpointer                            user_data);

/**
 * gowl_seat_clipboard_snapshot_read_cancel:
 * @read: (transfer full): a snapshot read whose callback has not run
 *
 * Stops @read; its callback is never called.  On the loop's thread.
 */
void      gowl_seat_clipboard_snapshot_read_cancel (
	GowlSeatClipboardSnapshotRead *read);

/**
 * gowl_seat_clear_clipboard:
 * @self: a #GowlSeat
 *
 * Empties the clipboard: for putting back a clipboard that was empty
 * before it was borrowed.  Under a compositor, #GowlSeat::clipboard-changed
 * is emitted, as for any clear.
 */
void      gowl_seat_clear_clipboard (GowlSeat *self);

/**
 * gowl_seat_get_clipboard_mime_types:
 * @self: a #GowlSeat
 * @out_transient: (out) (optional): whether the clipboard offers
 *   %GOWL_SEAT_TRANSIENT_MIME
 *
 * The clipboard's MIME types, in its order, without the transient hint,
 * at most %GOWL_SEAT_CLIPBOARD_SNAPSHOT_MAX_FORMS.  For a synchronous
 * snapshot from another thread (cmacs's), read with
 * gowl_seat_open_clipboard_mime() and gowl_seat_read_selection_fd_bytes().
 *
 * Returns: (transfer full) (nullable): the types, or %NULL when there
 *   is no clipboard
 */
gchar   **gowl_seat_get_clipboard_mime_types (GowlSeat *self,
                                              gboolean *out_transient);

/**
 * gowl_seat_open_clipboard_mime:
 * @self: a #GowlSeat
 * @mime: one of the clipboard's MIME types
 *
 * gowl_seat_open_clipboard() for one named type.  Same rules: call it
 * under whatever lock guards the compositor, then read the fd with
 * gowl_seat_read_selection_fd_bytes() with that lock released.
 *
 * Returns: the read end of the pipe, or -1 when there is no clipboard
 *   or it does not offer @mime
 */
gint      gowl_seat_open_clipboard_mime (GowlSeat    *self,
                                         const gchar *mime);

/**
 * gowl_seat_read_selection_fd_bytes:
 * @fd: (transfer full): from gowl_seat_open_clipboard_mime(), or -1
 *
 * gowl_seat_read_selection_fd() keeping the length, for any form.
 * Bounded the same way.
 *
 * Returns: (transfer full) (nullable): the bytes (possibly empty), or
 *   %NULL on failure
 */
GBytes   *gowl_seat_read_selection_fd_bytes (gint fd);

/**
 * gowl_seat_push_focus_redirect:
 * @self: a #GowlSeat
 * @target: (nullable): the client the caller wants to transfer
 *   keyboard focus to.  %NULL is valid and clears the focus while
 *   still recording a token for a later pop.
 * @reason: why the redirect is being initiated
 *
 * Records the currently focused client in a new #GowlFocusToken,
 * then transfers focus to @target.  The seat holds no ownership
 * over the returned token beyond what is required for the
 * corresponding pop — callers are expected to keep the token alive
 * between push and pop and pass it verbatim to
 * #gowl_seat_pop_focus_redirect.  Tokens can be freed at any time
 * if a pop is not desired (the saved focus is lost in that case).
 *
 * Emits the `focus-redirected` signal on success.
 *
 * Returns: (transfer full) (nullable): a new token to pass to pop,
 *   or %NULL when the seat is invalid / no-op.
 */
GowlFocusToken *
gowl_seat_push_focus_redirect(GowlSeat         *self,
                               gpointer          target,
                               GowlFocusReason   reason);

/**
 * gowl_seat_pop_focus_redirect:
 * @self: a #GowlSeat
 * @token: (transfer full) (nullable): the token returned by
 *   #gowl_seat_push_focus_redirect.  Ownership transfers to the
 *   seat — the token is freed before this function returns.
 *
 * Restores the focused client recorded in @token.  When @token is
 * %NULL this is a no-op.  Emits the `focus-restored` signal with
 * the token's #GowlFocusReason.
 */
void
gowl_seat_pop_focus_redirect(GowlSeat        *self,
                              GowlFocusToken  *token);

G_END_DECLS

#endif /* GOWL_SEAT_H */
