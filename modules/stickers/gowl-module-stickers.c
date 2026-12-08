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
 * gowl-module-stickers.c - Put a sticker into the window you are in.
 *
 * The library itself is libgowl's (src/stickers): this module is what
 * acts on it.  Picking a sticker -- from the Super+space menu, from
 * gowl-msg, from cmacs -- ends in `sticker-paste ID', and the module
 * decides what that means for the focused window:
 *
 *   PASTE  the sticker goes on the clipboard (its own bytes, a PNG of
 *          it, and its file URI) and the paste chord is pressed, then
 *          the old clipboard is put back.  gabbrev's paste pipeline
 *          does this part (gabbrev-insert-image), so focus loss, the
 *          password-window deny list and terminal chords are handled
 *          in one place, not two.
 *   COPY   the sticker goes on the clipboard and a toast says so; you
 *          paste it yourself.  For terminals (where Ctrl+V is a key,
 *          not a paste, and an image means nothing) and anything the
 *          rules name.
 *   EMACS  under cmacs, a window that is Emacs's own frame: the module
 *          raises `EVENT stickers insert-emacs ID' and cmacs inserts
 *          the sticker into the buffer itself.
 *
 * The rules (modules.stickers in gowl.yaml, or cmacs's
 * cmacs-gowl-stickers-* variables):
 *
 *   paste_mode            auto | allow | copy           (auto)
 *   copy_only_apps        globs that only copy          (the terminals)
 *   copy_only_apps_extra  globs ADDED to those          (none)
 *   paste_apps            the only globs that paste in `allow' mode
 *   paste_chord           the chord pressed             (ctrl+v)
 *   paste_chords          "glob=chord" per application
 *   restore_clipboard     put the clipboard back        (true)
 *   toast_on_copy         say so when it only copied    (true)
 *   emacs_insert          hand Emacs frames to cmacs    (true)
 *   directory             the library folder            ($XDG_DATA_HOME/gowl/stickers)
 *
 * A glob matches the window's app_id case-insensitively; an XWayland
 * window's app_id is its X11 class.
 *
 * Threading.  Everything runs on the compositor's thread except one
 * step: a GIF or WebP sticker's PNG twin is decoded by an image loader,
 * which is slow, so a worker thread makes it and posts the request back
 * through an eventfd on the compositor's wl_event_loop.  Nothing here
 * touches GLib's default main context (tests/test-glib-context-guard.sh).
 *
 * IPC (replies "OK ..." or "ERROR ..."):
 *
 *   sticker-paste ID          paste (or copy, by the rules) into the focused window
 *   sticker-copy ID           put it on the clipboard
 *   sticker-search [QUERY]    matches as JSON (empty: favourites/recent first)
 *   sticker-favorite ID on|off
 *   sticker-reload            read the library again
 *   sticker-status            counts, problems, settings (JSON)
 *   sticker-config            the effective rules (JSON)
 *   sticker-rule-test APP_ID  what a paste would do there, and why
 *
 * Events: EVENT stickers pasted ID, copied ID REASON, insert-emacs ID,
 * failed ID REASON.
 */

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-stickers"

#include <errno.h>
#include <glib-object.h>
#include <gmodule.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <wayland-server-core.h>

#include "module/gowl-module.h"
#include "interfaces/gowl-ipc-handler.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-shutdown-handler.h"
#include "core/gowl-compositor.h"
#include "core/gowl-client.h"
#include "core/gowl-seat.h"
#include "core/gowl-app-class.h"
#include "core/gowl-file-transfer.h"
#include "stickers/gowl-sticker.h"
#include "stickers/gowl-sticker-store.h"

#define STICKERS_PREFIX       "sticker-"
#define STICKERS_DEFAULT_CHORD "ctrl+v"
#define STICKERS_GRAB_WAIT_MS (25)
#define STICKERS_GRAB_TRIES   (80)    /* two seconds for a launcher to let go */

typedef enum {
	PASTE_MODE_AUTO = 0,
	PASTE_MODE_ALLOW,
	PASTE_MODE_COPY
} PasteMode;

typedef enum {
	ACT_PASTE = 0,
	ACT_COPY,
	ACT_EMACS
} Action;

/*
 * Shared:
 *
 * What a worker thread and the module both hold: the queue of finished
 * requests and the eventfd that wakes the compositor's loop.  Reference
 * counted, so a worker that finishes after the module is gone writes
 * into something that still exists, and nobody reads it.
 */
typedef struct {
	gint         ref_count;
	GAsyncQueue *done;
	gint         fd;
} Shared;

typedef struct {
	gchar       *sticker_id;
	gchar       *path;
	gchar       *png;          /* filled by the worker, may stay NULL */
	gchar       *transfer;     /* the worker's document-portal key, may stay NULL */
	gchar       *mime;
	Action       action;
	gboolean     explicit_copy;
	gchar       *reason;       /* why it only copies */
	gchar       *chord;
	guint        client_id;    /* the window it was meant for, 0 none */
	guint        tries;
	GowlSticker *sticker;      /* a reference, for the worker */
	GowlStickerStore *store;   /* a reference, for the worker */
} Request;

#define GOWL_TYPE_MODULE_STICKERS (gowl_module_stickers_get_type())
G_DECLARE_FINAL_TYPE(GowlModuleStickers, gowl_module_stickers,
                     GOWL, MODULE_STICKERS, GowlModule)

struct _GowlModuleStickers {
	GowlModule         parent_instance;

	GowlCompositor    *compositor;    /* weak */
	GowlStickerStore  *store;
	gboolean           active;

	Shared            *shared;
	struct wl_event_source *done_source;

	/* rules */
	PasteMode          paste_mode;
	gchar            **copy_only;     /* NULL: the terminals */
	gchar            **copy_only_extra;
	gchar            **paste_apps;
	gchar             *paste_chord;
	GPtrArray         *paste_chords;  /* "glob=chord" strings */
	gboolean           restore_clipboard;
	gboolean           toast_on_copy;
	gboolean           emacs_insert;
	gchar             *directory;
};

static void stk_ipc_init(GowlIpcHandlerInterface *iface);
static void stk_startup_init(GowlStartupHandlerInterface *iface);
static void stk_shutdown_init(GowlShutdownHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleStickers, gowl_module_stickers, GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_IPC_HANDLER, stk_ipc_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER, stk_startup_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_SHUTDOWN_HANDLER, stk_shutdown_init))

/* ------------------------------------------------------------------ */
/* Requests and the shared queue                                      */
/* ------------------------------------------------------------------ */

static void
request_free(Request *r)
{
	if (r == NULL)
		return;
	g_free(r->sticker_id);
	g_free(r->path);
	g_free(r->png);
	g_free(r->transfer);
	g_free(r->mime);
	g_free(r->reason);
	g_free(r->chord);
	g_clear_object(&r->sticker);
	g_clear_object(&r->store);
	g_free(r);
}

static Shared *
shared_new(void)
{
	Shared *s;

	s = g_new0(Shared, 1);
	s->ref_count = 1;
	s->done = g_async_queue_new_full((GDestroyNotify)request_free);
	s->fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	return s;
}

static Shared *
shared_ref(Shared *s)
{
	g_atomic_int_inc(&s->ref_count);
	return s;
}

static void
shared_unref(Shared *s)
{
	if (s == NULL || !g_atomic_int_dec_and_test(&s->ref_count))
		return;
	g_async_queue_unref(s->done);
	if (s->fd >= 0)
		close(s->fd);
	g_free(s);
}

typedef struct {
	Shared  *shared;
	Request *request;
} Work;

/*
 * worker:
 *
 * Off the compositor's thread: make the PNG twin of a GIF or WebP (an
 * image loader may take a long time, or run a sandboxed helper), and
 * register the file with the document portal (a D-Bus round trip), then
 * hand the request back.  No GLib main context is touched.
 *
 * The portal key is what lets a Flatpak application have the FILE: the
 * path itself, as text/uri-list, is outside its sandbox, and such an
 * application attached an empty `sticker-14.webp'.  Without a portal
 * (no session bus, a bare test compositor) the key stays NULL and the
 * path is offered as before.
 */
