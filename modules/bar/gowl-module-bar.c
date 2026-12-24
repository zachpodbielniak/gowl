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

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-bar"

#define _GNU_SOURCE

#include <glib-object.h>
#include <gmodule.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/random.h>

#include <linux/input-event-codes.h>

#include <cairo.h>
#include <pango/pangocairo.h>

#include <drm_fourcc.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_scene.h>

#include "gowl-enums.h"
#include "module/gowl-module.h"
#include "interfaces/gowl-bar-provider.h"
#include "interfaces/gowl-ipc-handler.h"
#include "interfaces/gowl-keybind-handler.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-shutdown-handler.h"
#include "core/gowl-compositor.h"
#include "core/gowl-client.h"
#include "core/gowl-monitor.h"
#include "core/gowl-seat.h"
#include "core/gowl-bar.h"
#include "core/gowl-input-recorder.h"
#include "config/gowl-config.h"

#include "barkit/gowl-bar-entry.h"
#include "barkit/gowl-bar-guard.h"
#include "barkit/gowl-bar-host.h"
#include "barkit/gowl-bar-layout.h"
#include "barkit/gowl-bar-panel.h"
#include "barkit/gowl-bar-panel-render.h"
#include "barkit/gowl-bar-plugin.h"
#include "barkit/gowl-bar-registry.h"
#include "barkit/gowl-bar-theme.h"
#include "barkit/gowl-bar-toast.h"

#include <json-glib/json-glib.h>

#include "ipc/gowl-ipc.h"

#include "bar-internal.h"
#include "bar-slots.h"
#include "bar-sysinfo.h"

#include <xkbcommon/xkbcommon-keysyms.h>

/**
 * SECTION:gowl-module-bar
 * @title: The bar module
 * @short_description: hosts the bar's plugins, panels and toasts
 *
 * The module owns everything that touches the compositor --- scene
 * buffers, pointer routing, the tick timer, the thread pool --- and
 * nothing about what any particular widget shows.  That lives in
 * plugins, shipped and third-party alike, behind the #GowlBarPlugin
 * contract.
 *
 * There are three kinds of surface here, all built the same way: a
 * cairo image blitted into a #wlr_scene_buffer.  The bar sits on the
 * TOP scene layer, a panel and the toast stack sit on OVERLAY so they
 * float above fullscreen windows --- a notification you cannot see is
 * not a notification.
 */

/* ----------------------------------------------------------------
 * wlr_buffer backed by a cairo image surface
 * ---------------------------------------------------------------- */

typedef struct {
	struct wlr_buffer base;
	guchar *pixels;
	gsize   size;
	gint    stride;
} BarBuffer;

static void
bar_buffer_destroy(struct wlr_buffer *wlr_buf)
{
	BarBuffer *buf = wl_container_of(wlr_buf, buf, base);

	g_free(buf->pixels);
	g_free(buf);
}

static bool
bar_buffer_begin_data_ptr_access(struct wlr_buffer *wlr_buf, uint32_t flags,
                                 void **data, uint32_t *format,
                                 size_t *stride)
{
	BarBuffer *buf = wl_container_of(wlr_buf, buf, base);

	*data   = buf->pixels;
	*format = DRM_FORMAT_ARGB8888;
	*stride = (size_t)buf->stride;
	return true;
}


static void
bar_buffer_end_data_ptr_access(struct wlr_buffer *wlr_buf)
{
	(void)wlr_buf;
}

static const struct wlr_buffer_impl bar_buffer_impl = {
	.destroy = bar_buffer_destroy,
	.begin_data_ptr_access = bar_buffer_begin_data_ptr_access,
	.end_data_ptr_access = bar_buffer_end_data_ptr_access,
};

/* Wrap a finished cairo surface in a wlr_buffer.  Takes a copy: the
   scene graph holds the buffer past the point where the cairo surface
   is destroyed. */
static BarBuffer *
bar_buffer_from_cairo(cairo_surface_t *cs, gint width, gint height)
{
	BarBuffer *buf;
	gint stride;

	cairo_surface_flush(cs);
	stride = cairo_image_surface_get_stride(cs);

	buf = g_new0(BarBuffer, 1);
	buf->stride = stride;
	buf->size   = (gsize)stride * (gsize)height;
	buf->pixels = g_malloc(buf->size);
	memcpy(buf->pixels, cairo_image_surface_get_data(cs), buf->size);
	wlr_buffer_init(&buf->base, &bar_buffer_impl, width, height);
	return buf;
}

/* ----------------------------------------------------------------
 * Module state
 * ---------------------------------------------------------------- */

#define GOWL_TYPE_MODULE_BAR (gowl_module_bar_get_type())
G_DECLARE_FINAL_TYPE(GowlModuleBar, gowl_module_bar,
                     GOWL, MODULE_BAR, GowlModule)

/**
 * GowlBarPosition:
 * @GOWL_BAR_POSITION_TOP: flush with the monitor's top edge.
 * @GOWL_BAR_POSITION_BOTTOM: flush with the bottom edge.
 * @GOWL_BAR_POSITION_COUNT: sentinel.
 *
 * Two slots is the deliberate limit: stacking more bars on one edge
 * does not fit the screen budget of a tiling session.
 */
typedef enum {
	GOWL_BAR_POSITION_TOP = 0,
	GOWL_BAR_POSITION_BOTTOM = 1,
	GOWL_BAR_POSITION_COUNT
} GowlBarPosition;

/* One plugin instance placed in a bar slot. */
typedef struct {
	GowlBarPlugin *plugin;
	gchar         *spec;
	GowlBarRegion  region;
	guint64        seq;            /* the order it was asked for in */
	GowlBarSlot    slot;          /* filled by the last layout pass */
	time_t         last_poll;
	/* The module, for bar_item_free(): a GDestroyNotify gets nothing
	   else, and the plugin's deactivate runs under the guard. */
	GowlModuleBar *module;
	gulong         changed_id;
	gulong         panel_changed_id;

	/*
	 * The pushed slot this item shows, or NULL for an ordinary widget.
	 * The slot points back (BarSlot.item), and bar_item_free() is the
	 * one place that link is cut, so a slot can never be left holding
	 * an item that has gone -- whichever of a dozen paths freed it.
	 */
	BarSlot       *pushed;
	/* TRUE when the slot machinery made this item, and so places it
	   and removes it.  FALSE for a `slot:ID' the user wrote into a
	   widget list: the list decides where that one sits. */
	gboolean       pushed_owned;
} BarItem;

/* Per-monitor scene surface for one bar slot. */
typedef struct {
	struct wlr_scene_buffer *scene_buf;
	gint   width;
	gint   height;
	gint   mon_x;
	gint   mon_y;
	gchar *last_signature;
} BarSurface;

/* One bar slot: top or bottom. */
typedef struct {
	GowlBarPosition position;
	gboolean        enabled;
	gboolean        visible;
	gint            bar_height;

	/* TRUE while the slot still carries the layout the module ships
	   rather than one the user asked for.  The first configuration
	   that names any widget list clears it --- see
	   bar_configure_slot(). */
	gboolean        defaults_pending;

	GowlBarTheme   *theme;

	GPtrArray      *items;      /* BarItem*, owned */
	gint            anchor;     /* index of the centre anchor, or -1 */
	gchar          *anchor_id;  /* what the config asked for */

	GHashTable     *surfaces;   /* monitor name -> BarSurface* */

	/*
	 * Which output the items' `slot' rectangles were last laid out
	 * for; identity only, never dereferenced.  The bar is laid out per
	 * output and the result lives in the items, so a hit test has to
	 * know whose layout it is reading -- see bar_ensure_layout().
	 */
	gpointer        laid_out_for;

	/*
	 * Every `<widget>.<key>' setting this bar has been given, by
	 * widget, so a widget added LATER still gets it.  Without this a
	 * setting sent before its widget was on the bar reached nothing
	 * and was lost: cmacs pointing every AI widget at cmacs-ai worked
	 * only for the ones already placed.
	 * target -> (key -> value), all owned.
	 */
	GHashTable     *widget_settings;
} GowlBarInstance;

/*
 * One panel text field's live state.  The host owns an entry's text for
 * as long as the panel is open (see GOWL_BAR_ENTRY_PROP_REVISION), so
 * it lives here, keyed by the entry's id, and survives every rebuild.
 */
typedef struct {
	GowlBarEntry *entry;
	gchar        *revision;   /* the plugin's last revision prop */
} BarEntrySlot;

static void
bar_entry_slot_free(gpointer data)
{
	BarEntrySlot *slot = data;

	if (slot == NULL)
		return;
	gowl_bar_entry_free(slot->entry);
	g_free(slot->revision);
	g_free(slot);
}

/*
 * A paste in flight.  The clipboard's owner writes into a pipe, and it
 * can only do that while the compositor thread is free -- so the read
 * is an fd source on the compositor's own wl_event_loop, never a
 * blocking read and never a GLib watch (which, under cmacs, would fire
 * on Emacs's thread).
 */
typedef struct {
	struct wl_event_source *source;
	gint                    fd;
	GString                *data;
	gchar                  *entry_id;
	gpointer                panel_item;  /* BarItem*, identity only */
} BarPaste;

/* The one open dropdown. */
typedef struct {
	GowlBarInstance *bar;
	BarItem         *item;         /* borrowed */
	GowlBarPanel    *panel;        /* owned */
	gpointer         monitor;      /* GowlMonitor*, borrowed */

	struct wlr_scene_buffer *scene_buf;
	gint    surf_x, surf_y;        /* monitor-local surface origin */
	gint    surf_w, surf_h;
	gint    frame_x, frame_y;      /* frame origin within the surface */
	gint    frame_w, frame_h;
	gint    content_h;
	gint    scroll;

	gint    hover_item, hover_child;
	gint    focus_item, focus_child;
	GArray *hits;                  /* GowlBarHitRect */

	gboolean drag_active;
	gchar   *drag_id;
	gint     drag_x, drag_w;
	gchar   *dirty_signature;

	GHashTable *entries;           /* entry id -> BarEntrySlot*, owned */
	BarPaste   *paste;             /* in flight, or NULL */
	gchar      *canvas_fault;      /* plugin name that faulted painting
	                                  a canvas, handled after the render */
	gchar      *focus_token;       /* last GOWL_BAR_PANEL_PROP_FOCUS
	                                  obeyed, see bar_panel_apply_focus */
} BarPanelState;

/*
 * The hover tooltip.
 *
 * Every plugin has always set one through gowl_bar_plugin_set_tooltip()
 * and nothing ever drew it -- dup_tooltip() had no callers at all.  A
 * bar of glyphs with no hover text is a row of small mysteries, and the
 * caffeine toggle was the one nobody could name.
 */
typedef struct {
	struct wlr_scene_buffer *scene_buf;
	gpointer                 monitor;
	struct wl_event_source  *timer;
	gint                     bar_index;    /* which bar, -1 for none */
	gint                     item_index;   /* item under the pointer */
	gint                     anchor_x;     /* centre of that item */
	gint                     anchor_y;     /* the bar edge to sit against */
	gboolean                 below;        /* hangs down from the bar */
	gchar                   *text;
} BarTipLayer;

/* The toast overlay, drawn on one monitor at a time. */
typedef struct {
	struct wlr_scene_buffer *scene_buf;
	gpointer monitor;
	gint     surf_x, surf_y, surf_w, surf_h;
	GArray  *hits;                 /* GowlBarHitRect, id = toast id */
	gchar   *last_signature;
} BarToastLayer;

struct _GowlModuleBar {
	GowlModule parent_instance;

	GowlBarInstance   bars[GOWL_BAR_POSITION_COUNT];
	GowlBarRegistry  *registry;
	GowlBarToastStack *toasts;
	BarSysinfo       *sysinfo;
	BarEnv            env;

	gpointer          compositor;
	gulong            focus_handler_id;
	gulong            client_added_id;
	gulong            client_removed_id;
	gulong            renderer_replaced_id;
	struct wl_event_source *tick_timer;

	BarPanelState     panel;
	BarToastLayer     toast_layer;
	BarTipLayer       tip;
	/*
	 * Notification filtering.  Module-level rather than per-bar: a
	 * notification is suppressed for the session, not for one edge of
	 * one screen.
	 */
	gchar            *notify_discard;
	gchar            *notify_dnd_allow;
	gboolean          notify_dnd;

	/* A scratch cairo context kept alive purely so plugins can be
	   measured without a real surface; recreated only if it is lost. */
	cairo_surface_t  *measure_surface;
	cairo_t          *measure_cr;
	PangoLayout      *measure_layout;

	GThreadPool      *worker_pool;

	/*
	 * What a worker thread asks of the host, handed to the compositor
	 * thread.  A plugin's poll_async and its queued work run on the
	 * pool, and the toast stack and the open panel's state belong to
	 * the compositor thread: a toast pushed from a worker raced the
	 * render and expiry walking the same array, and a panel refresh
	 * from a worker freed `dirty_signature' while the tick was
	 * freeing it too.  Both now land here and bar_drain_inbox() takes
	 * them on the compositor thread.
	 */
	GMutex            inbox_lock;
	GPtrArray        *inbox_toasts;     /* GowlBarToast*, owned */
	GPtrArray        *inbox_refresh;    /* GowlBarPlugin*, identity only */

	/*
	 * Plugins being compiled.  A `.c' plugin is pkg-config and gcc, and
	 * waiting for those is seconds with the desktop frozen, so they run
	 * on a thread of their own -- one, which keeps the plugins in the
	 * order they were named -- and bar_build_poll() loads the result.
	 * builds_pending and missing are the compositor thread's.
	 */
	GThreadPool      *build_pool;
	GPtrArray        *inbox_builds;     /* BarBuild*, owned, inbox_lock */
	guint             builds_pending;
	struct wl_event_source *build_timer;
	GPtrArray        *missing;          /* BarMissing*, owned */
	gboolean          replacing;        /* a plugin is being swapped */
	guint64           next_seq;

	/* Toast ids by caller key (`bar-toast'), so a notification can be
	   replaced or closed by the id its sender knows it by.  key ->
	   GUINT_TO_POINTER(toast id). */
	GHashTable       *toast_keys;

	/* `private:<random>:' -- the one prefix under which a key in the
	   reserved `private:' namespace is accepted.  Made fresh per
	   instance and handed to other modules as object data
	   (BAR_PRIVATE_KEY_DATA), never put on the socket, so a toast
	   keyed with it (notifyd's) cannot be replaced or closed by an IPC
	   client guessing its key.  Owned by the object data. */
	const gchar      *private_key_prefix;

	/* A faulted plugin is waiting to be taken off the bar.  Set where
	   the fault is caught; the removal itself waits for the tick, the
	   one place no caller is holding an item. */
	gboolean          drop_pending;
	/* A fault in one plugin unwound through host code running inside
	   ANOTHER plugin's guarded call (bar_guarded()): whatever the host
	   was doing there -- opening or closing a panel -- was cut short,
	   and the tick puts the panel back in a known state. */
	gboolean          unwound_host;

	gulong            monitor_removed_id;

	gchar            *state_dir;
	gchar            *plugin_dir;
	GStrv             plugin_dirs;
	GHashTable       *scanned_dirs;

	/* Coalescing: a plugin may ask for a redraw from anywhere, and
	   several will in one tick.  The flag is checked once per tick
	   rather than repainting per request. */
	volatile gint     redraw_pending;
	gboolean          in_render;

	/* Elisp-driven values, addressed by name.  Kept for the widget
	   data channel the editor already uses. */
	GHashTable       *widget_data;

	/*
	 * Pushed bar items (bar-slots.h).  The table outlives the items:
	 * a slot whose item was dropped -- its plugin held back, its bar
	 * rebuilt -- is put back by bar_slots_sync().
	 */
	BarSlotStore     *slots;
	gboolean          slot_plugin_warned;

	/* The IPC server the slot methods are registered on, held weakly;
	   NULL when they are not registered anywhere. */
	GowlIpc          *ipc;
	gulong            ipc_changed_id;
};

static void bar_provider_iface_init(GowlBarProviderInterface *iface);
static void bar_startup_iface_init(GowlStartupHandlerInterface *iface);
static void bar_shutdown_iface_init(GowlShutdownHandlerInterface *iface);
static void bar_host_iface_init(GowlBarHostInterface *iface);
static void bar_rebuild_plugin_search_path(GowlModuleBar *self,
                                           const gchar   *configured);
static void bar_scan_plugin_dirs(GowlModuleBar *self);
static void bar_ipc_iface_init(GowlIpcHandlerInterface *iface);
static void bar_keybind_iface_init(GowlKeybindHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleBar, gowl_module_bar, GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_BAR_PROVIDER, bar_provider_iface_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER, bar_startup_iface_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_SHUTDOWN_HANDLER, bar_shutdown_iface_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_BAR_HOST, bar_host_iface_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_IPC_HANDLER, bar_ipc_iface_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_KEYBIND_HANDLER, bar_keybind_iface_init))

/* Forward declarations for the mutual recursion between rendering,
   panel management and input. */
static void bar_redraw_all(GowlModuleBar *self);
static void bar_panel_close(GowlModuleBar *self);
static void bar_panel_open(GowlModuleBar *self, GowlBarInstance *bar,
                           BarItem *item, gpointer monitor);
static void bar_panel_rebuild(GowlModuleBar *self);
static void bar_panel_render(GowlModuleBar *self);
static void bar_toast_render(GowlModuleBar *self);
static gint bar_tick_ms(GowlModuleBar *self);

/* ----------------------------------------------------------------
 * Shared environment for the shipped plugins
 * ---------------------------------------------------------------- */

static const BarEnv *bar_shared_env;

/**
 * bar_env:
 *
 * Returns: (transfer none) (nullable): the shared environment
 */
const BarEnv *
bar_env(void)
{
	return bar_shared_env;
}

/**
 * bar_env_set:
 * @env: (nullable): the environment
 */
void
bar_env_set(const BarEnv *env)
{
	bar_shared_env = env;
}

/* ----------------------------------------------------------------
 * Subprocess helpers
 * ---------------------------------------------------------------- */

/**
 * bar_run_argv:
 * @argv: (array zero-terminated=1): the command and its arguments
 *
 * Returns: (transfer full) (nullable): the command's standard output
 */
gchar *
bar_run_argv(const gchar * const *argv)
{
	gchar *out = NULL;
	gint status = 0;

	if (argv == NULL || argv[0] == NULL)
		return NULL;

	if (!g_spawn_sync(NULL, (gchar **)argv, NULL,
	                  G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
	                  NULL, NULL, &out, NULL, &status, NULL)) {
		g_free(out);
		return NULL;
	}
	if (!g_spawn_check_wait_status(status, NULL)) {
		g_free(out);
		return NULL;
	}
	if (out != NULL && out[0] == '\0') {
		g_free(out);
		return NULL;
	}
	return out;
}

/**
 * bar_run_argv_line:
 * @argv: (array zero-terminated=1): the command and its arguments
 *
 * Returns: (transfer full) (nullable): the first line of output
 */
gchar *
bar_run_argv_line(const gchar * const *argv)
{
	gchar *out;
	gchar *nl;

	out = bar_run_argv(argv);
	if (out == NULL)
		return NULL;

	nl = strchr(out, '\n');
	if (nl != NULL)
		*nl = '\0';
	g_strchomp(out);
	if (out[0] == '\0') {
		g_free(out);
		return NULL;
	}
	return out;
}

/**
 * bar_expand_tilde:
 * @path: a path that may start with `~/'
 *
 * Returns: (transfer full): the expanded path
 */
gchar *
bar_expand_tilde(const gchar *path)
{
	if (path == NULL)
		return NULL;
	if (path[0] == '~' && path[1] == '/')
		return g_build_filename(g_get_home_dir(), path + 2, NULL);
	return g_strdup(path);
}

/**
 * bar_run_shell_line:
 * @cmdline: a command line
 *
 * Returns: (transfer full) (nullable): the first line of output
 */
/*
 * Turn a command line into an argv.
 *
 * g_shell_parse_argv() splits words and honours quotes and nothing
 * else: `$(slurp)' reaches the program as a literal argument, `&&'
 * as another, and a pipe as a third.  Every one of those was in a
 * shipped command -- the recorder's fallback was `mkdir -p ~/Videos
 * && wf-recorder -g "$(slurp)" ...', so mkdir was handed `&&' and
 * nothing recorded -- and the documented `button.command' example had
 * the same shape.  A line that needs a shell is given one; a line
 * that does not is run directly, which keeps the parse error for a
 * mistyped simple command and spares the common case a process.
 *
 * `~' is expanded here for the direct case and by sh in the other.
 */
static gchar **
bar_command_argv(const gchar *cmdline, GError **error)
{
	gchar **argv;
	gint argc = 0;
	gint i;

	if (bar_shell_needs_sh(cmdline)) {
		argv = g_new0(gchar *, 4);
		argv[0] = g_strdup("/bin/sh");
		argv[1] = g_strdup("-c");
		argv[2] = g_strdup(cmdline);
		return argv;
	}

	if (!g_shell_parse_argv(cmdline, &argc, &argv, error))
		return NULL;

	/* Shell parsing does not expand `~', and a bar command written by
	   hand almost always contains one. */
	for (i = 0; i < argc; i++) {
		gchar *expanded;

		expanded = bar_expand_tilde(argv[i]);
		g_free(argv[i]);
		argv[i] = expanded;
	}
	return argv;
}

gchar *
bar_run_shell_line(const gchar *cmdline)
{
	g_auto(GStrv) argv = NULL;

	if (cmdline == NULL || cmdline[0] == '\0')
		return NULL;
	argv = bar_command_argv(cmdline, NULL);
	if (argv == NULL)
		return NULL;

	return bar_run_argv_line((const gchar * const *)argv);
}

/**
 * bar_spawn_shell:
 * @cmdline: a command line
 */
void
bar_spawn_shell(const gchar *cmdline)
{
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) error = NULL;

	if (cmdline == NULL || cmdline[0] == '\0')
		return;
	argv = bar_command_argv(cmdline, &error);
	if (argv == NULL) {
		g_warning("gowl-bar: cannot parse command '%s': %s", cmdline,
		          error->message);
		return;
	}

	if (!g_spawn_async(NULL, argv, NULL,
	                   G_SPAWN_SEARCH_PATH |
	                   G_SPAWN_STDOUT_TO_DEV_NULL |
	                   G_SPAWN_STDERR_TO_DEV_NULL,
	                   NULL, NULL, NULL, &error)) {
		g_warning("gowl-bar: cannot launch '%s': %s", cmdline,
		          error->message);
	}
}

gchar *
bar_app_command(const gchar *binary, const gchar *flatpak_id,
                const gchar *args)
{
	const gchar *extra = (args != NULL) ? args : "";

	if (binary == NULL)
		return NULL;

	if (flatpak_id == NULL)
		return g_strdup_printf("%s %s", binary, extra);

	/*
	 * Native first, then the user flatpak, then the system one.
	 *
	 * The choice is made by the SHELL at launch rather than probed
	 * here, on purpose: a panel button runs on the compositor's
	 * dispatch thread while it holds cmacs_gowl_mutex, so asking
	 * `flatpak info' which form is installed would block the editor
	 * for the length of a subprocess -- the same mistake that stopped
	 * windows mapping.  The spawn is already detached, so the test
	 * costs nothing here and stays right if the user installs or
	 * removes either form later.
	 *
	 * `flatpak run' on an id that is not installed fails rather than
	 * hanging, so chaining with || needs no probe of its own.  The
	 * --user attempt comes first because that is how these desktop
	 * helpers are normally installed.
	 */
	return g_strdup_printf(
		"sh -c 'if command -v %s >/dev/null 2>&1; then exec %s %s; fi; "
		"flatpak run --user %s %s 2>/dev/null || "
		"exec flatpak run %s %s'",
		binary, binary, extra,
		flatpak_id, extra,
		flatpak_id, extra);
}

/**
 * bar_have_command:
 * @name: an executable name
 *
 * Returns: %TRUE when @name is on `PATH'
 */
gboolean
bar_have_command(const gchar *name)
{
	g_autofree gchar *found = NULL;

	if (name == NULL || name[0] == '\0')
		return FALSE;
	found = g_find_program_in_path(name);
	return (found != NULL);
}

/* ----------------------------------------------------------------
 * Worker pool
 * ---------------------------------------------------------------- */

/*
 * Per-plugin-instance host state, hung on the plugin as qdata.
 *
 * It lives on the PLUGIN, not on the BarItem, because a queued work
 * holds a reference to the plugin and nothing to the item: the item is
 * freed by every config pass that rebuilds a region, by a slot's TTL,
 * by an unload.  The in-flight flag used to be a field of the item, so
 * a slow poll_async (a subprocess, an HTTP request) still running when
 * the bar was reconfigured cleared four bytes of freed heap when it
 * finished -- the compositor's heap, which under cmacs is Emacs's.
 * The work's plugin reference keeps this alive until the worker is
 * done with it.
 */
typedef struct {
	volatile gint inflight;   /* a poll_async is queued or running */
	volatile gint faulted;    /* a call into it faulted; never again */
} BarPluginState;

static GQuark
bar_plugin_state_quark(void)
{
	static GQuark quark = 0;

	if (quark == 0)
		quark = g_quark_from_static_string("gowl-bar-plugin-state");
	return quark;
}

/* The plugin's host state, created on first use.  Created on the
   compositor thread (bar_item_new() asks first); a worker only ever
   reads one that already exists. */
static BarPluginState *
bar_plugin_state(GowlBarPlugin *plugin)
{
	BarPluginState *st;

	st = g_object_get_qdata(G_OBJECT(plugin), bar_plugin_state_quark());
	if (st == NULL) {
		st = g_new0(BarPluginState, 1);
		g_object_set_qdata_full(G_OBJECT(plugin),
		                        bar_plugin_state_quark(), st, g_free);
	}
	return st;
}

/* Has a call into @plugin faulted?  A faulted plugin is never called
   again -- not to poll, draw, measure, click, nor even to be told its
   panel closed or that it is being deactivated: the fault unwound out
   of the middle of it, and whatever it held (its own mutex, as the
   shipped plugins all take one) is held for good.  Calling in again is
   how a recovered fault became a frozen session. */
static gboolean
bar_plugin_faulted(GowlBarPlugin *plugin)
{
	BarPluginState *st;

	if (plugin == NULL)
		return TRUE;
	st = g_object_get_qdata(G_OBJECT(plugin), bar_plugin_state_quark());
	return st != NULL && g_atomic_int_get(&st->faulted) != 0;
}

/*
 * Mark @plugin faulted (any thread), and leak it on purpose.
 *
 * The first time a plugin is marked it gets one extra reference that is
 * never dropped, so its proxy is never finalized.  Finalizing calls the
 * plugin's vt->destroy, and the shipped destroy functions end in
 * g_mutex_clear() on the plugin's own lock -- which a fault that
 * unwound out of the middle of the plugin may have left held, and
 * GLib's g_mutex_clear() aborts the process on a held mutex.  Dropping
 * the faulted item at the next tick made that the normal path: a
 * plugin that faulted while holding its lock took the whole session
 * with it a few milliseconds later.  A faulted plugin is code that must
 * not run again, and destroy is code; what it owns is the price.
 *
 * Takes the state that already exists rather than creating it, because
 * a worker may get here: every plugin that reaches a worker or a
 * guarded call has had its state made on the compositor thread first
 * (bar_item_new()).
 */
static void
bar_plugin_mark_faulted(GowlBarPlugin *plugin)
{
	BarPluginState *st;

	if (plugin == NULL)
		return;
	st = g_object_get_qdata(G_OBJECT(plugin), bar_plugin_state_quark());
	if (st == NULL)
		return;
	if (g_atomic_int_compare_and_exchange(&st->faulted, 0, 1))
		(void)g_object_ref(plugin);	/* deliberate leak, see above */
}

/*
 * Which plugin's code is running, innermost last (per thread).
 *
 * The fault guard does not nest: a guarded call made inside another one
 * runs bare under the outer frame, so a fault anywhere inside unwinds
 * to the OUTERMOST guard.  A click on one plugin that opens a panel
 * runs the panel-closed notice of another, and every widget's measure
 * and draw, inside the clicked plugin's guard -- and a fault in any of
 * them used to mark, quarantine (for good) and drop the clicked plugin,
 * while the real offender stayed on the bar to fault again.
 *
 * So every guarded call pushes its plugin here and pops it when it
 * returns normally.  A fault longjmps past the inner pops, which leaves
 * the plugin whose code was running on top: that is the one the
 * outermost frame blames.  Each frame resets the depth to what it was
 * at its own start, so the stack is right again after an unwind.
 */
#define BAR_GUARD_STACK_MAX (32)

static __thread GowlBarPlugin *bar_guard_stack[BAR_GUARD_STACK_MAX];
static __thread guint          bar_guard_depth;

/* Run @body for @plugin under the guard, tracking the plugin on the
   stack above.  On a fault, *@culprit is the plugin whose code was
   innermost when it happened (never NULL: @plugin when nothing deeper
   was recorded).  Returns what gowl_bar_guard_call() returned. */
static gboolean
bar_guard_run(GowlBarPlugin *plugin, GowlBarGuardFunc body, gpointer ctx,
              const gchar *what, GowlBarPlugin **culprit)
{
	gint signo = 0;
	guint base;
	guint top;
	gboolean ok;

	base = bar_guard_depth;
	if (base < BAR_GUARD_STACK_MAX)
		bar_guard_stack[base] = plugin;
	bar_guard_depth = base + 1;

	ok = gowl_bar_guard_call(body, ctx, &signo, what);

	/* After a fault the inner frames never popped: the deepest entry
	   still recorded is the code that was running.  Past the fixed
	   size the deepest recorded one is the best answer there is. */
	top = bar_guard_depth;
	if (top > BAR_GUARD_STACK_MAX)
		top = BAR_GUARD_STACK_MAX;
	*culprit = (!ok && top > base && bar_guard_stack[top - 1] != NULL)
		? bar_guard_stack[top - 1] : plugin;
	bar_guard_depth = base;
	return ok;
}

/* TRUE on a worker-pool thread, for the length of one work.  The host
   entry points a plugin may reach from poll_async read it to decide
   between acting now and handing the request to the compositor thread
   (see GowlModuleBar.inbox_lock). */
static __thread gboolean bar_on_worker;

static void bar_note_panel_refresh(GowlModuleBar *self,
                                   GowlBarPlugin *plugin);

typedef struct {
	GowlModuleBar   *module;
	GowlBarPlugin   *plugin;      /* strong ref: the item may be
	                                 replaced while the work runs */
	GowlBarWorkFunc  func;
	gpointer         user_data;
	GDestroyNotify   destroy;
	volatile gint   *inflight;    /* in the plugin's BarPluginState,
	                                 cleared when done, may be NULL */
} BarWork;

/* The guard takes one opaque pointer, so a two-argument callback has
   to travel in a struct rather than through a function-pointer cast:
   calling through an incompatible type is undefined even when the
   arguments happen to line up. */
static void
bar_work_body(gpointer data)
{
	BarWork *work = data;

	work->func(work->plugin, work->user_data);
}

static void
bar_work_run(gpointer data, gpointer user_data)
{
	BarWork *work = data;
	gboolean faulted = FALSE;

	(void)user_data;

	if (work->func != NULL && work->plugin != NULL &&
	    !bar_plugin_faulted(work->plugin)) {
		/* Under the guard: a third-party plugin's async poll is
		   still the compositor's process, and a fault here would
		   end the session just as surely as one in a draw. */
		GowlBarPlugin *culprit = NULL;
		gboolean ok;

		bar_on_worker = TRUE;
		ok = bar_guard_run(work->plugin, bar_work_body, work,
		                   "a bar plugin's background poll", &culprit);
		bar_on_worker = FALSE;

		if (!ok) {
			g_warning("gowl-bar: plugin '%s' faulted while "
			          "polling in the background",
			          gowl_bar_plugin_get_id(culprit));
			/* Marked here, quarantined and dropped by the tick on
			   the compositor thread: the registry and the item
			   list are not this thread's to touch.  Until then
			   nothing calls into it, and it is not queued
			   again. */
			bar_plugin_mark_faulted(culprit);
			faulted = TRUE;
		}
	}

	if (work->inflight != NULL)
		g_atomic_int_set(work->inflight, 0);
	/* The work's destroy is the plugin's code too, and after a fault
	   it may be freeing what the unwound call was using, or taking
	   the lock that call still holds.  Leaked instead, like the
	   plugin itself (bar_plugin_mark_faulted()) -- also when the
	   plugin faulted elsewhere before this work got to run. */
	if (!faulted && work->plugin != NULL &&
	    bar_plugin_faulted(work->plugin))
		faulted = TRUE;
	if (!faulted && work->destroy != NULL && work->user_data != NULL)
		work->destroy(work->user_data);
	g_clear_object(&work->plugin);
	g_free(work);
}

/* The plugin's own poll_async, adapted to the generic work signature so
   both paths run through one queue. */
static void
bar_poll_async_trampoline(GowlBarPlugin *plugin, gpointer user_data)
{
	(void)user_data;
	gowl_bar_plugin_poll_async(plugin);
}

static void
bar_queue_work(GowlModuleBar *self, GowlBarPlugin *plugin,
               GowlBarWorkFunc func, gpointer user_data,
               GDestroyNotify destroy, volatile gint *inflight)
{
	BarWork *work;

	if (self->worker_pool == NULL || plugin == NULL) {
		if (destroy != NULL && user_data != NULL)
			destroy(user_data);
		if (inflight != NULL)
			g_atomic_int_set(inflight, 0);
		return;
	}

	work = g_new0(BarWork, 1);
	work->module    = self;
	work->plugin    = g_object_ref(plugin);
	work->func      = func;
	work->user_data = user_data;
	work->destroy   = destroy;
	work->inflight  = inflight;

	if (!g_thread_pool_push(self->worker_pool, work, NULL)) {
		g_clear_object(&work->plugin);
		if (destroy != NULL && user_data != NULL)
			destroy(user_data);
		if (inflight != NULL)
			g_atomic_int_set(inflight, 0);
		g_free(work);
	}
}

/* ----------------------------------------------------------------
 * Measurement context
 * ---------------------------------------------------------------- */

/* A 1x1 image surface is enough to own a PangoLayout: measurement
   never touches the target, and creating one per render would allocate
   a font map on every tick. */
static PangoLayout *
bar_measure_layout(GowlModuleBar *self)
{
	if (self->measure_layout != NULL)
		return self->measure_layout;

	self->measure_surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
	                                                   1, 1);
	self->measure_cr      = cairo_create(self->measure_surface);
	self->measure_layout  = pango_cairo_create_layout(self->measure_cr);
	return self->measure_layout;
}

/* ----------------------------------------------------------------
 * Guarded plugin entry points
 * ---------------------------------------------------------------- */

