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
 * gowl-stage.c - Windows that run on no screen anybody is looking at.
 *
 * A "staged" window lives in this compositor, with this compositor's
 * clipboard, fonts, portals and GPU, but is shown on no physical
 * output.  A program (an agent) can watch it, click it and type into it
 * while the person at the desk keeps working, and then hand it over:
 * presenting moves it onto a real monitor and focuses it.
 *
 * Hiding a window the ordinary ways -- a tag nobody views, a hidden
 * overlay, minimize -- disables its scene node, and a disabled node is
 * on no output, so it is sent no frame callbacks and the program stops
 * drawing.  A capture of it is a picture of whatever it last drew.
 *
 * So a staged window gets an output of its own: a headless wlr_output
 * from a headless backend gowl adds to its multi-backend, sized to the
 * window, with a scene output positioned over a cell of the layout
 * plane far from every real monitor (GOWL_STAGE_ORIGIN_*).  The
 * output is NEVER added to the output layout, which is what keeps it
 * invisible to everything that walks outputs -- the cursor cannot
 * reach it, no bar or wallpaper is drawn on it, no client is told
 * about it as a wl_output, and it is not a #GowlMonitor at all
 * (on_new_output ignores it), so no monitor loop has to be taught
 * about it.  The window gets real frame pacing from the output, a
 * capture is a render of that output, and pointer input is hit-tested
 * against the window's own scene tree, so popups and subsurfaces take
 * clicks too.
 *
 * The cell is inside the 16-bit range on purpose: an X11 window is
 * configured in absolute coordinates, and X coordinates are int16.
 *
 * A staged window is also `isembedded' -- the flag the whole core
 * already reads as "not mine to tile, focus, list or animate" -- and on
 * no tag, so focustop() and every VISIBLEON() pass over it.  A dialog
 * whose parent is staged is staged too, on its own output, so nothing
 * a staged program opens lands on the person's screen.
 *
 * Threading: everything here runs on the compositor's thread (the
 * dispatch thread under cmacs --gowl, holding the gowl lock), from
 * wl_event_loop callbacks or from callers that hold that lock.
 */

#include "gowl-core-private.h"
#include "gowl-effects.h"
#include "interfaces/gowl-capture-provider.h"

#include <wlr/backend/headless.h>
#include <wlr/backend/multi.h>
#include <wlr/types/wlr_scene.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif

/* Where the stage cells start, how big one is, and how many fit in a
 * row.  Seven rows of fourteen cells stay inside [-30000, 27344) x
 * [-30000, -1328), clear of any layout that starts at or near 0,0, and
 * inside X11's int16 coordinate space. */
#define GOWL_STAGE_ORIGIN_X     (-30000)
#define GOWL_STAGE_ORIGIN_Y     (-30000)
#define GOWL_STAGE_CELL         (4096)
#define GOWL_STAGE_COLUMNS      (14)
#define GOWL_STAGE_ROWS         (7)
#define GOWL_STAGE_SLOTS        (GOWL_STAGE_COLUMNS * GOWL_STAGE_ROWS)

/* The largest and smallest window a stage takes, and the size a window
 * gets when nobody names one. */
#define GOWL_STAGE_MAX_SIZE     (4000)
#define GOWL_STAGE_MIN_SIZE     (64)
#define GOWL_STAGE_DEFAULT_W    (1280)
#define GOWL_STAGE_DEFAULT_H    (800)

/* Defaults for the limits; gowl_compositor_set_stage_limits() changes
 * them. */
#define GOWL_STAGE_DEFAULT_MAX          (16)
#define GOWL_STAGE_DEFAULT_REFRESH_MHZ  (30000)

/* How far up the process tree a staged pid is looked for: a launcher
 * script or a toolkit's helper is usually one or two levels down. */
#define GOWL_STAGE_PID_DEPTH    (6)

/*
 * One staged window: the output that shows it and what presenting it
 * gives back.
 */
typedef struct {
	GowlCompositor          *compositor;
	GowlClient              *client;
	guint                    slot;
	gint                     x;
	gint                     y;
	gint                     width;
	gint                     height;

	struct wlr_output       *output;
	struct wlr_scene_output *scene_output;
	struct wl_listener       frame;
	struct wl_listener       destroy;
	gboolean                 listening;

	/* What it was before it was staged, for present. */
	guint                    saved_bw;
	gboolean                 saved_floating;

	/* Set by gowl_compositor_stage_ready(): the program working in it
	 * says it is done, and why. */
	gboolean                 ready;
	gchar                   *note;

	/* The pid of the every-window entry that staged it, or 0: presenting
	 * the window, or the program's process exiting, takes
	 * that entry back (see gowl_compositor_stage_pid_full()). */
	pid_t                    every_pid;
} GowlStage;

/*
 * Watches the process of an every-window entry: when it exits, its
 * entry goes, so a process that later reuses the pid is not staged.
 * A pidfd names the process itself, not the number, so a reuse can
 * never be mistaken for the program.  Heap-allocated because the
 * entry it serves moves inside its GArray.
 */
typedef struct {
	GowlCompositor          *compositor;
	pid_t                    pid;
	gint                     pidfd;
	struct wl_event_source  *source;
} GowlStagePidWatch;

/*
 * A pid whose next window is to be staged, and at what size.  An
 * @every entry stages each window the program maps, not only the first,
 * until it is taken back, one of its windows is presented, or the
 * process exits (@watch).
 */
typedef struct {
	pid_t               pid;
	gint                width;
	gint                height;
	gboolean            every;
	GowlStagePidWatch  *watch;
} GowlStagePidEntry;

/* ------------------------------------------------------------------ */
/*  Small helpers                                                     */
/* ------------------------------------------------------------------ */

static guint32
stage_now_msec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (guint32)((guint64)ts.tv_sec * 1000 + (guint64)ts.tv_nsec / 1000000);
}

/* Clamp a requested dimension; 0 or less means "not given". */
static gint
stage_clamp(gint v, gint fallback)
{
	if (v <= 0)
		v = fallback;
	return CLAMP(v, GOWL_STAGE_MIN_SIZE, GOWL_STAGE_MAX_SIZE);
}

/* The parent of @pid from /proc, or 0 when it cannot be read. */
static pid_t
stage_parent_pid(pid_t pid)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	const gchar *close_paren;
	gint ppid;

	if (pid <= 1)
		return 0;
	path = g_strdup_printf("/proc/%d/stat", (gint)pid);
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return 0;
	/* The command name is in parentheses and may hold spaces or a
	 * ')' of its own: the fields follow the LAST ')'. */
	close_paren = strrchr(text, ')');
	if (close_paren == NULL)
		return 0;
	if (sscanf(close_paren + 1, " %*c %d", &ppid) != 1)
		return 0;
	return (pid_t)ppid;
}

/* Whether @pid names a live process (a zombie counts as gone only
 * once it is reaped; the pidfd watch sees the exit itself). */
static gboolean
stage_pid_alive(pid_t pid)
{
	if (pid <= 0)
		return FALSE;
	return kill(pid, 0) == 0 || errno != ESRCH;
}

static gboolean stage_drop_every(GowlCompositor *self, pid_t pid);

/* The watched process exited: its every-window entry goes. */
static gint
stage_pid_exited(gint fd, guint32 mask, gpointer data)
{
	GowlStagePidWatch *w = (GowlStagePidWatch *)data;

	(void)fd;
	(void)mask;
	g_debug("gowl: staged pid %d exited; its every-window entry goes",
	        (gint)w->pid);
	/* Frees @w and removes this source, which libwayland allows from
	 * the source's own callback (it is destroyed after dispatch). */
	stage_drop_every(w->compositor, w->pid);
	return 0;
}

/*
 * Starts watching @pid for its exit on the compositor's wl_event_loop
 * (never GLib's default context: under cmacs that is Emacs's thread).
 * NULL where there is no pidfd (not Linux, a kernel before 5.3, or the
 * process already gone): the entry then lasts until it is taken back,
 * a window is presented, or its last window unmaps after the process
 * has gone (gowl_stage_client_unmapped()).
 */
static GowlStagePidWatch *
stage_pid_watch_new(GowlCompositor *self, pid_t pid)
{
#if defined(__linux__) && defined(SYS_pidfd_open)
	GowlStagePidWatch *w;
	gint fd;

	if (self->event_loop == NULL)
		return NULL;
	fd = (gint)syscall(SYS_pidfd_open, pid, 0);
	if (fd < 0)
		return NULL;
	w = g_new0(GowlStagePidWatch, 1);
	w->compositor = self;
	w->pid = pid;
	w->pidfd = fd;
	w->source = wl_event_loop_add_fd(self->event_loop, fd,
		WL_EVENT_READABLE, stage_pid_exited, w);
	if (w->source == NULL) {
		close(fd);
		g_free(w);
		return NULL;
	}
	return w;
#else
	(void)self;
	(void)pid;
	return NULL;
#endif
}

/* GArray clear func: an entry that goes takes its watch with it. */
static void
stage_pid_entry_clear(gpointer data)
{
	GowlStagePidEntry *e = (GowlStagePidEntry *)data;
	GowlStagePidWatch *w = e->watch;

	e->watch = NULL;
	if (w == NULL)
		return;
	if (w->source != NULL)
		wl_event_source_remove(w->source);
	if (w->pidfd >= 0)
		close(w->pidfd);
	g_free(w);
}

/* The client of @self whose staging state is @st, for the listeners. */
static GowlStage *
stage_of(GowlClient *c)
{
	return c != NULL ? (GowlStage *)c->stage : NULL;
}

/* A free cell, or -1 when every one the limit allows is taken. */
static gint
stage_free_slot(GowlCompositor *self)
{
	gboolean used[GOWL_STAGE_SLOTS];
	GList *l;
	guint i, limit;

	memset(used, 0, sizeof(used));
	for (l = self->stages; l != NULL; l = l->next) {
		GowlStage *st = (GowlStage *)l->data;

		if (st->slot < GOWL_STAGE_SLOTS)
			used[st->slot] = TRUE;
	}
	limit = MIN(self->stage_max, (guint)GOWL_STAGE_SLOTS);
	if (g_list_length(self->stages) >= limit)
		return -1;
	for (i = 0; i < GOWL_STAGE_SLOTS; i++)
		if (!used[i])
			return (gint)i;
	return -1;
}

/* Push one text event for the IPC socket; the wire formatter turns
 * it into window.staged / window.presented / ... */
static void
stage_event(GowlCompositor *self, GowlClient *c, const gchar *what)
{
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT stage %s %u", what, c->id);
}

/* ------------------------------------------------------------------ */
/*  The output                                                        */
/* ------------------------------------------------------------------ */

/*
 * A frame on a stage output: render what the window drew and tell it
 * it may draw the next one.  The headless output asks for frames only
 * while something is damaged or a frame callback is pending (the
 * scene schedules one either way), so an idle staged window costs
 * nothing.
 */
static void
stage_on_frame(struct wl_listener *listener, void *data)
{
	GowlStage *st = wl_container_of(listener, st, frame);
	struct timespec now;

	(void)data;
	if (st->scene_output == NULL)
		return;
	wlr_scene_output_commit(st->scene_output, NULL);
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(st->scene_output, &now);
}

/* Disconnect the output's listeners, once. */
static void
stage_unlisten(GowlStage *st)
{
	if (!st->listening)
		return;
	wl_list_remove(&st->frame.link);
	wl_list_remove(&st->destroy.link);
	st->listening = FALSE;
}

/*
 * The output went away under us -- the backend is being destroyed at
 * shutdown.  wlroots destroys the scene output with it.  The window
 * stays staged with nothing showing it, which is only ever true for
 * the moment between this and its own teardown.
 */
static void
stage_on_destroy(struct wl_listener *listener, void *data)
{
	GowlStage *st = wl_container_of(listener, st, destroy);

	(void)data;
	stage_unlisten(st);
	st->output = NULL;
	st->scene_output = NULL;
}

/* Commit @st's output at its size and the stage refresh. */
static gboolean
stage_commit_mode(GowlStage *st)
{
	struct wlr_output_state state;
	gboolean ok;

	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	wlr_output_state_set_custom_mode(&state, st->width, st->height,
	                                 st->compositor->stage_refresh_mhz);
	wlr_output_state_set_scale(&state, 1);
	ok = wlr_output_commit_state(st->output, &state);
	wlr_output_state_finish(&state);
	return ok;
}

/*
 * Make @st's output and scene output.  The headless backend announces
 * the output on the multi-backend, and on_new_output passes over it
 * (gowl_stage_owns_output), so nothing else ever sees it.
 */
static gboolean
stage_output_create(GowlStage *st, GError **error)
{
	GowlCompositor *self = st->compositor;
	g_autofree gchar *name = NULL;

	st->output = wlr_headless_add_output(self->stage_backend,
	                                     (unsigned int)st->width,
	                                     (unsigned int)st->height);
	if (st->output == NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		            "the stage backend made no output");
		return FALSE;
	}
	name = g_strdup_printf("STAGE-%u", st->slot);
	wlr_output_set_name(st->output, name);
	wlr_output_set_description(st->output, "gowl stage (never shown)");

	if (!wlr_output_init_render(st->output, self->allocator, self->renderer)) {
		wlr_output_destroy(st->output);
		st->output = NULL;
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		            "the stage output would not take the renderer");
		return FALSE;
	}
	if (!stage_commit_mode(st))
		g_warning("gowl: stage %s: the first mode commit failed", name);

	st->scene_output = wlr_scene_output_create(self->scene, st->output);
	if (st->scene_output == NULL) {
		wlr_output_destroy(st->output);
		st->output = NULL;
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		            "no scene output for the stage");
		return FALSE;
	}
	wlr_scene_output_set_position(st->scene_output, st->x, st->y);

	st->frame.notify = stage_on_frame;
	wl_signal_add(&st->output->events.frame, &st->frame);
	st->destroy.notify = stage_on_destroy;
	wl_signal_add(&st->output->events.destroy, &st->destroy);
	st->listening = TRUE;

	wlr_output_schedule_frame(st->output);
	return TRUE;
}

/* Destroy @st's output, if it still has one. */
static void
stage_output_destroy(GowlStage *st)
{
	struct wlr_output *output = st->output;

	stage_unlisten(st);
	if (st->scene_output != NULL) {
		wlr_scene_output_destroy(st->scene_output);
		st->scene_output = NULL;
	}
	st->output = NULL;
	if (output != NULL)
		wlr_output_destroy(output);
}

/* A new staging record for @c, not yet in the list, with no output. */
static GowlStage *
stage_new(GowlCompositor *self, GowlClient *c, guint slot, gint w, gint h)
{
	GowlStage *st = g_new0(GowlStage, 1);

	st->compositor = self;
	st->client = c;
	st->slot = slot;
	st->x = GOWL_STAGE_ORIGIN_X + (gint)(slot % GOWL_STAGE_COLUMNS) * GOWL_STAGE_CELL;
	st->y = GOWL_STAGE_ORIGIN_Y + (gint)(slot / GOWL_STAGE_COLUMNS) * GOWL_STAGE_CELL;
	st->width = w;
	st->height = h;
	st->saved_bw = c->bw;
	st->saved_floating = c->isfloating;
	return st;
}

static void
stage_free(GowlStage *st)
{
	stage_output_destroy(st);
	g_free(st->note);
	g_free(st);
}

/*
 * Put @c's content on @st's cell, borderless, at the stage size, and
 * enable its node in the floating layer.  The scene node has to be
 * enabled -- a disabled node is on no output, which is the whole
 * problem this file exists for -- and no real output looks at the
 * cell, so enabling it shows it nowhere a person can see.
 */
static void
stage_place(GowlCompositor *self, GowlClient *c, GowlStage *st)
{
	c->bw = 0;
	if (c->scene != NULL) {
		wlr_scene_node_reparent(&c->scene->node,
		                        self->layers[GOWL_SCENE_LAYER_FLOAT]);
		wlr_scene_node_set_enabled(&c->scene->node, TRUE);
	}
	gowl_compositor_place_client(self, c, st->x, st->y, st->width,
	                             st->height + GOWL_CLIENT_INSET_TOP(c));
}

/* ------------------------------------------------------------------ */
/*  Lifecycle (private, called from gowl-compositor.c)                */
/* ------------------------------------------------------------------ */

/**
 * gowl_stage_init:
 * @self: the compositor, its backend just created
 *
 * Adds the stage's headless backend to the multi-backend, before
 * wlr_backend_start() starts them all.  GOWL_STAGE=0 in the environment
 * leaves staging off; so does a backend that is not a multi-backend.
 */
void
gowl_stage_init(GowlCompositor *self)
{
	const gchar *env = g_getenv("GOWL_STAGE");

	self->stage_max = GOWL_STAGE_DEFAULT_MAX;
	self->stage_refresh_mhz = GOWL_STAGE_DEFAULT_REFRESH_MHZ;
	self->stage_pids = g_array_new(FALSE, FALSE, sizeof(GowlStagePidEntry));
	g_array_set_clear_func(self->stage_pids, stage_pid_entry_clear);

	if (env != NULL && g_strcmp0(env, "0") == 0) {
		g_debug("gowl: staging is off (GOWL_STAGE=0)");
		return;
	}
	if (!wlr_backend_is_multi(self->backend)) {
		g_warning("gowl: the backend is not a multi-backend; "
		          "windows cannot be staged");
		return;
	}
	self->stage_backend = wlr_headless_backend_create(self->event_loop);
	if (self->stage_backend == NULL) {
		g_warning("gowl: no headless backend for the stage; "
		          "windows cannot be staged");
		return;
	}
	if (!wlr_multi_backend_add(self->backend, self->stage_backend)) {
		g_warning("gowl: the multi-backend refused the stage backend; "
		          "windows cannot be staged");
		wlr_backend_destroy(self->stage_backend);
		self->stage_backend = NULL;
	}
}

/**
 * gowl_stage_fini:
 * @self: the compositor, before its backend is destroyed
 *
 * Destroys every stage output still standing.  The stage backend
 * itself is owned by the multi-backend and goes with it.
 */
void
gowl_stage_fini(GowlCompositor *self)
{
	GList *l;

	for (l = self->stages; l != NULL; l = l->next) {
		GowlStage *st = (GowlStage *)l->data;

		if (st->client != NULL) {
			st->client->stage = NULL;
			st->client->isstaged = FALSE;
		}
		stage_free(st);
	}
	g_list_free(self->stages);
	self->stages = NULL;
	g_clear_pointer(&self->stage_pids, g_array_unref);
	self->stage_backend = NULL;
}

/**
 * gowl_stage_owns_output:
 * @self: the compositor
 * @output: a new output
 *
 * Returns: %TRUE for a stage output, which on_new_output must leave alone
 */
gboolean
gowl_stage_owns_output(GowlCompositor *self, struct wlr_output *output)
{
	return self->stage_backend != NULL && output != NULL
	       && output->backend == self->stage_backend;
}

/**
 * gowl_stage_claim_on_map:
 * @self: the compositor
 * @c: a window being mapped, before setmon() gives it a tag and focus
 * @parent: (nullable): the window it is a dialog of
 *
 * Decides whether @c maps staged: its pid (or an ancestor's, a few
 * levels up) was named by gowl_compositor_stage_pid(), or it is a
 * dialog of a staged window.  A claimed window is marked staged now --
 * embedded, floating, not fullscreen -- so setmon() puts it on no tag
 * and does not focus it; gowl_stage_place_claimed() gives it its
 * output once the map's placement has run.
 *
 * Returns: %TRUE when @c was claimed
 */
/*
 * stage_drop_every:
 *
 * Takes back the every-window entry for @pid, if there is one.
 * Returns TRUE when one was removed.
 */
static gboolean
stage_drop_every(GowlCompositor *self, pid_t pid)
{
	guint i;
	gboolean removed = FALSE;

	if (self->stage_pids == NULL || pid <= 0)
		return FALSE;
	for (i = self->stage_pids->len; i > 0; i--) {
		GowlStagePidEntry *e = &g_array_index(self->stage_pids,
			GowlStagePidEntry, i - 1);

		if (e->pid == pid && e->every) {
			g_array_remove_index_fast(self->stage_pids, i - 1);
			removed = TRUE;
		}
	}
	return removed;
}

/*
 * stage_every_left:
 *
 * Whether a staged window other than @except came from the every-window
 * entry for @pid.
 */
static gboolean
stage_every_left(GowlCompositor *self, pid_t pid, GowlStage *except)
{
	GList *l;

	for (l = self->stages; l != NULL; l = l->next) {
		GowlStage *st = (GowlStage *)l->data;

		if (st != except && st->every_pid == pid)
			return TRUE;
	}
	return FALSE;
}

gboolean
gowl_stage_claim_on_map(GowlCompositor *self, GowlClient *c, GowlClient *parent)
{
	gint width = 0, height = 0;
	gboolean claim = FALSE;
	pid_t every_pid = 0;
	gint slot;

	if (self->stage_backend == NULL || c->isstaged || c->isembedded)
		return FALSE;

	if (parent != NULL && parent->isstaged) {
		/* A dialog: its own size, whatever the toolkit asks. */
		width = c->geom.width;
		height = c->geom.height;
		claim = TRUE;
	} else if (self->stage_pids != NULL && self->stage_pids->len > 0) {
		pid_t pid = gowl_client_get_pid(c);
		guint depth, i;

		for (depth = 0; depth < GOWL_STAGE_PID_DEPTH && pid > 1 && !claim;
		     depth++) {
			for (i = 0; i < self->stage_pids->len; i++) {
				GowlStagePidEntry *e = &g_array_index(self->stage_pids,
					GowlStagePidEntry, i);

				if (e->pid != pid)
					continue;
				width = e->width;
				height = e->height;
				/* A one-shot entry is spent; an every-window one
				 * stays for the program's next window. */
				if (e->every)
					every_pid = e->pid;
				else
					g_array_remove_index_fast(self->stage_pids, i);
				claim = TRUE;
				break;
			}
			pid = stage_parent_pid(pid);
		}
	}
	if (!claim)
		return FALSE;

	slot = stage_free_slot(self);
	if (slot < 0) {
		/* Asked for, and not to be had.  It must not map on screen
		 * either: nothing but the person presents a window an agent
		 * opened, and an ordinary map would take the keyboard.  So
		 * it maps minimized -- on no tag, never focused -- and
		 * gowl_stage_place_claimed() tells whoever listens.  setmon()
		 * keeps a minimized window on no tag and remembers the tags
		 * it would have had, for the restore. */
		g_message("gowl: every stage is taken (%u); %s maps minimized",
		          self->stage_max,
		          c->app_id != NULL ? c->app_id : "a window");
		c->isminimized = TRUE;
		c->stage_refused = TRUE;
		/* And the bottom of the focus stack, as a no-focus rule
		 * does: a new window is pushed on top, and the top is what
		 * "the focused window" means to everything that asks. */
		self->fstack = g_list_remove(self->fstack, c);
		self->fstack = g_list_append(self->fstack, c);
		return FALSE;
	}

	c->stage = stage_new(self, c, (guint)slot,
	                     stage_clamp(width, GOWL_STAGE_DEFAULT_W),
	                     stage_clamp(height, GOWL_STAGE_DEFAULT_H));
	stage_of(c)->every_pid = every_pid;
	c->isstaged = TRUE;
	c->isembedded = TRUE;
	c->isfloating = TRUE;
	c->isfullscreen = FALSE;
	c->issticky = FALSE;
	c->pending_rule_geom_set = FALSE;
	self->stages = g_list_append(self->stages, c->stage);
	return TRUE;
}

/*
 * @c was to map staged and could not, and maps minimized instead (see
 * gowl_stage_claim_on_map()).  Tell the IPC socket and the signal's
 * listeners (cmacs raises a toast), so the person learns there is a
 * window to restore, and the minimize listeners, as a minimize would.
 */
static void
stage_refused(GowlCompositor *self, GowlClient *c)
{
	c->stage_refused = FALSE;
	g_signal_emit_by_name(self, "client-minimized", c, TRUE);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT client-minimized %u", c->id);
	stage_event(self, c, "refused");
	gowl_compositor_emit_stage_changed(self, c, "refused",
		"no stage was free; it is minimized, restore it to see it");
}

/**
 * gowl_stage_place_claimed:
 * @self: the compositor
 * @c: a window gowl_stage_claim_on_map() claimed, now through setmon()
 *
 * Gives @c its output and puts it on it.  A window that could not be
 * staged (no free stage, or no output for it) is left minimized --
 * never on screen, never focused -- and reported as "refused".
 */
void
gowl_stage_place_claimed(GowlCompositor *self, GowlClient *c)
{
	GowlStage *st = stage_of(c);
	g_autoptr(GError) error = NULL;

	/* Refused at claim time (no free stage): it stays minimized, and
	 * gowl_stage_announce_refused() reports it once it is listed. */
	if (c->stage_refused)
		return;
	if (!c->isstaged || st == NULL || st->output != NULL)
		return;
	if (!stage_output_create(st, &error)) {
		g_warning("gowl: could not stage %s: %s; it maps minimized",
		          c->app_id != NULL ? c->app_id : "a window",
		          error->message);
		/* Not presented: that would put an agent's window on the
		 * person's screen with the keyboard.  Undo the claim and
		 * hold it minimized, as for a full stage.  setmon() already
		 * put it on no tag (it was staged then), so the tags it
		 * restores to are the selected output's view. */
		/* The pid's every-window entry stays, as for a full stage:
		 * dropping it made the program's NEXT window (its main window
		 * after a splash, a dialog) map on screen with the keyboard. */
		self->stages = g_list_remove(self->stages, st);
		c->stage = NULL;
		c->isstaged = FALSE;
		c->isembedded = FALSE;
		c->bw = st->saved_bw;
		c->isfloating = st->saved_floating;
		stage_free(st);
		c->isminimized = TRUE;
		c->minimized_tags = c->mon != NULL
			? c->mon->tagset[c->mon->seltags] : 1;
		c->tags = 0;
		self->fstack = g_list_remove(self->fstack, c);
		self->fstack = g_list_append(self->fstack, c);
		if (c->mon != NULL)
			gowl_compositor_arrange(self, c->mon);
		/* Reported by gowl_stage_announce_refused(), after the map
		 * has announced the window. */
		c->stage_refused = TRUE;
		return;
	}
	c->tags = 0;
	stage_place(self, c, st);
	stage_event(self, c, "staged");
	gowl_compositor_emit_stage_changed(self, c, "staged", NULL);
}

/**
 * gowl_stage_announce_refused:
 * @self: the compositor
 * @c: a window at the end of its map
 *
 * Reports a window that was to be staged and maps minimized instead
 * (see gowl_stage_place_claimed()).  on_client_map() calls it last,
 * after "client-added", the taskbar listing and the IPC client-added
 * event: reported from gowl_stage_place_claimed() itself, listeners
 * heard "client-minimized" and "stage refused" for an id they had
 * never seen.  A no-op for every other window.
 */
void
gowl_stage_announce_refused(GowlCompositor *self, GowlClient *c)
{
	if (!c->stage_refused)
		return;
	stage_refused(self, c);
}

/**
 * gowl_stage_client_unmapped:
 * @self: the compositor
 * @c: a window being unmapped
 *
 * A staged window that closes takes its stage with it.
 */
void
gowl_stage_client_unmapped(GowlCompositor *self, GowlClient *c)
{
	GowlStage *st = stage_of(c);

	if (!c->isstaged || st == NULL)
		return;
	stage_event(self, c, "closed");
	gowl_compositor_emit_stage_changed(self, c, "closed", NULL);
	/* The entry lives as long as the PROCESS, not its windows: a
	 * splash that gives way to the main window, or a toplevel hidden
	 * and shown again, unmaps the program's last staged window while
	 * it carries on -- dropping the entry here put its next window on
	 * the person's screen with the keyboard.  The pidfd watch takes the
	 * entry back when the process exits; without one (no pidfd), it
	 * goes here once the last window is gone AND the process with it,
	 * so a process that later reuses the pid is not staged by it. */
	if (st->every_pid > 0 && !stage_every_left(self, st->every_pid, st)
	    && !stage_pid_alive(st->every_pid))
		stage_drop_every(self, st->every_pid);
	self->stages = g_list_remove(self->stages, st);
	c->stage = NULL;
	c->isstaged = FALSE;
	c->isembedded = FALSE;
	c->bw = st->saved_bw;
	c->isfloating = st->saved_floating;
	stage_free(st);
}

/* ------------------------------------------------------------------ */
/*  Public API                                                        */
/* ------------------------------------------------------------------ */

/**
 * gowl_compositor_set_stage_limits:
 * @self: a #GowlCompositor
 * @max_windows: how many windows may be staged at once, 1..98, or 0
 *   to keep the current limit
 * @refresh_mhz: the stage outputs' refresh in mHz (e.g. 30000), or 0
 *   to keep the current one
 *
 * Applies to stages made from now on; standing ones keep their rate.
 */
void
gowl_compositor_set_stage_limits(
	GowlCompositor *self,
	guint           max_windows,
	gint            refresh_mhz
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (max_windows > 0)
		self->stage_max = MIN(max_windows, (guint)GOWL_STAGE_SLOTS);
	if (refresh_mhz > 0)
		self->stage_refresh_mhz = CLAMP(refresh_mhz, 1000, 240000);
}

/**
 * gowl_compositor_stage_available:
 * @self: a #GowlCompositor
 *
 * Returns: %TRUE when windows can be staged in this session
 */
gboolean
gowl_compositor_stage_available(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	return self->stage_backend != NULL;
}

/**
 * gowl_compositor_stage_pid:
 * @self: a #GowlCompositor
 * @pid: a process about to open a window
 * @width: the stage width, or 0 for the default
 * @height: the stage height, or 0 for the default
 *
 * The next window @pid -- or a descendant of it a few levels down --
 * maps is staged instead of shown, and never takes focus on the way.
 * Consumed by that first window.
 */
void
gowl_compositor_stage_pid(
	GowlCompositor *self,
	pid_t           pid,
	gint            width,
	gint            height
){
	gowl_compositor_stage_pid_full(self, pid, width, height, FALSE);
}

/**
 * gowl_compositor_stage_pid_full:
 * @self: a #GowlCompositor
 * @pid: a process about to open windows
 * @width: the stage width, or 0 for the default
 * @height: the stage height, or 0 for the default
 * @every: %FALSE to stage only the next window, as
 *   gowl_compositor_stage_pid() does; %TRUE to stage every window @pid
 *   (or a descendant) maps
 *
 * An @every entry is for a program moved in from another compositor
 * (gowl-hop), whose windows all map at once and which may open more
 * while it is staged, and for an agent's program (cmacs stage_spawn).
 * It is taken back when one of its windows is presented, when the
 * process @pid exits, or by gowl_compositor_forget_stage_pid() -- NOT
 * when its last staged window unmaps, since a program whose splash or
 * hidden toplevel goes away maps its next window soon after.  A second
 * @every entry for the same pid replaces the first.
 */
void
gowl_compositor_stage_pid_full(
	GowlCompositor *self,
	pid_t           pid,
	gint            width,
	gint            height,
	gboolean        every
){
	GowlStagePidEntry e;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(pid > 0);

	if (self->stage_pids == NULL)
		return;
	if (every)
		stage_drop_every(self, pid);
	e.pid = pid;
	e.width = width;
	e.height = height;
	e.every = every ? TRUE : FALSE;
	e.watch = every ? stage_pid_watch_new(self, pid) : NULL;
	g_array_append_val(self->stage_pids, e);
}

/**
 * gowl_compositor_forget_stage_pid:
 * @self: a #GowlCompositor
 * @pid: a pid given to gowl_compositor_stage_pid() or
 *   gowl_compositor_stage_pid_full()
 *
 * Takes back every entry for @pid that no window has used yet, and its
 * every-window entry: windows @pid maps from now on are shown as usual.
 * Windows already staged stay staged.
 *
 * Returns: %TRUE when there was an entry to take back
 */
gboolean
gowl_compositor_forget_stage_pid(
	GowlCompositor *self,
	pid_t           pid
){
	guint i;
	gboolean removed = FALSE;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	if (self->stage_pids == NULL || pid <= 0)
		return FALSE;
	for (i = self->stage_pids->len; i > 0; i--) {
		if (g_array_index(self->stage_pids, GowlStagePidEntry,
		                  i - 1).pid == pid) {
			g_array_remove_index_fast(self->stage_pids, i - 1);
			removed = TRUE;
		}
	}
	return removed;
}

/**
 * gowl_compositor_stage_client:
 * @self: a #GowlCompositor
 * @client: a mapped window on a monitor
 * @width: the stage width, or 0 for the window's current width
 * @height: the stage height, or 0 for the window's current height
 * @error: (nullable): return location for a #GError
 *
 * Takes a window off the screen and onto a stage of its own: it keeps
 * running and drawing, and can be captured and driven, but no monitor
 * shows it.  Its tile closes and its focus passes on.
 *
 * Returns: %TRUE when @client is staged
 */
gboolean
gowl_compositor_stage_client(
	GowlCompositor *self,
	GowlClient     *client,
	gint            width,
	gint            height,
	GError        **error
){
	GowlStage *st;
	GowlMonitor *old_mon;
	gboolean had_focus;
	gint slot;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);

	if (self->stage_backend == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
		                    "staging is not available in this session");
		return FALSE;
	}
	if (client->isstaged) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
		                    "the window is already staged");
		return FALSE;
	}
	/* An embedded window belongs to its host, an overlay to its panel
	 * and an override-redirect popup to the window that opened it. */
	if (client->isembedded || client->isoverlay
	    || g_list_find(self->clients, client) == NULL
	    || gowl_client_get_wlr_surface(client) == NULL
	    || client->scene == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		                    "only an ordinary mapped window can be staged");
		return FALSE;
	}
	slot = stage_free_slot(self);
	if (slot < 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
		            "every stage is taken (%u)", self->stage_max);
		return FALSE;
	}

	had_focus = gowl_compositor_get_focused_client(self) == client;
	old_mon = client->mon;

	if (client->isfullscreen)
		gowl_compositor_set_client_fullscreen(self, client, FALSE);
	gowl_compositor_abandon_interactive(self, client);
	if (client == self->confine_client)
		gowl_compositor_release_pointer_confine(self, "staged");

	st = stage_new(self, client, (guint)slot,
	               stage_clamp(width, client->geom.width - 2 * (gint)client->bw),
	               stage_clamp(height, client->geom.height - 2 * (gint)client->bw
	                                   - GOWL_CLIENT_INSET_TOP(client)));
	if (!stage_output_create(st, error)) {
		stage_free(st);
		return FALSE;
	}

	/* End any tile animation; the stage presents it from here. */
	gowl_effects_client_event(self, client, GOWL_SCENE_EFFECT_DESTROY,
	                          NULL, FALSE);

	/* Off the taskbars and the window list, as an embedded window is. */
	gowl_foreign_toplevel_client_unmap(client);
	if (self->capture_provider != NULL)
		gowl_capture_provider_remove_window(
			(GowlCaptureProvider *)self->capture_provider, client);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT client-removed %u", client->id);

	client->stage = st;
	client->isstaged = TRUE;
	client->isembedded = TRUE;
	client->isfloating = TRUE;
	client->issticky = FALSE;
	client->tags = 0;
	self->stages = g_list_append(self->stages, st);
	self->fstack = g_list_remove(self->fstack, client);
	self->fstack = g_list_append(self->fstack, client);

	stage_place(self, client, st);

	/* Close the gap it leaves, and hand its focus on. */
	if (old_mon != NULL)
		gowl_compositor_arrange(self, old_mon);
	if (had_focus)
		gowl_compositor_focus_client(self, focustop_public(self, self->selmon),
		                             TRUE);

	stage_event(self, client, "staged");
	gowl_compositor_emit_stage_changed(self, client, "staged", NULL);
	return TRUE;
}

/**
 * gowl_compositor_present_client:
 * @self: a #GowlCompositor
 * @client: a staged window
 * @monitor: (nullable): where it goes; %NULL for the selected output
 *
 * Takes a window off its stage and onto a monitor's current tags, the
 * way it would have mapped there, and focuses it -- unless a launcher,
 * a popup or the lock screen holds the keyboard, which keeps it.
 *
 * Returns: %TRUE when @client was staged and is now on @monitor
 */
gboolean
gowl_compositor_present_client(
	GowlCompositor *self,
	GowlClient     *client,
	GowlMonitor    *monitor
){
	GowlStage *st;
	gint w, h;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);

	st = stage_of(client);
	if (!client->isstaged || st == NULL)
		return FALSE;

	if (monitor == NULL)
		monitor = self->selmon != NULL ? self->selmon : client->mon;

	/* Presenting a window presents its program: windows it opens from
	 * now on are shown like any other's. */
	if (st->every_pid > 0)
		stage_drop_every(self, st->every_pid);

	/* The stage goes first: from here the window is ordinary again. */
	w = st->width;
	h = st->height;
	self->stages = g_list_remove(self->stages, st);
	client->stage = NULL;
	client->isstaged = FALSE;
	client->isembedded = FALSE;
	client->bw = st->saved_bw;
	client->isfloating = st->saved_floating;
	stage_free(st);

	if (monitor == NULL) {
		/* No monitor at all (a headless session with every output
		 * gone): nothing to show it on.  It stays mapped, hidden. */
		wlr_scene_node_set_enabled(&client->scene->node, FALSE);
		return TRUE;
	}

	/* Somewhere on the monitor to start from, so neither the tile nor
	 * the float animates in from the stage's far-away cell. */
	client->geom.width = MIN(w + 2 * (gint)client->bw, monitor->w.width);
	client->geom.height = MIN(h + 2 * (gint)client->bw
	                          + GOWL_CLIENT_INSET_TOP(client),
	                          monitor->w.height);
	client->geom.x = monitor->w.x + (monitor->w.width - client->geom.width) / 2;
	client->geom.y = monitor->w.y + (monitor->w.height - client->geom.height) / 2;

	client->tags = monitor->tagset[monitor->seltags];
	if (client->mon != monitor)
		gowl_compositor_move_client(self, client, monitor, client->tags);
	gowl_compositor_set_floating(self, client, client->isfloating);
	gowl_compositor_arrange(self, monitor);

	/* Back on the taskbars and the window list. */
	gowl_foreign_toplevel_client_map(self, client);
	if (self->capture_provider != NULL)
		gowl_capture_provider_add_window(
			(GowlCaptureProvider *)self->capture_provider, client);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT client-added %u %s",
		                    client->id,
		                    client->app_id != NULL ? client->app_id : "");

	if (!gowl_compositor_keyboard_is_grabbed(self) && !self->locked)
		gowl_compositor_focus_client(self, client, TRUE);

	stage_event(self, client, "presented");
	gowl_compositor_emit_stage_changed(self, client, "presented", NULL);
	return TRUE;
}

/**
 * gowl_compositor_client_is_staged:
 * @self: a #GowlCompositor
 * @client: a window
 *
 * Returns: %TRUE when @client is on a stage
 */
gboolean
gowl_compositor_client_is_staged(GowlCompositor *self, GowlClient *client)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);
	return client->isstaged;
}

/**
 * gowl_compositor_get_staged_clients:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer container) (element-type GowlClient): the staged
 *   windows, oldest first
 */
GList *
gowl_compositor_get_staged_clients(GowlCompositor *self)
{
	GList *out = NULL, *l;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	for (l = self->stages; l != NULL; l = l->next) {
		GowlStage *st = (GowlStage *)l->data;

		if (st->client != NULL)
			out = g_list_prepend(out, st->client);
	}
	return g_list_reverse(out);
}

/**
 * gowl_compositor_get_stage_info:
 * @self: a #GowlCompositor
 * @client: a staged window
 * @width: (out) (optional): the stage width
 * @height: (out) (optional): the stage height
 * @ready: (out) (optional): whether it was marked ready
 * @note: (out) (optional) (transfer none) (nullable): the ready note
 *
 * Returns: %TRUE when @client is staged
 */
gboolean
gowl_compositor_get_stage_info(
	GowlCompositor *self,
	GowlClient     *client,
	gint           *width,
	gint           *height,
	gboolean       *ready,
	const gchar   **note
){
	GowlStage *st;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);

	st = stage_of(client);
	if (!client->isstaged || st == NULL)
		return FALSE;
	if (width != NULL)
		*width = st->width;
	if (height != NULL)
		*height = st->height;
	if (ready != NULL)
		*ready = st->ready;
	if (note != NULL)
		*note = st->note;
	return TRUE;
}

/**
 * gowl_compositor_resize_staged:
 * @self: a #GowlCompositor
 * @client: a staged window
 * @width: the new width
 * @height: the new height
 *
 * Changes a staged window's size, and its output's with it.
 *
 * Returns: %TRUE when @client is staged
 */
gboolean
gowl_compositor_resize_staged(
	GowlCompositor *self,
	GowlClient     *client,
	gint            width,
	gint            height
){
	GowlStage *st;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);

	st = stage_of(client);
	if (!client->isstaged || st == NULL)
		return FALSE;
	st->width = stage_clamp(width, st->width);
	st->height = stage_clamp(height, st->height);
	if (st->output != NULL && !stage_commit_mode(st))
		g_warning("gowl: stage %u: the resize commit failed", st->slot);
	stage_place(self, client, st);
	if (st->output != NULL)
		wlr_output_schedule_frame(st->output);
	return TRUE;
}

/**
 * gowl_compositor_stage_ready:
 * @self: a #GowlCompositor
 * @client: a staged window
 * @note: (nullable): what is ready, for the person, in a sentence
 *
 * The program working in a staged window says it is done.  Nothing
 * moves: this emits #GowlCompositor::stage-changed ("ready") and the
 * `window.stage_ready' event, and whoever shows notifications asks the
 * person whether to present it.
 *
 * Returns: %TRUE when @client is staged
 */