static gpointer
worker(gpointer data)
{
	Work *w;
	guint64 one;
	g_autoptr(GError) err = NULL;

	w = data;
	w->request->png = gowl_sticker_store_png_twin(w->request->store,
	                                              w->request->sticker, &err);
	if (w->request->png == NULL)
		g_debug("stickers: no PNG twin of %s: %s", w->request->path,
		        err ? err->message : "?");
	{
		const gchar *paths[2];
		g_autoptr(GError) ft_err = NULL;

		paths[0] = w->request->path;
		paths[1] = NULL;
		w->request->transfer = gowl_file_transfer_start(paths, &ft_err);
		if (w->request->transfer == NULL)
			g_debug("stickers: no portal transfer of %s: %s", w->request->path,
			        ft_err ? ft_err->message : "?");
	}
	g_async_queue_push(w->shared->done, w->request);
	one = 1;
	if (w->shared->fd >= 0 && write(w->shared->fd, &one, sizeof(one)) < 0)
		g_debug("stickers: eventfd: %s", g_strerror(errno));
	shared_unref(w->shared);
	g_free(w);
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Rules                                                              */
/* ------------------------------------------------------------------ */

/*
 * effective_copy_only:
 *
 * The copy-only globs in force: the configured list (or the terminals),
 * plus the extras.  Returns a new vector of borrowed strings.
 */
static GPtrArray *
effective_copy_only(GowlModuleStickers *self)
{
	GPtrArray *out;
	const gchar * const *base;
	guint i;

	out = g_ptr_array_new();
	base = self->copy_only != NULL
		? (const gchar * const *)self->copy_only
		: gowl_app_class_default_terminals();
	for (i = 0; base[i] != NULL; i++)
		if (base[i][0] != '\0')
			g_ptr_array_add(out, (gpointer)base[i]);
	for (i = 0; self->copy_only_extra != NULL && self->copy_only_extra[i] != NULL; i++)
		if (self->copy_only_extra[i][0] != '\0')
			g_ptr_array_add(out, self->copy_only_extra[i]);
	g_ptr_array_add(out, NULL);
	return out;
}

/*
 * decide:
 *
 * What a paste into a window with @app_id does, and (for COPY) why, in
 * words the rule-test command and the toast both use.  @is_emacs is
 * whether the window is Emacs's own frame.
 */
static Action
decide(
	GowlModuleStickers  *self,
	const gchar         *app_id,
	gboolean             is_emacs,
	gchar              **reason
){
	g_autoptr(GPtrArray) copy_only = NULL;
	const gchar *hit;

	*reason = NULL;
	if (is_emacs && self->emacs_insert)
		return ACT_EMACS;
	if (self->paste_mode == PASTE_MODE_COPY) {
		*reason = g_strdup("paste_mode is copy");
		return ACT_COPY;
	}
	if (app_id == NULL || app_id[0] == '\0') {
		*reason = g_strdup("no window has focus");
		return ACT_COPY;
	}
	if (self->paste_mode == PASTE_MODE_ALLOW) {
		if (gowl_app_class_match_any((const gchar * const *)self->paste_apps,
		                             app_id, NULL, NULL, &hit))
			return ACT_PASTE;
		*reason = g_strdup_printf("`%s' is not in paste_apps", app_id);
		return ACT_COPY;
	}
	copy_only = effective_copy_only(self);
	if (gowl_app_class_match_any((const gchar * const *)copy_only->pdata,
	                             app_id, NULL, NULL, &hit)) {
		*reason = g_strdup_printf("`%s' matches copy_only_apps `%s'",
		                          app_id, hit);
		return ACT_COPY;
	}
	return ACT_PASTE;
}

/*
 * chord_for:
 *
 * The paste chord for @app_id: the first `glob=chord' that matches,
 * else paste_chord.
 */
static const gchar *
chord_for(
	GowlModuleStickers *self,
	const gchar        *app_id
){
	guint i;

	for (i = 0; self->paste_chords != NULL && i < self->paste_chords->len; i++) {
		const gchar *rule;
		const gchar *eq;
		g_autofree gchar *glob = NULL;

		rule = g_ptr_array_index(self->paste_chords, i);
		eq = strrchr(rule, '=');
		if (eq == NULL || eq == rule || eq[1] == '\0')
			continue;
		glob = g_strstrip(g_strndup(rule, (gsize)(eq - rule)));
		if (gowl_app_class_glob_match(glob, app_id))
			return eq + 1;
	}
	return self->paste_chord != NULL ? self->paste_chord : STICKERS_DEFAULT_CHORD;
}

/* ------------------------------------------------------------------ */
/* Doing it                                                           */
/* ------------------------------------------------------------------ */

static void
notify(
	GowlModuleStickers *self,
	const gchar        *summary,
	const gchar        *body
){
	g_autofree gchar *s = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *line = NULL;

	if (self->compositor == NULL)
		return;
	s = g_strdelimit(g_strdup(summary), "|\n", ' ');
	b = g_strdelimit(g_strdup(body != NULL ? body : ""), "|\n", ' ');
	line = g_strdup_printf("bar-notify %s|%s", s, b);
	g_free(gowl_compositor_run_command(self->compositor, line));
	g_signal_emit_by_name(self->compositor, "toast-requested",
	                      gowl_compositor_get_selected_monitor(self->compositor),
	                      s);
}

/*
 * put_on_clipboard:
 *
 * The sticker on the clipboard in every form we have: its own bytes,
 * the PNG twin, and the file -- as a document-portal transfer key when
 * the worker got one, which sandboxed and unsandboxed readers both turn
 * into a file they can open, else as its file URI.  Never both: a
 * Flatpak reader that prefers text/uri-list gets a name it cannot open
 * and attaches nothing, while one that finds no file at all takes the
 * image.  Not transient: the user asked for it, so the history may
 * keep it.
 */
static gboolean
put_on_clipboard(
	GowlModuleStickers *self,
	Request            *r
){
	GowlSeat *seat;
	GPtrArray *mimes;
	GPtrArray *datas;
	gchar *data;
	gsize len;
	g_autofree gchar *uri = NULL;

	seat = self->compositor ? gowl_compositor_get_seat(self->compositor) : NULL;
	if (seat == NULL)
		return FALSE;
	if (!g_file_get_contents(r->path, &data, &len, NULL))
		return FALSE;

	mimes = g_ptr_array_new_with_free_func(g_free);
	datas = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
	g_ptr_array_add(mimes, g_strdup(r->mime ? r->mime : "image/png"));
	g_ptr_array_add(datas, g_bytes_new_take(data, len));
	if (r->png != NULL && g_strcmp0(r->png, r->path) != 0 &&
	    g_file_get_contents(r->png, &data, &len, NULL)) {
		g_ptr_array_add(mimes, g_strdup("image/png"));
		g_ptr_array_add(datas, g_bytes_new_take(data, len));
	}
	if (r->transfer != NULL) {
		gsize klen;

		/* The key with its NUL, as GTK writes it. */
		klen = strlen(r->transfer) + 1;
		g_ptr_array_add(mimes, g_strdup(GOWL_FILE_TRANSFER_MIME));
		g_ptr_array_add(datas, g_bytes_new(r->transfer, klen));
		g_ptr_array_add(mimes, g_strdup(GOWL_FILE_TRANSFER_MIME_LEGACY));
		g_ptr_array_add(datas, g_bytes_new(r->transfer, klen));
	} else {
		uri = g_filename_to_uri(r->path, NULL, NULL);
	}
	if (uri != NULL) {
		gchar *line;

		line = g_strdup_printf("%s\r\n", uri);
		g_ptr_array_add(mimes, g_strdup("text/uri-list"));
		g_ptr_array_add(datas, g_bytes_new_take(line, strlen(line)));
	}
	gowl_seat_set_clipboard_offers(seat, (const gchar * const *)mimes->pdata,
	                               (GBytes * const *)datas->pdata,
	                               mimes->len, FALSE);
	g_ptr_array_unref(mimes);
	g_ptr_array_unref(datas);
	return TRUE;
}

static void
do_copy(
	GowlModuleStickers *self,
	Request            *r
){
	if (!put_on_clipboard(self, r)) {
		gowl_compositor_emit_module_event(self->compositor, "stickers",
		                                  "failed %s the clipboard is not available",
		                                  r->sticker_id);
		return;
	}
	gowl_compositor_emit_module_event(self->compositor, "stickers", "copied %s %s",
	                                  r->sticker_id,
	                                  r->reason ? r->reason : "asked to copy");
	if (self->toast_on_copy && !r->explicit_copy)
		notify(self, "Sticker copied",
		       r->reason != NULL ? r->reason : "paste it with Ctrl+V");
}

static gint finish(gpointer data);

/*
 * finish_request:
 *
 * On the compositor's thread, once the PNG twin is ready: paste, copy
 * or hand to Emacs.  A paste waits (a little) for a launcher to let go
 * of the keyboard -- the menu card the sticker was picked from is still
 * closing -- and copies instead when focus moved to another window
 * meanwhile, since pasting into a window you did not pick from is the
 * one wrong answer.
 */
static void
finish_request(
	GowlModuleStickers *self,
	Request            *r
){
	GowlClient *c;
	g_autofree gchar *line = NULL;
	g_autofree gchar *reply = NULL;

	if (self->compositor == NULL || !self->active) {
		request_free(r);
		return;
	}

	if (r->action == ACT_EMACS) {
		gowl_compositor_emit_module_event(self->compositor, "stickers",
		                                  "insert-emacs %s", r->sticker_id);
		request_free(r);
		return;
	}
	if (r->action == ACT_COPY) {
		do_copy(self, r);
		request_free(r);
		return;
	}

	/* PASTE: wait out a launcher's grab, then check the target. */
	if (gowl_compositor_keyboard_is_grabbed(self->compositor) &&
	    r->tries < STICKERS_GRAB_TRIES) {
		gpointer *slot;

		/* { module, request, source }: finish() frees the source. */
		r->tries++;
		slot = g_new0(gpointer, 3);
		slot[0] = g_object_ref(self);
		slot[1] = r;
		slot[2] = wl_event_loop_add_timer(
			gowl_compositor_get_event_loop(self->compositor), finish, slot);
		if (slot[2] != NULL) {
			wl_event_source_timer_update(slot[2], STICKERS_GRAB_WAIT_MS);
			return;
		}
		g_object_unref(slot[0]);
		g_free(slot);
	}

	c = gowl_compositor_get_focused_client(self->compositor);
	if (c == NULL || (r->client_id != 0 && gowl_client_get_id(c) != r->client_id)) {
		g_free(r->reason);
		r->reason = g_strdup("focus moved before it could paste");
		do_copy(self, r);
		request_free(r);
		return;
	}

	/* gabbrev-insert-image [--no-restore] --chord C [--png P]
	   [--transfer KEY] PATH.  The chord, the twin's path and the portal
	   key hold no spaces (a chord is `ctrl+v'; the twin is named by its
	   hash -- skipped if the cache folder itself has a space; a key with
	   one is skipped too); the sticker's path goes last because it may. */
	{
		GString *cmd;
		gboolean twin;

		twin = r->png != NULL && g_strcmp0(r->png, r->path) != 0 &&
		       strchr(r->png, ' ') == NULL;
		cmd = g_string_new("gabbrev-insert-image ");
		if (!self->restore_clipboard)
			g_string_append(cmd, "--no-restore ");
		g_string_append_printf(cmd, "--chord %s ", r->chord);
		if (twin)
			g_string_append_printf(cmd, "--png %s ", r->png);
		if (r->transfer != NULL && *r->transfer != '\0' &&
		    strpbrk(r->transfer, " \t\r\n") == NULL)
			g_string_append_printf(cmd, "--transfer %s ", r->transfer);
		g_string_append(cmd, r->path);
		line = g_string_free(cmd, FALSE);
	}
	reply = gowl_compositor_run_command(self->compositor, line);
	if (reply == NULL || !g_str_has_prefix(reply, "OK")) {
		/* No gabbrev, or it refused (a password window): copy. */
		g_free(r->reason);
		r->reason = g_strdup_printf("could not paste: %s",
		                            reply ? reply : "the gabbrev module is not loaded");
		do_copy(self, r);
		request_free(r);
		return;
	}
	gowl_compositor_emit_module_event(self->compositor, "stickers", "pasted %s",
	                                  r->sticker_id);
	request_free(r);
}

/*
 * finish:
 *
 * The grab-wait timer: try again.  @data is { module, request, source }.
 */
static gint
finish(gpointer data)
{
	gpointer *pair;
	GowlModuleStickers *self;
	Request *r;

	pair = data;
	if (pair == NULL)
		return 0;
	self = pair[0];
	r = pair[1];
	wl_event_source_remove(pair[2]);
	g_free(pair);
	finish_request(self, r);
	g_object_unref(self);
	return 0;
}

/*
 * on_done_fd:
 *
 * The eventfd fired: every finished request, in order.
 */
static gint
on_done_fd(
	gint     fd,
	guint32  mask,
	gpointer data
){
	GowlModuleStickers *self;
	guint64 n;
	Request *r;

	self = data;
	while (read(fd, &n, sizeof(n)) > 0)
		;
	while ((r = g_async_queue_try_pop(self->shared->done)) != NULL)
		finish_request(self, r);
	return 0;
}

/*
 * start_request:
 *
 * Common to paste and copy: look the sticker up, decide, count the use,
 * and send the twin-making to a worker.
 */
static gchar *
start_request(
	GowlModuleStickers *self,
	const gchar        *id,
	gboolean            copy_only
){
	g_autoptr(GowlSticker) s = NULL;
	GowlClient *c;
	const gchar *app_id;
	gboolean is_emacs;
	Request *r;
	Work *w;
	GThread *t;

	if (id == NULL || *id == '\0')
		return g_strdup("ERROR usage: sticker-paste ID");
	gowl_sticker_store_refresh(self->store);
	s = gowl_sticker_store_lookup(self->store, id);
	if (s == NULL)
		return g_strdup_printf("ERROR no sticker `%s'", id);

	r = g_new0(Request, 1);
	r->sticker_id = g_strdup(id);
	r->path = g_strdup(gowl_sticker_get_path(s));
	r->mime = g_strdup(gowl_sticker_get_mime(s));
	r->sticker = g_object_ref(s);
	r->store = g_object_ref(self->store);

	c = gowl_compositor_get_focused_client(self->compositor);
	app_id = c ? gowl_client_get_app_id(c) : NULL;
	/* Under cmacs the compositor runs inside Emacs, so Emacs's frames
	   are this process's own windows. */
	is_emacs = c != NULL && gowl_client_get_pid(c) == getpid();
	if (copy_only) {
		r->action = ACT_COPY;
		r->explicit_copy = TRUE;
	} else {
		r->action = decide(self, app_id, is_emacs, &r->reason);
	}
	r->chord = g_strdup(chord_for(self, app_id));
	r->client_id = c ? gowl_client_get_id(c) : 0;
	gowl_sticker_store_note_used(self->store, id);

	/* Emacs needs no twin: it reads the file. */
	if (r->action == ACT_EMACS) {
		finish_request(self, r);
		return g_strdup_printf("OK emacs %s", id);
	}

	w = g_new0(Work, 1);
	w->shared = shared_ref(self->shared);
	w->request = r;
	t = g_thread_try_new("gowl-sticker", worker, w, NULL);
	if (t == NULL) {
		/* No thread: go without the twin. */
		shared_unref(w->shared);
		g_free(w);
		finish_request(self, r);
	} else {
		g_thread_unref(t);
	}
	return g_strdup_printf("OK %s %s", r->action == ACT_PASTE ? "paste" : "copy", id);
}

/* ------------------------------------------------------------------ */
/* IPC                                                                */
/* ------------------------------------------------------------------ */

static void
add_sticker_json(
	JsonBuilder      *b,
	GowlSticker      *s,
	GowlStickerStore *store
){
	const gchar * const *tags;
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "id");
	json_builder_add_string_value(b, gowl_sticker_get_id(s));
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, gowl_sticker_get_name(s));
	json_builder_set_member_name(b, "pack");
	json_builder_add_string_value(b, gowl_sticker_get_pack_name(s));
	json_builder_set_member_name(b, "pack_id");
	json_builder_add_string_value(b, gowl_sticker_get_pack_id(s));
	json_builder_set_member_name(b, "collection");
	json_builder_add_string_value(b, gowl_sticker_get_collection_name(s));
	json_builder_set_member_name(b, "collection_id");
	json_builder_add_string_value(b, gowl_sticker_get_collection_id(s));
	json_builder_set_member_name(b, "path");
	json_builder_add_string_value(b, gowl_sticker_get_path(s));
	json_builder_set_member_name(b, "mime");
	json_builder_add_string_value(b, gowl_sticker_get_mime(s));
	json_builder_set_member_name(b, "animated");
	json_builder_add_boolean_value(b, gowl_sticker_get_animated(s));
	json_builder_set_member_name(b, "favorite");
	json_builder_add_boolean_value(b, gowl_sticker_get_favorite(s));
	json_builder_set_member_name(b, "uses");
	json_builder_add_int_value(b, gowl_sticker_store_get_use_count(store,
		gowl_sticker_get_id(s)));
	json_builder_set_member_name(b, "tags");
	json_builder_begin_array(b);
	tags = gowl_sticker_get_tags(s);
	for (i = 0; tags != NULL && tags[i] != NULL; i++)
		json_builder_add_string_value(b, tags[i]);
	json_builder_end_array(b);
	json_builder_end_object(b);
}