/*
 * Every call the bar makes into plugin code goes through one of these.
 *
 * docs/bar.org promised that every call into a plugin runs under the
 * signal guard, and only poll, work, click and the panel calls did.
 * Measure and draw -- run once per output per repaint, the MOST
 * frequently executed plugin code there is -- and signature, configure,
 * activate, deactivate, interval, scroll and the panel open/close
 * notices ran bare, so a NULL label in somebody's draw ended the
 * session.  tests/test-bar-guard.sh now refuses a call into a plugin
 * from anywhere but a bar_*_body function.
 */

static void bar_plugin_fault(GowlModuleBar *self, GowlBarPlugin *plugin,
                             const gchar *reason);

/* Run @body for @plugin under the guard.  A plugin that has already
   faulted is not run at all.  Returns FALSE when it was not run or it
   faulted (and then it has been marked, quarantined and scheduled to
   be dropped). */
static gboolean
bar_guarded(GowlModuleBar *self, GowlBarPlugin *plugin,
            GowlBarGuardFunc body, gpointer ctx, const gchar *reason)
{
	GowlBarPlugin *culprit = NULL;

	if (bar_plugin_faulted(plugin))
		return FALSE;
	if (bar_guard_run(plugin, body, ctx, gowl_bar_plugin_get_id(plugin),
	                  &culprit))
		return TRUE;

	if (culprit == plugin) {
		bar_plugin_fault(self, plugin, reason);
		return FALSE;
	}

	/* The fault was in another plugin's code, called by the host from
	   inside this one's call (a panel opened from a click redraws
	   every widget).  That plugin is the one to blame.  This one's
	   call did not finish, but it was in host code, not its own, when
	   the unwind went past: a plugin holds no lock of its own across a
	   host call (the host may call straight back into it), so it is
	   left alone.  The host state the unwind cut short -- a panel half
	   opened or half closed -- is reset at the next tick. */
	g_warning("gowl-bar: plugin '%s' faulted inside a call to '%s'; "
	          "'%s' is not blamed",
	          gowl_bar_plugin_get_id(culprit),
	          gowl_bar_plugin_get_id(plugin),
	          gowl_bar_plugin_get_id(plugin));
	bar_plugin_fault(self, culprit,
	                 "it faulted inside another plugin's call");
	if (self != NULL)
		self->unwound_host = TRUE;
	return FALSE;
}

typedef struct {
	GowlBarPlugin      *plugin;
	PangoLayout        *layout;
	const GowlBarTheme *theme;
	gint                height;
	gint                result;
} MeasureCtx;

static void
bar_measure_body(gpointer data)
{
	MeasureCtx *ctx = data;

	ctx->result = gowl_bar_plugin_measure(ctx->plugin, ctx->layout,
	                                      ctx->theme, ctx->height);
}

static gint
bar_plugin_measure_guarded(GowlModuleBar *self, GowlBarPlugin *plugin,
                           PangoLayout *layout, const GowlBarTheme *theme,
                           gint height)
{
	MeasureCtx ctx;

	ctx.plugin = plugin;
	ctx.layout = layout;
	ctx.theme  = theme;
	ctx.height = height;
	ctx.result = 0;
	if (!bar_guarded(self, plugin, bar_measure_body, &ctx,
	                 "it faulted while measuring itself"))
		return 0;
	return ctx.result;
}

typedef struct {
	GowlBarPlugin      *plugin;
	cairo_t            *cr;
	PangoLayout        *layout;
	const GowlBarTheme *theme;
	gint                x, y, width, height;
	gboolean            hovered, panel_open;
} DrawCtx;

static void
bar_draw_body(gpointer data)
{
	DrawCtx *ctx = data;

	gowl_bar_plugin_draw(ctx->plugin, ctx->cr, ctx->layout, ctx->theme,
	                     ctx->x, ctx->y, ctx->width, ctx->height,
	                     ctx->hovered, ctx->panel_open);
}

/* The cairo state is saved around the draw, so a fault that unwinds out
   of the middle of it leaves the next widget a sane context (one save
   level the plugin pushed and never popped is the worst left over, and
   the context dies with this render). */
static void
bar_plugin_draw_guarded(GowlModuleBar *self, GowlBarPlugin *plugin,
                        cairo_t *cr, PangoLayout *layout,
                        const GowlBarTheme *theme, gint x, gint y,
                        gint width, gint height, gboolean hovered,
                        gboolean panel_open)
{
	DrawCtx ctx;

	ctx.plugin     = plugin;
	ctx.cr         = cr;
	ctx.layout     = layout;
	ctx.theme      = theme;
	ctx.x          = x;
	ctx.y          = y;
	ctx.width      = width;
	ctx.height     = height;
	ctx.hovered    = hovered;
	ctx.panel_open = panel_open;

	cairo_save(cr);
	bar_guarded(self, plugin, bar_draw_body, &ctx,
	            "it faulted while drawing");
	cairo_restore(cr);
}

typedef struct {
	GowlBarPlugin *plugin;
	GString       *out;
} SignatureCtx;

static void
bar_signature_body(gpointer data)
{
	SignatureCtx *ctx = data;

	gowl_bar_plugin_signature(ctx->plugin, ctx->out);
}

static void
bar_plugin_signature_guarded(GowlModuleBar *self, GowlBarPlugin *plugin,
                             GString *out)
{
	SignatureCtx ctx;

	ctx.plugin = plugin;
	ctx.out    = out;
	if (!bar_guarded(self, plugin, bar_signature_body, &ctx,
	                 "it faulted while describing itself"))
		g_string_append(out, "faulted;");
}

typedef struct {
	GowlBarPlugin *plugin;
	GHashTable    *settings;
} ConfigureCtx;

static void
bar_configure_body(gpointer data)
{
	ConfigureCtx *ctx = data;

	gowl_bar_plugin_configure(ctx->plugin, ctx->settings);
}

static void
bar_plugin_configure_guarded(GowlModuleBar *self, GowlBarPlugin *plugin,
                             GHashTable *settings)
{
	ConfigureCtx ctx;

	ctx.plugin   = plugin;
	ctx.settings = settings;
	bar_guarded(self, plugin, bar_configure_body, &ctx,
	            "it faulted while being configured");
}

typedef struct {
	GowlBarPlugin *plugin;
	GError       **error;
	gboolean       result;
} ActivateCtx;

static void
bar_activate_body(gpointer data)
{
	ActivateCtx *ctx = data;

	ctx->result = gowl_bar_plugin_activate(ctx->plugin, ctx->error);
}

static gboolean
bar_plugin_activate_guarded(GowlModuleBar *self, GowlBarPlugin *plugin,
                            GError **error)
{
	ActivateCtx ctx;

	ctx.plugin = plugin;
	ctx.error  = error;
	ctx.result = FALSE;
	if (!bar_guarded(self, plugin, bar_activate_body, &ctx,
	                 "it faulted while starting")) {
		if (error != NULL && *error == NULL)
			g_set_error_literal(error, G_IO_ERROR,
			                    G_IO_ERROR_FAILED,
			                    "it faulted while starting");
		return FALSE;
	}
	return ctx.result;
}

static void
bar_deactivate_body(gpointer data)
{
	gowl_bar_plugin_deactivate(GOWL_BAR_PLUGIN(data));
}

static void
bar_plugin_deactivate_guarded(GowlModuleBar *self, GowlBarPlugin *plugin)
{
	bar_guarded(self, plugin, bar_deactivate_body, plugin,
	            "it faulted while stopping");
}

typedef struct {
	GowlBarPlugin *plugin;
	gint           result;
} IntervalCtx;

static void
bar_interval_body(gpointer data)
{
	IntervalCtx *ctx = data;

	ctx->result = gowl_bar_plugin_get_interval(ctx->plugin);
}

/* A faulted plugin answers 0, which is "no preference": it is about to
   be dropped and must not drag the tick down to its interval. */
static gint
bar_plugin_interval_guarded(GowlModuleBar *self, GowlBarPlugin *plugin)
{
	IntervalCtx ctx;

	ctx.plugin = plugin;
	ctx.result = 0;
	if (!bar_guarded(self, plugin, bar_interval_body, &ctx,
	                 "it faulted reporting its interval"))
		return 0;
	return ctx.result;
}

typedef struct {
	GowlBarPlugin *plugin;
	gdouble        delta;
	gint           discrete;
	guint          modifiers;
	gboolean       consumed;
} ScrollCtx;

static void
bar_scroll_body(gpointer data)
{
	ScrollCtx *ctx = data;

	ctx->consumed = gowl_bar_plugin_on_scroll(ctx->plugin, ctx->delta,
	                                          ctx->discrete,
	                                          ctx->modifiers);
}

static gboolean
bar_plugin_scroll_guarded(GowlModuleBar *self, GowlBarPlugin *plugin,
                          gdouble delta, gint discrete, guint modifiers)
{
	ScrollCtx ctx;

	ctx.plugin    = plugin;
	ctx.delta     = delta;
	ctx.discrete  = discrete;
	ctx.modifiers = modifiers;
	ctx.consumed  = FALSE;
	if (!bar_guarded(self, plugin, bar_scroll_body, &ctx,
	                 "it faulted handling a scroll"))
		return TRUE;   /* eaten: it must not reach the window behind */
	return ctx.consumed;
}

static void
bar_panel_opened_body(gpointer data)
{
	gowl_bar_plugin_panel_opened(GOWL_BAR_PLUGIN(data));
}

static void
bar_panel_closed_body(gpointer data)
{
	gowl_bar_plugin_panel_closed(GOWL_BAR_PLUGIN(data));
}

/* ----------------------------------------------------------------
 * Items
 * ---------------------------------------------------------------- */

static void bar_on_plugin_changed(GowlBarPlugin *plugin, gpointer user_data);
static void bar_on_plugin_panel_changed(GowlBarPlugin *plugin,
                                        gpointer user_data);

static BarItem *
bar_item_new(GowlModuleBar *self, GowlBarPlugin *plugin, const gchar *spec,
             GowlBarRegion region)
{
	BarItem *item;

	item = g_new0(BarItem, 1);
	item->plugin = plugin;
	item->spec   = g_strdup(spec);
	item->region = region;
	item->module = self;
	item->seq    = self->next_seq++;

	/* Made here, on the compositor thread, before any work for this
	   plugin can be queued: a worker only ever reads it. */
	(void)bar_plugin_state(plugin);

	item->changed_id = g_signal_connect(plugin, "changed",
		G_CALLBACK(bar_on_plugin_changed), self);
	item->panel_changed_id = g_signal_connect(plugin, "panel-changed",
		G_CALLBACK(bar_on_plugin_panel_changed), self);

	return item;
}

static void
bar_item_free(gpointer data)
{
	BarItem *item = data;

	if (item == NULL)
		return;

	/* Cut the slot's link here and nowhere else: this is the only way
	   an item dies. */
	if (item->pushed != NULL) {
		item->pushed->item = NULL;
		item->pushed = NULL;
	}

	if (item->plugin != NULL) {
		if (item->changed_id != 0)
			g_signal_handler_disconnect(item->plugin,
			                            item->changed_id);
		if (item->panel_changed_id != 0)
			g_signal_handler_disconnect(item->plugin,
			                            item->panel_changed_id);
		/* Guarded, and skipped for a plugin that faulted: stopping
		   it would mean calling into code that may be holding its
		   own lock from the call that faulted. */
		bar_plugin_deactivate_guarded(item->module, item->plugin);
		gowl_bar_plugin_set_host(item->plugin, NULL);
		g_object_unref(item->plugin);
	}
	g_free(item->spec);
	g_free(item);
}

/* ----------------------------------------------------------------
 * Bar rendering
 * ---------------------------------------------------------------- */

/* Lay a slot out for a given width.  Fills every item's `slot' and
   returns the anchor index actually used. */
static void
bar_layout_slot(GowlModuleBar *self, GowlBarInstance *bar, gint width)
{
	g_autofree gint *widths = NULL;
	g_autofree GowlBarRegion *regions = NULL;
	g_autofree GowlBarSlot *slots = NULL;
	PangoLayout *layout;
	guint n, i;
	gint pad, gap;

	n = bar->items->len;
	if (n == 0)
		return;

	layout  = bar_measure_layout(self);
	widths  = g_new0(gint, n);
	regions = g_new0(GowlBarRegion, n);
	slots   = g_new0(GowlBarSlot, n);

	pad = gowl_bar_theme_metric(bar->theme, GOWL_BAR_METRIC_ITEM_GAP);
	gap = gowl_bar_theme_metric(bar->theme, GOWL_BAR_METRIC_ITEM_GAP);

	for (i = 0; i < n; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);

		widths[i]  = bar_plugin_measure_guarded(self, item->plugin,
		                                        layout, bar->theme,
		                                        bar->bar_height);
		if (widths[i] < 0)
			widths[i] = 0;
		regions[i] = item->region;
	}

	gowl_bar_layout_run(width, pad, gap, widths, regions, (gint)n,
	                    bar->anchor, slots);

	for (i = 0; i < n; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);

		item->slot = slots[i];
	}
}

static BarBuffer *
bar_render_slot(GowlModuleBar *self, GowlBarInstance *bar, gint width,
                gint height)
{
	cairo_surface_t *cs;
	cairo_t *cr;
	PangoLayout *layout;
	BarBuffer *buf;
	guint i;

	cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
	cr = cairo_create(cs);

	gowl_bar_theme_cairo_set(bar->theme, cr, GOWL_BAR_COLOR_BASE);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	layout = pango_cairo_create_layout(cr);

	bar_layout_slot(self, bar, width);

	for (i = 0; i < bar->items->len; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);
		gboolean hovered;
		gboolean panel_open;

		if (!item->slot.visible || item->slot.width <= 0)
			continue;

		hovered    = FALSE;
		panel_open = (self->panel.item == item);

		bar_plugin_draw_guarded(self, item->plugin, cr, layout,
		                        bar->theme, item->slot.x, 0,
		                        item->slot.width, height, hovered,
		                        panel_open);
	}

	g_object_unref(layout);
	buf = bar_buffer_from_cairo(cs, width, height);
	cairo_destroy(cr);
	cairo_surface_destroy(cs);
	return buf;
}

/* Everything that changes the bar's pixels, as one string.  A tick
   whose signature matches the last one skips the cairo pass and the
   scene-buffer swap, which is what keeps an idle bar from forcing a
   compositor repaint every few seconds. */
static gchar *
bar_slot_signature(GowlModuleBar *self, GowlBarInstance *bar, gint width,
                   gint height)
{
	GString *s;
	guint i;

	s = g_string_sized_new(256);
	g_string_append_printf(s, "g:%dx%d;a:%d;", width, height, bar->anchor);

	for (i = 0; i < bar->items->len; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);

		g_string_append_printf(s, "r%d:", (gint)item->region);
		bar_plugin_signature_guarded(self, item->plugin, s);
		if (self->panel.item == item)
			g_string_append(s, "*open*;");
	}
	return g_string_free(s, FALSE);
}

static gint
bar_surface_y(GowlBarInstance *bar, gint mon_y, gint mon_h)
{
	if (bar->position == GOWL_BAR_POSITION_BOTTOM)
		return mon_y + mon_h - bar->bar_height;
	return mon_y;
}

static void
bar_surface_free(gpointer data)
{
	BarSurface *surface = data;

	if (surface == NULL)
		return;
	if (surface->scene_buf != NULL)
		wlr_scene_node_destroy(&surface->scene_buf->node);
	g_free(surface->last_signature);
	g_free(surface);
}

/* ----------------------------------------------------------------
 * Which output a plugin is being run for
 * ---------------------------------------------------------------- */

/*
 * One set of plugin objects serves every screen.
 *
 * The bar is laid out, measured and drawn once per output from the
 * SAME plugins, and a click or a panel belongs to whichever output it
 * happened on.  A plugin with no way to ask therefore asked the
 * compositor for the selected monitor, which answers about the focused
 * screen -- so the display widget on the laptop panel chose between the
 * backlight and a software ramp from the OTHER screen's HDR state, and
 * the recorder's "whole screen" photographed the screen you were not
 * pointing at.
 *
 * So the host says, around every call that belongs to one output, and
 * puts back what was there before rather than clearing: these nest.  A
 * panel action draws the bar again before it returns, and the draw runs
 * once per monitor.
 */
static gpointer
bar_plugin_serve(GowlBarPlugin *plugin, gpointer monitor)
{
	gpointer previous;

	previous = gowl_bar_plugin_get_monitor(plugin);
	gowl_bar_plugin_set_monitor(plugin, monitor);
	return previous;
}

/* The same, for every widget in one bar: a draw pass serves them all
   for the same output. */
static void
bar_items_serve(GowlBarInstance *bar, gpointer monitor)
{
	guint i;

	for (i = 0; i < bar->items->len; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);

		gowl_bar_plugin_set_monitor(item->plugin, monitor);
	}
}

/* bar_items_serve() with the previous value handed back, for a render
   that may be nested inside another one's serve.  One item speaks for
   all of them: they are only ever set together. */
static gpointer
bar_plugin_serve_all(GowlBarInstance *bar, gpointer monitor)
{
	gpointer previous = NULL;

	if (bar->items->len > 0) {
		BarItem *first = g_ptr_array_index(bar->items, 0);

		previous = gowl_bar_plugin_get_monitor(first->plugin);
	}
	bar_items_serve(bar, monitor);
	return previous;
}

/**
 * bar_plugin_monitor:
 * @plugin: the plugin the current call is for
 *
 * What the shipped widgets ask.  The served output when there is one,
 * and otherwise the focused one --- which is a guess, but the only
 * answer available in a poll.
 *
 * Returns: (transfer none) (nullable): the output
 */
void
bar_plugin_apply_color(GowlBarPlugin *plugin, const gchar *spec,
                       GowlBarColor fallback)
{
	GowlBarColor role;
	gdouble rgba[4];

	if (spec == NULL || spec[0] == '\0') {
		gowl_bar_plugin_set_color(plugin, fallback);
		return;
	}
	if (gowl_bar_theme_color_from_name(spec, &role)) {
		gowl_bar_plugin_set_color(plugin, role);
		return;
	}
	if (gowl_bar_color_parse(spec, rgba)) {
		/* The role first, as the fallback the literal sits over;
		   set_color() clears any literal, so the order matters. */
		gowl_bar_plugin_set_color(plugin, fallback);
		gowl_bar_plugin_set_color_rgba(plugin, rgba);
		return;
	}

	/* Neither a role nor a colour.  Once, not every poll: the setting
	   does not change between polls and a warning a second is noise. */
	if (g_strcmp0(gowl_bar_plugin_get_setting(plugin, "color-warned"),
	              spec) != 0) {
		gowl_bar_plugin_set_setting(plugin, "color-warned", spec);
		g_warning("gowl-bar: %s: '%s' is neither a palette role nor "
		          "a #rrggbb colour", gowl_bar_plugin_get_id(plugin),
		          spec);
	}
	gowl_bar_plugin_set_color(plugin, fallback);
}

gpointer
bar_plugin_monitor(GowlBarPlugin *plugin)
{
	const BarEnv *env;
	gpointer      served;

	served = gowl_bar_plugin_get_monitor(plugin);
	if (served != NULL)
		return served;

	env = bar_env();
	if (env == NULL || env->compositor == NULL)
		return NULL;
	return gowl_compositor_get_selected_monitor(
		GOWL_COMPOSITOR(env->compositor));
}

static void
bar_create_surface(GowlModuleBar *self, GowlBarInstance *bar,
                   GowlMonitor *monitor)
{
	GowlCompositor *comp;
	struct wlr_scene_tree *top_layer;
	BarSurface *surface;
	BarBuffer *buf;
	const gchar *name;
	gint mon_x, mon_y, mon_w, mon_h, surf_y;

	if (!bar->enabled || !bar->visible || bar->bar_height <= 0)
		return;
	if (self->compositor == NULL)
		return;

	comp = GOWL_COMPOSITOR(self->compositor);
	name = gowl_monitor_get_name(monitor);
	gowl_monitor_get_geometry(monitor, &mon_x, &mon_y, &mon_w, &mon_h);
	if (mon_w <= 0 || mon_h <= 0)
		return;

	g_hash_table_remove(bar->surfaces, name);

	top_layer = gowl_compositor_get_scene_layer(comp,
	                                            GOWL_SCENE_LAYER_TOP);
	if (top_layer == NULL)
		return;

	/* Served here as well as in bar_redraw_all(): startup creates
	   every surface directly, and a per-output widget painted before
	   anything told it which output would show the focused screen's
	   state until the first tick corrected it. */
	{
		gpointer previous = bar_plugin_serve_all(bar, monitor);

		buf = bar_render_slot(self, bar, mon_w, bar->bar_height);
		bar->laid_out_for = monitor;
		bar_items_serve(bar, previous);
	}
	surf_y = bar_surface_y(bar, mon_y, mon_h);

	surface = g_new0(BarSurface, 1);
	surface->scene_buf = wlr_scene_buffer_create(top_layer, &buf->base);
	surface->width  = mon_w;
	surface->height = bar->bar_height;
	surface->mon_x  = mon_x;
	surface->mon_y  = surf_y;

	wlr_scene_node_set_position(&surface->scene_buf->node, mon_x, surf_y);
	/* wlroots' damage tracking otherwise leaves a second surface in
	   the same layer added-but-unrendered until something else forces
	   a traversal; raising it forces that traversal now. */
	wlr_scene_node_raise_to_top(&surface->scene_buf->node);
	wlr_buffer_drop(&buf->base);

	g_hash_table_insert(bar->surfaces, g_strdup(name), surface);
}

static void
bar_instance_destroy_surfaces(GowlBarInstance *bar)
{
	if (bar->surfaces != NULL)
		g_hash_table_remove_all(bar->surfaces);
	/* Whatever output the items were laid out for, its surface has
	   gone; the next hit test lays out again. */
	bar->laid_out_for = NULL;
}

static void
bar_destroy_all_surfaces(GowlModuleBar *self)
{
	gint i;

	for (i = 0; i < GOWL_BAR_POSITION_COUNT; i++)
		bar_instance_destroy_surfaces(&self->bars[i]);
}

/* ----------------------------------------------------------------
 * Polling
 * ---------------------------------------------------------------- */

/* gowl_bar_plugin_poll takes a GowlBarPlugin*, the guard takes a
   gpointer; one thin wrapper rather than a cast between function
   types. */
static void
bar_poll_body(gpointer data)
{
	gowl_bar_plugin_poll(GOWL_BAR_PLUGIN(data));
}

static void
bar_poll_items(GowlModuleBar *self)
{
	time_t now;
	gint bi;
	guint i;

	now = time(NULL);
	bar_sysinfo_tick(self->sysinfo);

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];

		if (!bar->enabled)
			continue;

		for (i = 0; i < bar->items->len; i++) {
			BarItem *item = g_ptr_array_index(bar->items, i);
			BarPluginState *st;
			gint interval;

			/* Faulted, waiting for the tick to drop it: not
			   polled, and above all not queued again. */
			if (bar_plugin_faulted(item->plugin))
				continue;

			interval = bar_plugin_interval_guarded(self,
			                                       item->plugin);
			if (interval > 0 &&
			    now - item->last_poll < interval)
				continue;
			item->last_poll = now;

			if (!bar_guarded(self, item->plugin, bar_poll_body,
			                 item->plugin,
			                 "it faulted while polling"))
				continue;

			st = bar_plugin_state(item->plugin);
			if (gowl_bar_plugin_wants_async(item->plugin) &&
			    g_atomic_int_compare_and_exchange(
				    &st->inflight, 0, 1)) {
				bar_queue_work(self, item->plugin,
				               bar_poll_async_trampoline, NULL,
				               NULL, &st->inflight);
			}
		}
	}
}

/* ----------------------------------------------------------------
 * Redraw
 * ---------------------------------------------------------------- */

/*
 * Drop every surface whose output is not on @monitors any more.  The
 * monitor-removed handler is the first line; this is the second, for an
 * output that went while the bar was not listening (or one the handler
 * could not name), so a gone screen's bar can never stay in the scene.
 */
static void
bar_sweep_gone_surfaces(GowlModuleBar *self, GList *monitors)
{
	gint bi;

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];
		GHashTableIter iter;
		gpointer key;

		if (bar->surfaces == NULL)
			continue;
		g_hash_table_iter_init(&iter, bar->surfaces);
		while (g_hash_table_iter_next(&iter, &key, NULL)) {
			GList *l;
			gboolean live = FALSE;

			for (l = monitors; l != NULL; l = l->next) {
				if (g_strcmp0(gowl_monitor_get_name(
					    GOWL_MONITOR(l->data)),
				              (const gchar *)key) == 0) {
					live = TRUE;
					break;
				}
			}
			if (!live)
				g_hash_table_iter_remove(&iter);
		}
	}
}

static void
bar_redraw_all(GowlModuleBar *self)
{
	GowlCompositor *comp;
	GList *monitors, *l;
	gint bi;

	if (self->compositor == NULL)
		return;

	/* A plugin's draw may set a label, which emits ::changed, which
	   asks for a redraw.  Without this the first paint after a label
	   change would recurse once per plugin. */
	if (self->in_render)
		return;
	self->in_render = TRUE;

	comp = GOWL_COMPOSITOR(self->compositor);
	monitors = gowl_compositor_get_monitors(comp);

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];

		if (!bar->enabled || !bar->visible || bar->bar_height <= 0)
			continue;

		for (l = monitors; l != NULL; l = l->next) {
			GowlMonitor *mon = GOWL_MONITOR(l->data);
			const gchar *name = gowl_monitor_get_name(mon);
			BarSurface *surface;
			BarBuffer *buf;
			gchar *sig;
			gint mon_x, mon_y, mon_w, mon_h, surf_y;

			/* A disabled output (a shut lid, say) keeps its
			   GowlMonitor; drawing a bar for it would stack an
			   invisible surface over the working display. */
			if (!gowl_monitor_get_enabled(mon)) {
				g_hash_table_remove(bar->surfaces, name);
				continue;
			}

			/* Everything below -- the signature, the measure
			   and the draw -- is this output's copy of the bar,
			   so the widgets are told so for all of it.  Cleared
			   once the monitor loop is done. */
			bar_items_serve(bar, mon);

			surface = g_hash_table_lookup(bar->surfaces, name);
			if (surface == NULL || surface->scene_buf == NULL) {
				bar_create_surface(self, bar, mon);
				continue;
			}

			gowl_monitor_get_geometry(mon, &mon_x, &mon_y,
			                          &mon_w, &mon_h);
			if (surface->width != mon_w ||
			    surface->height != bar->bar_height) {
				bar_create_surface(self, bar, mon);
				continue;
			}

			surf_y = bar_surface_y(bar, mon_y, mon_h);
			if (surface->mon_x != mon_x || surface->mon_y != surf_y) {
				wlr_scene_node_set_position(
					&surface->scene_buf->node, mon_x,
					surf_y);
				surface->mon_x = mon_x;
				surface->mon_y = surf_y;
			}

			sig = bar_slot_signature(self, bar, surface->width,
			                         surface->height);
			if (surface->last_signature != NULL &&
			    strcmp(sig, surface->last_signature) == 0) {
				g_free(sig);
				continue;
			}
			g_free(surface->last_signature);
			surface->last_signature = sig;

			buf = bar_render_slot(self, bar, surface->width,
			                      surface->height);
			bar->laid_out_for = mon;
			wlr_scene_buffer_set_buffer(surface->scene_buf,
			                            &buf->base);
			wlr_buffer_drop(&buf->base);
		}

		bar_items_serve(bar, NULL);
	}

	bar_sweep_gone_surfaces(self, monitors);
	self->in_render = FALSE;
}

/* ----------------------------------------------------------------
 * Hover tooltip
 * ---------------------------------------------------------------- */

/* A tip explains the thing under it, so a click belongs to that thing
   and not to the explanation. */
static bool
bar_layer_passthrough(struct wlr_scene_buffer *buffer, double *x, double *y)
{
	(void)buffer;
	(void)x;
	(void)y;
	return false;
}

static void
bar_tip_hide(GowlModuleBar *self)
{
	if (self->tip.scene_buf != NULL) {
		wlr_scene_node_destroy(&self->tip.scene_buf->node);
		self->tip.scene_buf = NULL;
	}
	g_clear_pointer(&self->tip.text, g_free);
	self->tip.bar_index = -1;
	self->tip.item_index = -1;
	if (self->tip.timer != NULL)
		wl_event_source_timer_update(self->tip.timer, 0);
}

/*
 * Draw the tip against the bar it belongs to.
 *
 * Deliberately plain: one line, the widget's own tooltip text, on the
 * panel's ground so it reads as part of the same furniture.  It is
 * click-through -- a tip is an explanation, and a click belongs to the
 * widget underneath it.
 */
static void
bar_tip_render(GowlModuleBar *self)
{
	GowlCompositor       *comp;
	GowlMonitor          *mon;
	struct wlr_scene_tree *overlay;
	const GowlBarTheme   *theme;
	cairo_surface_t      *cs;
	cairo_t              *cr;
	PangoLayout          *layout;
	BarBuffer            *buf;
	const gdouble        *fg, *bg, *line;
	PangoFontDescription *font;
	gint                  mon_x, mon_y, mon_w, mon_h;
	gint                  tw = 0, th = 0, pad, w, h, x, y;

	if (self->tip.text == NULL || self->compositor == NULL
	    || self->tip.monitor == NULL)
		return;

	comp = GOWL_COMPOSITOR(self->compositor);
	mon = GOWL_MONITOR(self->tip.monitor);
	theme = self->bars[GOWL_BAR_POSITION_TOP].theme;
	gowl_monitor_get_geometry(mon, &mon_x, &mon_y, &mon_w, &mon_h);
	pad = gowl_bar_theme_metric(theme, GOWL_BAR_METRIC_PAD_X);

	/* Measure first, on a throwaway surface: the tip is exactly as
	   wide as its text and no wider. */
	cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cr = cairo_create(cs);
	layout = pango_cairo_create_layout(cr);
	font = pango_font_description_from_string(
		gowl_bar_theme_get_font(theme));
	pango_layout_set_font_description(layout, font);
	pango_layout_set_text(layout, self->tip.text, -1);
	pango_layout_get_pixel_size(layout, &tw, &th);
	g_object_unref(layout);
	pango_font_description_free(font);
	cairo_destroy(cr);
	cairo_surface_destroy(cs);

	if (tw <= 0 || th <= 0)
		return;

	w = tw + 2 * pad;
	h = th + pad;

	cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cr = cairo_create(cs);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	bg   = gowl_bar_theme_color(theme, GOWL_BAR_COLOR_MANTLE);
	fg   = gowl_bar_theme_color(theme, GOWL_BAR_COLOR_TEXT);
	line = gowl_bar_theme_color(theme, GOWL_BAR_COLOR_OVERLAY);

	gowl_bar_cairo_rounded_rect(cr, 0.5, 0.5, w - 1.0, h - 1.0, 6.0);
	cairo_set_source_rgba(cr, bg[0], bg[1], bg[2], 0.98);
	cairo_fill_preserve(cr);
	cairo_set_source_rgba(cr, line[0], line[1], line[2], 0.9);
	cairo_set_line_width(cr, 1.0);
	cairo_stroke(cr);

	layout = pango_cairo_create_layout(cr);
	font = pango_font_description_from_string(
		gowl_bar_theme_get_font(theme));
	pango_layout_set_font_description(layout, font);
	pango_layout_set_text(layout, self->tip.text, -1);
	cairo_set_source_rgba(cr, fg[0], fg[1], fg[2], 1.0);
	cairo_move_to(cr, pad, (h - th) / 2.0);
	pango_cairo_show_layout(cr, layout);
	g_object_unref(layout);
	pango_font_description_free(font);

	buf = bar_buffer_from_cairo(cs, w, h);
	cairo_destroy(cr);
	cairo_surface_destroy(cs);
	if (buf == NULL)
		return;

	overlay = gowl_compositor_get_scene_layer(comp,
	                                          GOWL_SCENE_LAYER_OVERLAY);
	if (overlay == NULL) {
		wlr_buffer_drop(&buf->base);
		return;
	}

	/* Centred on the widget, clamped so a tip for the widget at either
	   end of the bar does not hang off the output. */
	x = self->tip.anchor_x - w / 2;
	x = CLAMP(x, 4, MAX(4, mon_w - w - 4));
	y = self->tip.below ? self->tip.anchor_y + 4
	                    : self->tip.anchor_y - h - 4;

	if (self->tip.scene_buf == NULL) {
		self->tip.scene_buf = wlr_scene_buffer_create(overlay,
		                                              &buf->base);
		if (self->tip.scene_buf == NULL) {
			wlr_buffer_drop(&buf->base);
			return;
		}
		self->tip.scene_buf->point_accepts_input = bar_layer_passthrough;
	} else {
		wlr_scene_buffer_set_buffer(self->tip.scene_buf, &buf->base);
	}
	wlr_scene_buffer_set_dest_size(self->tip.scene_buf, w, h);
	wlr_scene_node_set_position(&self->tip.scene_buf->node,
	                            mon_x + x, mon_y + y);
	wlr_scene_node_raise_to_top(&self->tip.scene_buf->node);
	wlr_buffer_drop(&buf->base);
}

static int
bar_tip_expire(void *data)
{
	bar_tip_render((GowlModuleBar *)data);
	return 0;
}

/*
 * The pointer moved over @item on @bar.  Arm, move or cancel the tip.
 *
 * The delay is what keeps it from being noise: sweeping the pointer
 * across the bar on the way somewhere else should not flash six tips.
 */
static void
bar_tip_track(GowlModuleBar *self, gint bar_index, GowlBarInstance *bar,
              gint item_index, gpointer monitor)
{
	BarItem          *item;
	g_autofree gchar *text = NULL;
	gint              mon_x, mon_y, mon_w, mon_h;

	if (item_index < 0 || bar == NULL
	    || item_index >= (gint)bar->items->len) {
		bar_tip_hide(self);
		return;
	}

	if (bar_index == self->tip.bar_index
	    && item_index == self->tip.item_index)
		return;                       /* same widget, nothing to do */

	bar_tip_hide(self);

	item = g_ptr_array_index(bar->items, item_index);
	text = gowl_bar_plugin_dup_tooltip(item->plugin);
	if (text == NULL || *text == '\0') {
		/* Nothing to say.  The widget's own name is better than
		   silence for a glyph nobody can read, so fall back to it. */
		g_free(text);
		text = g_strdup(gowl_bar_plugin_get_title(item->plugin));
		if (text == NULL || *text == '\0')
			return;
	}

	gowl_monitor_get_geometry(GOWL_MONITOR(monitor), &mon_x, &mon_y,
	                          &mon_w, &mon_h);

	self->tip.bar_index  = bar_index;
	self->tip.item_index = item_index;
	self->tip.monitor    = monitor;
	self->tip.text       = g_steal_pointer(&text);
	self->tip.anchor_x   = item->slot.x + item->slot.width / 2;
	self->tip.below      = (bar_index == GOWL_BAR_POSITION_TOP);
	self->tip.anchor_y   = self->tip.below
		? bar->bar_height
		: mon_h - bar->bar_height;

	if (self->tip.timer != NULL)
		wl_event_source_timer_update(self->tip.timer, 420);
}