gboolean
gowl_compositor_stage_ready(
	GowlCompositor *self,
	GowlClient     *client,
	const gchar    *note
){
	GowlStage *st;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);

	st = stage_of(client);
	if (!client->isstaged || st == NULL)
		return FALSE;
	st->ready = TRUE;
	g_free(st->note);
	st->note = g_strdup(note);
	stage_event(self, client, "ready");
	gowl_compositor_emit_stage_changed(self, client, "ready", note);
	return TRUE;
}

/**
 * gowl_compositor_screenshot_staged:
 * @self: a #GowlCompositor
 * @client: a staged window
 * @width: (out): receives the width
 * @height: (out): receives the height
 * @error: (nullable): return location for a #GError
 *
 * A render of the window's stage output: the window with its popups
 * and subsurfaces, whatever its buffers are (SHM or DMA-BUF).
 *
 * Returns: (transfer full) (nullable): the pixels, 4 bytes each, in
 *   the same layout gowl_compositor_screenshot_output() returns
 */
GBytes *
gowl_compositor_screenshot_staged(
	GowlCompositor  *self,
	GowlClient      *client,
	gint            *width,
	gint            *height,
	GError         **error
){
	GowlStage *st;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), NULL);

	st = stage_of(client);
	if (!client->isstaged || st == NULL || st->scene_output == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                    "the window is not staged");
		return NULL;
	}
	return gowl_compositor_read_scene_output(self, st->scene_output,
	                                         width, height, error);
}