static gchar *
builder_text(JsonBuilder *b)
{
	g_autoptr(JsonGenerator) gen = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *text = NULL;

	root = json_builder_get_root(b);
	gen = json_generator_new();
	json_generator_set_root(gen, root);
	text = json_generator_to_data(gen, NULL);
	return g_strdup_printf("OK %s", text);
}

static gchar *
cmd_search(
	GowlModuleStickers *self,
	const gchar        *query
){
	g_autoptr(GPtrArray) hits = NULL;
	g_autoptr(JsonBuilder) b = NULL;
	guint i;

	gowl_sticker_store_refresh(self->store);
	hits = gowl_sticker_store_search(self->store, query, 200);
	b = json_builder_new();
	json_builder_begin_array(b);
	for (i = 0; i < hits->len; i++)
		add_sticker_json(b, g_ptr_array_index(hits, i), self->store);
	json_builder_end_array(b);
	return builder_text(b);
}

static void
add_strv(
	JsonBuilder         *b,
	const gchar         *name,
	const gchar * const *v
){
	guint i;

	json_builder_set_member_name(b, name);
	json_builder_begin_array(b);
	for (i = 0; v != NULL && v[i] != NULL; i++)
		json_builder_add_string_value(b, v[i]);
	json_builder_end_array(b);
}