/* ----------------------------------------------------------------
 * Panel
 * ---------------------------------------------------------------- */

/* Drop a paste that has not finished.  Safe from inside its own fd
   callback: wl_event_source_remove() defers the free. */
static void
bar_paste_cancel(GowlModuleBar *self)
{
	BarPaste *paste = self->panel.paste;

	if (paste == NULL)
		return;
	self->panel.paste = NULL;
	if (paste->source != NULL)
		wl_event_source_remove(paste->source);
	if (paste->fd >= 0)
		close(paste->fd);
	g_string_free(paste->data, TRUE);
	g_free(paste->entry_id);
	g_free(paste);
}

/*
 * While a panel is open the bar takes the keyboard before any client:
 * its text fields (a network share's password, say) have no app-id or
 * title for the input recorder's deny list, so the recorder judged the
 * window underneath and recorded what was typed.  The panel holds the
 * recorder private for as long as it is open.
 */
static void
bar_panel_hold_recorder(GowlModuleBar *self, gboolean hold)
{
	GowlInputRecorder *rec;

	if (self->compositor == NULL)
		return;
	rec = gowl_compositor_get_input_recorder(
		GOWL_COMPOSITOR(self->compositor));
	if (rec == NULL)
		return;
	if (hold)
		gowl_input_recorder_hold_private(rec, self);
	else
		gowl_input_recorder_release_private(rec, self);
}

static void
bar_panel_clear_state(GowlModuleBar *self)
{
	bar_panel_hold_recorder(self, FALSE);
	bar_paste_cancel(self);
	if (self->panel.entries != NULL)
		g_hash_table_remove_all(self->panel.entries);
	g_clear_pointer(&self->panel.canvas_fault, g_free);
	g_clear_pointer(&self->panel.focus_token, g_free);
	if (self->panel.scene_buf != NULL) {
		wlr_scene_node_destroy(&self->panel.scene_buf->node);
		self->panel.scene_buf = NULL;
	}
	g_clear_object(&self->panel.panel);
	g_clear_pointer(&self->panel.hits, g_array_unref);
	g_clear_pointer(&self->panel.drag_id, g_free);
	g_clear_pointer(&self->panel.dirty_signature, g_free);
	self->panel.bar         = NULL;
	self->panel.item        = NULL;
	self->panel.monitor     = NULL;
	self->panel.scroll      = 0;
	self->panel.hover_item  = -1;
	self->panel.hover_child = -1;
	self->panel.focus_item  = -1;
	self->panel.focus_child = -1;
	self->panel.drag_active = FALSE;
}

static void
bar_panel_close(GowlModuleBar *self)
{
	BarItem  *item;
	gpointer  monitor;
	gpointer  previous;

	if (self->panel.item == NULL)
		return;

	item = self->panel.item;
	monitor = self->panel.monitor;
	bar_panel_clear_state(self);

	/* Not for a plugin that faulted: telling it means calling into
	   code that may still hold its own lock from the fault. */
	previous = bar_plugin_serve(item->plugin, monitor);
	bar_guarded(self, item->plugin, bar_panel_closed_body, item->plugin,
	            "it faulted as its panel closed");
	gowl_bar_plugin_set_monitor(item->plugin, previous);

	bar_redraw_all(self);
}

/* Ask the plugin for a fresh panel, guarded.  A plugin that faults
   building its dropdown loses the dropdown, not the session. */
typedef struct {
	GowlBarPlugin *plugin;
	GowlBarPanel  *result;
} BuildCtx;

static void
bar_build_panel_body(gpointer data)
{
	BuildCtx *ctx = data;

	ctx->result = gowl_bar_plugin_build_panel(ctx->plugin);
}

/*
 * @monitor is passed rather than read from self->panel: the first build
 * happens before bar_panel_open() has committed the panel state, and a
 * panel whose rows describe the wrong output is the bug this exists to
 * stop.
 */
static GowlBarPanel *
bar_build_panel_guarded(GowlModuleBar *self, BarItem *item, gpointer monitor)
{
	BuildCtx ctx;
	gpointer previous;
	gboolean ok;

	ctx.plugin = item->plugin;
	ctx.result = NULL;

	previous = bar_plugin_serve(item->plugin, monitor);
	ok = bar_guarded(self, item->plugin, bar_build_panel_body, &ctx,
	                 "it faulted while building its panel");
	gowl_bar_plugin_set_monitor(item->plugin, previous);

	if (!ok)
		return NULL;
	return ctx.result;
}

/* ----------------------------------------------------------------
 * Panel text fields
 * ---------------------------------------------------------------- */

static gboolean
bar_item_prop_true(GowlBarPanelItem *item, const gchar *key)
{
	const gchar *v;

	v = gowl_bar_panel_item_get_prop(item, key);
	return v != NULL && (g_ascii_strcasecmp(v, "true") == 0 ||
	                     g_strcmp0(v, "1") == 0 ||
	                     g_ascii_strcasecmp(v, "yes") == 0);
}

/*
 * Reconcile the freshly built panel's entries with the live text.
 *
 * The host's text wins -- the plugin's panel is rebuilt after every
 * keystroke and would otherwise undo the typing -- unless the plugin
 * bumped the entry's revision, which is how it says "replace it".  The
 * winning text is then written back into the item, which is what the
 * renderer draws.
 */
static void
bar_panel_sync_entries(GowlModuleBar *self)
{
	guint i, n;

	if (self->panel.panel == NULL)
		return;
	if (self->panel.entries == NULL)
		self->panel.entries = g_hash_table_new_full(g_str_hash,
			g_str_equal, g_free, bar_entry_slot_free);

	n = gowl_bar_panel_n_items(self->panel.panel);
	for (i = 0; i < n; i++) {
		GowlBarPanelItem *item;
		BarEntrySlot *slot;
		const gchar *id, *rev;

		item = gowl_bar_panel_get_item(self->panel.panel, i);
		if (item == NULL ||
		    gowl_bar_panel_item_get_kind(item) != GOWL_BAR_ITEM_ENTRY)
			continue;
		id = gowl_bar_panel_item_get_id(item);
		if (id == NULL)
			continue;
		rev = gowl_bar_panel_item_get_prop(item,
		                                   GOWL_BAR_ENTRY_PROP_REVISION);

		slot = g_hash_table_lookup(self->panel.entries, id);
		if (slot == NULL) {
			slot = g_new0(BarEntrySlot, 1);
			slot->entry = gowl_bar_entry_new(
				gowl_bar_panel_item_get_value(item));
			slot->revision = g_strdup(rev);
			g_hash_table_insert(self->panel.entries, g_strdup(id),
			                    slot);
		} else if (g_strcmp0(slot->revision, rev) != 0) {
			gowl_bar_entry_set_text(slot->entry,
				gowl_bar_panel_item_get_value(item));
			g_free(slot->revision);
			slot->revision = g_strdup(rev);
		}
		gowl_bar_panel_item_set_value(item,
			gowl_bar_entry_get_text(slot->entry));
	}
}

/* The entry the keyboard is on, or NULL when it is on something else. */
static BarEntrySlot *
bar_panel_focused_entry(GowlModuleBar *self, GowlBarPanelItem **out_item)
{
	GowlBarPanelItem *item;
	const gchar *id;

	if (self->panel.panel == NULL || self->panel.entries == NULL)
		return NULL;
	if (self->panel.focus_item < 0 || self->panel.focus_child >= 0)
		return NULL;
	if ((guint)self->panel.focus_item >=
	    gowl_bar_panel_n_items(self->panel.panel))
		return NULL;
	item = gowl_bar_panel_get_item(self->panel.panel,
	                               (guint)self->panel.focus_item);
	if (item == NULL ||
	    gowl_bar_panel_item_get_kind(item) != GOWL_BAR_ITEM_ENTRY)
		return NULL;
	id = gowl_bar_panel_item_get_id(item);
	if (id == NULL)
		return NULL;
	if (out_item != NULL)
		*out_item = item;
	return g_hash_table_lookup(self->panel.entries, id);
}

/* Whether the keyboard is on a canvas. */
static gboolean
bar_panel_focused_canvas(GowlModuleBar *self)
{
	GowlBarPanelItem *item;

	if (self->panel.panel == NULL || self->panel.focus_item < 0 ||
	    self->panel.focus_child >= 0 ||
	    (guint)self->panel.focus_item >=
	    gowl_bar_panel_n_items(self->panel.panel))
		return FALSE;
	item = gowl_bar_panel_get_item(self->panel.panel,
	                               (guint)self->panel.focus_item);
	return item != NULL &&
	       gowl_bar_panel_item_get_kind(item) == GOWL_BAR_ITEM_CANVAS;
}

typedef struct {
	GowlBarPlugin *plugin;
	const gchar   *item_id;
	const gchar   *text;
	gboolean       submitted;
} TextCtx;

static void
bar_panel_text_body(gpointer data)
{
	TextCtx *ctx = data;

	gowl_bar_plugin_panel_text(ctx->plugin, ctx->item_id, ctx->text,
	                           ctx->submitted);
}

/*
 * Tell the plugin what an entry now says, under the fault guard, then
 * rebuild -- the same shape as an action, because to the plugin it is
 * one.
 */
static void
bar_panel_deliver_text(GowlModuleBar *self, const gchar *entry_id,
                       gboolean submitted)
{
	BarEntrySlot *slot;
	BarItem *item;
	TextCtx ctx;
	g_autofree gchar *owned_id = NULL;
	g_autofree gchar *owned_text = NULL;
	gpointer previous;
	gboolean ok;

	item = self->panel.item;
	if (item == NULL || entry_id == NULL || self->panel.entries == NULL)
		return;
	slot = g_hash_table_lookup(self->panel.entries, entry_id);
	if (slot == NULL)
		return;

	/* Copies: the rebuild that follows may drop the slot's owner. */
	owned_id   = g_strdup(entry_id);
	owned_text = g_strdup(gowl_bar_entry_get_text(slot->entry));

	ctx.plugin    = item->plugin;
	ctx.item_id   = owned_id;
	ctx.text      = owned_text;
	ctx.submitted = submitted;

	previous = bar_plugin_serve(item->plugin, self->panel.monitor);
	ok = bar_guarded(self, item->plugin, bar_panel_text_body, &ctx,
	                 "it faulted handling panel text");
	gowl_bar_plugin_set_monitor(item->plugin, previous);

	if (!ok) {
		bar_panel_close(self);
		return;
	}

	bar_panel_rebuild(self);
	bar_redraw_all(self);
}

/* Put the clipboard's text into the entry it was asked for. */
static void
bar_paste_finish(GowlModuleBar *self)
{
	BarPaste *paste = self->panel.paste;
	g_autofree gchar *id = NULL;
	g_autofree gchar *text = NULL;
	gboolean same_panel;
	BarEntrySlot *slot;
	GowlBarPanelItem *item;

	if (paste == NULL)
		return;

	id = g_strdup(paste->entry_id);
	text = g_strdup(paste->data->str);
	same_panel = (paste->panel_item == (gpointer)self->panel.item);
	bar_paste_cancel(self);

	if (!same_panel || self->panel.entries == NULL ||
	    self->panel.panel == NULL)
		return;
	slot = g_hash_table_lookup(self->panel.entries, id);
	item = gowl_bar_panel_find(self->panel.panel, id);
	if (slot == NULL || item == NULL)
		return;

	if (gowl_bar_entry_insert(slot->entry, text,
	        bar_item_prop_true(item, GOWL_BAR_ENTRY_PROP_MULTILINE)))
		bar_panel_deliver_text(self, id, FALSE);
}

/* Paste text is capped: a clipboard holding a video file's worth of
   "text" would otherwise be laid out by pango on every keystroke. */
#define BAR_PASTE_MAX (1024 * 1024)

static int
bar_paste_readable(int fd, uint32_t mask, void *data)
{
	GowlModuleBar *self = data;
	BarPaste *paste = self->panel.paste;
	gchar buf[4096];
	gssize n;

	if (paste == NULL)
		return 0;

	if (mask & WL_EVENT_READABLE) {
		n = read(fd, buf, sizeof(buf));
		if (n > 0) {
			if (paste->data->len + (gsize)n <= BAR_PASTE_MAX)
				g_string_append_len(paste->data, buf, n);
			return 0;
		}
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			return 0;
	}

	/* End of stream, an error, or the writer hung up: done. */
	bar_paste_finish(self);
	return 0;
}

/*
 * Ask the clipboard for its text and wait for it on the compositor's
 * own loop.  The owner can only answer while this thread is free, so
 * blocking here would wait forever.
 */
static void
bar_paste_begin(GowlModuleBar *self, const gchar *entry_id)
{
	GowlCompositor *comp;
	GowlSeat *seat;
	struct wl_event_loop *loop;
	BarPaste *paste;
	gint fd, flags;

	if (self->compositor == NULL || entry_id == NULL)
		return;
	comp = GOWL_COMPOSITOR(self->compositor);
	seat = gowl_compositor_get_seat(comp);
	if (seat == NULL)
		return;

	bar_paste_cancel(self);

	fd = gowl_seat_open_clipboard(seat);
	if (fd < 0)
		return;
	flags = fcntl(fd, F_GETFL);
	if (flags >= 0)
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	loop = wl_display_get_event_loop(gowl_compositor_get_wl_display(comp));

	paste = g_new0(BarPaste, 1);
	paste->fd         = fd;
	paste->data       = g_string_new(NULL);
	paste->entry_id   = g_strdup(entry_id);
	paste->panel_item = self->panel.item;
	paste->source     = wl_event_loop_add_fd(loop, fd, WL_EVENT_READABLE,
	                                         bar_paste_readable, self);
	self->panel.paste = paste;
	if (paste->source == NULL)
		bar_paste_cancel(self);
}

/*
 * Obey a plugin's request to move the keyboard (GOWL_BAR_PANEL_PROP_FOCUS).
 * Only a token different from the last one obeyed moves it, so a
 * request left in place does not pull focus back on every rebuild.
 */
static gboolean
bar_panel_apply_focus(GowlModuleBar *self)
{
	guint i, n;

	if (self->panel.panel == NULL)
		return FALSE;

	n = gowl_bar_panel_n_items(self->panel.panel);
	for (i = 0; i < n; i++) {
		GowlBarPanelItem *item;
		const gchar *token;

		item = gowl_bar_panel_get_item(self->panel.panel, i);
		token = (item != NULL)
			? gowl_bar_panel_item_get_prop(item,
			                               GOWL_BAR_PANEL_PROP_FOCUS)
			: NULL;
		if (token == NULL || gowl_bar_panel_item_get_disabled(item))
			continue;
		if (g_strcmp0(token, self->panel.focus_token) == 0)
			continue;
		g_free(self->panel.focus_token);
		self->panel.focus_token = g_strdup(token);
		self->panel.focus_item  = (gint)i;
		self->panel.focus_child = -1;
		return TRUE;
	}
	return FALSE;
}

/* Put the keyboard on the first entry or canvas that asked for it. */
static gboolean
bar_panel_autofocus(GowlModuleBar *self)
{
	guint i, n;

	if (self->panel.panel == NULL || self->panel.focus_item >= 0)
		return FALSE;

	n = gowl_bar_panel_n_items(self->panel.panel);
	for (i = 0; i < n; i++) {
		GowlBarPanelItem *item;

		item = gowl_bar_panel_get_item(self->panel.panel, i);
		if (item == NULL ||
		    (gowl_bar_panel_item_get_kind(item) != GOWL_BAR_ITEM_ENTRY &&
		     gowl_bar_panel_item_get_kind(item) != GOWL_BAR_ITEM_CANVAS) ||
		    gowl_bar_panel_item_get_disabled(item) ||
		    !bar_item_prop_true(item, GOWL_BAR_ENTRY_PROP_AUTOFOCUS))
			continue;
		self->panel.focus_item  = (gint)i;
		self->panel.focus_child = -1;
		return TRUE;
	}
	return FALSE;
}

/* ----------------------------------------------------------------
 * Panel canvases
 * ---------------------------------------------------------------- */

typedef struct {
	GowlBarPlugin      *plugin;
	const gchar        *item_id;
	cairo_t            *cr;
	const GowlBarTheme *theme;
	gint                width;
	gint                height;
} CanvasCtx;

static void
bar_panel_canvas_body(gpointer data)
{
	CanvasCtx *ctx = data;

	gowl_bar_plugin_panel_canvas(ctx->plugin, ctx->item_id, ctx->cr,
	                             ctx->theme, ctx->width, ctx->height);
}

/*
 * The renderer's canvas callback.  Runs inside a render, so a fault is
 * only RECORDED here: quarantining and closing the panel mid-render
 * would free the panel the renderer is still walking.
 */
static void
bar_panel_canvas_draw(gpointer user_data, gint item_index,
                      GowlBarPanelItem *item, cairo_t *cr, gint width,
                      gint height)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(user_data);
	CanvasCtx ctx;
	gpointer previous;
	GowlBarPlugin *culprit;

	(void)item_index;

	if (self->panel.item == NULL || self->panel.canvas_fault != NULL)
		return;

	ctx.plugin  = self->panel.item->plugin;
	ctx.item_id = gowl_bar_panel_item_get_id(item);
	ctx.cr      = cr;
	ctx.theme   = self->panel.bar->theme;
	ctx.width   = width;
	ctx.height  = height;

	previous = bar_plugin_serve(ctx.plugin, self->panel.monitor);
	culprit = ctx.plugin;
	if (bar_plugin_faulted(ctx.plugin) ||
	    !bar_guard_run(ctx.plugin, bar_panel_canvas_body, &ctx,
	                   gowl_bar_plugin_get_id(ctx.plugin), &culprit)) {
		const gchar *name;

		/* Marked now, so no other canvas of this render calls in
		   again; quarantined and closed once the render is done. */
		(void)bar_plugin_state(culprit);
		bar_plugin_mark_faulted(culprit);
		name = gowl_bar_plugin_get_setting(culprit, "name");
		self->panel.canvas_fault = g_strdup((name != NULL) ? name
			: gowl_bar_plugin_get_id(culprit));
	}
	gowl_bar_plugin_set_monitor(ctx.plugin, previous);
}

static void
bar_panel_open(GowlModuleBar *self, GowlBarInstance *bar, BarItem *item,
               gpointer monitor)
{
	GowlBarPanel *panel;

	if (item == NULL || !gowl_bar_plugin_has_panel(item->plugin))
		return;

	/* Clicking the open panel's own widget closes it; clicking a
	   different one switches, which is what a row of dropdowns is
	   expected to do. */
	if (self->panel.item == item) {
		bar_panel_close(self);
		return;
	}
	if (self->panel.item != NULL)
		bar_panel_close(self);

	panel = bar_build_panel_guarded(self, item, monitor);
	if (panel == NULL)
		return;

	bar_panel_hold_recorder(self, TRUE);
	self->panel.bar         = bar;
	self->panel.item        = item;
	self->panel.panel       = panel;
	self->panel.monitor     = monitor;
	self->panel.scroll      = 0;
	self->panel.hover_item  = -1;
	self->panel.hover_child = -1;
	self->panel.focus_item  = -1;
	self->panel.focus_child = -1;
	if (self->panel.hits == NULL) {
		self->panel.hits = g_array_new(FALSE, FALSE,
		                               sizeof(GowlBarHitRect));
		g_array_set_clear_func(self->panel.hits,
		                       gowl_bar_hit_rect_clear);
	}

	{
		gpointer previous;

		previous = bar_plugin_serve(item->plugin, monitor);
		bar_guarded(self, item->plugin, bar_panel_opened_body,
		            item->plugin, "it faulted as its panel opened");
		gowl_bar_plugin_set_monitor(item->plugin, previous);
	}
	bar_panel_sync_entries(self);
	bar_panel_autofocus(self);
	bar_panel_apply_focus(self);
	bar_panel_render(self);
	bar_redraw_all(self);
}

static void
bar_panel_rebuild(GowlModuleBar *self)
{
	GowlBarPanel *panel;

	if (self->panel.item == NULL)
		return;

	panel = bar_build_panel_guarded(self, self->panel.item,
	                                self->panel.monitor);
	if (panel == NULL) {
		bar_panel_close(self);
		return;
	}

	/*
	 * Hits first.  They describe the panel that is about to go, and a
	 * render that returns early -- no monitor, a faulting plugin --
	 * would otherwise leave them pointing at an object that no longer
	 * exists.  They are rebuilt by the render below.
	 */
	if (self->panel.hits != NULL)
		g_array_set_size(self->panel.hits, 0);

	g_clear_object(&self->panel.panel);
	self->panel.panel = panel;
	bar_panel_sync_entries(self);
	bar_panel_apply_focus(self);
	bar_panel_render(self);
}

/* Where the panel wants to sit: under its widget for a top bar, above
   it for a bottom one, nudged inwards so it never leaves the output. */
static void
bar_panel_place(GowlModuleBar *self, gint mon_w, gint mon_h, gint panel_w,
                gint panel_h, gint *out_x, gint *out_y)
{
	GowlBarInstance *bar = self->panel.bar;
	BarItem *item = self->panel.item;
	gint offset, margin, x, y;

	offset = gowl_bar_theme_metric(bar->theme,
	                               GOWL_BAR_METRIC_PANEL_OFFSET);
	margin = gowl_bar_theme_metric(bar->theme, GOWL_BAR_METRIC_PAD_X);

	/* An overlay-style panel sits a little above the middle of the
	   output, where a dialog would, whatever widget owns it. */
	if (self->panel.panel != NULL &&
	    gowl_bar_panel_get_centered(self->panel.panel)) {
		x = (mon_w - panel_w) / 2;
		y = (mon_h - panel_h) * 2 / 5;
		*out_x = (x < margin) ? margin : x;
		*out_y = (y < margin) ? margin : y;
		return;
	}

	/* Centre the panel on its widget: aligning an edge looks wrong
	   for a widget near the middle of the bar, and clamping below
	   handles the ends. */
	x = item->slot.x + item->slot.width / 2 - panel_w / 2;
	if (x + panel_w > mon_w - margin)
		x = mon_w - margin - panel_w;
	if (x < margin)
		x = margin;

	if (bar->position == GOWL_BAR_POSITION_BOTTOM)
		y = mon_h - bar->bar_height - offset - panel_h;
	else
		y = bar->bar_height + offset;

	if (y < margin)
		y = margin;
	if (y + panel_h > mon_h - margin)
		y = mon_h - margin - panel_h;

	*out_x = x;
	*out_y = y;
}

static void
bar_panel_render(GowlModuleBar *self)
{
	GowlCompositor *comp;
	struct wlr_scene_tree *overlay;
	GowlBarPanelRenderCtx ctx;
	cairo_surface_t *cs;
	cairo_t *cr;
	PangoLayout *layout;
	PangoFontDescription *font;
	BarBuffer *buf;
	GowlBarInstance *bar;
	gint mon_x, mon_y, mon_w, mon_h;
	gint panel_w, panel_h, content_h, max_h;
	gint shadow, radius;
	gint px, py;

	if (self->panel.item == NULL || self->panel.panel == NULL)
		return;
	if (self->compositor == NULL || self->panel.monitor == NULL)
		return;

	bar  = self->panel.bar;
	comp = GOWL_COMPOSITOR(self->compositor);
	gowl_monitor_get_geometry(GOWL_MONITOR(self->panel.monitor),
	                          &mon_x, &mon_y, &mon_w, &mon_h);

	panel_w = gowl_bar_panel_get_width(self->panel.panel);
	if (panel_w <= 0)
		panel_w = gowl_bar_theme_metric(bar->theme,
		                                GOWL_BAR_METRIC_PANEL_WIDTH);
	if (panel_w > mon_w - 2 * gowl_bar_theme_metric(bar->theme,
	                                GOWL_BAR_METRIC_PAD_X))
		panel_w = mon_w - 2 * gowl_bar_theme_metric(bar->theme,
		                                GOWL_BAR_METRIC_PAD_X);
	if (panel_w < 120)
		panel_w = 120;

	layout    = bar_measure_layout(self);
	font      = pango_font_description_from_string(
			gowl_bar_theme_get_font(bar->theme));
	pango_layout_set_font_description(layout, font);
	pango_font_description_free(font);

	content_h = gowl_bar_panel_measure(self->panel.panel, layout,
	                                   bar->theme, panel_w);

	max_h = gowl_bar_panel_get_max_height(self->panel.panel);
	if (max_h <= 0)
		max_h = mon_h - bar->bar_height -
		        4 * gowl_bar_theme_metric(bar->theme,
		                                  GOWL_BAR_METRIC_PAD_Y);
	if (max_h < 80)
		max_h = 80;

	panel_h = (content_h < max_h) ? content_h : max_h;
	self->panel.content_h = content_h;

	if (self->panel.scroll > content_h - panel_h)
		self->panel.scroll = content_h - panel_h;
	if (self->panel.scroll < 0)
		self->panel.scroll = 0;

	shadow = gowl_bar_theme_metric(bar->theme, GOWL_BAR_METRIC_SHADOW);
	radius = gowl_bar_theme_metric(bar->theme, GOWL_BAR_METRIC_RADIUS);

	bar_panel_place(self, mon_w, mon_h, panel_w, panel_h, &px, &py);

	/* The surface is larger than the frame so the drop shadow has
	   somewhere to land; the frame sits inset by the shadow spread. */
	self->panel.frame_x = shadow;
	self->panel.frame_y = shadow;
	self->panel.frame_w = panel_w;
	self->panel.frame_h = panel_h;
	self->panel.surf_x  = px - shadow;
	self->panel.surf_y  = py - shadow;
	self->panel.surf_w  = panel_w + 2 * shadow;
	self->panel.surf_h  = panel_h + 2 * shadow;

	if (self->panel.surf_x < 0)
		self->panel.surf_x = 0;
	if (self->panel.surf_y < 0)
		self->panel.surf_y = 0;

	cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
	                                self->panel.surf_w,
	                                self->panel.surf_h);
	cr = cairo_create(cs);

	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	gowl_bar_panel_draw_frame(cr, bar->theme, self->panel.frame_x,
	                          self->panel.frame_y, panel_w, panel_h,
	                          NULL);

	cairo_save(cr);
	gowl_bar_cairo_rounded_rect(cr, self->panel.frame_x,
	                            self->panel.frame_y, panel_w, panel_h,
	                            radius);
	cairo_clip(cr);
	cairo_translate(cr, self->panel.frame_x, self->panel.frame_y);

	{
		PangoLayout *draw_layout;

		draw_layout = pango_cairo_create_layout(cr);

		gowl_bar_panel_render_ctx_init(&ctx, panel_w);
		ctx.max_height  = panel_h;
		ctx.scroll      = self->panel.scroll;
		ctx.hover_item  = self->panel.hover_item;
		ctx.hover_child = self->panel.hover_child;
		ctx.focus_item  = self->panel.focus_item;
		ctx.focus_child = self->panel.focus_child;
		ctx.hits        = self->panel.hits;
		ctx.canvas_draw = bar_panel_canvas_draw;
		ctx.canvas_data = self;
		{
			BarEntrySlot *slot;

			slot = bar_panel_focused_entry(self, NULL);
			if (slot != NULL)
				ctx.entry_cursor = (gint)
					gowl_bar_entry_get_cursor(slot->entry);
		}

		gowl_bar_panel_render(self->panel.panel, cr, draw_layout,
		                      bar->theme, &ctx);
		g_object_unref(draw_layout);
	}
	cairo_restore(cr);

	/* Scroll indicator: without one, a panel taller than the screen
	   looks like a panel that is simply missing its last rows. */
	if (content_h > panel_h) {
		gdouble track_h, thumb_h, thumb_y;

		track_h = (gdouble)panel_h - 2.0 * (gdouble)radius;
		thumb_h = track_h * (gdouble)panel_h / (gdouble)content_h;
		if (thumb_h < 18.0)
			thumb_h = 18.0;
		thumb_y = (gdouble)self->panel.frame_y + (gdouble)radius +
		          (track_h - thumb_h) *
		          (gdouble)self->panel.scroll /
		          (gdouble)(content_h - panel_h);

		gowl_bar_cairo_rounded_rect(cr,
			(gdouble)(self->panel.frame_x + panel_w) - 5.0,
			thumb_y, 3.0, thumb_h, 1.5);
		gowl_bar_theme_cairo_set_alpha(bar->theme, cr,
		                               GOWL_BAR_COLOR_OVERLAY, 0.7);
		cairo_fill(cr);
	}

	buf = bar_buffer_from_cairo(cs, self->panel.surf_w,
	                            self->panel.surf_h);
	cairo_destroy(cr);
	cairo_surface_destroy(cs);

	overlay = gowl_compositor_get_scene_layer(comp,
	                                          GOWL_SCENE_LAYER_OVERLAY);
	if (overlay == NULL) {
		wlr_buffer_drop(&buf->base);
		return;
	}

	if (self->panel.scene_buf == NULL) {
		self->panel.scene_buf = wlr_scene_buffer_create(overlay,
		                                                &buf->base);
	} else {
		wlr_scene_buffer_set_buffer(self->panel.scene_buf, &buf->base);
	}
	wlr_scene_node_set_position(&self->panel.scene_buf->node,
	                            mon_x + self->panel.surf_x,
	                            mon_y + self->panel.surf_y);
	wlr_scene_node_raise_to_top(&self->panel.scene_buf->node);
	wlr_buffer_drop(&buf->base);

	/* A canvas that faulted during that render: now that the render
	   is over it is safe to take the panel away. */
	if (self->panel.canvas_fault != NULL) {
		g_clear_pointer(&self->panel.canvas_fault, g_free);
		/* The panel's plugin only when it is the one that was
		   marked; a canvas that called into another plugin's code
		   which faulted has had that one marked instead, and the
		   tick quarantines and drops it. */
		if (self->panel.item != NULL &&
		    bar_plugin_faulted(self->panel.item->plugin))
			bar_plugin_fault(self, self->panel.item->plugin,
			                 "it faulted drawing a panel canvas");
		else
			self->drop_pending = TRUE;
		bar_panel_close(self);
	}
}

/* Translate a monitor-local point into the panel's content
   coordinates.  Returns FALSE when the point is outside the frame. */
static gboolean
bar_panel_point(GowlModuleBar *self, gint x, gint y, gint *out_x, gint *out_y)
{
	gint lx, ly;

	if (self->panel.item == NULL)
		return FALSE;

	lx = x - self->panel.surf_x - self->panel.frame_x;
	ly = y - self->panel.surf_y - self->panel.frame_y;

	if (lx < 0 || ly < 0 || lx >= self->panel.frame_w ||
	    ly >= self->panel.frame_h)
		return FALSE;

	if (out_x != NULL)
		*out_x = lx;
	if (out_y != NULL)
		*out_y = ly;
	return TRUE;
}

/* Deliver a panel action to the plugin under the fault guard. */
typedef struct {
	GowlBarPlugin *plugin;
	const gchar   *item_id;
	gint           index;
	gdouble        value;
	guint          button;
} ActionCtx;

static void
bar_panel_action_body(gpointer data)
{
	ActionCtx *ctx = data;

	gowl_bar_plugin_panel_action(ctx->plugin, ctx->item_id, ctx->index,
	                            ctx->value, ctx->button);
}

typedef struct {
	GowlBarPlugin *plugin;
	guint          keysym;
	guint          modifiers;
	gint           focused;
	gboolean       claimed;
} KeyCtx;

static void
bar_panel_key_body(gpointer data)
{
	KeyCtx *ctx = data;

	ctx->claimed = gowl_bar_plugin_panel_key(ctx->plugin, ctx->keysym,
	                                         ctx->modifiers,
	                                         ctx->focused);
}

/*
 * Offer a key to the panel's plugin, under the fault guard.
 *
 * Returns %FALSE when the plugin faulted -- it has been quarantined by
 * then, and the caller should behave as though the key was declined.
 */
static gboolean
bar_guard_call_key(GowlModuleBar *self, GowlBarPlugin *plugin, guint keysym,
                   guint modifiers, gint focused, gboolean *claimed)
{
	KeyCtx   ctx;
	gpointer previous;
	gboolean ok;

	ctx.plugin    = plugin;
	ctx.keysym    = keysym;
	ctx.modifiers = modifiers;
	ctx.focused   = focused;
	ctx.claimed   = FALSE;

	previous = bar_plugin_serve(plugin, self->panel.monitor);
	ok = bar_guarded(self, plugin, bar_panel_key_body, &ctx,
	                 "faulted handling a panel key");
	gowl_bar_plugin_set_monitor(plugin, previous);

	if (!ok) {
		bar_panel_close(self);
		return FALSE;
	}

	*claimed = ctx.claimed;
	return TRUE;
}

/*
 * The `value' a click carries to the plugin.
 *
 * A slider has a drag path of its own; everything else used to be
 * handed a flat 0.0, which is a lie for a TOGGLE: the parameter looks
 * like the state the switch was flipped into, and a plugin that read it
 * saw "off" on every click.  The desktop plugin's HDR switch did read
 * it, so HDR could never be turned ON -- each click asked the
 * compositor to turn off an output that was already off, which
 * succeeds, and reported "back to sRGB".  Every other toggle in the
 * tree happened to ignore the parameter and invert its own remembered
 * state, which is why nothing else showed it.
 *
 * A toggle now carries the state it is being flipped INTO.  Anything
 * else still carries 0.0.
 */
static gdouble
bar_panel_hit_value(GowlModuleBar *self, const GowlBarHitRect *rect)
{
	GowlBarPanelItem *item;

	if (rect->kind != GOWL_BAR_ITEM_TOGGLE || self->panel.panel == NULL)
		return 0.0;
	if (rect->item_index < 0
	    || (guint)rect->item_index
	       >= gowl_bar_panel_n_items(self->panel.panel))
		return 0.0;
	item = gowl_bar_panel_get_item(self->panel.panel,
	                               (guint)rect->item_index);
	if (item == NULL)
		return 0.0;
	return gowl_bar_panel_item_get_active(item) ? 0.0 : 1.0;
}