/*
 * The surface of @c under the stage-local point (@x, @y), the point in
 * that surface's coordinates, and the surface's origin in layout
 * coordinates.  The window's own subtree is searched, so a popup or a
 * subsurface answers for itself; a point on no surface falls back to
 * the window's root surface.
 */
static struct wlr_surface *
stage_surface_at(GowlStage *st, GowlClient *c, gdouble x, gdouble y,
                 gdouble *sx, gdouble *sy, gint *ox, gint *oy)
{
	struct wlr_scene_node *node;
	gdouble nx = 0.0, ny = 0.0;
	gint nodex = 0, nodey = 0;

	if (c->scene != NULL) {
		node = wlr_scene_node_at(&c->scene->node, st->x + x, st->y + y,
		                         &nx, &ny);
		if (node != NULL && node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
			struct wlr_scene_surface *ss =
				wlr_scene_surface_try_from_buffer(buffer);

			if (ss != NULL) {
				wlr_scene_node_coords(node, &nodex, &nodey);
				*sx = nx;
				*sy = ny;
				*ox = nodex;
				*oy = nodey;
				return ss->surface;
			}
		}
	}
	*sx = x;
	*sy = y - (gdouble)GOWL_CLIENT_INSET_TOP(c);
	*ox = st->x;
	*oy = st->y + GOWL_CLIENT_INSET_TOP(c);
	return gowl_client_get_wlr_surface(c);
}