static void
add_config(
	GowlModuleStickers *self,
	JsonBuilder        *b
){
	g_autoptr(GPtrArray) copy_only = NULL;

	copy_only = effective_copy_only(self);
	json_builder_set_member_name(b, "paste_mode");
	json_builder_add_string_value(b,
		self->paste_mode == PASTE_MODE_ALLOW ? "allow"
		: self->paste_mode == PASTE_MODE_COPY ? "copy" : "auto");
	add_strv(b, "copy_only_apps", (const gchar * const *)copy_only->pdata);
	add_strv(b, "paste_apps", (const gchar * const *)self->paste_apps);
	json_builder_set_member_name(b, "paste_chord");
	json_builder_add_string_value(b, self->paste_chord ? self->paste_chord
	                                                   : STICKERS_DEFAULT_CHORD);
	json_builder_set_member_name(b, "paste_chords");
	json_builder_begin_array(b);
	if (self->paste_chords != NULL) {
		guint i;

		for (i = 0; i < self->paste_chords->len; i++)
			json_builder_add_string_value(b, g_ptr_array_index(self->paste_chords, i));
	}
	json_builder_end_array(b);
	json_builder_set_member_name(b, "restore_clipboard");
	json_builder_add_boolean_value(b, self->restore_clipboard);
	json_builder_set_member_name(b, "toast_on_copy");
	json_builder_add_boolean_value(b, self->toast_on_copy);
	json_builder_set_member_name(b, "emacs_insert");
	json_builder_add_boolean_value(b, self->emacs_insert);
	json_builder_set_member_name(b, "directory");
	json_builder_add_string_value(b, gowl_sticker_store_get_root(self->store));
}