static void
bar_panel_deliver(GowlModuleBar *self, const gchar *item_id, gint index,
                  gdouble value, guint button)
{
	ActionCtx ctx;
	g_autofree gchar *owned_id = NULL;
	gpointer  previous;
	gboolean  ok;
	BarItem *item;

	item = self->panel.item;
	if (item == NULL || item_id == NULL)
		return;

	/*
	 * Copied: a plugin acting on a click routinely asks for its panel
	 * to be rebuilt, and the id it is holding belongs to the panel
	 * being replaced.
	 */
	owned_id = g_strdup(item_id);

	ctx.plugin  = item->plugin;
	ctx.item_id = owned_id;
	ctx.index   = index;
	ctx.value   = value;
	ctx.button  = button;

	previous = bar_plugin_serve(item->plugin, self->panel.monitor);
	ok = bar_guarded(self, item->plugin, bar_panel_action_body, &ctx,
	                 "it faulted handling a panel action");
	gowl_bar_plugin_set_monitor(item->plugin, previous);

	if (!ok) {
		bar_panel_close(self);
		return;
	}

	bar_panel_rebuild(self);
	bar_redraw_all(self);
}

/*
 * Deliver an action to a widget whose panel need not be open -- the
 * `bar-widget-action' IPC command.  @button 0 says "not a pointer".
 * Returns FALSE when the plugin faulted (it is quarantined by then).
 */
static gboolean
bar_widget_deliver_action(GowlModuleBar *self, BarItem *item,
                          const gchar *item_id, gint index, gdouble value)
{
	ActionCtx ctx;
	g_autofree gchar *owned_id = NULL;

	owned_id = g_strdup(item_id);
	ctx.plugin  = item->plugin;
	ctx.item_id = owned_id;
	ctx.index   = index;
	ctx.value   = value;
	ctx.button  = 0;

	if (!bar_guarded(self, item->plugin, bar_panel_action_body, &ctx,
	                 "it faulted handling a widget action")) {
		if (self->panel.item == item)
			bar_panel_close(self);
		return FALSE;
	}
	if (self->panel.item == item)
		bar_panel_rebuild(self);
	g_atomic_int_set(&self->redraw_pending, 1);
	return TRUE;
}

/* ----------------------------------------------------------------
 * Toasts
 * ---------------------------------------------------------------- */

/* Draw one toast card and record its hit region.  Returns its height. */
static gint
bar_toast_draw_card(GowlModuleBar *self, cairo_t *cr, PangoLayout *layout,
                    const GowlBarTheme *theme, GowlBarToast *toast,
                    gint x, gint y, gint width)
{
	PangoFontDescription *font;
	PangoRectangle logical;
	GowlBarColor accent_role;
	const gdouble *accent;
	gint pad, icon_w, text_x, text_w, height, cursor_y;
	gint base_size;

	pad = gowl_bar_theme_metric(theme, GOWL_BAR_METRIC_PAD_X);
	font = pango_font_description_from_string(
		gowl_bar_theme_get_font(theme));
	base_size = pango_font_description_get_size(font);
	if (base_size <= 0)
		base_size = 11 * PANGO_SCALE;

	accent_role = gowl_bar_toast_urgency_color(
		gowl_bar_toast_get_urgency(toast));
	accent = gowl_bar_theme_color(theme, accent_role);

	/* Measure first: the card's height is whatever its text needs,
	   and a fixed height truncates exactly the long message that
	   most needed reading. */
	icon_w = 0;
	if (gowl_bar_toast_get_icon(toast) != NULL) {
		PangoFontDescription *icon_font;

		icon_font = pango_font_description_from_string(
			gowl_bar_theme_get_icon_font(theme));
		pango_font_description_set_size(icon_font,
			(gint)((gdouble)base_size * 1.6));
		pango_layout_set_font_description(layout, icon_font);
		pango_layout_set_width(layout, -1);
		pango_layout_set_text(layout, gowl_bar_toast_get_icon(toast),
		                      -1);
		pango_layout_get_pixel_extents(layout, NULL, &logical);
		icon_w = logical.width + pad;
		pango_font_description_free(icon_font);
	}

	text_x = x + pad + icon_w;
	text_w = width - 2 * pad - icon_w;
	if (text_w < 40)
		text_w = 40;

	height = pad;

	pango_font_description_set_weight(font, PANGO_WEIGHT_BOLD);
	pango_layout_set_font_description(layout, font);
	pango_layout_set_width(layout, text_w * PANGO_SCALE);
	pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
	pango_layout_set_text(layout, gowl_bar_toast_get_summary(toast), -1);
	pango_layout_get_pixel_extents(layout, NULL, &logical);
	height += logical.height;

	if (gowl_bar_toast_get_body(toast) != NULL) {
		pango_font_description_set_weight(font, PANGO_WEIGHT_NORMAL);
		pango_font_description_set_size(font,
			(gint)((gdouble)base_size * 0.92));
		pango_layout_set_font_description(layout, font);
		pango_layout_set_text(layout, gowl_bar_toast_get_body(toast),
		                      -1);
		pango_layout_get_pixel_extents(layout, NULL, &logical);
		height += 4 + logical.height;
	}
	if (gowl_bar_toast_get_hint(toast) != NULL)
		height += 4 + (base_size / PANGO_SCALE) + 4;

	height += pad;
	if (height < 3 * pad)
		height = 3 * pad;

	/* Now draw. */
	gowl_bar_panel_draw_frame(cr, theme, x, y, width, height, accent);

	cursor_y = y + pad;

	if (gowl_bar_toast_get_icon(toast) != NULL) {
		PangoFontDescription *icon_font;

		icon_font = pango_font_description_from_string(
			gowl_bar_theme_get_icon_font(theme));
		pango_font_description_set_size(icon_font,
			(gint)((gdouble)base_size * 1.6));
		pango_layout_set_font_description(layout, icon_font);
		pango_layout_set_width(layout, -1);
		pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
		pango_layout_set_text(layout, gowl_bar_toast_get_icon(toast),
		                      -1);
		cairo_set_source_rgba(cr, accent[0], accent[1], accent[2],
		                      accent[3]);
		cairo_move_to(cr, x + pad, cursor_y);
		pango_cairo_show_layout(cr, layout);
		pango_font_description_free(icon_font);
	}

	pango_font_description_set_size(font, base_size);
	pango_font_description_set_weight(font, PANGO_WEIGHT_BOLD);
	pango_layout_set_font_description(layout, font);
	pango_layout_set_width(layout, text_w * PANGO_SCALE);
	pango_layout_set_text(layout, gowl_bar_toast_get_summary(toast), -1);
	pango_layout_get_pixel_extents(layout, NULL, &logical);
	gowl_bar_theme_cairo_set(theme, cr, GOWL_BAR_COLOR_TEXT);
	cairo_move_to(cr, text_x, cursor_y);
	pango_cairo_show_layout(cr, layout);
	cursor_y += logical.height;

	if (gowl_bar_toast_get_body(toast) != NULL) {
		pango_font_description_set_weight(font, PANGO_WEIGHT_NORMAL);
		pango_font_description_set_size(font,
			(gint)((gdouble)base_size * 0.92));
		pango_layout_set_font_description(layout, font);
		pango_layout_set_text(layout, gowl_bar_toast_get_body(toast),
		                      -1);
		pango_layout_get_pixel_extents(layout, NULL, &logical);
		gowl_bar_theme_cairo_set(theme, cr, GOWL_BAR_COLOR_SUBTEXT);
		cairo_move_to(cr, text_x, cursor_y + 4);
		pango_cairo_show_layout(cr, layout);
		cursor_y += 4 + logical.height;
	}

	if (gowl_bar_toast_get_hint(toast) != NULL) {
		pango_font_description_set_size(font,
			(gint)((gdouble)base_size * 0.82));
		pango_layout_set_font_description(layout, font);
		pango_layout_set_text(layout, gowl_bar_toast_get_hint(toast),
		                      -1);
		cairo_set_source_rgba(cr, accent[0], accent[1], accent[2],
		                      accent[3] * 0.9);
		cairo_move_to(cr, text_x, cursor_y + 4);
		pango_cairo_show_layout(cr, layout);
	}

	pango_layout_set_wrap(layout, PANGO_WRAP_WORD);
	pango_font_description_free(font);

	{
		GowlBarHitRect rect;

		rect.item_index  = (gint)gowl_bar_toast_get_id(toast);
		rect.child_index = -1;
		rect.kind        = GOWL_BAR_ITEM_ROW;
		rect.id          = NULL;
		rect.x           = x;
		rect.y           = y;
		rect.width       = width;
		rect.height      = height;
		if (self->toast_layer.hits != NULL)
			g_array_append_val(self->toast_layer.hits, rect);
	}

	return height;
}

/* The toast stack's visible content, as one string, so an unchanged
   stack does not repaint. */
static gchar *
bar_toast_signature(GowlModuleBar *self)
{
	GString *s;
	guint i, n;

	s = g_string_sized_new(128);
	n = gowl_bar_toast_stack_size(self->toasts);
	for (i = 0; i < n; i++) {
		GowlBarToast *t = gowl_bar_toast_stack_get(self->toasts, i);

		g_string_append_printf(s, "%u:%d:%s|%s|%s;",
			gowl_bar_toast_get_id(t),
			(gint)gowl_bar_toast_get_urgency(t),
			gowl_bar_toast_get_summary(t),
			(gowl_bar_toast_get_body(t) != NULL)
				? gowl_bar_toast_get_body(t) : "",
			(gowl_bar_toast_get_hint(t) != NULL)
				? gowl_bar_toast_get_hint(t) : "");
	}
	return g_string_free(s, FALSE);
}

static void
bar_toast_destroy_surface(GowlModuleBar *self)
{
	if (self->toast_layer.scene_buf != NULL) {
		wlr_scene_node_destroy(&self->toast_layer.scene_buf->node);
		self->toast_layer.scene_buf = NULL;
	}
	g_clear_pointer(&self->toast_layer.last_signature, g_free);
	self->toast_layer.monitor = NULL;
}

static void
bar_toast_render(GowlModuleBar *self)
{
	GowlCompositor *comp;
	GowlMonitor *mon;
	struct wlr_scene_tree *overlay;
	const GowlBarTheme *theme;
	cairo_surface_t *cs;
	cairo_t *cr;
	PangoLayout *layout;
	BarBuffer *buf;
	g_autofree gchar *sig = NULL;
	gint mon_x, mon_y, mon_w, mon_h;
	gint card_w, gap, margin, bar_h;
	gint total_h, y;
	guint i, n;

	if (self->compositor == NULL)
		return;

	n = gowl_bar_toast_stack_size(self->toasts);
	if (n == 0) {
		bar_toast_destroy_surface(self);
		return;
	}

	comp = GOWL_COMPOSITOR(self->compositor);
	mon  = gowl_compositor_get_selected_monitor(comp);
	if (mon == NULL) {
		GList *monitors = gowl_compositor_get_monitors(comp);

		if (monitors == NULL)
			return;
		mon = GOWL_MONITOR(monitors->data);
	}

	theme = self->bars[GOWL_BAR_POSITION_TOP].theme;
	gowl_monitor_get_geometry(mon, &mon_x, &mon_y, &mon_w, &mon_h);

	card_w = gowl_bar_theme_metric(theme, GOWL_BAR_METRIC_TOAST_WIDTH);
	gap    = gowl_bar_theme_metric(theme, GOWL_BAR_METRIC_GAP);
	margin = gowl_bar_theme_metric(theme, GOWL_BAR_METRIC_PAD_X);
	if (card_w > mon_w - 2 * margin)
		card_w = mon_w - 2 * margin;

	bar_h = 0;
	if (self->bars[GOWL_BAR_POSITION_TOP].enabled &&
	    self->bars[GOWL_BAR_POSITION_TOP].visible)
		bar_h = self->bars[GOWL_BAR_POSITION_TOP].bar_height;

	sig = bar_toast_signature(self);
	if (self->toast_layer.scene_buf != NULL &&
	    self->toast_layer.monitor == mon &&
	    self->toast_layer.last_signature != NULL &&
	    strcmp(sig, self->toast_layer.last_signature) == 0)
		return;

	if (self->toast_layer.hits == NULL) {
		self->toast_layer.hits = g_array_new(FALSE, FALSE,
		                                     sizeof(GowlBarHitRect));
		g_array_set_clear_func(self->toast_layer.hits,
		                       gowl_bar_hit_rect_clear);
	}
	g_array_set_size(self->toast_layer.hits, 0);

	/* A generous height: the cards are measured while drawing, and
	   the surface is trimmed to what they actually used. */
	total_h = (gint)n * (10 * gap + 120) + 2 * margin;
	if (total_h > mon_h)
		total_h = mon_h;

	cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
	                                card_w + 2 * margin, total_h);
	cr = cairo_create(cs);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	layout = pango_cairo_create_layout(cr);

	y = margin;
	for (i = 0; i < n; i++) {
		GowlBarToast *toast;
		gint h;

		toast = gowl_bar_toast_stack_get(self->toasts, i);
		if (toast == NULL)
			continue;
		if (y + 60 > total_h)
			break;
		h = bar_toast_draw_card(self, cr, layout, theme, toast,
		                        margin, y, card_w);
		y += h + gap;
	}

	g_object_unref(layout);
	buf = bar_buffer_from_cairo(cs, card_w + 2 * margin, total_h);
	cairo_destroy(cr);
	cairo_surface_destroy(cs);

	overlay = gowl_compositor_get_scene_layer(comp,
	                                          GOWL_SCENE_LAYER_OVERLAY);
	if (overlay == NULL) {
		wlr_buffer_drop(&buf->base);
		return;
	}

	self->toast_layer.surf_w = card_w + 2 * margin;
	self->toast_layer.surf_h = total_h;
	self->toast_layer.surf_x = mon_w - self->toast_layer.surf_w;
	self->toast_layer.surf_y = bar_h;
	self->toast_layer.monitor = mon;
	g_free(self->toast_layer.last_signature);
	self->toast_layer.last_signature = g_strdup(sig);

	if (self->toast_layer.scene_buf == NULL) {
		self->toast_layer.scene_buf =
			wlr_scene_buffer_create(overlay, &buf->base);
	} else {
		wlr_scene_buffer_set_buffer(self->toast_layer.scene_buf,
		                            &buf->base);
	}
	wlr_scene_node_set_position(&self->toast_layer.scene_buf->node,
	                            mon_x + self->toast_layer.surf_x,
	                            mon_y + self->toast_layer.surf_y);
	wlr_scene_node_raise_to_top(&self->toast_layer.scene_buf->node);
	wlr_buffer_drop(&buf->base);
}

/* A click on a toast: run whatever it was pointing at, then dismiss
   it.  This is the "Setup Wi-Fi" path -- a notification that hands you
   the dropdown that fixes the thing it is telling you about. */
static gboolean
bar_toast_click(GowlModuleBar *self, gint x, gint y)
{
	gint lx, ly, i;

	if (self->toast_layer.scene_buf == NULL ||
	    self->toast_layer.hits == NULL)
		return FALSE;

	lx = x - self->toast_layer.surf_x;
	ly = y - self->toast_layer.surf_y;
	if (lx < 0 || ly < 0 || lx >= self->toast_layer.surf_w ||
	    ly >= self->toast_layer.surf_h)
		return FALSE;

	i = gowl_bar_hit_find(self->toast_layer.hits, lx, ly);
	if (i < 0)
		return FALSE;

	{
		GowlBarHitRect *rect;
		GowlBarToast *toast;
		guint id;
		g_autofree gchar *panel_id = NULL;
		g_autofree gchar *command = NULL;

		rect = &g_array_index(self->toast_layer.hits, GowlBarHitRect,
		                      i);
		id = (guint)rect->item_index;

		toast = NULL;
		{
			guint j, n;

			n = gowl_bar_toast_stack_size(self->toasts);
			for (j = 0; j < n; j++) {
				GowlBarToast *t;

				t = gowl_bar_toast_stack_get(self->toasts, j);
				if (gowl_bar_toast_get_id(t) == id) {
					toast = t;
					break;
				}
			}
		}
		if (toast == NULL)
			return FALSE;

		/* Copy what the toast points at before dismissing it: the
		   dismiss frees the toast, and the panel open below would
		   otherwise read a freed string. */
		panel_id = g_strdup(gowl_bar_toast_get_panel(toast));
		command  = g_strdup(gowl_bar_toast_get_command(toast));

		gowl_bar_toast_stack_dismiss(self->toasts, id);
		bar_toast_render(self);

		if (panel_id != NULL) {
			gowl_bar_host_open_panel(GOWL_BAR_HOST(self), panel_id);
		} else if (command != NULL) {
			bar_spawn_shell(command);
		}
	}
	return TRUE;
}

/* ----------------------------------------------------------------
 * GowlBarHost
 * ---------------------------------------------------------------- */

static const GowlBarTheme *
host_get_theme(GowlBarHost *host)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(host);

	return self->bars[GOWL_BAR_POSITION_TOP].theme;
}

static void
host_request_redraw(GowlBarHost *host)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(host);

	/* Only a flag: a plugin may call this from a worker thread, and
	   touching the scene graph off the dispatch thread is how a
	   compositor corrupts itself.  The tick picks it up. */
	g_atomic_int_set(&self->redraw_pending, 1);
}

static void
host_request_panel_refresh(GowlBarHost *host, GowlBarPlugin *plugin)
{
	/* Shipped plugins call this from poll_async and queued work, on a
	   worker thread; the panel state is the compositor thread's. */
	bar_note_panel_refresh(GOWL_MODULE_BAR(host), plugin);
}

static BarItem *
bar_find_item(GowlModuleBar *self, const gchar *plugin_id,
              GowlBarInstance **out_bar)
{
	gint bi;
	guint i;

	if (plugin_id == NULL)
		return NULL;

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];

		for (i = 0; i < bar->items->len; i++) {
			BarItem *item = g_ptr_array_index(bar->items, i);
			const gchar *name;

			if (g_strcmp0(gowl_bar_plugin_get_id(item->plugin),
			              plugin_id) == 0) {
				if (out_bar != NULL)
					*out_bar = bar;
				return item;
			}
			/* Also match on the registry name, so a toast can
			   say `network' without knowing the instance was
			   configured as `network:wlan0'. */
			name = gowl_bar_plugin_get_setting(item->plugin,
			                                   "name");
			if (g_strcmp0(name, plugin_id) == 0) {
				if (out_bar != NULL)
					*out_bar = bar;
				return item;
			}
		}
	}
	return NULL;
}

static void
host_open_panel(GowlBarHost *host, const gchar *plugin_id)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(host);
	GowlBarInstance *bar = NULL;
	BarItem *item;
	GowlMonitor *mon;

	item = bar_find_item(self, plugin_id, &bar);
	if (item == NULL || bar == NULL) {
		g_message("gowl-bar: no bar widget named '%s' to open",
		          (plugin_id != NULL) ? plugin_id : "(null)");
		return;
	}

	if (self->compositor == NULL)
		return;
	mon = gowl_compositor_get_selected_monitor(
		GOWL_COMPOSITOR(self->compositor));
	if (mon == NULL) {
		GList *monitors;

		monitors = gowl_compositor_get_monitors(
			GOWL_COMPOSITOR(self->compositor));
		if (monitors == NULL)
			return;
		mon = GOWL_MONITOR(monitors->data);
	}

	/* The widget must have been laid out for the panel to know where
	   to sit, and it has not been if the bar has never drawn. */
	if (item->slot.width <= 0)
		bar_redraw_all(self);

	bar_panel_open(self, bar, item, mon);
}

static void
host_close_panel(GowlBarHost *host)
{
	bar_panel_close(GOWL_MODULE_BAR(host));
}

/*
 * Does @toast match any pattern in @setting?
 *
 * Patterns are newline- or semicolon-separated extended regexes, tested
 * against the summary and the body.  An unparsable pattern is reported
 * once and then ignored rather than silently matching nothing --- a
 * filter that quietly does nothing is worse than no filter, because it
 * looks like it is working.
 */
static gboolean
bar_notify_matches(GowlModuleBar *self, const GowlBarToast *toast,
                   const gchar *spec, const gchar *what)
{
	g_auto(GStrv) patterns = NULL;
	const gchar *summary, *body;
	gint i;

	if (spec == NULL || *spec == '\0')
		return FALSE;

	summary = gowl_bar_toast_get_summary(toast);
	body    = gowl_bar_toast_get_body(toast);

	patterns = g_strsplit_set(spec, "\n;", -1);
	for (i = 0; patterns[i] != NULL; i++) {
		g_autoptr(GError) error = NULL;
		g_autoptr(GRegex) re = NULL;
		const gchar *pat = g_strstrip(patterns[i]);

		if (*pat == '\0')
			continue;

		re = g_regex_new(pat, G_REGEX_CASELESS, 0, &error);
		if (re == NULL) {
			g_warning("gowl-bar: %s: bad pattern '%s': %s",
			          what, pat, error->message);
			continue;
		}
		if ((summary != NULL
		     && g_regex_match(re, summary, 0, NULL))
		    || (body != NULL && g_regex_match(re, body, 0, NULL)))
			return TRUE;
	}
	return FALSE;
}

/* Do the notification filters drop @toast?  Compositor thread. */
static gboolean
bar_notify_filtered(GowlModuleBar *self, const GowlBarToast *toast)
{
	/*
	 * Discard outright: a notification nobody ever wants to see should
	 * not be shown and should not be kept.  Checked before DND,
	 * because a discarded notification is discarded in both modes.
	 */
	if (bar_notify_matches(self, toast, self->notify_discard,
	                       "notify-discard"))
		return TRUE;

	/*
	 * Do not disturb suppresses the interruption, and the allow list
	 * is what keeps it usable: a mode that hides everything is a mode
	 * people turn off and never turn back on.
	 */
	if (self->notify_dnd
	    && !bar_notify_matches(self, toast, self->notify_dnd_allow,
	                           "notify-dnd-allow"))
		return TRUE;
	return FALSE;
}

/* Filter and push one toast (transfer full).  Compositor thread.
   Returns the toast's id, or 0 when a filter dropped it. */
static guint
bar_notify_push_id(GowlModuleBar *self, GowlBarToast *toast)
{
	if (bar_notify_filtered(self, toast)) {
		gowl_bar_toast_free(toast);
		return 0;
	}
	g_atomic_int_set(&self->redraw_pending, 1);
	return gowl_bar_toast_stack_push(self->toasts, toast);
}

static void
bar_notify_push(GowlModuleBar *self, GowlBarToast *toast)
{
	(void)bar_notify_push_id(self, toast);
}

static void
host_notify(GowlBarHost *host, GowlBarToast *toast)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(host);

	/* From a worker the toast waits in the inbox: the stack is walked
	   by the render and the expiry on the compositor thread, and a
	   push from here raced both (an eviction freeing a toast the
	   render was drawing). */
	if (bar_on_worker) {
		g_mutex_lock(&self->inbox_lock);
		g_ptr_array_add(self->inbox_toasts, toast);
		g_mutex_unlock(&self->inbox_lock);
		g_atomic_int_set(&self->redraw_pending, 1);
		return;
	}
	bar_notify_push(self, toast);
}

static void
host_queue_work(GowlBarHost *host, GowlBarPlugin *plugin,
                GowlBarWorkFunc func, gpointer user_data,
                GDestroyNotify destroy)
{
	bar_queue_work(GOWL_MODULE_BAR(host), plugin, func, user_data,
	               destroy, NULL);
}

static void
host_spawn(GowlBarHost *host, const gchar *cmdline)
{
	(void)host;
	bar_spawn_shell(cmdline);
}

static const gchar *
host_get_state_dir(GowlBarHost *host)
{
	return GOWL_MODULE_BAR(host)->state_dir;
}

/*
 * Change one of the bar's own settings from a plugin panel.
 *
 * Routed through the same gowl_bar_theme_apply_setting() a config pass
 * uses, so a change made from a panel and one made in the config file
 * are indistinguishable -- and then the bar is re-measured, because a
 * scale or font change alters every widget's width and a redraw alone
 * would paint the new size into the old slots.
 *
 * Only `theme-*' is accepted.  A plugin reaching further into the bar's
 * configuration -- rewriting the widget list, moving regions -- is a
 * different and much larger question than "make this text bigger".
 */
static gboolean
host_set_bar_setting(GowlBarHost *host, const gchar *key, const gchar *value)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(host);
	gboolean       applied = FALSE;
	gint           i;

	if (key == NULL || !g_str_has_prefix(key, "theme-"))
		return FALSE;

	for (i = 0; i < GOWL_BAR_POSITION_COUNT; i++) {
		GowlBarInstance *bar = &self->bars[i];

		if (bar->theme == NULL)
			continue;
		if (gowl_bar_theme_apply_setting(bar->theme, key, value))
			applied = TRUE;
	}

	/*
	 * A redraw is enough: bar_layout_slot() re-measures every item on
	 * every render, so the new metrics are picked up on the next frame.
	 * The bar's HEIGHT is its own config key rather than something
	 * derived from the theme, so this cannot invalidate the surface --
	 * and the size check in the per-monitor pass would rebuild it
	 * anyway if it ever did.
	 */
	if (applied)
		host_request_redraw(host);
	return applied;
}

static void
bar_host_iface_init(GowlBarHostInterface *iface)
{
	iface->get_theme             = host_get_theme;
	iface->request_redraw        = host_request_redraw;
	iface->request_panel_refresh = host_request_panel_refresh;
	iface->open_panel            = host_open_panel;
	iface->close_panel           = host_close_panel;
	iface->notify                = host_notify;
	iface->queue_work            = host_queue_work;
	iface->spawn                 = host_spawn;
	iface->get_state_dir         = host_get_state_dir;
	iface->set_bar_setting       = host_set_bar_setting;
}

/* ----------------------------------------------------------------
 * Plugin signals
 * ---------------------------------------------------------------- */

static void
bar_on_plugin_changed(GowlBarPlugin *plugin, gpointer user_data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(user_data);

	(void)plugin;
	g_atomic_int_set(&self->redraw_pending, 1);
}

static void
bar_on_plugin_panel_changed(GowlBarPlugin *plugin, gpointer user_data)
{
	/* Emitted by gowl_bar_plugin_refresh_panel() on whatever thread
	   called it, worker included. */
	bar_note_panel_refresh(GOWL_MODULE_BAR(user_data), plugin);
}

static void
bar_on_toasts_changed(GowlBarToastStack *stack, gpointer user_data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(user_data);

	(void)stack;
	g_atomic_int_set(&self->redraw_pending, 1);
}

/*
 * Take every item whose registry name is in @names off the bars.
 * Returns TRUE when anything went.
 *
 * Only from a point where no caller holds a BarItem: the tick, or a
 * registry signal (which the registry raises from its own calls, never
 * from inside an item walk).
 */
static gboolean
bar_remove_items_named(GowlModuleBar *self, GHashTable *names)
{
	gint bi;
	guint i;
	gboolean removed;

	removed = FALSE;
	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];
		gboolean here = FALSE;

		i = 0;
		while (i < bar->items->len) {
			BarItem *item = g_ptr_array_index(bar->items, i);
			const gchar *item_name;

			item_name = gowl_bar_plugin_get_setting(item->plugin,
			                                        "name");
			if (item_name == NULL ||
			    !g_hash_table_contains(names, item_name)) {
				i++;
				continue;
			}

			if (self->panel.item == item)
				bar_panel_clear_state(self);
			if (bar->anchor == (gint)i)
				bar->anchor = -1;
			else if (bar->anchor > (gint)i)
				bar->anchor--;

			g_ptr_array_remove_index(bar->items, i);
			removed = TRUE;
			here = TRUE;
		}

		/* The tip names its widget by index, and the indices just
		   moved. */
		if (here && self->tip.bar_index == bi)
			bar_tip_hide(self);
		if (here)
			bar->laid_out_for = NULL;
	}

	if (removed)
		g_atomic_int_set(&self->redraw_pending, 1);
	return removed;
}

/* A widget a list asks for whose plugin is not there yet: still being
   compiled, or being swapped for a new build. */
typedef struct {
	GowlBarInstance *bar;
	GowlBarRegion    region;
	gchar           *spec;
	guint64          seq;     /* where it goes, see BarItem.seq */
} BarMissing;

static void
bar_missing_free(gpointer data)
{
	BarMissing *m = data;

	g_free(m->spec);
	g_free(m);
}

static void
bar_missing_note(GowlModuleBar *self, GowlBarInstance *bar,
                 GowlBarRegion region, const gchar *spec, guint64 seq)
{
	BarMissing *m = g_new0(BarMissing, 1);

	m->bar    = bar;
	m->region = region;
	m->spec   = g_strdup(spec);
	m->seq    = seq;
	g_ptr_array_add(self->missing, m);
}

/* Remember where @name's widgets are, so its new build goes there. */
static void
bar_missing_note_items(GowlModuleBar *self, const gchar *name)
{
	gint bi;
	guint i;

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];

		for (i = 0; i < bar->items->len; i++) {
			BarItem *item = g_ptr_array_index(bar->items, i);

			if (item->pushed_owned ||
			    g_strcmp0(gowl_bar_plugin_get_setting(
			                  item->plugin, "name"), name) != 0)
				continue;
			bar_missing_note(self, bar, item->region, item->spec,
			                 item->seq);
		}
	}
}

/* Stop waiting for @spec in @region, or for all of it with NULL: its
   list was replaced, or the widget taken off it. */
static void
bar_missing_drop(GowlModuleBar *self, GowlBarInstance *bar,
                 GowlBarRegion region, const gchar *spec)
{
	guint i = 0;

	while (i < self->missing->len) {
		BarMissing *m = g_ptr_array_index(self->missing, i);

		if (m->bar == bar && m->region == region &&
		    (spec == NULL || strcmp(m->spec, spec) == 0))
			g_ptr_array_remove_index(self->missing, i);
		else
			i++;
	}
}

/* A plugin leaving the registry takes every instance of it with it:
   the vtable those instances call through belongs to the entry being
   dropped. */
static void
bar_on_plugin_unloaded(GowlBarRegistry *registry, const gchar *name,
                       gpointer user_data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(user_data);
	g_autoptr(GHashTable) names = NULL;

	(void)registry;

	if (name == NULL)
		return;
	if (self->replacing)
		bar_missing_note_items(self, name);
	names = g_hash_table_new(g_str_hash, g_str_equal);
	g_hash_table_add(names, (gpointer)name);
	bar_remove_items_named(self, names);
}

/* The name a plugin is quarantined under. */
static const gchar *
bar_plugin_quarantine_name(GowlBarPlugin *plugin)
{
	const gchar *name;

	name = gowl_bar_plugin_get_setting(plugin, "name");
	return (name != NULL) ? name : gowl_bar_plugin_get_id(plugin);
}

/*
 * A call into @plugin faulted (compositor thread).
 *
 * Marked, so nothing calls into it again; quarantined, so a reload does
 * not bring it back; and scheduled to be dropped -- every instance of
 * that plugin goes from the bar at the next tick.  docs/bar.org said
 * the bar "quarantines the plugin, drops it" and it only quarantined:
 * the item stayed, and was polled, measured, drawn and clicked again,
 * each fault another journal rewrite and another toast -- and a fault
 * that unwound out of a plugin holding its own mutex left the next
 * call to that plugin blocked on it forever, on the thread that runs
 * the desktop.
 *
 * The drop is deferred because every caller is in the middle of
 * something that holds the item; the tick holds none.
 */
static void
bar_plugin_fault(GowlModuleBar *self, GowlBarPlugin *plugin,
                 const gchar *reason)
{
	const gchar *name;

	if (plugin == NULL)
		return;
	(void)bar_plugin_state(plugin);	/* made here if it never was */
	bar_plugin_mark_faulted(plugin);
	if (self == NULL)
		return;

	name = bar_plugin_quarantine_name(plugin);
	if (name != NULL &&
	    !gowl_bar_registry_is_quarantined(self->registry, name))
		gowl_bar_registry_quarantine(self->registry, name, reason);

	self->drop_pending = TRUE;
	if (self->tick_timer != NULL)
		wl_event_source_timer_update(self->tick_timer, 1);
}

/*
 * Drop every faulted plugin from the bars (compositor thread, tick).
 * A worker's fault only marks the plugin; it is quarantined here, where
 * the registry may be touched.  Every instance of a faulted plugin's
 * name goes, as the quarantine would refuse to make them again anyway.
 */
static void
bar_drop_faulted(GowlModuleBar *self)
{
	g_autoptr(GHashTable) names = NULL;
	gint bi;
	guint i;

	self->drop_pending = FALSE;
	names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];

		for (i = 0; i < bar->items->len; i++) {
			BarItem *item = g_ptr_array_index(bar->items, i);
			const gchar *name;

			if (!bar_plugin_faulted(item->plugin))
				continue;
			name = bar_plugin_quarantine_name(item->plugin);
			if (name == NULL)
				continue;
			if (!gowl_bar_registry_is_quarantined(self->registry,
			                                      name))
				gowl_bar_registry_quarantine(self->registry,
					name, "it faulted in the background");
			g_hash_table_add(names, g_strdup(name));
		}
	}

	if (g_hash_table_size(names) > 0)
		bar_remove_items_named(self, names);
}

/*
 * The inbox: what a worker asked of the host, taken on the compositor
 * thread.
 */

/* Queue (worker) or apply (compositor thread) a panel refresh for
   @plugin.  The pointer is only compared, never followed: a plugin
   that has gone and been replaced at the same address costs one
   needless rebuild. */
static void
bar_note_panel_refresh(GowlModuleBar *self, GowlBarPlugin *plugin)
{
	if (bar_on_worker) {
		g_mutex_lock(&self->inbox_lock);
		g_ptr_array_add(self->inbox_refresh, plugin);
		g_mutex_unlock(&self->inbox_lock);
		g_atomic_int_set(&self->redraw_pending, 1);
		return;
	}

	if (self->panel.item == NULL || self->panel.item->plugin != plugin)
		return;
	g_atomic_int_set(&self->redraw_pending, 1);
	g_free(self->panel.dirty_signature);
	self->panel.dirty_signature = g_strdup("refresh");
}

static void bar_notify_push(GowlModuleBar *self, GowlBarToast *toast);

/* Take everything workers queued.  Compositor thread. */
static void
bar_drain_inbox(GowlModuleBar *self)
{
	g_autoptr(GPtrArray) toasts = NULL;
	g_autoptr(GPtrArray) refresh = NULL;
	guint i;

	g_mutex_lock(&self->inbox_lock);
	if (self->inbox_toasts->len > 0) {
		toasts = self->inbox_toasts;
		self->inbox_toasts = g_ptr_array_new_with_free_func(
			(GDestroyNotify)gowl_bar_toast_free);
	}
	if (self->inbox_refresh->len > 0) {
		refresh = self->inbox_refresh;
		self->inbox_refresh = g_ptr_array_new();
	}
	g_mutex_unlock(&self->inbox_lock);

	if (refresh != NULL && self->panel.item != NULL) {
		for (i = 0; i < refresh->len; i++) {
			if (g_ptr_array_index(refresh, i) ==
			    (gpointer)self->panel.item->plugin) {
				g_free(self->panel.dirty_signature);
				self->panel.dirty_signature =
					g_strdup("refresh");
				break;
			}
		}
	}

	if (toasts != NULL) {
		/* Ownership moves to the stack (or the filter frees it). */
		while (toasts->len > 0)
			bar_notify_push(self,
				g_ptr_array_steal_index(toasts, 0));
	}
}