/**
 * gowl_compositor_stage_pointer:
 * @self: a #GowlCompositor
 * @client: a staged window
 * @events: (array length=n_events): what the pointer does, in order
 * @n_events: how many
 *
 * Plays pointer events into a staged window, in window-local
 * coordinates (0,0 is the top-left of what a capture shows), and then
 * hands the seat's pointer back to the surface it was on, where it
 * was.  The real cursor does not move and the real button state is
 * not touched.  Every event of one call happens inside one pointer
 * focus, so a press, motions and a release in one call are a drag the
 * program sees whole; a press and a release in two calls are two
 * separate gestures with a leave between them.  Refused while locked.
 *
 * Returns: %TRUE when delivered
 */
gboolean
gowl_compositor_stage_pointer(
	GowlCompositor              *self,
	GowlClient                  *client,
	const GowlStagePointerEvent *events,
	guint                        n_events
){
	GowlStage *st;
	struct wlr_surface *previous, *current = NULL;
	gdouble px, py, lx = 0.0, ly = 0.0, sx = 0.0, sy = 0.0;
	gint cur_ox = 0, cur_oy = 0;
	guint held = 0;
	guint32 t;
	guint i;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);
	g_return_val_if_fail(events != NULL || n_events == 0, FALSE);

	st = stage_of(client);
	if (!client->isstaged || st == NULL || self->wlr_seat == NULL
	    || self->locked)
		return FALSE;

	previous = self->wlr_seat->pointer_state.focused_surface;
	px = self->wlr_seat->pointer_state.sx;
	py = self->wlr_seat->pointer_state.sy;
	t = stage_now_msec();

	for (i = 0; i < n_events; i++) {
		const GowlStagePointerEvent *ev = &events[i];
		struct wlr_surface *target;
		gint ox = 0, oy = 0;

		/* Every event carries a position; a button or a wheel
		 * happens where the pointer is. */
		if (ev->kind == GOWL_STAGE_POINTER_MOTION || i == 0) {
			lx = CLAMP(ev->x, 0.0, (gdouble)st->width - 1.0);
			ly = CLAMP(ev->y, 0.0, (gdouble)st->height - 1.0);
		}
		target = stage_surface_at(st, client, lx, ly, &sx, &sy, &ox, &oy);
		if (held > 0 && current != NULL) {
			/* A button is held: the surface that took the press
			 * keeps the pointer, as an implicit grab would, and
			 * the point is given in ITS coordinates. */
			target = current;
			sx = (gdouble)st->x + lx - (gdouble)cur_ox;
			sy = (gdouble)st->y + ly - (gdouble)cur_oy;
		} else if (target == NULL) {
			continue;
		} else if (target != current) {
			wlr_seat_pointer_enter(self->wlr_seat, target, sx, sy);
			current = target;
			cur_ox = ox;
			cur_oy = oy;
		}
		wlr_seat_pointer_send_motion(self->wlr_seat, t, sx, sy);

		switch (ev->kind) {
		case GOWL_STAGE_POINTER_MOTION:
			break;
		case GOWL_STAGE_POINTER_BUTTON:
			if (ev->pressed)
				held++;
			else if (held > 0)
				held--;
			wlr_seat_pointer_send_button(self->wlr_seat, t, ev->button,
				ev->pressed ? WL_POINTER_BUTTON_STATE_PRESSED
				            : WL_POINTER_BUTTON_STATE_RELEASED);
			break;
		case GOWL_STAGE_POINTER_AXIS:
			wlr_seat_pointer_send_axis(self->wlr_seat, t,
				ev->horizontal ? WL_POINTER_AXIS_HORIZONTAL_SCROLL
				               : WL_POINTER_AXIS_VERTICAL_SCROLL,
				ev->value, ev->value120,
				WL_POINTER_AXIS_SOURCE_WHEEL,
				WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
			break;
		default:
			break;
		}
		wlr_seat_pointer_send_frame(self->wlr_seat);
		t++;
	}

	/* Hand the pointer back. */
	if (current != NULL && previous != current) {
		if (previous != NULL) {
			wlr_seat_pointer_enter(self->wlr_seat, previous, px, py);
			wlr_seat_pointer_send_motion(self->wlr_seat, t, px, py);
		} else {
			wlr_seat_pointer_clear_focus(self->wlr_seat);
		}
		wlr_seat_pointer_send_frame(self->wlr_seat);
	}
	if (st->output != NULL)
		wlr_output_schedule_frame(st->output);
	return TRUE;
}