static gchar *
cmd_status(GowlModuleStickers *self)
{
	g_autoptr(JsonBuilder) b = NULL;
	g_autoptr(GPtrArray) cols = NULL;
	g_autoptr(GPtrArray) problems = NULL;
	guint i;

	gowl_sticker_store_refresh(self->store);
	cols = gowl_sticker_store_list_collections(self->store);
	problems = gowl_sticker_store_get_problems(self->store);
	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "stickers");
	json_builder_add_int_value(b, gowl_sticker_store_count(self->store));
	json_builder_set_member_name(b, "collections");
	json_builder_begin_array(b);
	for (i = 0; i < cols->len; i++) {
		GowlStickerCollection *c;

		c = g_ptr_array_index(cols, i);
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "id");
		json_builder_add_string_value(b, gowl_sticker_collection_get_id(c));
		json_builder_set_member_name(b, "name");
		json_builder_add_string_value(b, gowl_sticker_collection_get_name(c));
		json_builder_set_member_name(b, "packs");
		json_builder_add_int_value(b, gowl_sticker_collection_get_packs(c)->len);
		json_builder_set_member_name(b, "stickers");
		json_builder_add_int_value(b, gowl_sticker_collection_count_stickers(c));
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_set_member_name(b, "problems");
	json_builder_begin_array(b);
	for (i = 0; i < problems->len; i++)
		json_builder_add_string_value(b, g_ptr_array_index(problems, i));
	json_builder_end_array(b);
	json_builder_set_member_name(b, "config");
	json_builder_begin_object(b);
	add_config(self, b);
	json_builder_end_object(b);
	json_builder_end_object(b);
	return builder_text(b);
}