/* Raised from a load, a poll or a panel action -- every one of which
   runs on a thread that owns the compositor -- so the overlay can be
   rebuilt here rather than waiting up to a tick.  A plugin-crash notice
   that appears five seconds later has already been overtaken by the
   user wondering what happened. */
static void
bar_on_plugin_failed(GowlBarRegistry *registry, const gchar *name,
                     const gchar *message, gpointer user_data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(user_data);
	GowlBarToast *toast;
	g_autofree gchar *summary = NULL;

	(void)registry;

	summary = g_strdup_printf("Bar plugin '%s' held back",
	                          (name != NULL) ? name : "(unknown)");
	toast = gowl_bar_toast_new(summary, message);
	gowl_bar_toast_set_urgency(toast, GOWL_BAR_TOAST_CRITICAL);
	gowl_bar_toast_set_icon(toast, "\xef\x81\xb1");   /* U+F071 warning */
	gowl_bar_toast_set_app(toast, "gowl bar");
	gowl_bar_toast_set_hint(toast,
		"Click to dismiss. Clear it with: gowl bar-plugin-clear "
		"<name>");
	gowl_bar_toast_stack_push(self->toasts, toast);
	g_atomic_int_set(&self->redraw_pending, 1);
	bar_toast_render(self);
}

/* ----------------------------------------------------------------
 * Configuration
 * ---------------------------------------------------------------- */

static gboolean
bar_parse_bool(const gchar *value, gboolean fallback)
{
	if (value == NULL)
		return fallback;
	if (g_ascii_strcasecmp(value, "true") == 0 ||
	    g_ascii_strcasecmp(value, "t") == 0 ||
	    g_ascii_strcasecmp(value, "1") == 0 ||
	    g_ascii_strcasecmp(value, "yes") == 0 ||
	    g_ascii_strcasecmp(value, "on") == 0)
		return TRUE;
	if (g_ascii_strcasecmp(value, "false") == 0 ||
	    g_ascii_strcasecmp(value, "nil") == 0 ||
	    g_ascii_strcasecmp(value, "0") == 0 ||
	    g_ascii_strcasecmp(value, "no") == 0 ||
	    g_ascii_strcasecmp(value, "off") == 0)
		return FALSE;
	return fallback;
}

/* Remember a `<widget>.<key>' setting for widgets added later. */
static void
bar_remember_widget_setting(GowlBarInstance *bar, const gchar *target,
                            const gchar *key, const gchar *value)
{
	GHashTable *keys;

	if (bar->widget_settings == NULL || target == NULL || key == NULL)
		return;
	keys = g_hash_table_lookup(bar->widget_settings, target);
	if (keys == NULL) {
		keys = g_hash_table_new_full(g_str_hash, g_str_equal,
		                             g_free, g_free);
		g_hash_table_insert(bar->widget_settings, g_strdup(target),
		                    keys);
	}
	g_hash_table_insert(keys, g_strdup(key),
	                    g_strdup((value != NULL) ? value : ""));
}

/* Hand a new widget whatever was remembered for its name, then for its
   whole spec, so `disk:/var.color' beats `disk.color'. */
static void
bar_apply_remembered_settings(GowlBarInstance *bar, GowlBarPlugin *plugin,
                              const gchar *spec)
{
	const gchar *targets[2];
	guint t;

	if (bar->widget_settings == NULL)
		return;
	targets[0] = gowl_bar_plugin_get_setting(plugin, "name");
	targets[1] = spec;
	for (t = 0; t < G_N_ELEMENTS(targets); t++) {
		GHashTable *keys;
		GHashTableIter iter;
		gpointer k, v;

		if (targets[t] == NULL ||
		    (t == 1 && g_strcmp0(targets[0], targets[1]) == 0))
			continue;
		keys = g_hash_table_lookup(bar->widget_settings, targets[t]);
		if (keys == NULL)
			continue;
		g_hash_table_iter_init(&iter, keys);
		while (g_hash_table_iter_next(&iter, &k, &v))
			gowl_bar_plugin_set_setting(plugin, (const gchar *)k,
			                            (const gchar *)v);
	}
}

/* Make one widget from its spec, running and in no list yet.  NULL with
   @unknown set when there is no such plugin; any other failure is said
   here. */
static BarItem *
bar_make_item(GowlModuleBar *self, GowlBarInstance *bar, const gchar *spec,
              GowlBarRegion region, gboolean *unknown)
{
	g_autoptr(GError) error = NULL;
	GowlBarPlugin *plugin;

	*unknown = FALSE;
	plugin = gowl_bar_registry_instantiate(self->registry, spec, &error);
	if (plugin == NULL) {
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
			*unknown = TRUE;
		else
			g_warning("gowl-bar: cannot add widget '%s': %s",
			          spec, error->message);
		return NULL;
	}

	gowl_bar_plugin_set_host(plugin, GOWL_BAR_HOST(self));
	bar_apply_remembered_settings(bar, plugin, spec);
	bar_plugin_configure_guarded(self, plugin, NULL);

	if (!bar_plugin_activate_guarded(self, plugin, &error)) {
		g_warning("gowl-bar: widget '%s' declined to run: %s", spec,
		          (error != NULL) ? error->message : "no reason given");
		gowl_bar_plugin_set_host(plugin, NULL);
		g_object_unref(plugin);
		return NULL;
	}

	return bar_item_new(self, plugin, spec, region);
}

static void
bar_warn_unknown(const gchar *spec)
{
	g_warning("gowl-bar: cannot add widget '%s': no bar plugin of that "
	          "name", spec);
}

/* Instantiate one widget spec into @bar's item list. */
static void
bar_add_item(GowlModuleBar *self, GowlBarInstance *bar, const gchar *spec,
             GowlBarRegion region)
{
	BarItem *item;
	gboolean unknown;

	if (spec == NULL || spec[0] == '\0')
		return;

	item = bar_make_item(self, bar, spec, region, &unknown);
	if (item != NULL)
		g_ptr_array_add(bar->items, item);
	else if (unknown && self->builds_pending > 0)
		bar_missing_note(self, bar, region, spec, self->next_seq++);
	else if (unknown)
		bar_warn_unknown(spec);
}

/* Replace one region's items, keeping the other two intact.  A config
   that sets only `widgets-right' must not blank the left. */
static void
bar_set_region(GowlModuleBar *self, GowlBarInstance *bar,
               GowlBarRegion region, const gchar *spec_list)
{
	g_auto(GStrv) parts = NULL;
	GPtrArray *next;
	guint i;

	next = g_ptr_array_new_with_free_func(bar_item_free);
	bar_missing_drop(self, bar, region, NULL);

	for (i = 0; i < bar->items->len; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);

		/* A pushed slot is not part of any widget list, so replacing
		   a list does not take it: it would vanish on every
		   configuration reload and its owner would never know. */
		if (item->region != region || item->pushed_owned) {
			g_ptr_array_add(next, item);
			continue;
		}
		if (self->panel.item == item)
			bar_panel_clear_state(self);
		bar_item_free(item);
	}

	/* The survivors now belong to `next'; clearing the old array's
	   free function is what stops it freeing them a second time on
	   the way out. */
	g_ptr_array_set_free_func(bar->items, NULL);
	g_ptr_array_free(bar->items, TRUE);
	bar->items = next;

	if (spec_list != NULL) {
		parts = g_strsplit_set(spec_list, " \t", -1);
		for (i = 0; parts[i] != NULL; i++) {
			if (parts[i][0] == '\0')
				continue;
			bar_add_item(self, bar, parts[i], region);
		}
	}

	bar->anchor = -1;
}

/*
 * Put widgets into a region without disturbing what is already there.
 *
 * A region is otherwise configured wholesale, which makes "and also
 * show me this one widget" cost whatever else was in that region ---
 * the system tray took the entire bottom bar that way.  Appended in the
 * order given, after everything already in the region.
 */
static void
bar_region_add(GowlModuleBar *self, GowlBarInstance *bar,
               GowlBarRegion region, const gchar *spec_list)
{
	g_auto(GStrv) parts = NULL;
	guint i;

	if (spec_list == NULL)
		return;

	parts = g_strsplit_set(spec_list, " \t", -1);
	for (i = 0; parts[i] != NULL; i++) {
		if (parts[i][0] == '\0')
			continue;
		bar_add_item(self, bar, parts[i], region);
	}

	/* The items moved, so the anchor's index did too. */
	bar->anchor = -1;
}

/*
 * Take named widgets out of a region, leaving the rest of it alone.
 *
 * The counterpart to bar_region_add(), and what makes moving one widget
 * between regions possible at all: take it out of the one it is in, put
 * it in the one you want.  Matched on the WHOLE spec, so `disk' does not
 * remove `disk:/var' --- a widget's parameter is part of which widget it
 * is, and a rule that guessed would be the wrong one exactly when two
 * disks are on the bar.  A name that is not there is not an error.
 */
static void
bar_region_remove(GowlModuleBar *self, GowlBarInstance *bar,
                  GowlBarRegion region, const gchar *spec_list)
{
	g_auto(GStrv) parts = NULL;
	GPtrArray *next;
	guint i;

	if (spec_list == NULL)
		return;

	parts = g_strsplit_set(spec_list, " \t", -1);
	next = g_ptr_array_new_with_free_func(bar_item_free);
	for (i = 0; parts[i] != NULL; i++) {
		if (parts[i][0] != '\0')
			bar_missing_drop(self, bar, region, parts[i]);
	}

	for (i = 0; i < bar->items->len; i++) {
		BarItem  *item = g_ptr_array_index(bar->items, i);
		gboolean  drop = FALSE;
		guint     j;

		/* A pushed slot goes by `bar-slot-remove', which also tells
		   the table; taken out here it would only be put back. */
		if (item->region == region && !item->pushed_owned) {
			for (j = 0; parts[j] != NULL; j++) {
				if (parts[j][0] == '\0')
					continue;
				if (g_strcmp0(parts[j], item->spec) == 0) {
					drop = TRUE;
					break;
				}
			}
		}
		if (!drop) {
			g_ptr_array_add(next, item);
			continue;
		}
		/* An open dropdown belongs to the item it came from. */
		if (self->panel.item == item)
			bar_panel_clear_state(self);
		bar_item_free(item);
	}

	/* The survivors belong to `next' now; clearing the old array's
	   free function is what stops it freeing them a second time. */
	g_ptr_array_set_free_func(bar->items, NULL);
	g_ptr_array_free(bar->items, TRUE);
	bar->items = next;

	bar->anchor = -1;
}

static void bar_resolve_anchor(GowlBarInstance *bar);

/* Put in the widgets that were waiting for a plugin and can have it
   now, each where its list has it.  With no more builds to wait for,
   the rest are not coming. */
static void
bar_missing_fill(GowlModuleBar *self)
{
	guint i = 0;

	while (i < self->missing->len) {
		BarMissing *m = g_ptr_array_index(self->missing, i);
		BarItem *item;
		gboolean unknown;
		guint at;

		item = bar_make_item(self, m->bar, m->spec, m->region,
		                     &unknown);
		if (item == NULL && unknown && self->builds_pending > 0) {
			i++;
			continue;
		}
		if (item == NULL && unknown)
			bar_warn_unknown(m->spec);
		if (item != NULL) {
			item->seq = m->seq;
			for (at = 0; at < m->bar->items->len; at++) {
				BarItem *other;

				other = g_ptr_array_index(m->bar->items, at);
				if (other->region == item->region &&
				    other->seq > item->seq)
					break;
			}
			g_ptr_array_insert(m->bar->items, (gint)at, item);

			/* Indices moved under the anchor and the tooltip */
			bar_resolve_anchor(m->bar);
			bar_tip_hide(self);
			m->bar->laid_out_for = NULL;
		}
		g_ptr_array_remove_index(self->missing, i);
	}
}

/* One plugin file on its way in. */
typedef struct {
	GowlBarRegistry *registry;   /* borrowed: the module waits for the
	                                pool before it lets go of it */
	gchar           *path;
	gchar           *name;       /* what it replaces, or NULL */
	gchar           *so_path;    /* the result, or @error */
	GError          *error;
} BarBuild;

static void
bar_build_free(gpointer data)
{
	BarBuild *b = data;

	g_free(b->path);
	g_free(b->name);
	g_free(b->so_path);
	g_clear_error(&b->error);
	g_free(b);
}

/* The build thread: compiles, and touches nothing else of the bar's. */
static void
bar_build_run(gpointer data, gpointer user_data)
{
	GowlModuleBar *self = user_data;
	BarBuild *b = data;

	b->so_path = gowl_bar_registry_build_file(b->registry, b->path,
	                                          &b->error);
	g_mutex_lock(&self->inbox_lock);
	g_ptr_array_add(self->inbox_builds, b);
	g_mutex_unlock(&self->inbox_lock);
}

/* Register a built plugin, new or (@name) in place of the one there. */
static gboolean
bar_plugin_take(GowlModuleBar *self, const gchar *path, const gchar *name,
                const gchar *so_path, GError **error)
{
	gboolean ok;

	self->replacing = TRUE;
	ok = (name != NULL)
		? gowl_bar_registry_reload_built(self->registry, name,
		                                 so_path, error)
		: gowl_bar_registry_load_built(self->registry, path,
		                               so_path, error);
	self->replacing = FALSE;
	bar_missing_fill(self);
	return ok;
}

/* How long a finished build may wait to be noticed */
#define BAR_BUILD_POLL_MS (50)

/* Take what the build thread has finished (compositor thread). */
static int
bar_build_poll(void *data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(data);
	gboolean any = FALSE;

	for (;;) {
		g_autoptr(GError) error = NULL;
		BarBuild *b = NULL;

		g_mutex_lock(&self->inbox_lock);
		if (self->inbox_builds->len > 0)
			b = g_ptr_array_steal_index(self->inbox_builds, 0);
		g_mutex_unlock(&self->inbox_lock);
		if (b == NULL)
			break;

		any = TRUE;
		self->builds_pending--;
		if (b->so_path == NULL) {
			g_autofree gchar *base = NULL;

			base = g_path_get_basename(b->path);
			g_warning("gowl-bar: could not build '%s': %s",
			          b->path, b->error->message);
			bar_on_plugin_failed(self->registry, base,
			                     b->error->message, self);
			bar_missing_fill(self);
		} else if (bar_plugin_take(self, b->path, b->name, b->so_path,
		                           &error)) {
			g_message("gowl-bar: %s plugin %s",
			          b->name != NULL ? "reloaded" : "loaded",
			          b->path);
		} else {
			g_warning("gowl-bar: could not load '%s': %s",
			          b->path, error->message);
		}
		bar_build_free(b);
	}
	if (any)
		bar_redraw_all(self);
	if (self->builds_pending > 0 && self->build_timer != NULL)
		wl_event_source_timer_update(self->build_timer,
		                             BAR_BUILD_POLL_MS);
	return 0;
}

/*
 * Load a plugin file, or with @name reload that plugin from it.
 *
 * A `.c' is built first, on the build thread, and comes in when it is
 * done: @later is set and the answer is TRUE.  So does a `.so' named
 * after one, or the later of two files with one plugin name would no
 * longer be the one that has it.
 */
static gboolean
bar_plugin_load(GowlModuleBar *self, const gchar *path, const gchar *name,
                gboolean *later, GError **error)
{
	BarBuild *b;

	*later = g_str_has_suffix(path, ".c") || self->builds_pending > 0;
	if (!*later)
		return bar_plugin_take(self, path, name, path, error);

	b = g_new0(BarBuild, 1);
	b->registry = self->registry;
	b->path     = g_strdup(path);
	b->name     = g_strdup(name);
	self->builds_pending++;
	/* Pushed even when it says it could not start its thread: that is
	   a warning about the thread, and the work is queued */
	g_thread_pool_push(self->build_pool, b, NULL);
	if (self->build_timer != NULL)
		wl_event_source_timer_update(self->build_timer,
		                             BAR_BUILD_POLL_MS);
	return TRUE;
}

/* Resolve the configured anchor name to an index in the current item
   list.  Re-run after any change to the items, since the index moves. */
static void
bar_resolve_anchor(GowlBarInstance *bar)
{
	guint i;

	bar->anchor = -1;
	if (bar->anchor_id == NULL)
		return;

	for (i = 0; i < bar->items->len; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);
		const gchar *name;

		if (item->region != GOWL_BAR_REGION_CENTER)
			continue;
		if (g_strcmp0(item->spec, bar->anchor_id) == 0) {
			bar->anchor = (gint)i;
			return;
		}
		name = gowl_bar_plugin_get_setting(item->plugin, "name");
		if (g_strcmp0(name, bar->anchor_id) == 0) {
			bar->anchor = (gint)i;
			return;
		}
	}
}

/* ----------------------------------------------------------------
 * Slots
 * ---------------------------------------------------------------- */

/*
 * Bar items whose content is pushed from outside (bar-slots.h is the
 * model; bar-plugins-slots.c the widget).  What is here is the part
 * that needs the bars: putting a slot's item where it asked to be,
 * keeping it there across configuration, and taking it away.
 *
 * Two kinds of item can show a slot, told apart by BarItem.pushed_owned:
 *
 *  - one this code made, because `bar-slot-set' named a bar, a region
 *    and an order.  It is not in any widget list, so bar_set_region()
 *    and bar_region_remove() leave it alone and only `bar-slot-remove'
 *    (or its owner's `bar-slot-clear', or its time-to-live) removes it;
 *
 *  - a `slot:ID' the user wrote into a widget list.  That one sits
 *    exactly where the list put it, between the neighbours the user
 *    chose, and a push to ID fills it.  The list owns its place and
 *    its life; removing the slot only empties it.
 *
 * Under cmacs every function here runs with the gowl lock held, on
 * whichever thread took it; none of them blocks and none reaches Lisp.
 */

#define BAR_SLOT_SPEC_PREFIX "slot:"

static GowlBarInstance *
bar_slot_bar(GowlModuleBar *self, const BarSlot *slot)
{
	return &self->bars[(slot->bar == 1) ? GOWL_BAR_POSITION_BOTTOM
	                                    : GOWL_BAR_POSITION_TOP];
}

/* Which bar holds @item, or NULL. */
static GowlBarInstance *
bar_item_bar(GowlModuleBar *self, BarItem *item)
{
	gint bi;

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		if (g_ptr_array_find(self->bars[bi].items, item, NULL))
			return &self->bars[bi];
	}
	return NULL;
}

/*
 * Write a slot's content into the plugin that shows it.
 *
 * The same two calls bar_forward_setting() makes for a
 * `<widget>.<key>' setting -- store, then configure -- so a slot is
 * pushed along the path every pushed setting has always taken.  A NULL
 * value unsets the key.
 */
static void
bar_slot_apply_to(GowlModuleBar *self, GowlBarPlugin *plugin,
                  const BarSlot *slot)
{
	gowl_bar_plugin_set_setting(plugin, "text", slot->text);
	gowl_bar_plugin_set_setting(plugin, "icon", slot->icon);
	gowl_bar_plugin_set_setting(plugin, "role", slot->role);
	gowl_bar_plugin_set_setting(plugin, "tooltip", slot->tooltip);
	gowl_bar_plugin_set_setting(plugin, "urgency",
	                            bar_slot_urgency_name(slot->urgency));
	gowl_bar_plugin_set_setting(plugin, "output", slot->output);
	gowl_bar_plugin_set_setting(plugin, "click",
	                            slot->click ? "true" : "false");
	gowl_bar_plugin_set_setting(plugin, "owner", slot->owner);
	bar_plugin_configure_guarded(self, plugin, NULL);
}

/* Empty a `slot:ID' the user placed, when its slot is removed: it
   measures to nothing and waits for the next push. */
static void
bar_slot_blank(GowlModuleBar *self, GowlBarPlugin *plugin)
{
	gowl_bar_plugin_set_setting(plugin, "text", NULL);
	gowl_bar_plugin_set_setting(plugin, "icon", NULL);
	gowl_bar_plugin_set_setting(plugin, "role", NULL);
	gowl_bar_plugin_set_setting(plugin, "tooltip", NULL);
	gowl_bar_plugin_set_setting(plugin, "urgency", NULL);
	gowl_bar_plugin_set_setting(plugin, "output", NULL);
	gowl_bar_plugin_set_setting(plugin, "click", NULL);
	gowl_bar_plugin_set_setting(plugin, "owner", NULL);
	bar_plugin_configure_guarded(self, plugin, NULL);
}

/* Take @item off whichever bar holds it and free it.  bar_item_free()
   cuts the slot's link, so the slot is left unplaced, not dangling. */
static void
bar_slot_item_remove(GowlModuleBar *self, BarItem *item)
{
	GowlBarInstance *bar;

	bar = bar_item_bar(self, item);
	if (bar == NULL)
		return;

	if (self->panel.item == item)
		bar_panel_clear_state(self);
	/* The tooltip remembers an item by its index, which is about to
	   name something else. */
	bar_tip_hide(self);

	g_ptr_array_remove(bar->items, item);
	bar_resolve_anchor(bar);
}

/*
 * Put @bar's items in the order slots ask for.
 *
 * Within each region: the slots this code made whose order is negative,
 * by order; then every other item exactly as it was; then the slots
 * whose order is zero or more, by order.  Equal orders keep creation
 * order.  The region's own widgets are never moved relative to each
 * other, which is what lets a slot be added to a bar somebody else
 * configured.
 *
 * In the right region "before" means nearer the screen edge, as it does
 * in `widgets-right': that list reads outward from the edge.
 */
static void
bar_slots_arrange(GowlModuleBar *self, GowlBarInstance *bar)
{
	GPtrArray *next;
	gint       region, pass;
	guint      i;
	gboolean   any;

	/* Nothing of ours on this bar: its order is the user's, as given. */
	any = FALSE;
	for (i = 0; i < bar->items->len && !any; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);

		any = (item->pushed_owned && item->pushed != NULL);
	}
	if (!any)
		return;

	next = g_ptr_array_new();

	for (region = 0; region < GOWL_BAR_REGION_COUNT; region++) {
		for (pass = 0; pass < 3; pass++) {
			guint first = next->len;
			guint a, b;

			for (i = 0; i < bar->items->len; i++) {
				BarItem  *item = g_ptr_array_index(bar->items, i);
				gboolean  placed_here;

				if ((gint)item->region != region)
					continue;
				placed_here = (item->pushed_owned &&
				               item->pushed != NULL);
				if (pass == 1) {
					if (placed_here)
						continue;
				} else {
					if (!placed_here)
						continue;
					if ((item->pushed->order < 0) != (pass == 0))
						continue;
				}
				g_ptr_array_add(next, item);
			}

			if (pass == 1)
				continue;

			/* An insertion sort over the handful just added: it
			   is stable, and there are at most BAR_SLOTS_MAX. */
			for (a = first + 1; a < next->len; a++) {
				BarItem *moving = g_ptr_array_index(next, a);

				b = a;
				while (b > first) {
					BarItem *before;

					before = g_ptr_array_index(next, b - 1);
					if (bar_slot_compare(before->pushed,
					                     moving->pushed) <= 0)
						break;
					next->pdata[b] = before;
					b--;
				}
				next->pdata[b] = moving;
			}
		}
	}

	/*
	 * Already in order -- the usual case, since this runs after every
	 * configuration -- or, impossibly, an item that fell in no region:
	 * leave the bar exactly as it is.  Doing the swap anyway would
	 * hide the tooltip on every setting pushed to any widget.
	 */
	if (next->len != bar->items->len ||
	    memcmp(next->pdata, bar->items->pdata,
	           next->len * sizeof(gpointer)) == 0) {
		g_ptr_array_free(next, TRUE);
		return;
	}

	/* Every item moved across; the old array must not free them. */
	g_ptr_array_set_free_func(bar->items, NULL);
	g_ptr_array_free(bar->items, TRUE);
	g_ptr_array_set_free_func(next, bar_item_free);
	bar->items = next;

	/* Indices changed under the anchor and under the tooltip. */
	bar_resolve_anchor(bar);
	bar_tip_hide(self);
}

/* Make an item for @slot on the bar it asked for.  Appended; the caller
   arranges.  NULL when the `slot' plugin cannot be had -- unloaded, or
   held back after a fault -- which is said once, not on every push. */
static BarItem *
bar_slot_item_create(GowlModuleBar *self, BarSlot *slot)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *spec = NULL;
	GowlBarInstance *bar;
	GowlBarPlugin *plugin;
	BarItem *item;

	bar  = bar_slot_bar(self, slot);
	spec = g_strconcat(BAR_SLOT_SPEC_PREFIX, slot->id, NULL);

	plugin = gowl_bar_registry_instantiate(self->registry, spec, &error);
	if (plugin == NULL) {
		if (!self->slot_plugin_warned) {
			self->slot_plugin_warned = TRUE;
			g_warning("gowl-bar: bar slots cannot be shown: %s",
			          error->message);
		}
		return NULL;
	}
	self->slot_plugin_warned = FALSE;

	gowl_bar_plugin_set_host(plugin, GOWL_BAR_HOST(self));
	bar_slot_apply_to(self, plugin, slot);

	if (!bar_plugin_activate_guarded(self, plugin, &error)) {
		g_warning("gowl-bar: slot '%s' declined to run: %s", slot->id,
		          (error != NULL) ? error->message : "no reason given");
		gowl_bar_plugin_set_host(plugin, NULL);
		g_object_unref(plugin);
		return NULL;
	}

	item = bar_item_new(self, plugin, spec, slot->region);
	item->pushed       = slot;
	item->pushed_owned = TRUE;
	slot->item       = item;
	g_ptr_array_add(bar->items, item);
	return item;
}

/*
 * Give one `slot:ID' the user placed to the slot of that id, if there
 * is one and nothing the user placed is showing it yet.  An item this
 * code made for the slot gives way: the user's list says where it goes.
 *
 * One at a time, because taking the old item away shifts the array
 * being walked.
 *
 * Returns: %TRUE when an item was adopted
 */
static gboolean
bar_slots_adopt_one(GowlModuleBar *self)
{
	gint  bi;
	guint i;

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];

		for (i = 0; i < bar->items->len; i++) {
			BarItem *item = g_ptr_array_index(bar->items, i);
			BarSlot *slot;

			if (item->pushed != NULL ||
			    !g_str_has_prefix(item->spec, BAR_SLOT_SPEC_PREFIX))
				continue;
			slot = bar_slot_store_lookup(self->slots,
				item->spec + strlen(BAR_SLOT_SPEC_PREFIX));
			if (slot == NULL)
				continue;
			if (slot->item != NULL) {
				BarItem *old = slot->item;

				/* Listed twice: the first one has it. */
				if (!old->pushed_owned)
					continue;
				bar_slot_item_remove(self, old);
			}

			item->pushed       = slot;
			item->pushed_owned = FALSE;
			slot->item       = item;
			bar_slot_apply_to(self, item->plugin, slot);
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * Make the bars agree with the table: every slot shown by exactly one
 * item.  Run after anything that can add or drop items behind the
 * table's back -- a configuration (which may have listed a `slot:ID',
 * or rebuilt the region one was listed in) and a set.
 *
 * With every slot already placed and in order this is a pass or two
 * over the items and one over the slots, comparing pointers.
 */
static void
bar_slots_sync(GowlModuleBar *self)
{
	g_autoptr(GPtrArray) list = NULL;
	gint     bi;
	guint    i;

	if (self->slots == NULL || bar_slot_store_size(self->slots) == 0)
		return;

	while (bar_slots_adopt_one(self))
		;

	list = bar_slot_store_list(self->slots);
	for (i = 0; i < list->len; i++) {
		BarSlot *slot = g_ptr_array_index(list, i);

		if (slot->item == NULL)
			bar_slot_item_create(self, slot);
	}

	/* Both bars, every time: a region rebuilt by a configuration put
	   its new widgets after the slots that survived it, and a slot
	   whose order is zero or more belongs after them.  A bar already
	   in order is left untouched. */
	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++)
		bar_slots_arrange(self, &self->bars[bi]);
}

/* Repaint after a slot changed.  Direct, not the pending flag: a push
   arrives on a thread that owns the compositor, exactly as a
   configuration does, and a count that updates up to five seconds late
   is not a status. */
static void
bar_slots_redraw(GowlModuleBar *self)
{
	if (self->compositor != NULL)
		bar_redraw_all(self);
}

/**
 * bar_slot_set:
 * @self: the module
 * @params: the request (see bar_slot_store_set())
 * @out_created: (out) (optional): whether the slot is new
 * @error: return location for a #GError
 *
 * Creates or updates one slot and shows the result.
 *
 * Updating what an existing slot SAYS is a hash lookup, eight settings
 * and a repaint.  Only a slot that is new, or that asked to move, costs
 * a pass over its bar's items.
 *
 * Returns: (transfer none) (nullable): the slot, or %NULL with @error
 */
static BarSlot *
bar_slot_set(GowlModuleBar *self, JsonObject *params, gboolean *out_created,
             GError **error)
{
	BarSlot  *slot;
	BarItem  *item;
	gboolean  created = FALSE;
	gboolean  moved = FALSE;

	slot = bar_slot_store_set(self->slots, params, g_get_monotonic_time(),
	                          &created, &moved, error);
	if (slot == NULL)
		return NULL;

	/* A slot the user's list placed stays where the list put it; one
	   this code placed follows its bar, region and order. */
	item = slot->item;
	if (item != NULL && moved && item->pushed_owned) {
		GowlBarInstance *want = bar_slot_bar(self, slot);

		if (bar_item_bar(self, item) != want) {
			/* Another bar is another array: remove, and let the
			   sync below make it again where it belongs. */
			bar_slot_item_remove(self, item);
		} else {
			item->region = slot->region;
			bar_slots_arrange(self, want);
		}
	}

	if (slot->item != NULL)
		bar_slot_apply_to(self, ((BarItem *)slot->item)->plugin,
		                  slot);
	else
		bar_slots_sync(self);

	bar_slots_redraw(self);

	if (out_created != NULL)
		*out_created = created;
	return slot;
}

/* Take @slot off its bar and out of the table.  No repaint. */
static void
bar_slot_drop(GowlModuleBar *self, BarSlot *slot)
{
	g_autofree gchar *id = NULL;
	BarItem *item = slot->item;

	if (item != NULL) {
		if (item->pushed_owned) {
			bar_slot_item_remove(self, item);
		} else {
			item->pushed = NULL;
			slot->item = NULL;
			bar_slot_blank(self, item->plugin);
		}
	}

	/* The table's key is the slot's own id, which the removal frees. */
	id = g_strdup(slot->id);
	bar_slot_store_remove(self->slots, id);
}

/**
 * bar_slot_remove:
 * @self: the module
 * @id: (nullable): the slot
 * @owner: (nullable): when given and not empty, the slot must be this
 *   owner's
 * @error: return location for a #GError
 *
 * Removes one slot.  Without @owner anything may be removed: that is
 * the user at a shell, who outranks every pusher.
 *
 * Returns: %TRUE if it was removed
 */
static gboolean
bar_slot_remove(GowlModuleBar *self, const gchar *id, const gchar *owner,
                GError **error)
{
	BarSlot *slot;

	slot = bar_slot_store_lookup(self->slots, id);
	if (slot == NULL) {
		g_set_error(error, GOWL_IPC_ERROR, GOWL_IPC_ERROR_NOT_FOUND,
		            "no bar slot named `%s'", (id != NULL) ? id : "");
		return FALSE;
	}
	if (owner != NULL && owner[0] != '\0' &&
	    strcmp(slot->owner, owner) != 0) {
		g_set_error(error, GOWL_IPC_ERROR, GOWL_IPC_ERROR_REFUSED,
		            "slot `%s' is not `%s's", slot->id, owner);
		return FALSE;
	}

	bar_slot_drop(self, slot);
	bar_slots_redraw(self);
	return TRUE;
}

/**
 * bar_slots_remove_matching:
 * @self: the module
 * @owner: (nullable): only this owner's slots, or %NULL for anyone's
 * @expired_at: only slots due at this monotonic time, or 0 for any
 *
 * Removes every slot that matches: an owner clearing up after itself,
 * or the tick retiring slots whose owner stopped pushing.
 *
 * Returns: how many were removed
 */
static guint
bar_slots_remove_matching(GowlModuleBar *self, const gchar *owner,
                          gint64 expired_at)
{
	g_autoptr(GPtrArray) ids = NULL;
	guint i, removed;

	if (self->slots == NULL || bar_slot_store_size(self->slots) == 0)
		return 0;

	ids = bar_slot_store_select(self->slots, owner, expired_at);
	removed = 0;
	for (i = 0; i < ids->len; i++) {
		BarSlot *slot;

		slot = bar_slot_store_lookup(self->slots,
		                             g_ptr_array_index(ids, i));
		if (slot == NULL)
			continue;
		bar_slot_drop(self, slot);
		removed++;
	}
	if (removed > 0)
		bar_slots_redraw(self);
	return removed;
}

/* --- The same four operations, as JSON-RPC methods ----------------- */

static JsonNode *
bar_rpc_slot_set(GowlIpc *ipc, const GowlIpcCaller *caller,
                 JsonObject *params, gpointer data, GError **error)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(data);
	BarSlot  *slot;
	JsonNode *node;
	gboolean  created = FALSE;

	(void)ipc;
	(void)caller;

	slot = bar_slot_set(self, params, &created, error);
	if (slot == NULL)
		return NULL;
	node = bar_slot_to_json(slot);
	json_object_set_boolean_member(json_node_get_object(node), "created",
	                               created);
	return node;
}

static JsonNode *
bar_rpc_slot_remove(GowlIpc *ipc, const GowlIpcCaller *caller,
                    JsonObject *params, gpointer data, GError **error)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(data);
	const gchar *owner = NULL;
	JsonNode *node;

	(void)ipc;
	(void)caller;

	if (json_object_has_member(params, "owner"))
		owner = json_object_get_string_member(params, "owner");
	if (!bar_slot_remove(self,
	                     json_object_get_string_member(params, "id"),
	                     owner, error))
		return NULL;

	node = json_node_new(JSON_NODE_VALUE);
	json_node_set_boolean(node, TRUE);
	return node;
}