static gchar *
cmd_config(GowlModuleStickers *self)
{
	g_autoptr(JsonBuilder) b = NULL;

	b = json_builder_new();
	json_builder_begin_object(b);
	add_config(self, b);
	json_builder_end_object(b);
	return builder_text(b);
}

static gchar *
cmd_rule_test(
	GowlModuleStickers *self,
	const gchar        *app_id
){
	g_autofree gchar *reason = NULL;
	Action a;

	if (app_id == NULL || *app_id == '\0')
		return g_strdup("ERROR usage: sticker-rule-test APP_ID");
	a = decide(self, app_id, FALSE, &reason);
	if (a == ACT_PASTE)
		return g_strdup_printf("OK paste with %s (no rule makes `%s' copy-only)",
		                       chord_for(self, app_id), app_id);
	return g_strdup_printf("OK copy (%s)", reason);
}

static gchar *
cmd_favorite(
	GowlModuleStickers *self,
	const gchar        *args
){
	g_autoptr(GError) err = NULL;
	g_autofree gchar *id = NULL;
	const gchar *sp;
	gboolean on;

	sp = args ? strrchr(args, ' ') : NULL;
	if (sp == NULL)
		return g_strdup("ERROR usage: sticker-favorite ID on|off");
	on = g_strcmp0(sp + 1, "on") == 0;
	if (!on && g_strcmp0(sp + 1, "off") != 0)
		return g_strdup("ERROR usage: sticker-favorite ID on|off");
	id = g_strndup(args, (gsize)(sp - args));
	if (!gowl_sticker_store_set_favorite(self->store, id, on, &err))
		return g_strdup_printf("ERROR %s", err->message);
	return g_strdup_printf("OK %s %s", id, on ? "on" : "off");
}

static gchar *
stk_handle_command(
	GowlIpcHandler *handler,
	const gchar    *command,
	const gchar    *args
){
	GowlModuleStickers *self;
	const gchar *verb;
	const gchar *a;

	if (command == NULL || !g_str_has_prefix(command, STICKERS_PREFIX))
		return NULL;
	self = GOWL_MODULE_STICKERS(handler);
	verb = command + strlen(STICKERS_PREFIX);
	a = args != NULL ? args : "";

	if (self->store == NULL || !self->active)
		return g_strdup("ERROR the stickers module is not active");
	if (g_strcmp0(verb, "search") == 0)
		return cmd_search(self, a);
	if (g_strcmp0(verb, "status") == 0)
		return cmd_status(self);
	if (g_strcmp0(verb, "config") == 0)
		return cmd_config(self);
	if (g_strcmp0(verb, "rule-test") == 0)
		return cmd_rule_test(self, a);
	if (g_strcmp0(verb, "favorite") == 0)
		return cmd_favorite(self, a);
	if (g_strcmp0(verb, "reload") == 0) {
		gowl_sticker_store_reload(self->store, NULL);
		return g_strdup_printf("OK %u stickers", gowl_sticker_store_count(self->store));
	}
	if (g_strcmp0(verb, "paste") == 0 || g_strcmp0(verb, "copy") == 0) {
		if (self->compositor == NULL)
			return g_strdup("ERROR the stickers module has not started");
		return start_request(self, a, g_strcmp0(verb, "copy") == 0);
	}
	return g_strdup_printf("ERROR unknown command %s; the stickers module knows "
	                       "sticker-paste, -copy, -search, -favorite, -reload, "
	                       "-status, -config and -rule-test", command);
}

static void
stk_ipc_init(GowlIpcHandlerInterface *iface)
{
	iface->handle_command = stk_handle_command;
}

/* ------------------------------------------------------------------ */
/* Settings                                                           */
/* ------------------------------------------------------------------ */

/*
 * setting:
 *
 * A setting by its YAML name (`copy_only_apps') or its dashed name
 * (`copy-only-apps'), which is how cmacs spells them.
 */
static const gchar *
setting(
	GHashTable  *settings,
	const gchar *name
){
	g_autofree gchar *dashed = NULL;
	const gchar *v;

	v = g_hash_table_lookup(settings, name);
	if (v != NULL)
		return v;
	dashed = g_strdelimit(g_strdup(name), "_", '-');
	return g_hash_table_lookup(settings, dashed);
}

/*
 * split_list:
 *
 * A list setting: YAML sequences arrive joined by newlines, a scalar
 * may use commas.  Empty items are dropped; "" is an empty list.
 */