static JsonNode *
bar_rpc_slot_clear(GowlIpc *ipc, const GowlIpcCaller *caller,
                   JsonObject *params, gpointer data, GError **error)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(data);
	const gchar *owner = NULL;
	gboolean all = FALSE;
	JsonNode *node;

	(void)ipc;
	(void)caller;

	if (json_object_has_member(params, "owner"))
		owner = json_object_get_string_member(params, "owner");
	if (json_object_has_member(params, "all"))
		all = json_object_get_boolean_member(params, "all");

	/* "Everything" has to be asked for by name.  A missing owner that
	   meant all of them would turn one forgotten parameter into an
	   empty bar. */
	if (!all && owner == NULL) {
		g_set_error(error, GOWL_IPC_ERROR, GOWL_IPC_ERROR_INVALID_PARAMS,
		            "name an `owner', or pass `all': true");
		return NULL;
	}

	node = json_node_new(JSON_NODE_VALUE);
	json_node_set_int(node,
		bar_slots_remove_matching(self, all ? NULL : owner, 0));
	return node;
}

static JsonNode *
bar_rpc_slot_list(GowlIpc *ipc, const GowlIpcCaller *caller,
                  JsonObject *params, gpointer data, GError **error)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(data);
	const gchar *owner = NULL;

	(void)ipc;
	(void)caller;
	(void)error;

	if (json_object_has_member(params, "owner"))
		owner = json_object_get_string_member(params, "owner");
	return bar_slot_store_to_json(self->slots, owner);
}

static const GowlIpcParam bar_rpc_slot_set_params[] = {
	{ "id", GOWL_IPC_PARAM_STRING, TRUE,
	  "the slot's name: 1 to 64 of A-Z a-z 0-9 _ . -" },
	{ "text", GOWL_IPC_PARAM_STRING, FALSE,
	  "what it says; cut at 256 bytes" },
	{ "icon", GOWL_IPC_PARAM_STRING, FALSE,
	  "a glyph drawn before the text" },
	{ "role", GOWL_IPC_PARAM_STRING, FALSE,
	  "a theme role for its colour (text, accent, red, ...); \"\" for "
	  "the urgency's own" },
	{ "tooltip", GOWL_IPC_PARAM_STRING, FALSE, "hover text" },
	{ "urgency", GOWL_IPC_PARAM_STRING, FALSE, "low, normal or critical" },
	{ "click", GOWL_IPC_PARAM_BOOL, FALSE,
	  "report clicks as the `bar' event \"slot-click ...\"" },
	{ "bar", GOWL_IPC_PARAM_STRING, FALSE, "top (the default) or bottom" },
	{ "region", GOWL_IPC_PARAM_STRING, FALSE,
	  "left, center or right (the default)" },
	{ "order", GOWL_IPC_PARAM_INT, FALSE,
	  "place among the region's slots; negative sorts before the "
	  "region's own widgets" },
	{ "output", GOWL_IPC_PARAM_STRING, FALSE,
	  "the one output to show on; \"\" for all" },
	{ "owner", GOWL_IPC_PARAM_STRING, FALSE,
	  "who it belongs to; an update must name the same owner" },
	{ "ttl", GOWL_IPC_PARAM_INT, FALSE,
	  "seconds after the last push at which it removes itself; 0 never" },
	{ NULL, 0, FALSE, NULL }
};

static const GowlIpcParam bar_rpc_slot_remove_params[] = {
	{ "id", GOWL_IPC_PARAM_STRING, TRUE, "the slot" },
	{ "owner", GOWL_IPC_PARAM_STRING, FALSE,
	  "refuse unless the slot is this owner's" },
	{ NULL, 0, FALSE, NULL }
};

static const GowlIpcParam bar_rpc_slot_clear_params[] = {
	{ "owner", GOWL_IPC_PARAM_STRING, FALSE, "remove this owner's slots" },
	{ "all", GOWL_IPC_PARAM_BOOL, FALSE, "remove every slot" },
	{ NULL, 0, FALSE, NULL }
};

static const GowlIpcParam bar_rpc_slot_list_params[] = {
	{ "owner", GOWL_IPC_PARAM_STRING, FALSE, "only this owner's slots" },
	{ NULL, 0, FALSE, NULL }
};

static const struct {
	const gchar        *name;
	const gchar        *summary;
	const GowlIpcParam *params;
	const gchar        *result;
	GowlIpcMethodFunc   func;
} bar_rpc_methods[] = {
	{ "bar.slot.set",
	  "Create a bar slot, or change what one shows or where it sits",
	  bar_rpc_slot_set_params, "the slot, with {created}",
	  bar_rpc_slot_set },
	{ "bar.slot.remove", "Remove one bar slot",
	  bar_rpc_slot_remove_params, "true", bar_rpc_slot_remove },
	{ "bar.slot.clear", "Remove an owner's bar slots, or all of them",
	  bar_rpc_slot_clear_params, "how many were removed",
	  bar_rpc_slot_clear },
	{ "bar.slot.list", "The bar slots, in the order the bar shows them",
	  bar_rpc_slot_list_params,
	  "[{id, owner, bar, region, order, output, text, icon, role, "
	  "tooltip, urgency, click, ttl, placed}]", bar_rpc_slot_list },
	{ NULL, NULL, NULL, NULL, NULL }
};

static void
bar_rpc_uninstall(GowlModuleBar *self)
{
	guint i;

	if (self->ipc == NULL)
		return;
	for (i = 0; bar_rpc_methods[i].name != NULL; i++)
		gowl_ipc_unregister_method(self->ipc, bar_rpc_methods[i].name);
	g_object_remove_weak_pointer(G_OBJECT(self->ipc),
	                             (gpointer *)&self->ipc);
	self->ipc = NULL;
}

/* Register the methods on the compositor's IPC server, if it has one
   and they are not on it already. */
static void
bar_rpc_install(GowlModuleBar *self)
{
	GowlIpc *ipc;
	guint i;

	if (self->compositor == NULL)
		return;
	ipc = gowl_compositor_get_ipc(GOWL_COMPOSITOR(self->compositor));
	if (ipc == NULL || ipc == self->ipc)
		return;
	bar_rpc_uninstall(self);

	for (i = 0; bar_rpc_methods[i].name != NULL; i++)
		gowl_ipc_register_method(ipc, bar_rpc_methods[i].name,
		                         bar_rpc_methods[i].summary,
		                         bar_rpc_methods[i].params,
		                         bar_rpc_methods[i].result,
		                         bar_rpc_methods[i].func, self, NULL);
	gowl_ipc_declare_event(ipc, "bar",
	                       "the bar module: slot-click ID BUTTON "
	                       "MODIFIERS OUTPUT OWNER when a slot made with "
	                       "click: true is clicked");

	/* Weakly: the server is the embedder's to release, and may go
	   before this module does. */
	self->ipc = ipc;
	g_object_add_weak_pointer(G_OBJECT(ipc), (gpointer *)&self->ipc);
}

/* The compositor was given another IPC server.  Under cmacs that is
   the usual order of things: the socket is started from Lisp, after
   every module has started. */
static void
bar_on_ipc_changed(GowlCompositor *comp, GowlIpc *ipc, gpointer user_data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(user_data);

	(void)comp;
	(void)ipc;

	bar_rpc_uninstall(self);
	bar_rpc_install(self);
}

/* Forward a `<target>.<key>' or legacy `<plugin>-<key>' setting to the
   items it names.  @target matches either a plugin's registry name --
   so `toggle.icon' reaches every toggle -- or one item's whole spec --
   so `toggle:caffeine.icon' reaches exactly one of them.  That
   distinction is what makes two instances of the same widget
   separately configurable.

   This is also what keeps a config written against the old widget list
   -- `cpu-color', `tag-active-bg', `title-palette' -- working
   unchanged.

   Returns how many items it reached. */
static gint
bar_forward_setting(GowlModuleBar *self, GowlBarInstance *bar,
                    const gchar *target, const gchar *key,
                    const gchar *value)
{
	guint i;
	gint reached;

	(void)self;

	reached = 0;
	for (i = 0; i < bar->items->len; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);
		const gchar *name;

		name = gowl_bar_plugin_get_setting(item->plugin, "name");
		if (g_strcmp0(name, target) != 0 &&
		    g_strcmp0(item->spec, target) != 0)
			continue;
		gowl_bar_plugin_set_setting(item->plugin, key, value);
		bar_plugin_configure_guarded(self, item->plugin, NULL);
		reached++;
	}
	return reached;
}

/* Apply one settings map to one slot.  Split out from bar_configure so
   the `bottom-' prefix below can reuse it verbatim rather than growing
   a second, subtly different copy. */
static void
bar_configure_slot(GowlModuleBar *self, GowlBarInstance *bar,
                   GHashTable *settings)
{
	const gchar *val;
	GHashTableIter iter;
	gpointer k, v;

	/* Reaching configure at all is what marks a slot as in play; an
	   explicit `enabled: false' is how the bottom bar is turned off
	   again without deleting its whole block. */
	val = g_hash_table_lookup(settings, "enabled");
	if (val != NULL && !bar_parse_bool(val, TRUE)) {
		bar->enabled = FALSE;
		bar_instance_destroy_surfaces(bar);
		return;
	}
	bar->enabled = TRUE;

	val = g_hash_table_lookup(settings, "notify-discard");
	if (val != NULL) {
		g_free(self->notify_discard);
		self->notify_discard = g_strdup(val);
	}
	val = g_hash_table_lookup(settings, "notify-dnd-allow");
	if (val != NULL) {
		g_free(self->notify_dnd_allow);
		self->notify_dnd_allow = g_strdup(val);
	}
	val = g_hash_table_lookup(settings, "notify-dnd");
	if (val != NULL)
		self->notify_dnd = (g_strcmp0(val, "1") == 0
		                    || g_strcmp0(val, "true") == 0
		                    || g_strcmp0(val, "yes") == 0);

	val = g_hash_table_lookup(settings, "height");
	if (val != NULL)
		bar->bar_height = (gint)g_ascii_strtoll(val, NULL, 10);

	val = g_hash_table_lookup(settings, "visible");
	if (val != NULL) {
		gboolean want = bar_parse_bool(val, TRUE);

		bar->visible = want;
		if (!want)
			bar_instance_destroy_surfaces(bar);
	}

	/* Theme.  The legacy colour keys are applied first so an explicit
	   `theme-*' in the same call still wins. */
	val = g_hash_table_lookup(settings, "bg-color");
	if (val != NULL)
		gowl_bar_theme_set_color(bar->theme, GOWL_BAR_COLOR_BASE, val);
	val = g_hash_table_lookup(settings, "fg-color");
	if (val != NULL)
		gowl_bar_theme_set_color(bar->theme, GOWL_BAR_COLOR_TEXT, val);
	val = g_hash_table_lookup(settings, "font");
	if (val != NULL)
		gowl_bar_theme_set_font(bar->theme, val);
	val = g_hash_table_lookup(settings, "font-size");
	if (val != NULL) {
		g_autofree gchar *font = NULL;

		font = g_strdup_printf("monospace %.0f",
		                       g_ascii_strtod(val, NULL));
		gowl_bar_theme_set_font(bar->theme, font);
	}

	g_hash_table_iter_init(&iter, settings);
	while (g_hash_table_iter_next(&iter, &k, &v))
		gowl_bar_theme_apply_setting(bar->theme, (const gchar *)k,
		                             (const gchar *)v);

	/*
	 * The shipped layout is what a bar nobody has configured looks
	 * like, not a base to add to --- but only for the REGION a
	 * configuration actually names.
	 *
	 * `bar_set_region' already replaces one region and leaves the
	 * other two alone, so a configuration written in region keys
	 * needs nothing here: naming `widgets-center' replaces the centre
	 * and the shipped left and right stay put.  Clearing all three
	 * was how the system tray --- which sets `widgets-center' on the
	 * bottom bar and nothing else --- silently took `user host git'
	 * and the whole status list off it, leaving an empty strip.
	 *
	 * A `widgets' key with no region is the one that still has to
	 * replace the layout wholesale.  It describes the bar as it was
	 * before regions existed --- the tag row and the window title on
	 * the left, one status list on the right --- and lands in the
	 * RIGHT region.  Left to merge, it would keep the shipped centre,
	 * and a list of its own ending in a clock would draw the time
	 * twice.  The left goes back afterwards, because that bar drew
	 * the tags and the title unconditionally and upgrading must not
	 * silently cost such a configuration either.
	 */
	if (bar->defaults_pending) {
		GowlBarConfigKind kind;

		kind = gowl_bar_layout_config_kind(settings);
		if (kind == GOWL_BAR_CONFIG_LEGACY) {
			bar_set_region(self, bar, GOWL_BAR_REGION_LEFT, NULL);
			bar_set_region(self, bar, GOWL_BAR_REGION_CENTER, NULL);
			bar_set_region(self, bar, GOWL_BAR_REGION_RIGHT, NULL);
			g_clear_pointer(&bar->anchor_id, g_free);
			bar_set_region(self, bar, GOWL_BAR_REGION_LEFT,
			               "tags title");
		}
		if (kind != GOWL_BAR_CONFIG_NONE)
			bar->defaults_pending = FALSE;
	}

	/* Widget lists.  `widgets' without a region keeps its historical
	   meaning: the right-hand status list. */
	/*
	 * Plugin loading comes BEFORE the widget lists, so a plugin named
	 * in `widgets-right' is registered by the time that list is
	 * parsed.  The other order silently drops the widget: an unknown
	 * name is skipped rather than being an error, which is right for a
	 * typo and wrong for a plugin that simply had not loaded yet.
	 */
	val = g_hash_table_lookup(settings, "plugin-dir");
	if (val == NULL)
		val = g_hash_table_lookup(settings, "plugin-path");
	if (val != NULL) {
		bar_rebuild_plugin_search_path(self, val);
		/* Configuration can arrive either side of attach.  Scanning
		   again is safe -- a directory is scanned at most once -- and
		   without it a plugin-dir named in a config read after attach
		   is searched but never auto-loaded. */
		if (self->compositor != NULL)
			bar_scan_plugin_dirs(self);
	}

	val = g_hash_table_lookup(settings, "plugins");
	if (val != NULL) {
		g_auto(GStrv) names = g_strsplit_set(val, " \t,", -1);
		gint pi;

		for (pi = 0; names[pi] != NULL; pi++) {
			g_autoptr(GError) perr = NULL;
			g_autofree gchar *resolved = NULL;
			gboolean later = FALSE;

			if (names[pi][0] == '\0')
				continue;
			resolved = gowl_bar_registry_resolve_file(
				self->registry, names[pi], &perr);
			if (resolved == NULL
			    || !bar_plugin_load(self, resolved, NULL,
			                        &later, &perr)) {
				/* Loud, because a plugin the user asked for
				   by name and did not get is not something
				   to discover from an empty space on the
				   bar. */
				g_warning("gowl-bar: %s", perr->message);
				continue;
			}
			g_message("gowl-bar: %s plugin '%s' from %s",
			          later ? "building" : "loaded",
			          names[pi], resolved);
		}
	}

	val = g_hash_table_lookup(settings, "widgets-left");
	if (val != NULL)
		bar_set_region(self, bar, GOWL_BAR_REGION_LEFT, val);
	val = g_hash_table_lookup(settings, "widgets-center");
	if (val == NULL)
		val = g_hash_table_lookup(settings, "widgets-centre");
	if (val != NULL)
		bar_set_region(self, bar, GOWL_BAR_REGION_CENTER, val);
	val = g_hash_table_lookup(settings, "widgets-right");
	if (val == NULL)
		val = g_hash_table_lookup(settings, "widgets");
	if (val != NULL)
		bar_set_region(self, bar, GOWL_BAR_REGION_RIGHT, val);

	/*
	 * Amendments, applied after the wholesale lists so that a single
	 * configuration can set a region and then adjust it.
	 *
	 * These are how something adds ONE widget to a bar it does not own
	 * --- the system tray, a module, a podomation rule --- without
	 * having to know, and restate, everything else that is in that
	 * region.  Removals run before additions so that moving a widget
	 * from one region to another in one call cannot depend on which
	 * key the hash table happens to hand back first.
	 */
	{
		static const struct {
			const gchar  *remove_key;
			const gchar  *add_key;
			const gchar  *alt_remove_key;
			const gchar  *alt_add_key;
			GowlBarRegion region;
		} amend[] = {
			{ "widgets-left-remove",   "widgets-left-add",
			  NULL,                    NULL,
			  GOWL_BAR_REGION_LEFT },
			{ "widgets-center-remove", "widgets-center-add",
			  "widgets-centre-remove", "widgets-centre-add",
			  GOWL_BAR_REGION_CENTER },
			{ "widgets-right-remove",  "widgets-right-add",
			  NULL,                    NULL,
			  GOWL_BAR_REGION_RIGHT }
		};
		gsize a;

		for (a = 0; a < G_N_ELEMENTS(amend); a++) {
			const gchar *spec;

			spec = g_hash_table_lookup(settings,
			                           amend[a].remove_key);
			if (spec == NULL && amend[a].alt_remove_key != NULL)
				spec = g_hash_table_lookup(settings,
					amend[a].alt_remove_key);
			bar_region_remove(self, bar, amend[a].region, spec);

			spec = g_hash_table_lookup(settings, amend[a].add_key);
			if (spec == NULL && amend[a].alt_add_key != NULL)
				spec = g_hash_table_lookup(settings,
					amend[a].alt_add_key);
			bar_region_add(self, bar, amend[a].region, spec);
		}
	}

	val = g_hash_table_lookup(settings, "center-anchor");
	if (val == NULL)
		val = g_hash_table_lookup(settings, "centre-anchor");
	if (val != NULL) {
		g_free(bar->anchor_id);
		bar->anchor_id = (val[0] != '\0') ? g_strdup(val) : NULL;
	}
	bar_resolve_anchor(bar);

	/* Legacy per-widget keys, and the generic `<widget>.<key>' form
	   that replaces them. */
	g_hash_table_iter_init(&iter, settings);
	while (g_hash_table_iter_next(&iter, &k, &v)) {
		const gchar *key = (const gchar *)k;
		const gchar *dot;

		/* The LAST dot, so a spec that contains one --
		   `disk:/etc/foo.d.color' -- still splits into the widget
		   and the key rather than at the path. */
		dot = strrchr(key, '.');
		if (dot != NULL && dot != key) {
			g_autofree gchar *target = NULL;

			target = g_strndup(key, (gsize)(dot - key));
			bar_remember_widget_setting(bar, target, dot + 1,
			                            (const gchar *)v);
			if (bar_forward_setting(self, bar, target, dot + 1,
			                        (const gchar *)v) == 0) {
				const gchar *first = strchr(key, '.');

				/* Nothing matched: the widget's own name may
				   be the part before the first dot instead. */
				if (first != NULL && first != dot &&
				    first != key) {
					g_autofree gchar *head = NULL;

					head = g_strndup(key,
						(gsize)(first - key));
					bar_forward_setting(self, bar, head,
						first + 1, (const gchar *)v);
				}
			}
			continue;
		}

		if (g_str_has_suffix(key, "-color") &&
		    strcmp(key, "bg-color") != 0 &&
		    strcmp(key, "fg-color") != 0 &&
		    strncmp(key, "tag-", 4) != 0 &&
		    strncmp(key, "title-", 6) != 0) {
			g_autofree gchar *plugin_name = NULL;

			plugin_name = g_strndup(key,
			                        strlen(key) - strlen("-color"));
			bar_forward_setting(self, bar, plugin_name, "color",
			                   (const gchar *)v);
			continue;
		}

		if (strncmp(key, "tag-", 4) == 0) {
			bar_forward_setting(self, bar, "tags", key + 4,
			                   (const gchar *)v);
			continue;
		}
		if (strncmp(key, "title-", 6) == 0) {
			bar_forward_setting(self, bar, "title", key + 6,
			                   (const gchar *)v);
			continue;
		}
		if (strncmp(key, "widget-data-", 12) == 0) {
			g_hash_table_insert(self->widget_data,
			                    g_strdup(key + 12),
			                    g_strdup((const gchar *)v));
			continue;
		}
	}

	val = g_hash_table_lookup(settings, "show-tags");
	if (val != NULL)
		bar_forward_setting(self, bar, "tags", "visible", val);

	val = g_hash_table_lookup(settings, "title");
	if (val != NULL)
		bar_forward_setting(self, bar, "title", "text", val);

	val = g_hash_table_lookup(settings, "cmd-interval");
	if (val != NULL)
		bar_forward_setting(self, bar, "cmd", "interval", val);
}

/*
 * The module owns two slots but a YAML `modules:' block names one
 * module, so the bottom bar is addressed by prefixing its keys with
 * `bottom-'.  A configuration pushed from Elisp or from config.c uses
 * `position: bottom' instead and arrives here as its own call; both
 * routes end in bar_configure_slot.
 */
static GHashTable *
bar_extract_prefixed(GHashTable *settings, const gchar *prefix)
{
	GHashTable *out;
	GHashTableIter iter;
	gpointer k, v;
	gsize prefix_len;

	out = NULL;
	prefix_len = strlen(prefix);

	g_hash_table_iter_init(&iter, settings);
	while (g_hash_table_iter_next(&iter, &k, &v)) {
		const gchar *key = (const gchar *)k;

		if (strncmp(key, prefix, prefix_len) != 0)
			continue;
		if (key[prefix_len] == '\0')
			continue;
		if (out == NULL) {
			out = g_hash_table_new_full(g_str_hash, g_str_equal,
			                            g_free, g_free);
		}
		g_hash_table_insert(out, g_strdup(key + prefix_len),
		                    g_strdup((const gchar *)v));
	}
	return out;
}

static void
bar_configure(GowlModule *mod, gpointer config)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(mod);
	GHashTable *settings;
	g_autoptr(GHashTable) bottom = NULL;
	GowlBarPosition pos;
	const gchar *val;

	if (config == NULL)
		return;
	settings = (GHashTable *)config;

	val = g_hash_table_lookup(settings, "position");
	pos = (val != NULL && g_ascii_strcasecmp(val, "bottom") == 0)
		? GOWL_BAR_POSITION_BOTTOM : GOWL_BAR_POSITION_TOP;

	bar_configure_slot(self, &self->bars[pos], settings);

	bottom = bar_extract_prefixed(settings, "bottom-");
	if (bottom != NULL) {
		bar_configure_slot(self,
			&self->bars[GOWL_BAR_POSITION_BOTTOM], bottom);
	}

	/* A configuration may have listed a `slot:ID', or rebuilt the
	   region one was listed in: put every pushed slot back on show. */
	bar_slots_sync(self);

	if (self->tick_timer != NULL)
		wl_event_source_timer_update(self->tick_timer,
		                             bar_tick_ms(self));

	if (self->compositor != NULL) {
		GList *monitors, *l;

		monitors = gowl_compositor_get_monitors(
			GOWL_COMPOSITOR(self->compositor));
		for (l = monitors; l != NULL; l = l->next)
			gowl_compositor_arrangelayers(
				GOWL_COMPOSITOR(self->compositor),
				GOWL_MONITOR(l->data));
		bar_redraw_all(self);
	}
}

/**
 * bar_widget_data:
 * @self: the module
 * @key: a data key
 *
 * Returns: (transfer none) (nullable): a value pushed in by the editor
 */
const gchar *
bar_module_widget_data(GowlModuleBar *self, const gchar *key)
{
	if (self == NULL || self->widget_data == NULL || key == NULL)
		return NULL;
	return g_hash_table_lookup(self->widget_data, key);
}

/* ----------------------------------------------------------------
 * Tick
 * ---------------------------------------------------------------- */

static gint
bar_tick_ms(GowlModuleBar *self)
{
	gint min_s = 5;
	gint bi;
	guint i;

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];

		if (!bar->enabled)
			continue;
		for (i = 0; i < bar->items->len; i++) {
			BarItem *item = g_ptr_array_index(bar->items, i);
			gint interval;

			interval = bar_plugin_interval_guarded(self,
			                                       item->plugin);
			if (interval > 0 && interval < min_s)
				min_s = interval;
		}
	}

	/* A live toast has to expire on time, and a one-second floor for
	   as long as one is showing costs nothing at idle. */
	if (gowl_bar_toast_stack_size(self->toasts) > 0)
		min_s = 1;

	if (min_s < 1)
		min_s = 1;
	return min_s * 1000;
}

static int
bar_tick(void *data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(data);

	/* First: the one place no caller holds an item, so a plugin that
	   faulted since the last tick can be taken off the bar here. */
	bar_drop_faulted(self);
	bar_drain_inbox(self);

	/* A fault blamed on a plugin nested inside another's call cut the
	   host short wherever it was; a half-opened panel (item set, the
	   recorder held, entries never synced) is closed rather than
	   left looking open. */
	if (self->unwound_host) {
		self->unwound_host = FALSE;
		bar_panel_close(self);
	}

	/* Nothing is rendering at the top of a timer.  A fault that
	   unwound out of a draw nested inside another guarded call (a
	   click that opened a panel, which redraws) lands at the OUTER
	   call's guard and skips the end of bar_redraw_all(); without
	   this the bar would never draw again. */
	self->in_render = FALSE;

	bar_poll_items(self);

	if (gowl_bar_toast_stack_expire(self->toasts, g_get_monotonic_time()))
		g_atomic_int_set(&self->redraw_pending, 1);

	/* A slot with a time-to-live whose owner stopped pushing: what is
	   left on the bar is the last thing a dead process said. */
	bar_slots_remove_matching(self, NULL, g_get_monotonic_time());

	if (self->panel.dirty_signature != NULL) {
		g_clear_pointer(&self->panel.dirty_signature, g_free);
		bar_panel_rebuild(self);
	}

	bar_redraw_all(self);
	bar_toast_render(self);
	g_atomic_int_set(&self->redraw_pending, 0);

	if (self->tick_timer != NULL)
		wl_event_source_timer_update(self->tick_timer,
		                             bar_tick_ms(self));
	return 0;
}

/* ----------------------------------------------------------------
 * Input
 * ---------------------------------------------------------------- */

/* Which bar slot, if any, owns monitor-local y. */
static GowlBarInstance *
bar_slot_at(GowlModuleBar *self, gint y, gint mon_h, gint *out_local_y)
{
	GowlBarInstance *top = &self->bars[GOWL_BAR_POSITION_TOP];
	GowlBarInstance *bot = &self->bars[GOWL_BAR_POSITION_BOTTOM];

	if (top->enabled && top->visible && top->bar_height > 0 &&
	    y >= 0 && y < top->bar_height) {
		if (out_local_y != NULL)
			*out_local_y = y;
		return top;
	}
	if (bot->enabled && bot->visible && bot->bar_height > 0 &&
	    y >= mon_h - bot->bar_height && y < mon_h) {
		if (out_local_y != NULL)
			*out_local_y = y - (mon_h - bot->bar_height);
		return bot;
	}
	return NULL;
}

static BarItem *
bar_item_at(GowlBarInstance *bar, gint x, gint *out_local_x)
{
	guint i;

	for (i = 0; i < bar->items->len; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);

		if (!item->slot.visible || item->slot.width <= 0)
			continue;
		if (x >= item->slot.x && x < item->slot.x + item->slot.width) {
			if (out_local_x != NULL)
				*out_local_x = x - item->slot.x;
			return item;
		}
	}
	return NULL;
}

/*
 * Make the items' rectangles describe @monitor's copy of the bar.
 *
 * A layout is per output -- outputs differ in width, and a widget may
 * show on one of them and not another (a slot with an `output', the
 * tag row's width) -- but its result is parked in the items, so it
 * describes whichever output was drawn LAST.  A click on any other
 * screen was hit-tested against that one's geometry and could land on
 * the neighbouring widget.
 *
 * With one output this never does anything: the only layout there is,
 * is that output's.
 */
static void
bar_ensure_layout(GowlModuleBar *self, GowlBarInstance *bar,
                  gpointer monitor, gint mon_w)
{
	gpointer previous;

	if (bar->laid_out_for == monitor || mon_w <= 0)
		return;

	previous = bar_plugin_serve_all(bar, monitor);
	bar_layout_slot(self, bar, mon_w);
	bar_items_serve(bar, previous);
	bar->laid_out_for = monitor;
}

/* Set a slider's value from a pointer x inside its track. */
static void
bar_panel_drag_to(GowlModuleBar *self, gint px)
{
	GowlBarPanelItem *item;
	gdouble fraction;

	if (!self->panel.drag_active || self->panel.drag_id == NULL ||
	    self->panel.drag_w <= 0)
		return;

	fraction = (gdouble)(px - self->panel.drag_x) /
	           (gdouble)self->panel.drag_w;
	if (fraction < 0.0)
		fraction = 0.0;
	if (fraction > 1.0)
		fraction = 1.0;

	item = gowl_bar_panel_find(self->panel.panel, self->panel.drag_id);
	if (item != NULL) {
		gdouble step = gowl_bar_panel_item_get_step(item);

		if (step > 0.0)
			fraction = step * (gdouble)((gint)(fraction / step +
			                                   0.5));
		/* Move the model before telling the plugin: the drag has
		   to track the pointer even when the plugin's own state
		   only catches up asynchronously (a volume set is a
		   subprocess). */
		gowl_bar_panel_item_set_fraction(item, fraction);
	}

	bar_panel_deliver(self, self->panel.drag_id, -1, fraction, BTN_LEFT);
	bar_panel_render(self);
}

/* A plugin's click callback, packaged so it can run under the fault
   guard --- which takes a single opaque pointer. */
typedef struct {
	GowlBarPlugin *plugin;
	guint          button;
	gint           x;
	gint           y;
	guint          modifiers;
	gboolean       consumed;
} BarClickCtx;

static void
bar_click_body(gpointer data)
{
	BarClickCtx *ctx = data;

	ctx->consumed = gowl_bar_plugin_on_click(ctx->plugin, ctx->button,
	                                         ctx->x, ctx->y,
	                                         ctx->modifiers);
}

static gboolean
bar_handle_button(GowlBarProvider *provider, gpointer monitor, gint x, gint y,
                  guint button, gboolean pressed, guint modifiers)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(provider);
	GowlBarInstance *bar;
	BarItem *item;
	gint mon_x, mon_y, mon_w, mon_h;
	gint local_y, local_x;

	if (monitor == NULL)
		return FALSE;

	if (!pressed) {
		/* Claim a release only when the bar has something in
		   flight.  Claiming every release that happens to land over
		   the bar would swallow the one ending a drag that started
		   inside a window -- the client would sit believing its
		   button was still held. */
		if (self->panel.drag_active) {
			self->panel.drag_active = FALSE;
			g_clear_pointer(&self->panel.drag_id, g_free);
			return TRUE;
		}
		return FALSE;
	}

	gowl_monitor_get_geometry(GOWL_MONITOR(monitor), &mon_x, &mon_y,
	                          &mon_w, &mon_h);

	/* Toasts first: they float over everything, including the bar. */
	if (self->toast_layer.monitor == monitor &&
	    bar_toast_click(self, x, y))
		return TRUE;

	/* Then an open panel. */
	if (self->panel.item != NULL) {
		gint px, py;

		if (self->panel.monitor == monitor &&
		    bar_panel_point(self, x, y, &px, &py)) {
			gint hit;

			hit = gowl_bar_hit_find(self->panel.hits, px, py);
			if (hit >= 0) {
				GowlBarHitRect *rect;

				rect = &g_array_index(self->panel.hits,
				                      GowlBarHitRect, hit);
				if (rect->kind == GOWL_BAR_ITEM_SLIDER &&
				    button == BTN_LEFT) {
					self->panel.drag_active = TRUE;
					g_free(self->panel.drag_id);
					self->panel.drag_id =
						g_strdup(rect->id);
					self->panel.drag_x = rect->x;
					self->panel.drag_w = rect->width;
					bar_panel_drag_to(self, px);
					return TRUE;
				}
				if (rect->kind == GOWL_BAR_ITEM_ENTRY) {
					/* A click puts the keyboard in the
					   field; the text is not an action. */
					self->panel.focus_item  =
						rect->item_index;
					self->panel.focus_child = -1;
					bar_panel_render(self);
					return TRUE;
				}
				if (rect->kind == GOWL_BAR_ITEM_CANVAS) {
					/* Canvas-local coordinates travel
					   in the index and the value. */
					gint cx = px - rect->x;
					gint cy = py - rect->y;

					self->panel.focus_item  =
						rect->item_index;
					self->panel.focus_child = -1;
					bar_panel_deliver(self, rect->id, cx,
					                  (gdouble)cy, button);
					return TRUE;
				}
				bar_panel_deliver(self, rect->id,
				                  rect->child_index,
				                  bar_panel_hit_value(self, rect),
				                  button);
			}
			return TRUE;
		}

		/* A press anywhere else dismisses the panel and is
		   swallowed, so the click that closed a dropdown does not
		   also land in the application behind it. */
		bar_panel_close(self);
		return TRUE;
	}

	bar = bar_slot_at(self, y, mon_h, &local_y);
	if (bar == NULL)
		return FALSE;

	/* A click answers the question the tip was asking, and an opening
	   panel would be drawn underneath it. */
	bar_tip_hide(self);

	bar_ensure_layout(self, bar, monitor, mon_w);
	item = bar_item_at(bar, x, &local_x);
	if (item == NULL) {
		/* Empty bar space: consumed so a stray click does not
		   punch through to the window behind the bar. */
		return TRUE;
	}

	{
		BarClickCtx ctx;
		gpointer previous;
		gboolean ok;

		ctx.plugin    = item->plugin;
		ctx.button    = button;
		ctx.x         = local_x;
		ctx.y         = local_y;
		ctx.modifiers = modifiers;
		ctx.consumed  = FALSE;

		/* Guarded like everything else a plugin exposes: a null
		   dereference in somebody's button handler must not be a
		   logout. */
		previous = bar_plugin_serve(item->plugin, monitor);
		ok = bar_guarded(self, item->plugin, bar_click_body, &ctx,
		                 "it faulted handling a click");
		gowl_bar_plugin_set_monitor(item->plugin, previous);

		if (!ok)
			return TRUE;

		if (ctx.consumed) {
			bar_redraw_all(self);
			return TRUE;
		}
	}

	if (button == BTN_LEFT && gowl_bar_plugin_has_panel(item->plugin)) {
		bar_panel_open(self, bar, item, monitor);
		return TRUE;
	}

	/* Not consumed and no panel: let the compositor's own bar
	   handling (the tag row) have it. */
	return FALSE;
}