static gchar **
split_list(const gchar *v)
{
	g_auto(GStrv) parts = NULL;
	GPtrArray *out;
	guint i;

	parts = g_strsplit_set(v, ",\n", -1);
	out = g_ptr_array_new();
	for (i = 0; parts[i] != NULL; i++) {
		g_strstrip(parts[i]);
		if (parts[i][0] != '\0')
			g_ptr_array_add(out, g_strdup(parts[i]));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

static gboolean
truthy(const gchar *v)
{
	return v != NULL && (g_ascii_strcasecmp(v, "true") == 0 ||
	                     g_ascii_strcasecmp(v, "yes") == 0 ||
	                     g_strcmp0(v, "1") == 0 || g_ascii_strcasecmp(v, "on") == 0);
}

static void
stk_configure(
	GowlModule *module,
	gpointer    config
){
	GowlModuleStickers *self;
	GHashTable *settings;
	const gchar *v;

	self = GOWL_MODULE_STICKERS(module);
	settings = config;
	if (settings == NULL)
		return;

	if ((v = setting(settings, "paste_mode")) != NULL) {
		if (g_ascii_strcasecmp(v, "allow") == 0)
			self->paste_mode = PASTE_MODE_ALLOW;
		else if (g_ascii_strcasecmp(v, "copy") == 0)
			self->paste_mode = PASTE_MODE_COPY;
		else if (g_ascii_strcasecmp(v, "auto") == 0)
			self->paste_mode = PASTE_MODE_AUTO;
		else
			g_warning("stickers: paste_mode `%s' is not auto, allow or copy", v);
	}
	if ((v = setting(settings, "copy_only_apps")) != NULL) {
		g_strfreev(self->copy_only);
		/* "default" means the built-in terminal list again. */
		self->copy_only = g_ascii_strcasecmp(v, "default") == 0
			? NULL : split_list(v);
	}
	if ((v = setting(settings, "copy_only_apps_extra")) != NULL) {
		g_strfreev(self->copy_only_extra);
		self->copy_only_extra = split_list(v);
	}
	if ((v = setting(settings, "paste_apps")) != NULL) {
		g_strfreev(self->paste_apps);
		self->paste_apps = split_list(v);
	}
	if ((v = setting(settings, "paste_chord")) != NULL) {
		g_free(self->paste_chord);
		self->paste_chord = *v != '\0' ? g_strdup(v) : NULL;
	}
	if ((v = setting(settings, "paste_chords")) != NULL) {
		g_auto(GStrv) items = split_list(v);
		guint i;

		g_ptr_array_set_size(self->paste_chords, 0);
		for (i = 0; items[i] != NULL; i++)
			g_ptr_array_add(self->paste_chords, g_strdup(items[i]));
	}
	if ((v = setting(settings, "restore_clipboard")) != NULL)
		self->restore_clipboard = truthy(v);
	if ((v = setting(settings, "toast_on_copy")) != NULL)
		self->toast_on_copy = truthy(v);
	if ((v = setting(settings, "emacs_insert")) != NULL)
		self->emacs_insert = truthy(v);
	if ((v = setting(settings, "directory")) != NULL && *v != '\0' &&
	    g_strcmp0(v, self->directory) != 0) {
		g_free(self->directory);
		self->directory = g_strdup(v);
		g_clear_object(&self->store);
		self->store = gowl_sticker_store_new(self->directory, NULL, NULL);
	}
	return;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

static gboolean
stk_activate(GowlModule *module)
{
	GowlModuleStickers *self;

	self = GOWL_MODULE_STICKERS(module);
	if (self->store == NULL)
		self->store = g_object_ref(gowl_sticker_store_get_default());
	self->active = TRUE;
	return TRUE;
}

static void
stop_listening(GowlModuleStickers *self)
{
	if (self->done_source != NULL) {
		wl_event_source_remove(self->done_source);
		self->done_source = NULL;
	}
}

static void
stk_deactivate(GowlModule *module)
{
	GowlModuleStickers *self;

	self = GOWL_MODULE_STICKERS(module);
	self->active = FALSE;
	stop_listening(self);
}

static const gchar *
stk_get_name(GowlModule *module)
{
	return "stickers";
}

static const gchar *
stk_get_description(GowlModule *module)
{
	return "Stickers: paste or copy one from the library into the focused window";
}

static const gchar *
stk_get_version(GowlModule *module)
{
	return "1.0.0";
}

static void
stk_on_startup(
	GowlStartupHandler *handler,
	gpointer            compositor
){
	GowlModuleStickers *self;
	struct wl_event_loop *loop;

	self = GOWL_MODULE_STICKERS(handler);
	if (self->compositor == NULL) {
		self->compositor = GOWL_COMPOSITOR(compositor);
		g_object_add_weak_pointer(G_OBJECT(compositor),
		                          (gpointer *)&self->compositor);
	}
	loop = gowl_compositor_get_event_loop(self->compositor);
	if (loop != NULL && self->done_source == NULL && self->shared->fd >= 0)
		self->done_source = wl_event_loop_add_fd(loop, self->shared->fd,
		                                         WL_EVENT_READABLE,
		                                         on_done_fd, self);
}

static void
stk_startup_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = stk_on_startup;
}

static void
stk_on_shutdown(
	GowlShutdownHandler *handler,
	gpointer             compositor
){
	GowlModuleStickers *self;

	self = GOWL_MODULE_STICKERS(handler);
	stop_listening(self);
	self->active = FALSE;
	/* The files we handed out go with us. */
	gowl_file_transfer_stop_all();
}

static void
stk_shutdown_init(GowlShutdownHandlerInterface *iface)
{
	iface->on_shutdown = stk_on_shutdown;
}

static void
gowl_module_stickers_finalize(GObject *object)
{
	GowlModuleStickers *self;

	self = GOWL_MODULE_STICKERS(object);
	stop_listening(self);
	shared_unref(self->shared);
	g_clear_object(&self->store);
	g_strfreev(self->copy_only);
	g_strfreev(self->copy_only_extra);
	g_strfreev(self->paste_apps);
	g_free(self->paste_chord);
	g_ptr_array_unref(self->paste_chords);
	g_free(self->directory);
	if (self->compositor != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->compositor),
		                             (gpointer *)&self->compositor);
	G_OBJECT_CLASS(gowl_module_stickers_parent_class)->finalize(object);
}

static void
gowl_module_stickers_class_init(GowlModuleStickersClass *klass)
{
	GObjectClass *object_class;
	GowlModuleClass *module_class;

	object_class = G_OBJECT_CLASS(klass);
	module_class = GOWL_MODULE_CLASS(klass);
	object_class->finalize = gowl_module_stickers_finalize;
	module_class->activate = stk_activate;
	module_class->deactivate = stk_deactivate;
	module_class->get_name = stk_get_name;
	module_class->get_description = stk_get_description;
	module_class->get_version = stk_get_version;
	module_class->configure = stk_configure;
}

static void
gowl_module_stickers_init(GowlModuleStickers *self)
{
	self->shared = shared_new();
	self->paste_mode = PASTE_MODE_AUTO;
	self->paste_chords = g_ptr_array_new_with_free_func(g_free);
	self->restore_clipboard = TRUE;
	self->toast_on_copy = TRUE;
	self->emacs_insert = TRUE;
}

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_STICKERS;
}