static gboolean
bar_handle_motion(GowlBarProvider *provider, gpointer monitor, gint x, gint y)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(provider);
	GowlBarInstance *bar;
	gint mon_x, mon_y, mon_w, mon_h;
	gint px, py;

	if (monitor == NULL)
		return FALSE;

	gowl_monitor_get_geometry(GOWL_MONITOR(monitor), &mon_x, &mon_y,
	                          &mon_w, &mon_h);

	if (self->panel.drag_active && self->panel.monitor == monitor) {
		gint lx;

		lx = x - self->panel.surf_x - self->panel.frame_x;
		bar_panel_drag_to(self, lx);
		return TRUE;
	}

	if (self->panel.item != NULL && self->panel.monitor == monitor &&
	    bar_panel_point(self, x, y, &px, &py)) {
		gint hit, item_index, child_index;

		hit = gowl_bar_hit_find(self->panel.hits, px, py);
		item_index  = -1;
		child_index = -1;
		if (hit >= 0) {
			GowlBarHitRect *rect;

			rect = &g_array_index(self->panel.hits,
			                      GowlBarHitRect, hit);
			item_index  = rect->item_index;
			child_index = rect->child_index;
		}
		if (item_index != self->panel.hover_item ||
		    child_index != self->panel.hover_child) {
			self->panel.hover_item  = item_index;
			self->panel.hover_child = child_index;
			bar_panel_render(self);
		}
		return TRUE;
	}

	if (self->panel.hover_item != -1 || self->panel.hover_child != -1) {
		self->panel.hover_item  = -1;
		self->panel.hover_child = -1;
		if (self->panel.item != NULL)
			bar_panel_render(self);
	}

	{
		bar = bar_slot_at(self, y, mon_h, NULL);
		if (bar != NULL) {
			/* Which of the two bars this is, derived from the
			   instance rather than passed back: bar_slot_at's
			   out parameter is a local y, not an index. */
			gint slot_index =
				(bar == &self->bars[GOWL_BAR_POSITION_TOP])
					? GOWL_BAR_POSITION_TOP
					: GOWL_BAR_POSITION_BOTTOM;
			gint local_x = 0;
			BarItem *hit;
			gint idx = -1;

			bar_ensure_layout(self, bar, monitor, mon_w);
			hit = bar_item_at(bar, x, &local_x);

			if (hit != NULL) {
				guint i;

				for (i = 0; i < bar->items->len; i++) {
					if (g_ptr_array_index(bar->items, i)
					    == hit) {
						idx = (gint)i;
						break;
					}
				}
			}
			bar_tip_track(self, slot_index, bar, idx, monitor);
		} else {
			/* Off the bar entirely: the tip goes with it. */
			bar_tip_hide(self);
		}
	}

	/* A bar's own pixels are claimed so the window behind never sees
	   the pointer; an open panel claims the rest of the output so a
	   drag started in it keeps arriving. */
	return (bar != NULL);
}

static gboolean
bar_handle_axis(GowlBarProvider *provider, gpointer monitor, gint x, gint y,
                gdouble delta, gint discrete, guint modifiers)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(provider);
	GowlBarInstance *bar;
	BarItem *item;
	gint mon_x, mon_y, mon_w, mon_h;
	gint local_x;

	if (monitor == NULL)
		return FALSE;

	gowl_monitor_get_geometry(GOWL_MONITOR(monitor), &mon_x, &mon_y,
	                          &mon_w, &mon_h);

	if (self->panel.item != NULL && self->panel.monitor == monitor &&
	    bar_panel_point(self, x, y, NULL, NULL)) {
		gint step;
		gint px = 0, py = 0, hit;

		/* The wheel over a canvas is the canvas's: a wheel of
		   faces turns, a remote's volume moves.  Anywhere else it
		   scrolls the panel. */
		bar_panel_point(self, x, y, &px, &py);
		hit = (self->panel.hits != NULL)
			? gowl_bar_hit_find(self->panel.hits, px, py) : -1;
		if (hit >= 0) {
			GowlBarHitRect *rect;

			rect = &g_array_index(self->panel.hits,
			                      GowlBarHitRect, hit);
			if (rect->kind == GOWL_BAR_ITEM_CANVAS) {
				gboolean up;

				up = (discrete != 0) ? (discrete < 0)
				                     : (delta < 0.0);
				bar_panel_deliver(self, rect->id,
					px - rect->x, (gdouble)(py - rect->y),
					up ? GOWL_BAR_BUTTON_SCROLL_UP
					   : GOWL_BAR_BUTTON_SCROLL_DOWN);
				return TRUE;
			}
		}

		step = gowl_bar_theme_metric(self->panel.bar->theme,
		                             GOWL_BAR_METRIC_ROW_HEIGHT);
		self->panel.scroll += (discrete != 0)
			? discrete * step
			: (gint)(delta * (gdouble)step / 10.0);
		if (self->panel.scroll < 0)
			self->panel.scroll = 0;
		bar_panel_render(self);
		return TRUE;
	}

	bar = bar_slot_at(self, y, mon_h, NULL);
	if (bar == NULL)
		return FALSE;

	bar_ensure_layout(self, bar, monitor, mon_w);
	item = bar_item_at(bar, x, &local_x);
	if (item == NULL)
		return FALSE;

	{
		gpointer previous;
		gboolean consumed;

		previous = bar_plugin_serve(item->plugin, monitor);
		consumed = bar_plugin_scroll_guarded(self, item->plugin, delta,
		                                     discrete, modifiers);
		gowl_bar_plugin_set_monitor(item->plugin, previous);

		if (consumed) {
			bar_redraw_all(self);
			return TRUE;
		}
	}
	return FALSE;
}

/* ----------------------------------------------------------------
 * Keyboard, while a panel is open
 * ---------------------------------------------------------------- */

/* Move the keyboard cursor to the next interactive row. */
static void
bar_panel_focus_step(GowlModuleBar *self, gint direction)
{
	gint n, start, i;

	if (self->panel.hits == NULL || self->panel.hits->len == 0)
		return;

	n = (gint)self->panel.hits->len;
	start = -1;
	for (i = 0; i < n; i++) {
		GowlBarHitRect *r;

		r = &g_array_index(self->panel.hits, GowlBarHitRect, i);
		if (r->item_index == self->panel.focus_item &&
		    r->child_index == self->panel.focus_child) {
			start = i;
			break;
		}
	}

	i = (start < 0) ? (direction > 0 ? 0 : n - 1) : start + direction;
	if (i < 0)
		i = n - 1;
	if (i >= n)
		i = 0;

	{
		GowlBarHitRect *r;

		r = &g_array_index(self->panel.hits, GowlBarHitRect, i);
		self->panel.focus_item  = r->item_index;
		self->panel.focus_child = r->child_index;

		/* Keep the cursor on screen: a keyboard walk that runs off
		   the bottom of a scrolling panel is a walk into nothing. */
		if (r->y < 0)
			self->panel.scroll += r->y - 8;
		else if (r->y + r->height > self->panel.frame_h)
			self->panel.scroll +=
				(r->y + r->height) - self->panel.frame_h + 8;
		if (self->panel.scroll < 0)
			self->panel.scroll = 0;
	}
	bar_panel_render(self);
}

static void
bar_panel_activate_focus(GowlModuleBar *self)
{
	gint i;

	if (self->panel.hits == NULL || self->panel.focus_item < 0)
		return;

	for (i = 0; i < (gint)self->panel.hits->len; i++) {
		GowlBarHitRect *r;

		r = &g_array_index(self->panel.hits, GowlBarHitRect, i);
		if (r->item_index == self->panel.focus_item &&
		    r->child_index == self->panel.focus_child) {
			if (r->kind == GOWL_BAR_ITEM_CANVAS) {
				bar_panel_deliver(self, r->id, -1, -1.0,
				                  BTN_LEFT);
				return;
			}
			bar_panel_deliver(self, r->id, r->child_index, 0.0,
			                  BTN_LEFT);
			return;
		}
	}
}

static gboolean
bar_handle_key(GowlKeybindHandler *handler, guint modifiers, guint keysym,
               gboolean pressed)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(handler);

	if (self->panel.item == NULL)
		return FALSE;

	/*
	 * A focused text field gets every key first.  j, k and space are
	 * letters there, not navigation; Tab and Shift+Tab still move on,
	 * Escape still closes, and window-manager chords (Alt, Super)
	 * still pass through to whatever wants them.
	 */
	if (keysym != XKB_KEY_Escape) {
		BarEntrySlot *slot;
		GowlBarPanelItem *eitem = NULL;

		slot = bar_panel_focused_entry(self, &eitem);
		if (slot != NULL) {
			gboolean multiline;
			GowlBarEntryResult r;
			g_autofree gchar *eid = NULL;

			if (!pressed)
				return (modifiers & (GOWL_KEY_MOD_ALT |
				                     GOWL_KEY_MOD_LOGO)) == 0;

			multiline = bar_item_prop_true(eitem,
				GOWL_BAR_ENTRY_PROP_MULTILINE);
			eid = g_strdup(gowl_bar_panel_item_get_id(eitem));
			r = gowl_bar_entry_handle_key(slot->entry, keysym,
			                              modifiers, multiline);
			switch (r) {
			case GOWL_BAR_ENTRY_EDITED:
				bar_panel_deliver_text(self, eid, FALSE);
				return TRUE;
			case GOWL_BAR_ENTRY_SUBMIT:
				bar_panel_deliver_text(self, eid, TRUE);
				return TRUE;
			case GOWL_BAR_ENTRY_MOVED:
				bar_panel_render(self);
				return TRUE;
			case GOWL_BAR_ENTRY_PASTE:
				bar_paste_begin(self, eid);
				return TRUE;
			case GOWL_BAR_ENTRY_LEAVE_NEXT:
				bar_panel_focus_step(self, 1);
				return TRUE;
			case GOWL_BAR_ENTRY_LEAVE_PREV:
				bar_panel_focus_step(self, -1);
				return TRUE;
			case GOWL_BAR_ENTRY_IGNORED:
			default:
				break;
			}
			if (!multiline && (keysym == XKB_KEY_Up ||
			                   keysym == XKB_KEY_Down)) {
				bar_panel_focus_step(self,
					keysym == XKB_KEY_Down ? 1 : -1);
				return TRUE;
			}
			/* Not text: the plugin's to claim (Ctrl+S, ...). */
			goto offer_plugin;
		}
	}

	/*
	 * A focused canvas gets first refusal on every key but Escape.  A
	 * canvas is a picture the plugin drives itself -- a remote's D-pad,
	 * a keybinding wheel -- and Up, Return and j mean something there.
	 * What it declines falls through to the navigation below, so a
	 * canvas that only wants clicks still lets Tab move on.
	 */
	if (keysym != XKB_KEY_Escape && bar_panel_focused_canvas(self)) {
		gboolean claimed = FALSE;

		if (!pressed)
			return (modifiers & (GOWL_KEY_MOD_ALT |
			                     GOWL_KEY_MOD_LOGO)) == 0;
		if (bar_guard_call_key(self, self->panel.item->plugin, keysym,
		                       modifiers, self->panel.focus_item,
		                       &claimed) && claimed) {
			bar_panel_rebuild(self);
			bar_redraw_all(self);
			return TRUE;
		}
		if (self->panel.item == NULL)   /* it faulted */
			return TRUE;
	}

	switch (keysym) {
	case XKB_KEY_Escape:
		if (pressed)
			bar_panel_close(self);
		return TRUE;
	case XKB_KEY_Down:
	case XKB_KEY_j:
	case XKB_KEY_Tab:
		if (pressed)
			bar_panel_focus_step(self, 1);
		return TRUE;
	case XKB_KEY_Up:
	case XKB_KEY_k:
	case XKB_KEY_ISO_Left_Tab:
		if (pressed)
			bar_panel_focus_step(self, -1);
		return TRUE;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
	case XKB_KEY_space:
		/*
		 * With nothing focused there is nothing for the host to
		 * activate, so Return is the widget's: an AI rewrite panel
		 * that opens on its result wants Enter to mean "paste it"
		 * without a Tab first.  Offered, not given -- a widget that
		 * declines gets the old behaviour (nothing happens).
		 */
		if (pressed && self->panel.focus_item < 0 &&
		    keysym != XKB_KEY_space) {
			gboolean claimed = FALSE;

			if (bar_guard_call_key(self, self->panel.item->plugin,
			                       keysym, modifiers, -1, &claimed)
			    && claimed) {
				bar_panel_rebuild(self);
				bar_redraw_all(self);
			}
			return TRUE;
		}
		if (pressed)
			bar_panel_activate_focus(self);
		return TRUE;
	default:
		break;
	}

	/*
	 * The plugin gets first refusal on anything the navigation above
	 * did not want.  `y' and `x' mean nothing in a Wi-Fi list and
	 * everything in a clipboard history, so the keys that are worth
	 * binding are exactly the ones the host cannot know about.
	 *
	 * Guarded like every other entry into a plugin: a panel key
	 * handler that faults costs the panel, not the session.
	 */
offer_plugin:
	if (pressed && self->panel.item != NULL) {
		BarItem *item = self->panel.item;
		gboolean claimed = FALSE;

		if (bar_guard_call_key(self, item->plugin, keysym, modifiers,
		                       self->panel.focus_item, &claimed)
		    && claimed) {
			/* Rebuilt now rather than at the next tick: a key
			   that changed what the panel shows -- or asked for
			   the keyboard to move -- should be seen at once. */
			if (self->panel.item != NULL) {
				bar_panel_rebuild(self);
				bar_redraw_all(self);
			}
			return TRUE;
		}
	}

	/*
	 * Anything else closes the panel and is NOT claimed.
	 *
	 * Swallowing every key while a dropdown is open would eat the
	 * window-manager bindings that other modules provide -- alt-tab,
	 * the overview, the cube -- and those are exactly the keys
	 * somebody reaches for to get out of a panel they opened by
	 * accident.  Closing and letting the key through does what they
	 * meant.
	 */
	if (pressed)
		bar_panel_close(self);
	return FALSE;
}

/* ----------------------------------------------------------------
 * GowlBarProvider
 * ---------------------------------------------------------------- */

static gint
bar_get_bar_height(GowlBarProvider *provider, gpointer monitor)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(provider);
	GowlBarInstance *top = &self->bars[GOWL_BAR_POSITION_TOP];

	(void)monitor;
	if (top->enabled && top->visible)
		return top->bar_height;
	return 0;
}

static void
bar_get_bar_insets_impl(GowlBarProvider *provider, gpointer monitor,
                        gint *top_out, gint *bottom_out)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(provider);
	GowlBarInstance *top = &self->bars[GOWL_BAR_POSITION_TOP];
	GowlBarInstance *bot = &self->bars[GOWL_BAR_POSITION_BOTTOM];
	gint t = 0, b = 0;

	(void)monitor;

	if (top->enabled && top->visible && top->bar_height > 0)
		t = top->bar_height;
	if (bot->enabled && bot->visible && bot->bar_height > 0)
		b = bot->bar_height;

	if (top_out != NULL)
		*top_out = t;
	if (bottom_out != NULL)
		*bottom_out = b;
}

static void
bar_render_bar(GowlBarProvider *provider, gpointer monitor)
{
	(void)monitor;
	bar_redraw_all(GOWL_MODULE_BAR(provider));
}

/* Tag hit-testing now comes from wherever the tags widget was laid
   out, rather than assuming it is pinned to the left edge --- with
   three regions it may be anywhere. */
static gint
bar_tag_at(GowlBarProvider *provider, gpointer monitor, gint x, gint y)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(provider);
	GowlBarInstance *bar;
	gint mon_x, mon_y, mon_w, mon_h;
	gint local_y;
	guint i;

	if (monitor == NULL)
		return -1;

	gowl_monitor_get_geometry(GOWL_MONITOR(monitor), &mon_x, &mon_y,
	                          &mon_w, &mon_h);
	bar = bar_slot_at(self, y, mon_h, &local_y);
	if (bar == NULL)
		return -1;

	bar_ensure_layout(self, bar, monitor, mon_w);

	for (i = 0; i < bar->items->len; i++) {
		BarItem *item = g_ptr_array_index(bar->items, i);
		const gchar *name;
		gint tag_count, box_w, index;

		name = gowl_bar_plugin_get_setting(item->plugin, "name");
		if (g_strcmp0(name, "tags") != 0)
			continue;
		if (!item->slot.visible || item->slot.width <= 0)
			continue;
		if (x < item->slot.x || x >= item->slot.x + item->slot.width)
			continue;

		tag_count = gowl_bar_plugin_get_setting_int(item->plugin,
		                                            "tag-count", 9);
		if (tag_count <= 0)
			return -1;
		box_w = item->slot.width / tag_count;
		if (box_w <= 0)
			return -1;
		index = (x - item->slot.x) / box_w;
		if (index < 0 || index >= tag_count)
			return -1;
		return index;
	}
	return -1;
}

static void
bar_provider_iface_init(GowlBarProviderInterface *iface)
{
	iface->get_bar_height = bar_get_bar_height;
	iface->get_bar_insets = bar_get_bar_insets_impl;
	iface->render_bar     = bar_render_bar;
	iface->tag_at         = bar_tag_at;
	iface->handle_button  = bar_handle_button;
	iface->handle_motion  = bar_handle_motion;
	iface->handle_axis    = bar_handle_axis;
}

static void
bar_keybind_iface_init(GowlKeybindHandlerInterface *iface)
{
	iface->handle_key = bar_handle_key;
}

/* ----------------------------------------------------------------
 * IPC
 * ---------------------------------------------------------------- */

/* The first two whitespace-separated words of @args, as copies; NULL
   for a word that is not there. */
static void
bar_split_two(const gchar *args, gchar **first, gchar **second)
{
	g_auto(GStrv) parts = NULL;
	guint i, n;

	*first  = NULL;
	*second = NULL;
	if (args == NULL)
		return;

	parts = g_strsplit_set(args, " \t\n", -1);
	n = 0;
	for (i = 0; parts[i] != NULL; i++) {
		if (parts[i][0] == '\0')
			continue;
		if (n == 0)
			*first = g_strdup(parts[i]);
		else if (n == 1)
			*second = g_strdup(parts[i]);
		n++;
	}
}

/* ----------------------------------------------------------------
 * Keyed toasts (`bar-toast')
 * ---------------------------------------------------------------- */

/* The object-data name under which the bar publishes its private key
   prefix to other modules.  notifyd reads it by this literal
   (modules/notifyd/gowl-module-notifyd.c); keep the two in step. */
#define BAR_PRIVATE_KEY_DATA      "gowl-bar-private-key-prefix"
#define BAR_PRIVATE_KEY_NAMESPACE "private:"

/* Make this instance's private prefix and publish it. */
static void
bar_private_key_init(GowlModuleBar *self)
{
	guint8 bytes[16];
	GString *out;
	gsize got = 0;
	guint i;

	/* getrandom() and not g_random: the prefix is the only thing that
	   stands between a socket client and a notification's toast, so
	   it must not be predictable from the time the bar started. */
	while (got < sizeof bytes) {
		ssize_t r = getrandom(bytes + got, sizeof bytes - got, 0);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		got += (gsize)r;
	}
	if (got < sizeof bytes) {
		g_warning("gowl-bar: getrandom failed (%s); private toast "
		          "keys fall back to a weaker random source",
		          g_strerror(errno));
		for (i = 0; i < sizeof bytes; i++)
			bytes[i] = (guint8)g_random_int_range(0, 256);
	}

	out = g_string_new(BAR_PRIVATE_KEY_NAMESPACE);
	for (i = 0; i < sizeof bytes; i++)
		g_string_append_printf(out, "%02x", bytes[i]);
	g_string_append_c(out, ':');
	self->private_key_prefix = out->str;
	g_object_set_data_full(G_OBJECT(self), BAR_PRIVATE_KEY_DATA,
	                       g_string_free(out, FALSE), g_free);
}

/* May a command name @key?  Everything outside the reserved
   `private:' namespace may; inside it only keys under this instance's
   own secret prefix, which only a module holding it can build. */
static gboolean
bar_toast_key_allowed(GowlModuleBar *self, const gchar *key)
{
	if (key == NULL || !g_str_has_prefix(key, BAR_PRIVATE_KEY_NAMESPACE))
		return TRUE;
	return self->private_key_prefix != NULL &&
	       g_str_has_prefix(key, self->private_key_prefix);
}

/* Is @key one an IPC client may be shown (not a private one)? */
static gboolean
bar_toast_key_public(const gchar *key)
{
	return key != NULL && !g_str_has_prefix(key, BAR_PRIVATE_KEY_NAMESPACE);
}

/* Is a toast with @id still on the stack? */
static gboolean
bar_toast_live(GowlModuleBar *self, guint id)
{
	guint i, n;

	n = gowl_bar_toast_stack_size(self->toasts);
	for (i = 0; i < n; i++) {
		GowlBarToast *t = gowl_bar_toast_stack_get(self->toasts, i);

		if (t != NULL && gowl_bar_toast_get_id(t) == id)
			return TRUE;
	}
	return FALSE;
}

/* Forget keys whose toast has expired, been evicted or been dismissed.
   The table is then never larger than the stack (five by default). */
static void
bar_toast_keys_prune(GowlModuleBar *self)
{
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, self->toast_keys);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		if (!bar_toast_live(self, GPOINTER_TO_UINT(value)))
			g_hash_table_iter_remove(&iter);
	}
}

/* Take down the toast raised under @key.  Returns TRUE if one was
   showing. */
static gboolean
bar_toast_close_key(GowlModuleBar *self, const gchar *key)
{
	gpointer value;
	gboolean gone = FALSE;

	if (g_hash_table_lookup_extended(self->toast_keys, key, NULL,
	                                 &value)) {
		gone = gowl_bar_toast_stack_dismiss(self->toasts,
		                                    GPOINTER_TO_UINT(value));
		g_hash_table_remove(self->toast_keys, key);
	}
	if (gone)
		bar_toast_render(self);
	return gone;
}

/*
 * `bar-toast {JSON}': a toast with an identity.
 *
 *   key      who it is, so the next one with the same key REPLACES it
 *            and `bar-toast-close KEY' takes it down
 *   summary, body, app
 *   urgency  0 low, 1 normal, 2 critical
 *   timeout  ms; 0 never expires; absent or negative: the default
 *
 * What notifyd uses, through the module manager (never
 * gowl_compositor_run_command(), which would announce the text to every
 * IPC subscriber).  Unlike `bar-notify' -- the user's own one-liner --
 * it goes through notify-discard and do-not-disturb, as a notification
 * from another program should.
 *
 * A key in the `private:' namespace is refused unless it is under this
 * instance's secret prefix (bar_private_key_init()): notifyd keys its
 * toasts that way, so a socket client cannot replace or close a real
 * notification by guessing `notifyd:N'.
 */
static gchar *
bar_command_toast(GowlModuleBar *self, const gchar *args)
{
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = NULL;
	JsonObject *obj;
	JsonNode *root;
	GowlBarToast *toast;
	const gchar *summary, *body, *app;
	gint64 urgency, timeout;
	guint id;

	if (args == NULL || args[0] == '\0')
		return g_strdup("error: usage: bar-toast {JSON}\n");

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, args, -1, &error))
		return g_strdup_printf("error: %s\n", error->message);
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return g_strdup("error: a toast is a JSON object\n");
	obj = json_node_get_object(root);

	summary = json_object_get_string_member_with_default(obj, "summary",
	                                                     "");
	body    = json_object_get_string_member_with_default(obj, "body", "");
	app     = json_object_get_string_member_with_default(obj, "app", "");
	urgency = json_object_get_int_member_with_default(obj, "urgency", 1);
	timeout = json_object_get_int_member_with_default(obj, "timeout", -1);
	key     = g_strdup(json_object_get_string_member_with_default(obj,
	                                                              "key",
	                                                              ""));
	if (!bar_toast_key_allowed(self, key))
		return g_strdup("error: that key is in the reserved "
		                "private: namespace\n");

	toast = gowl_bar_toast_new(summary, (body[0] != '\0') ? body : NULL);
	if (app[0] != '\0')
		gowl_bar_toast_set_app(toast, app);
	gowl_bar_toast_set_urgency(toast,
		(urgency <= 0) ? GOWL_BAR_TOAST_LOW
		: (urgency >= 2) ? GOWL_BAR_TOAST_CRITICAL
		: GOWL_BAR_TOAST_NORMAL);
	/* After the urgency: a critical toast clears its timeout, and an
	   explicit one from the sender still wins. */
	if (timeout >= 0)
		gowl_bar_toast_set_timeout(toast,
			(gint)MIN(timeout, (gint64)G_MAXINT));

	/* The one it replaces goes first, so an update never shows twice
	   and never pushes a sixth toast off the stack. */
	if (key[0] != '\0')
		bar_toast_close_key(self, key);
	bar_toast_keys_prune(self);

	id = bar_notify_push_id(self, toast);
	if (id == 0) {
		bar_toast_render(self);
		return g_strdup("filtered\n");
	}
	if (key[0] != '\0')
		g_hash_table_insert(self->toast_keys, g_steal_pointer(&key),
		                    GUINT_TO_POINTER(id));
	bar_toast_render(self);
	return g_strdup_printf("ok %u\n", id);
}

static gchar *
bar_handle_command(GowlIpcHandler *handler, const gchar *command,
                   const gchar *args)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(handler);
	g_autoptr(GError) error = NULL;

	if (command == NULL)
		return NULL;

	if (strcmp(command, "bar-plugins") == 0) {
		g_auto(GStrv) names = NULL;
		GString *out;
		gint i;

		names = gowl_bar_registry_list(self->registry);
		out = g_string_new(NULL);
		for (i = 0; names != NULL && names[i] != NULL; i++) {
			g_autofree gchar *line = NULL;

			line = gowl_bar_registry_describe(self->registry,
			                                  names[i]);
			if (line != NULL)
				g_string_append_printf(out, "%s\n", line);
		}
		return g_string_free(out, FALSE);
	}

	if (strcmp(command, "bar-widgets") == 0) {
		GString *out;
		gint bi;
		guint i;

		/* The laid-out truth, per slot and region.  "Why is my
		   widget missing" has three plausible answers -- it is not
		   registered, it measured to nothing, or the region it went
		   into is not the one that was configured -- and this is
		   the only thing that distinguishes them. */
		out = g_string_new(NULL);
		for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
			GowlBarInstance *bar = &self->bars[bi];

			g_string_append_printf(out, "%s\t%s\t%s\tanchor=%s\n",
				(bi == GOWL_BAR_POSITION_TOP) ? "top" : "bottom",
				bar->enabled ? "enabled" : "disabled",
				bar->visible ? "visible" : "hidden",
				(bar->anchor_id != NULL) ? bar->anchor_id
				                         : "-");

			for (i = 0; i < bar->items->len; i++) {
				BarItem *item;
				g_autofree gchar *label = NULL;

				const gchar *mark;

				item = g_ptr_array_index(bar->items, i);
				label = gowl_bar_plugin_dup_label(item->plugin);

				/* Two different problems wear the same
				   symptom.  `[off]' is the plugin saying it
				   has nothing to show here -- no battery, no
				   tailnet.  `[hidden]' is the layout saying
				   it did not fit. */
				if (!gowl_bar_plugin_get_visible(item->plugin))
					mark = "[off] ";
				else if (!item->slot.visible)
					mark = "[hidden] ";
				else
					mark = "";

				g_string_append_printf(out,
					"  %-6s %-28s %s%s\n",
					gowl_bar_layout_region_name(item->region),
					item->spec, mark,
					(label != NULL) ? label : "");
			}
		}
		return g_string_free(out, FALSE);
	}

	if (strcmp(command, "bar-plugin-load") == 0) {
		g_autofree gchar *resolved = NULL;
		gboolean later;

		if (args == NULL || args[0] == '\0')
			return g_strdup("error: a name or path is required\n");
		/* A bare name is searched for, so this matches what the
		   configuration accepts. */
		resolved = gowl_bar_registry_resolve_file(self->registry,
		                                          args, &error);
		if (resolved == NULL)
			return g_strdup_printf("error: %s\n", error->message);
		if (!bar_plugin_load(self, resolved, NULL, &later, &error))
			return g_strdup_printf("error: %s\n", error->message);
		if (later)
			return g_strdup_printf("building %s; it is loaded when "
			                       "that is done\n", resolved);
		return g_strdup_printf("loaded %s\n", resolved);
	}

	if (strcmp(command, "bar-plugin-unload") == 0) {
		if (args == NULL || args[0] == '\0')
			return g_strdup("error: a plugin name is required\n");
		if (!gowl_bar_registry_unload(self->registry, args, &error))
			return g_strdup_printf("error: %s\n", error->message);
		bar_redraw_all(self);
		return g_strdup_printf("unloaded %s\n", args);
	}

	if (strcmp(command, "bar-plugin-reload") == 0) {
		g_autofree gchar *path = NULL;
		gboolean later;

		if (args == NULL || args[0] == '\0')
			return g_strdup("error: a plugin name is required\n");
		path = gowl_bar_registry_dup_source(self->registry, args,
		                                    &error);
		if (path == NULL ||
		    !bar_plugin_load(self, path, args, &later, &error))
			return g_strdup_printf("error: %s\n", error->message);
		if (later)
			return g_strdup_printf("building %s; it is swapped in "
			                       "when that is done\n", path);
		bar_redraw_all(self);
		return g_strdup_printf("reloaded %s\n", args);
	}

	if (strcmp(command, "bar-plugin-clear") == 0) {
		if (args == NULL || args[0] == '\0')
			return g_strdup("error: a plugin name is required\n");
		if (!gowl_bar_registry_clear_quarantine(self->registry, args))
			return g_strdup_printf("'%s' was not quarantined\n",
			                       args);
		return g_strdup_printf("cleared %s\n", args);
	}

	if (strcmp(command, "bar-quarantined") == 0) {
		g_auto(GStrv) names = NULL;
		GString *out;
		gint i;

		names = gowl_bar_registry_list_quarantined(self->registry);
		out = g_string_new(NULL);
		for (i = 0; names != NULL && names[i] != NULL; i++) {
			g_string_append_printf(out, "%s\t%s\n", names[i],
				gowl_bar_registry_quarantine_reason(
					self->registry, names[i]));
		}
		if (out->len == 0)
			g_string_append(out, "nothing is quarantined\n");
		return g_string_free(out, FALSE);
	}

	if (strcmp(command, "bar-widget-action") == 0) {
		g_auto(GStrv) argv = NULL;
		BarItem *item;
		GowlBarInstance *bar = NULL;
		gint index = -1;
		gdouble value = 0.0;
		gboolean ok;

		/* WIDGET ID [INDEX [VALUE]] -- the panel action a click would
		   send, without the panel: what lets a media key turn a TV
		   down.  Delivered under the fault guard like any action. */
		argv = (args != NULL) ? g_strsplit_set(args, " \t", 4) : NULL;
		if (argv == NULL || argv[0] == NULL || argv[0][0] == '\0' ||
		    argv[1] == NULL || argv[1][0] == '\0')
			return g_strdup("error: usage: bar-widget-action "
			                "WIDGET ID [INDEX [VALUE]]\n");
		item = bar_find_item(self, argv[0], &bar);
		if (item == NULL)
			return g_strdup_printf("error: no bar widget named '%s'\n",
			                       argv[0]);
		if (argv[2] != NULL)
			index = (gint)g_ascii_strtoll(argv[2], NULL, 10);
		if (argv[2] != NULL && argv[3] != NULL)
			value = g_ascii_strtod(argv[3], NULL);
		ok = bar_widget_deliver_action(self, item, argv[1], index, value);
		return ok ? g_strdup("ok\n")
		          : g_strdup_printf("error: '%s' faulted and was held "
		                            "back\n", argv[0]);
	}

	if (strcmp(command, "bar-panel") == 0) {
		if (args == NULL || args[0] == '\0') {
			bar_panel_close(self);
			return g_strdup("closed\n");
		}
		gowl_bar_host_open_panel(GOWL_BAR_HOST(self), args);
		return g_strdup_printf("opened %s\n", args);
	}

	if (strcmp(command, "bar-notify") == 0) {
		GowlBarToast *toast;
		g_auto(GStrv) parts = NULL;

		if (args == NULL || args[0] == '\0')
			return g_strdup("error: a summary is required\n");

		/* `summary|body|panel-id' -- enough for a shell one-liner
		   to raise a toast that opens a dropdown. */
		parts = g_strsplit(args, "|", 3);
		toast = gowl_bar_toast_new(parts[0],
			(parts[1] != NULL && parts[1][0] != '\0')
				? parts[1] : NULL);
		if (parts[1] != NULL && parts[2] != NULL &&
		    parts[2][0] != '\0') {
			gowl_bar_toast_set_panel(toast, parts[2]);
			gowl_bar_toast_set_hint(toast, "Click to open");
		}
		gowl_bar_toast_stack_push(self->toasts, toast);
		bar_toast_render(self);
		return g_strdup("ok\n");
	}

	if (strcmp(command, "bar-dismiss") == 0) {
		gowl_bar_toast_stack_clear(self->toasts);
		bar_toast_render(self);
		return g_strdup("ok\n");
	}

	if (strcmp(command, "bar-toast") == 0)
		return bar_command_toast(self, args);

	if (strcmp(command, "bar-toast-close") == 0) {
		if (args == NULL || args[0] == '\0')
			return g_strdup("error: usage: bar-toast-close KEY\n");
		if (!bar_toast_key_allowed(self, args))
			return g_strdup("error: that key is in the reserved "
			                "private: namespace\n");
		return g_strdup(bar_toast_close_key(self, args)
		                ? "ok\n" : "none\n");
	}

	if (strcmp(command, "bar-toasts") == 0) {
		GString *out = g_string_new(NULL);
		guint i, n;

		/* id, urgency, timeout ms, key -- and NEVER the text.
		   Anything that can reach the socket can ask, and notifyd
		   keeps notification text (chat previews, mail subjects,
		   one-time codes) off the socket on purpose; listing the
		   summaries here handed all of it back to any poller.  A
		   private key (notifyd's) is not shown either: knowing it is
		   what would let a client replace or close the toast. */
		n = gowl_bar_toast_stack_size(self->toasts);
		for (i = 0; i < n; i++) {
			GowlBarToast *t;
			const gchar *key = NULL;
			GHashTableIter iter;
			gpointer k, v;
			guint id;

			t = gowl_bar_toast_stack_get(self->toasts, i);
			if (t == NULL)
				continue;
			id = gowl_bar_toast_get_id(t);
			g_hash_table_iter_init(&iter, self->toast_keys);
			while (g_hash_table_iter_next(&iter, &k, &v)) {
				if (GPOINTER_TO_UINT(v) == id) {
					key = k;
					break;
				}
			}
			g_string_append_printf(out, "%u\t%d\t%d\t%s\n", id,
				(gint)gowl_bar_toast_get_urgency(t),
				gowl_bar_toast_get_timeout(t),
				bar_toast_key_public(key) ? key : "");
		}
		return g_string_free(out, FALSE);
	}

	if (strcmp(command, "bar-slot-set") == 0) {
		g_autoptr(JsonNode) root = NULL;
		g_autoptr(JsonObject) built = NULL;
		JsonObject *params;
		BarSlot *slot;
		gboolean created = FALSE;

		if (args == NULL)
			args = "";
		while (g_ascii_isspace(*args))
			args++;

		if (args[0] == '{') {
			/* The whole of a slot, as a JSON object. */
			root = json_from_string(args, &error);
			if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
				return g_strdup_printf("error: %s\n",
					(error != NULL) ? error->message
					                : "a slot is a JSON object");
			params = json_node_get_object(root);
		} else {
			/* `ID TEXT...' -- what a shell one-liner wants: the
			   first word names the slot, the rest of the line is
			   what it says. */
			g_autofree gchar *id = NULL;
			const gchar *rest = args;

			while (*rest != '\0' && !g_ascii_isspace(*rest))
				rest++;
			id = g_strndup(args, (gsize)(rest - args));
			while (g_ascii_isspace(*rest))
				rest++;
			if (id[0] == '\0')
				return g_strdup("error: usage: bar-slot-set ID "
				                "TEXT... | bar-slot-set {JSON}\n");
			built = json_object_new();
			json_object_set_string_member(built, "id", id);
			json_object_set_string_member(built, "text", rest);
			params = built;
		}

		slot = bar_slot_set(self, params, &created, &error);
		if (slot == NULL)
			return g_strdup_printf("error: %s\n", error->message);
		return g_strdup_printf("%s %s\n",
		                       created ? "created" : "updated", slot->id);
	}

	if (strcmp(command, "bar-slot-remove") == 0) {
		g_autofree gchar *id = NULL;
		g_autofree gchar *owner = NULL;

		/* ID [OWNER] */
		bar_split_two(args, &id, &owner);
		if (id == NULL)
			return g_strdup("error: usage: bar-slot-remove ID "
			                "[OWNER]\n");
		if (!bar_slot_remove(self, id, owner, &error))
			return g_strdup_printf("error: %s\n", error->message);
		return g_strdup_printf("removed %s\n", id);
	}

	if (strcmp(command, "bar-slot-clear") == 0) {
		g_autofree gchar *owner = NULL;
		g_autofree gchar *extra = NULL;
		gboolean all;

		/* OWNER, or --all.  Never "all of them" by omission. */
		bar_split_two(args, &owner, &extra);
		if (owner == NULL)
			return g_strdup("error: usage: bar-slot-clear OWNER | "
			                "bar-slot-clear --all\n");
		all = (strcmp(owner, "--all") == 0);
		return g_strdup_printf("removed %u\n",
			bar_slots_remove_matching(self, all ? NULL : owner, 0));
	}

	if (strcmp(command, "bar-slot-list") == 0) {
		g_autofree gchar *owner = NULL;
		g_autofree gchar *extra = NULL;
		g_autofree gchar *text = NULL;
		g_autoptr(JsonNode) node = NULL;

		/* [OWNER] -- one line of JSON, an array in bar order. */
		bar_split_two(args, &owner, &extra);
		node = bar_slot_store_to_json(self->slots, owner);
		text = json_to_string(node, FALSE);
		return g_strdup_printf("%s\n", text);
	}

	return NULL;
}

static void
bar_ipc_iface_init(GowlIpcHandlerInterface *iface)
{
	iface->handle_command = bar_handle_command;
}

/* ----------------------------------------------------------------
 * Module lifecycle
 * ---------------------------------------------------------------- */

static gboolean
bar_activate(GowlModule *mod)
{
	(void)mod;
	return TRUE;
}

static void
bar_disconnect_signals(GowlModuleBar *self)
{
	if (self->compositor == NULL)
		return;

	if (self->focus_handler_id != 0) {
		g_signal_handler_disconnect(self->compositor,
		                            self->focus_handler_id);
		self->focus_handler_id = 0;
	}
	if (self->client_added_id != 0) {
		g_signal_handler_disconnect(self->compositor,
		                            self->client_added_id);
		self->client_added_id = 0;
	}
	if (self->client_removed_id != 0) {
		g_signal_handler_disconnect(self->compositor,
		                            self->client_removed_id);
		self->client_removed_id = 0;
	}
	if (self->renderer_replaced_id != 0) {
		g_signal_handler_disconnect(self->compositor,
		                            self->renderer_replaced_id);
		self->renderer_replaced_id = 0;
	}
	if (self->monitor_removed_id != 0) {
		g_signal_handler_disconnect(self->compositor,
		                            self->monitor_removed_id);
		self->monitor_removed_id = 0;
	}
	if (self->ipc_changed_id != 0) {
		g_signal_handler_disconnect(self->compositor,
		                            self->ipc_changed_id);
		self->ipc_changed_id = 0;
	}
}

/*
 * Drop every pointer into the compositor WITHOUT touching any of it.
 *
 * Reached only when the compositor was finalized first --- an embedder
 * releasing it before the module manager, which is the order a test
 * writes by accident and a shutdown path can reach for real.  By then
 * the wl_display has gone, and the event loop and every source on it
 * with it; the scene has gone, and every node below the root with it.
 * So removing the timers or destroying the scene buffers is a
 * use-after-free, and keeping them is the same bug one tick later.
 * Forgetting them is the only correct answer.
 *
 * Nulling each scene pointer first is what makes that cheap: every
 * destroy helper in this file is guarded on its pointer, so the
 * ordinary teardown below turns into a plain free with no second code
 * path to keep in step.
 *
 * The two wl_event_sources are leaked, because libwayland frees only
 * the sources already removed when a loop is destroyed.  Two structs,
 * once, on the way out of the process -- which is the whole of when
 * this runs.
 */
static void
bar_forget_compositor(GowlModuleBar *self)
{
	gint bi;

	/* The handlers died with the object that carried them, so the ids
	   name nothing and must never be disconnected. */
	self->focus_handler_id     = 0;
	self->client_added_id      = 0;
	self->client_removed_id    = 0;
	self->renderer_replaced_id = 0;
	self->monitor_removed_id   = 0;
	self->ipc_changed_id       = 0;

	self->tick_timer  = NULL;
	self->tip.timer   = NULL;
	self->build_timer = NULL;

	self->panel.scene_buf       = NULL;
	self->toast_layer.scene_buf = NULL;
	self->tip.scene_buf         = NULL;

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];
		GHashTableIter   iter;
		gpointer         value;

		if (bar->surfaces == NULL)
			continue;
		g_hash_table_iter_init(&iter, bar->surfaces);
		while (g_hash_table_iter_next(&iter, NULL, &value)) {
			BarSurface *surface = value;

			surface->scene_buf = NULL;
		}
	}

	/* The IPC server is a different object and may well outlive the
	   compositor; the methods come off it either way.  Held weakly, so
	   if it went first this is a no-op. */
	bar_rpc_uninstall(self);

	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++)
		self->bars[bi].laid_out_for = NULL;

	self->compositor     = NULL;
	self->env.compositor = NULL;
}

/*
 * The compositor is being finalized.
 *
 * A weak REF rather than a weak pointer: a weak pointer can only null
 * one location, and the bar holds the compositor twice --- once for
 * itself and once in the BarEnv every shipped plugin reads through
 * bar_env().  A plugin left pointing at a freed compositor is the same
 * crash one poll later.
 */
static void
bar_on_compositor_gone(gpointer data, GObject *where)
{
	GowlModuleBar *self = data;

	(void)where;

	bar_forget_compositor(self);
	bar_env_set(NULL);
}

/*
 * Give back everything the compositor lent us.
 *
 * One body for deactivate and for shutdown: the two used to differ only
 * in that shutdown also cleared the BarEnv, which meant a deactivate
 * reached without a shutdown left every shipped plugin holding a
 * compositor this module had already let go of.
 */
static void
bar_teardown(GowlModuleBar *self)
{
	if (self->compositor != NULL) {
		g_object_weak_unref(G_OBJECT(self->compositor),
		                    bar_on_compositor_gone, self);
		bar_disconnect_signals(self);
	}

	/* A method left registered would be called with this module as
	   its user data after the module had let go of everything. */
	bar_rpc_uninstall(self);

	if (self->tick_timer != NULL) {
		wl_event_source_remove(self->tick_timer);
		self->tick_timer = NULL;
	}

	if (self->build_timer != NULL) {
		wl_event_source_remove(self->build_timer);
		self->build_timer = NULL;
	}

	bar_tip_hide(self);
	if (self->tip.timer != NULL) {
		wl_event_source_remove(self->tip.timer);
		self->tip.timer = NULL;
	}

	bar_panel_clear_state(self);
	bar_toast_destroy_surface(self);
	bar_destroy_all_surfaces(self);

	bar_env_set(NULL);
	self->compositor     = NULL;
	self->env.compositor = NULL;
}

static void
bar_deactivate(GowlModule *mod)
{
	bar_teardown(GOWL_MODULE_BAR(mod));
}

static const gchar *
bar_get_name(GowlModule *mod)
{
	(void)mod;
	return "bar";
}

static const gchar *
bar_get_description(GowlModule *mod)
{
	(void)mod;
	return "Status bar with pluggable widgets, dropdown panels and toasts";
}

static const gchar *
bar_get_version(GowlModule *mod)
{
	(void)mod;
	return "0.3.0";
}

static void
bar_on_focus_changed(GowlCompositor *comp, GObject *client, gpointer user_data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(user_data);

	(void)comp;
	(void)client;
	g_atomic_int_set(&self->redraw_pending, 1);
	bar_redraw_all(self);
}

static void
bar_on_client_changed(GowlCompositor *comp, GObject *client,
                      gpointer user_data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(user_data);

	(void)comp;
	(void)client;
	bar_redraw_all(self);
}

/*
 * An output went (unplugged, undocked).  Emitted while the GowlMonitor
 * is still alive and already off the compositor's list; the compositor
 * drops its reference straight after, and nothing here holds one.
 *
 * The bar kept three borrowed pointers to monitors -- the open panel's,
 * the tip's and the toast layer's -- and never heard that one went, so
 * a dropdown left open on an external screen when it was unplugged
 * rendered, served its plugin and took keys against a freed monitor
 * (and the tip did the same within 420 ms of an unplug).  And the gone
 * output's bar surfaces stayed in the scene for good, at the old
 * coordinates -- over the live bar when the left screen of two went --
 * one full-width buffer per bar leaked per plug for a dock that names
 * outputs afresh each time.
 */
static void
bar_on_monitor_removed(GowlCompositor *comp, GowlMonitor *mon,
                       gpointer user_data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(user_data);
	const gchar *name;
	gint bi;

	(void)comp;

	if (mon == NULL)
		return;

	if (self->panel.item != NULL && self->panel.monitor == (gpointer)mon) {
		BarItem *item = self->panel.item;
		gpointer previous;

		/* Not bar_panel_close(): it redraws, and a redraw from
		   inside the unplug is a pass over outputs mid-removal.
		   The plugin is still told -- the monitor is alive for the
		   length of this handler. */
		bar_panel_clear_state(self);
		previous = bar_plugin_serve(item->plugin, mon);
		bar_guarded(self, item->plugin, bar_panel_closed_body,
		            item->plugin, "it faulted as its panel closed");
		gowl_bar_plugin_set_monitor(item->plugin, previous);
	}

	if (self->tip.monitor == (gpointer)mon) {
		bar_tip_hide(self);
		self->tip.monitor = NULL;
	}

	if (self->toast_layer.monitor == (gpointer)mon)
		bar_toast_destroy_surface(self);

	name = gowl_monitor_get_name(mon);
	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GowlBarInstance *bar = &self->bars[bi];

		if (name != NULL && bar->surfaces != NULL)
			g_hash_table_remove(bar->surfaces, name);
		/* Identity only, but a new monitor allocated at the same
		   address would otherwise match it. */
		if (bar->laid_out_for == (gpointer)mon)
			bar->laid_out_for = NULL;
	}

	g_atomic_int_set(&self->redraw_pending, 1);
}

/* After a GPU reset.  Every bar, panel, tip and toast was a texture on
   the renderer that just went away, and the scene kept none of their
   pixels.  Forget what was drawn, so each is painted again rather than
   skipped as unchanged. */
static void
bar_on_renderer_replaced(GowlCompositor *comp, gpointer user_data)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(user_data);
	gint bi;

	(void)comp;
	for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++) {
		GHashTableIter iter;
		gpointer value;

		if (self->bars[bi].surfaces == NULL)
			continue;
		g_hash_table_iter_init(&iter, self->bars[bi].surfaces);
		while (g_hash_table_iter_next(&iter, NULL, &value))
			g_clear_pointer(&((BarSurface *)value)->last_signature,
			                g_free);
	}
	g_clear_pointer(&self->toast_layer.last_signature, g_free);

	bar_redraw_all(self);
	if (self->panel.scene_buf != NULL)
		bar_panel_render(self);
	if (self->toast_layer.scene_buf != NULL)
		bar_toast_render(self);
	if (self->tip.scene_buf != NULL)
		bar_tip_render(self);
}

/* Rebuild both slots' themes from the session palette, keeping any
   role the config pinned. */
static void
bar_apply_palette(GowlModuleBar *self)
{
	GowlConfig *config;
	GowlPalette *palette;
	gint i;

	if (self->compositor == NULL)
		return;
	config = gowl_compositor_get_config(GOWL_COMPOSITOR(self->compositor));
	if (config == NULL)
		return;
	palette = gowl_config_get_palette(config);
	if (palette == NULL)
		return;

	for (i = 0; i < GOWL_BAR_POSITION_COUNT; i++)
		gowl_bar_theme_apply_palette(self->bars[i].theme, palette);
}

static void
bar_on_startup(GowlStartupHandler *handler, gpointer compositor)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(handler);
	GowlCompositor *comp = GOWL_COMPOSITOR(compositor);
	GList *monitors, *l;
	struct wl_event_loop *loop;
	g_autofree gchar *culprit = NULL;

	/* Held weakly, so a compositor released before this module takes
	   both of these with it rather than leaving them dangling --- see
	   bar_on_compositor_gone(). */
	if (self->compositor != compositor) {
		if (self->compositor != NULL)
			g_object_weak_unref(G_OBJECT(self->compositor),
			                    bar_on_compositor_gone, self);
		g_object_weak_ref(G_OBJECT(compositor),
		                  bar_on_compositor_gone, self);
	}
	self->compositor     = compositor;
	self->env.compositor = compositor;
	bar_env_set(&self->env);

	bar_apply_palette(self);

	/* Recover before anything is loaded: a plugin that took the last
	   session down must be held back before it gets a second try. */
	culprit = gowl_bar_registry_recover_journal(self->registry);

	bar_scan_plugin_dirs(self);

	self->focus_handler_id = g_signal_connect(compositor, "focus-changed",
		G_CALLBACK(bar_on_focus_changed), self);
	self->client_added_id = g_signal_connect(compositor, "client-added",
		G_CALLBACK(bar_on_client_changed), self);
	self->client_removed_id = g_signal_connect(compositor, "client-removed",
		G_CALLBACK(bar_on_client_changed), self);
	self->renderer_replaced_id = g_signal_connect(compositor,
		"renderer-replaced", G_CALLBACK(bar_on_renderer_replaced), self);
	self->monitor_removed_id = g_signal_connect(compositor,
		"monitor-removed", G_CALLBACK(bar_on_monitor_removed), self);

	/* The slot methods go on whatever IPC server there is now, and
	   follow the compositor to the next one: registering only here
	   would miss cmacs, which starts its socket later. */
	if (self->ipc_changed_id == 0)
		self->ipc_changed_id = g_signal_connect(compositor,
			"ipc-changed", G_CALLBACK(bar_on_ipc_changed), self);
	bar_rpc_install(self);

	/* Slots pushed before there was a compositor, or kept across a
	   deactivate, go back on show. */
	bar_slots_sync(self);

	monitors = gowl_compositor_get_monitors(comp);
	for (l = monitors; l != NULL; l = l->next) {
		GowlMonitor *mon = GOWL_MONITOR(l->data);
		gint bi;

		if (!gowl_monitor_get_enabled(mon))
			continue;
		for (bi = 0; bi < GOWL_BAR_POSITION_COUNT; bi++)
			bar_create_surface(self, &self->bars[bi], mon);
	}

	loop = wl_display_get_event_loop(gowl_compositor_get_wl_display(comp));
	if (loop != NULL) {
		self->tick_timer = wl_event_loop_add_timer(loop, bar_tick, self);
		self->tip.timer = wl_event_loop_add_timer(loop, bar_tip_expire,
		                                          self);
		if (self->tick_timer != NULL)
			wl_event_source_timer_update(self->tick_timer,
			                             bar_tick_ms(self));
		/* Builds a configuration asked for before now, too */
		self->build_timer = wl_event_loop_add_timer(loop,
			bar_build_poll, self);
		if (self->build_timer != NULL && self->builds_pending > 0)
			wl_event_source_timer_update(self->build_timer,
			                             BAR_BUILD_POLL_MS);
	}

	monitors = gowl_compositor_get_monitors(comp);
	for (l = monitors; l != NULL; l = l->next)
		gowl_compositor_arrangelayers(comp, GOWL_MONITOR(l->data));
}

static void
bar_startup_iface_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = bar_on_startup;
}

static void
bar_on_shutdown(GowlShutdownHandler *handler, gpointer compositor)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(handler);

	(void)compositor;

	bar_teardown(self);
}

static void
bar_shutdown_iface_init(GowlShutdownHandlerInterface *iface)
{
	iface->on_shutdown = bar_on_shutdown;
}

/* ----------------------------------------------------------------
 * GObject
 * ---------------------------------------------------------------- */

static void
gowl_module_bar_finalize(GObject *object)
{
	GowlModuleBar *self = GOWL_MODULE_BAR(object);
	gint i;

	/* Drain the pool first: a worker holds a reference to a plugin
	   and will touch it after this returns otherwise. */
	if (self->worker_pool != NULL) {
		g_thread_pool_free(self->worker_pool, FALSE, TRUE);
		self->worker_pool = NULL;
	}
	/* What has not been started is dropped; the one compile that may be
	   running is waited for, as it uses the registry. */
	if (self->build_pool != NULL) {
		g_thread_pool_free(self->build_pool, TRUE, TRUE);
		self->build_pool = NULL;
	}

	/* Idempotent, and the only thing that drops the weak ref when the
	   module is released without ever being deactivated --- a weak ref
	   left on a live compositor would fire into freed memory. */
	bar_teardown(self);

	bar_panel_clear_state(self);
	g_clear_pointer(&self->panel.entries, g_hash_table_unref);
	bar_toast_destroy_surface(self);
	g_clear_pointer(&self->toast_layer.hits, g_array_unref);

	for (i = 0; i < GOWL_BAR_POSITION_COUNT; i++) {
		GowlBarInstance *bar = &self->bars[i];

		g_clear_pointer(&bar->items, g_ptr_array_unref);
		g_clear_pointer(&bar->surfaces, g_hash_table_unref);
		g_clear_pointer(&bar->widget_settings, g_hash_table_unref);
		g_clear_pointer(&bar->theme, gowl_bar_theme_free);
		g_free(bar->anchor_id);
	}

	g_clear_object(&self->registry);
	g_clear_object(&self->toasts);
	g_clear_pointer(&self->sysinfo, bar_sysinfo_free);
	g_clear_pointer(&self->widget_data, g_hash_table_unref);
	/* After the items above: freeing an item is what cuts its slot's
	   link, and a slot freed first would be written to by that. */
	g_clear_pointer(&self->slots, bar_slot_store_free);
	g_free(self->state_dir);
	g_free(self->plugin_dir);
	g_free(self->notify_discard);
	g_free(self->notify_dnd_allow);
	g_clear_pointer(&self->plugin_dirs, g_strfreev);
	g_clear_pointer(&self->scanned_dirs, g_hash_table_unref);
	/* After the pool is drained above: nothing can queue any more. */
	g_clear_pointer(&self->inbox_toasts, g_ptr_array_unref);
	g_clear_pointer(&self->inbox_refresh, g_ptr_array_unref);
	g_clear_pointer(&self->inbox_builds, g_ptr_array_unref);
	g_clear_pointer(&self->missing, g_ptr_array_unref);
	g_mutex_clear(&self->inbox_lock);
	g_clear_pointer(&self->toast_keys, g_hash_table_unref);

	g_clear_object(&self->measure_layout);
	if (self->measure_cr != NULL) {
		cairo_destroy(self->measure_cr);
		self->measure_cr = NULL;
	}
	if (self->measure_surface != NULL) {
		cairo_surface_destroy(self->measure_surface);
		self->measure_surface = NULL;
	}

	bar_env_set(NULL);

	G_OBJECT_CLASS(gowl_module_bar_parent_class)->finalize(object);
}

static void
gowl_module_bar_class_init(GowlModuleBarClass *klass)
{
	GObjectClass *obj_class = G_OBJECT_CLASS(klass);
	GowlModuleClass *mod_class = GOWL_MODULE_CLASS(klass);

	obj_class->finalize = gowl_module_bar_finalize;

	mod_class->activate        = bar_activate;
	mod_class->deactivate      = bar_deactivate;
	mod_class->get_name        = bar_get_name;
	mod_class->get_description = bar_get_description;
	mod_class->get_version     = bar_get_version;
	mod_class->configure       = bar_configure;
}

static void
bar_instance_init(GowlBarInstance *bar, GowlBarPosition position)
{
	memset(bar, 0, sizeof(*bar));

	bar->position   = position;
	bar->enabled    = FALSE;
	bar->visible    = TRUE;
	bar->bar_height = 30;
	bar->anchor     = -1;
	bar->defaults_pending = FALSE;
	bar->theme      = gowl_bar_theme_new();
	bar->items      = g_ptr_array_new_with_free_func(bar_item_free);
	bar->surfaces   = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                        g_free, bar_surface_free);
	bar->widget_settings = g_hash_table_new_full(g_str_hash, g_str_equal,
		g_free, (GDestroyNotify)g_hash_table_unref);

	/* Slightly translucent by default: the bar sits over the
	   wallpaper and reads better as a layer than as a slab. */
	gowl_bar_theme_set_color(bar->theme, GOWL_BAR_COLOR_BASE, "#1e1e2ee6");
	gowl_bar_theme_set_font(bar->theme, "monospace 11");
}

/*
 * The shipped layout, as a settings table.
 *
 * Fed through bar_configure_slot() -- the same path a user
 * configuration takes -- so a default and a configured value cannot
 * diverge in how they are interpreted, and every per-widget key works
 * here exactly as it does in a config file.
 *
 * defaults_pending is put back afterwards, because the rule it drives
 * still has to hold: the FIRST configuration naming any widget list
 * replaces this layout wholesale rather than adding to it.  Without
 * that, a user who lists their own widgets gets them alongside these,
 * and the bar shows two clocks.
 *
 * ORDER.  The right region packs leftwards from the far edge, so the
 * first entry here ends up FURTHEST RIGHT.  The list below therefore
 * reads backwards from what appears on screen, which left to right is:
 * tailscale, cpu, memory, disk, network, battery,
 * notifications --- the bell last, at the very edge, where a bell
 * conventionally lives.  The centre is the
 * other way round -- entries before the anchor sit to its left -- so it
 * reads as it appears: the screenshot, recorder and caffeine buttons,
 * then the clock dead centre, then the weather.
 *
 * Colours name palette ROLES rather than hex, so the whole bar --
 * panels, toasts and third-party widgets included -- follows the
 * session flavour, which is Catppuccin Mocha by default.
 */
static void
bar_apply_shipped_defaults(GowlModuleBar *self)
{
	static const gchar *const top_kv[] = {
		"height",            "30",

		"widgets-left",      "tags title",
		"widgets-center",    "screenshot recorder toggle:caffeine clock weather",
		/* Reversed: first entry lands furthest right. */
		"widgets-right",     "notifications battery network disk memory cpu tailscale",
		"center-anchor",     "clock",

		"cpu-color",         "green",
		"memory-color",      "blue",
		"disk-color",        "yellow",
		"temp-color",        "peach",
		"battery-color",     "teal",
		"clock-color",       "text",
		"weather-color",     "sky",
		"audio-color",       "mauve",
		"network-color",     "sapphire",
		"tailscale-color",   "teal",

		"clock.format",      "%a %b %d  %H:%M",
		"title.max-width",   "520",
		"network.ping-host", "1.1.1.1",

		/* The title reads as a path; splitting it and cycling the
		   palette makes the interesting end easy to find. */
		"title-delimiters",       "-._/: *",
		"title-delimiter-color",  "#585b70",
		"title-palette",
		"#89b4fa #a6e3a1 #f9e2af #f5c2e7 #94e2d5 #cba6f7 #fab387 #89dceb",

		/* Caffeine asks its state-command whether idle inhibition is
		   running and flips it, so the glyph always reflects reality
		   even when something else started it. */
		"toggle:caffeine.state-command", "pgrep -x systemd-inhibit",
		"toggle:caffeine.command-on",
		"sh -c 'systemd-inhibit --what=idle:sleep --why=caffeine "
		"sleep infinity &'",
		"toggle:caffeine.command-off",
		"pkill -f 'systemd-inhibit.*caffeine'",
		/*
		 * A Nerd Font coffee cup (U+F0F4), NOT the emoji U+2615.
		 *
		 * A colour emoji is drawn from a bitmap font with its own
		 * palette baked in, so set_color() does nothing to it: the
		 * button looked exactly the same whether caffeine was on or
		 * off, which is the entire signal the widget exists to give.
		 * Monochrome glyphs take the theme colour.
		 */
		/* Named on hover: the cup says nothing on its own, and this
		   is the widget people could never identify. */
		"toggle:caffeine.tooltip-on",
		"Caffeine on -- the screen will not sleep",
		"toggle:caffeine.tooltip-off",
		"Caffeine off -- click to keep the screen awake",
		"toggle:caffeine.icon-on",  "\xef\x83\xb4",
		"toggle:caffeine.icon-off", "\xef\x83\xb4",
		"toggle:caffeine.color-on",  "yellow",
		"toggle:caffeine.color-off", "muted",
		NULL
	};
	static const gchar *const bottom_kv[] = {
		"enabled",         "true",
		"height",          "26",

		"widgets-left",    "user host git",
		/*
		 * The system tray, dead centre --- deliberately not where
		 * most desktops put one.  The corners of the bottom bar are
		 * already the busy end, and a row of icons that grows and
		 * shrinks as applications start would shove the rest of the
		 * region sideways every time.
		 *
		 * The widget draws nothing at all while the register is off,
		 * so the centre is simply empty in a session that has not
		 * asked for a tray --- `tray: true' in the config, which is
		 * what `cmacs --gowl' sets.
		 */
		"widgets-center",  "tray",
		/* Reversed: reads as ip, podman, bluetooth, display,
		   clipboard left to right.  The clipboard sits at the edge
		   because it is a thing you go to, not a reading you glance
		   at. */
		"widgets-right",   "clipboard display bluetooth podman ip",

		/* The tag row belongs to the top bar; two copies is noise. */
		"tags.visible",    "false",

		"ip-color",        "mauve",
		"podman-color",    "peach",
		"git-color",       "lavender",
		NULL
	};
	static const struct {
		GowlBarPosition           pos;
		const gchar *const *const kv;
	} shipped[] = {
		{ GOWL_BAR_POSITION_TOP,    top_kv },
		{ GOWL_BAR_POSITION_BOTTOM, bottom_kv }
	};
	gsize b;

	for (b = 0; b < G_N_ELEMENTS(shipped); b++) {
		GowlBarInstance *bar = &self->bars[shipped[b].pos];
		GHashTable      *kv;
		gsize            i;

		kv = g_hash_table_new(g_str_hash, g_str_equal);
		for (i = 0; shipped[b].kv[i] != NULL; i += 2)
			g_hash_table_insert(kv,
				(gpointer)shipped[b].kv[i],
				(gpointer)shipped[b].kv[i + 1]);

		bar->enabled = TRUE;
		bar_configure_slot(self, bar, kv);
		g_hash_table_destroy(kv);

		/* Still the shipped layout, so the first real configuration
		   still replaces it rather than adding to it. */
		bar->defaults_pending = TRUE;
	}
}

/*
 * Where a plugin named without a path is looked for, most specific
 * first.
 *
 * @configured is the `plugin-dir' setting, which may name several
 * directories separated by ':' the way PATH does.  It comes first so a
 * user or a development tree can shadow anything shipped, and the
 * remaining entries are always searched, so setting it ADDS somewhere
 * to look rather than cutting off the defaults -- which is what a
 * config key like this is nearly always meant to do.
 *
 * The first entry doubles as the directory scanned wholesale at
 * startup, so dropping a file in it is enough and naming it is
 * optional.
 */
/*
 * Auto-load every plugin sitting in the search path.  Each directory is
 * remembered, so a later rebuild of the path only scans what is new: the
 * registry has no notion of "already loaded this file", and scanning a
 * directory twice would load each plugin in it twice.
 */
static void
bar_scan_plugin_dirs(GowlModuleBar *self)
{
	gint i;

	if (self->plugin_dirs == NULL)
		return;

	for (i = 0; self->plugin_dirs[i] != NULL; i++) {
		const gchar *dir = self->plugin_dirs[i];
		g_auto(GStrv) files = NULL;
		guint f;

		if (g_hash_table_contains(self->scanned_dirs, dir))
			continue;
		g_hash_table_add(self->scanned_dirs, g_strdup(dir));
		files = gowl_bar_registry_list_directory(dir);
		for (f = 0; files[f] != NULL; f++) {
			g_autoptr(GError) error = NULL;
			gboolean later;

			if (!bar_plugin_load(self, files[f], NULL, &later,
			                     &error))
				g_warning("gowl-bar: could not load '%s': %s",
				          files[f], error->message);
		}
	}
}

static void
bar_rebuild_plugin_search_path(GowlModuleBar *self, const gchar *configured)
{
	g_autoptr(GPtrArray) dirs = NULL;
	const gchar *env_dir;

	dirs = g_ptr_array_new_with_free_func(g_free);

	if (configured != NULL && configured[0] != '\0') {
		g_auto(GStrv) parts = g_strsplit(configured, ":", -1);
		gint i;

		for (i = 0; parts[i] != NULL; i++) {
			if (parts[i][0] != '\0')
				g_ptr_array_add(dirs, g_strdup(parts[i]));
		}
	}

	env_dir = g_getenv("GOWL_BAR_PLUGIN_DIR");
	if (env_dir != NULL && env_dir[0] != '\0')
		g_ptr_array_add(dirs, g_strdup(env_dir));

	g_ptr_array_add(dirs, g_build_filename(g_get_user_config_dir(),
	                                       "gowl", "bar-plugins", NULL));
	g_ptr_array_add(dirs, g_build_filename(g_get_user_data_dir(),
	                                       "gowl", "bar-plugins", NULL));
	/*
	 * System locations spelled out rather than taken from
	 * GOWL_DATADIR: that macro reaches a module through a sub-make
	 * which eats the quoting, so -DGOWL_DATADIR=\"/usr/share\" arrives
	 * as a bare path and the expansion is a syntax error.  The same
	 * trap already bit G_LOG_DOMAIN here.
	 */
	g_ptr_array_add(dirs, g_strdup("/usr/local/share/gowl/bar-plugins"));
	g_ptr_array_add(dirs, g_strdup("/usr/share/gowl/bar-plugins"));
	g_ptr_array_add(dirs, NULL);

	g_free(self->plugin_dir);
	self->plugin_dir = g_strdup(g_ptr_array_index(dirs, 0));
	g_strfreev(self->plugin_dirs);
	self->plugin_dirs = g_strdupv((GStrv)dirs->pdata);
	gowl_bar_registry_set_search_path(self->registry,
		(const gchar * const *)dirs->pdata);
}

static void
gowl_module_bar_init(GowlModuleBar *self)
{
	gint i;

	gowl_bar_guard_init();

	for (i = 0; i < GOWL_BAR_POSITION_COUNT; i++)
		bar_instance_init(&self->bars[i], (GowlBarPosition)i);

	self->sysinfo    = bar_sysinfo_new();
	self->toasts     = gowl_bar_toast_stack_new();
	self->state_dir  = g_build_filename(g_get_user_state_dir(), "gowl",
	                                    NULL);
	self->registry   = gowl_bar_registry_new(self->state_dir);
	self->widget_data = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                          g_free, g_free);

	self->scanned_dirs = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                           g_free, NULL);
	bar_rebuild_plugin_search_path(self, NULL);

	self->env.sysinfo    = self->sysinfo;
	self->env.registry   = self->registry;
	self->env.compositor = NULL;
	bar_env_set(&self->env);

	bar_register_core_plugins(self->registry);
	bar_register_system_plugins(self->registry);
	bar_register_net_plugins(self->registry);
	bar_register_desktop_plugins(self->registry);
	bar_register_tray_plugins(self->registry);
	bar_register_tvremote_plugins(self->registry);
	bar_register_devservices_plugins(self->registry);
	bar_register_webmail_plugins(self->registry);
	bar_register_translate_plugins(self->registry);
	bar_register_keywheel_plugins(self->registry);
	bar_register_airewrite_plugins(self->registry);
	bar_register_meeting_plugins(self->registry);
	bar_register_netshares_plugins(self->registry);
	bar_register_assistant_plugins(self->registry);
	bar_register_wowgold_plugins(self->registry);
	bar_register_gabbrev_plugins(self->registry);
	bar_register_slot_plugins(self->registry);

	self->slots = bar_slot_store_new();

	g_signal_connect(self->registry, "plugin-unloaded",
	                 G_CALLBACK(bar_on_plugin_unloaded), self);
	g_signal_connect(self->registry, "plugin-failed",
	                 G_CALLBACK(bar_on_plugin_failed), self);
	g_signal_connect(self->toasts, "changed",
	                 G_CALLBACK(bar_on_toasts_changed), self);

	self->panel.hover_item  = -1;
	self->panel.hover_child = -1;
	self->panel.focus_item  = -1;
	self->panel.focus_child = -1;

	/* Four threads is plenty: the async pollers are subprocess waits,
	   not computation, and a deeper pool only means more concurrent
	   `podman ps' invocations. */
	g_mutex_init(&self->inbox_lock);
	self->inbox_toasts = g_ptr_array_new_with_free_func(
		(GDestroyNotify)gowl_bar_toast_free);
	self->inbox_refresh = g_ptr_array_new();
	self->inbox_builds = g_ptr_array_new_with_free_func(bar_build_free);
	self->missing = g_ptr_array_new_with_free_func(bar_missing_free);
	self->toast_keys = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                         g_free, NULL);
	bar_private_key_init(self);

	self->worker_pool = g_thread_pool_new(bar_work_run, NULL, 4, FALSE,
	                                      NULL);
	self->build_pool = g_thread_pool_new_full(bar_build_run, self,
	                                          bar_build_free, 1, FALSE,
	                                          NULL);

	bar_apply_shipped_defaults(self);
}

/* ----------------------------------------------------------------
 * Shared-object entry point
 * ---------------------------------------------------------------- */

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_BAR;
}
