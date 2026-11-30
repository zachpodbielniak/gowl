/*
 * gowl-hop - live-migrating Wayland proxy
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
 * X11 behind the proxy.
 *
 * An X11 program cannot use the compositor's own Xwayland: that server
 * is the compositor's, and it stays behind when the program moves.  So
 * gowl-hop gives the program an X server of its own that is itself one
 * of gowl-hop's Wayland clients -- xwayland-satellite, which runs a
 * rootless Xwayland and turns its windows into xdg toplevels -- and the
 * whole X side moves with everything else.
 *
 * gowl-hop claims the display itself: the lock file /tmp/.XN-lock and
 * both listening sockets (the file /tmp/.X11-unix/XN and the abstract
 * one), handed to xwayland-satellite as `-listenfd'.  That makes two
 * things free:
 *
 *   - nothing waits for the server: a client that connects before it
 *     is up sits in the socket's backlog and is answered when it is;
 *   - the server can start on demand.  xwayland-satellite starts its
 *     Xwayland at once whatever it is given, so in HOP_X11_DEMAND
 *     gowl-hop holds the sockets and starts it only when the first X
 *     client knocks -- a Wayland program that never touches X costs
 *     nothing.
 */

#include "hop.h"

#include <glib-unix.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* the first X display number gowl-hop tries */
#define HOP_X11_FIRST_DISPLAY (64)
/* and the last */
#define HOP_X11_LAST_DISPLAY  (511)
/* where the X socket files live */
#define HOP_X11_SOCKET_DIR    "/tmp/.X11-unix"

static void arm_demand (HopApp *app);

/**
 * hop_x11_satellite_program:
 *
 * Returns: (nullable): the xwayland-satellite to run --
 *   $GOWL_HOP_SATELLITE, else the one on PATH -- or %NULL when there
 *   is none.
 */
const gchar *
hop_x11_satellite_program(void)
{
	static gchar *found = NULL;
	static gboolean looked = FALSE;
	const gchar *env;

	env = g_getenv("GOWL_HOP_SATELLITE");
	if (env != NULL && env[0] != '\0')
		return g_file_test(env, G_FILE_TEST_IS_EXECUTABLE) ? env : NULL;
	if (!looked) {
		found = g_find_program_in_path("xwayland-satellite");
		looked = TRUE;
	}
	return found;
}

/*
 * socket_path:
 * @n: a display number
 *
 * Returns: (transfer full): the socket file's path for :@n.
 */
static gchar *
socket_path(
	gint n
){
	return g_strdup_printf(HOP_X11_SOCKET_DIR "/X%d", n);
}

static gchar *
lock_path(
	gint n
){
	return g_strdup_printf("/tmp/.X%d-lock", n);
}

/*
 * listen_on:
 * @path: the socket's name
 * @abstract: whether it is the abstract twin (no file)
 *
 * Returns: a listening socket, or -1 with errno set.
 */
static gint
listen_on(
	const gchar *path,
	gboolean     abstract
){
	struct sockaddr_un sa;
	socklen_t len;
	gsize n;
	gint fd;
	gint saved;

	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	n = strlen(path);
	if (n + 2 > sizeof(sa.sun_path)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	/* the abstract name is the path behind a NUL, as Xlib looks for it */
	memcpy(sa.sun_path + (abstract ? 1 : 0), path, n);
	len = (socklen_t)(G_STRUCT_OFFSET(struct sockaddr_un, sun_path)
	                  + n + (abstract ? 1 : 0));
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (bind(fd, (struct sockaddr *)&sa, len) != 0
	    || listen(fd, 64) != 0) {
		saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	return fd;
}

/*
 * claim:
 * @app: the process
 * @n: a display number
 *
 * Takes :@n if nobody has it: the lock file first (O_EXCL, so two
 * claimants cannot both win), then the two sockets.  A lock left by a
 * process that is gone is taken over, as the X server itself does.
 *
 * Returns: TRUE when :@n is now gowl-hop's.
 */
static gboolean
claim(
	HopApp *app,
	gint    n
){
	g_autofree gchar *lock = lock_path(n);
	g_autofree gchar *sock = socket_path(n);
	gchar text[16];
	gint fd;

	fd = open(lock, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
	if (fd < 0 && errno == EEXIST) {
		g_autofree gchar *old = NULL;
		glong pid;

		/* a stale lock: its process is gone */
		if (!g_file_get_contents(lock, &old, NULL, NULL))
			return FALSE;
		pid = strtol(old, NULL, 10);
		if (pid <= 0 || kill((pid_t)pid, 0) == 0 || errno != ESRCH)
			return FALSE;
		if (unlink(lock) != 0)
			return FALSE;
		/* its socket file is stale too */
		unlink(sock);
		fd = open(lock, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
	}
	if (fd < 0)
		return FALSE;
	g_snprintf(text, sizeof(text), "%10d\n", (gint)getpid());
	if (write(fd, text, strlen(text)) != (gssize)strlen(text)) {
		close(fd);
		unlink(lock);
		return FALSE;
	}
	close(fd);

	/* a socket file with no lock is someone else's mess: leave it */
	app->x11_fds[0] = listen_on(sock, FALSE);
	if (app->x11_fds[0] < 0) {
		unlink(lock);
		return FALSE;
	}
	app->x11_fds[1] = listen_on(sock, TRUE);
	if (app->x11_fds[1] < 0) {
		close(app->x11_fds[0]);
		app->x11_fds[0] = -1;
		unlink(sock);
		unlink(lock);
		return FALSE;
	}
	app->x11_display = n;
	return TRUE;
}

static void
on_satellite_exit(
	GPid     pid,
	gint     status,
	gpointer data
){
	HopApp *app;

	app = (HopApp *)data;
	g_spawn_close_pid(pid);
	app->satellite_exited = TRUE;
	app->satellite_pid = 0;
	hop_log("xwayland-satellite %d exited (%d)\n", (gint)pid, status);
	if (app->child_exited)
		return;
	if (app->x11_mode == HOP_X11_ALWAYS) {
		/* an X11 program has nothing left to draw on */
		if (app->child_pid > 0)
			kill(app->child_pid, SIGTERM);
		return;
	}
	/* on demand: the next X client starts a new server */
	arm_demand(app);
}

/*
 * start_satellite:
 * @app: the process
 * @error: return location for an error
 *
 * Starts xwayland-satellite on gowl-hop's display, as one of gowl-hop's
 * own Wayland clients, with the listening sockets as fds 3 and 4.
 *
 * Returns: TRUE when it is running.
 */
static gboolean
start_satellite(
	HopApp  *app,
	GError **error
){
	g_auto(GStrv) env = NULL;
	g_autofree gchar *disp = NULL;
	const gchar *bin;
	const gchar *argv[7];
	gint source_fds[2];
	gint target_fds[2];
	GPid pid;

	bin = hop_x11_satellite_program();
	if (bin == NULL) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_FAILED,
		            "xwayland-satellite is not installed");
		return FALSE;
	}
	disp = g_strdup_printf(":%d", app->x11_display);
	argv[0] = bin;
	argv[1] = disp;
	argv[2] = "-listenfd";
	argv[3] = "3";
	argv[4] = "-listenfd";
	argv[5] = "4";
	argv[6] = NULL;
	source_fds[0] = app->x11_fds[0];
	source_fds[1] = app->x11_fds[1];
	target_fds[0] = 3;
	target_fds[1] = 4;

	/* it talks Wayland to gowl-hop, never to the compositor itself */
	env = g_get_environ();
	env = g_environ_setenv(env, "WAYLAND_DISPLAY", app->socket_path, TRUE);
	env = g_environ_unsetenv(env, "WAYLAND_SOCKET");
	env = g_environ_unsetenv(env, "DISPLAY");
	if (!g_spawn_async_with_pipes_and_fds(NULL, argv, (const gchar *const *)env,
	                                      G_SPAWN_SEARCH_PATH
	                                      | G_SPAWN_DO_NOT_REAP_CHILD,
	                                      NULL, NULL, -1, -1, -1,
	                                      source_fds, target_fds, 2,
	                                      &pid, NULL, NULL, NULL, error)) {
		g_prefix_error(error, "cannot run %s: ", bin);
		return FALSE;
	}
	app->satellite_pid = pid;
	app->satellite_exited = FALSE;
	g_child_watch_add(pid, on_satellite_exit, app);
	hop_log("%s: X display :%d served by xwayland-satellite %d\n", app->id,
	        app->x11_display, (gint)pid);
	return TRUE;
}

static void
disarm_demand(
	HopApp *app
){
	gint i;

	for (i = 0; i < 2; i++)
		if (app->x11_watch[i] != 0) {
			g_source_remove(app->x11_watch[i]);
			app->x11_watch[i] = 0;
		}
}

/*
 * on_x11_knock:
 *
 * The first X client is waiting in a backlog: start the server, which
 * will answer it.  Nothing is accepted here.
 */
static gboolean
on_x11_knock(
	gint         fd,
	GIOCondition cond,
	gpointer     data
){
	g_autoptr(GError) error = NULL;
	HopApp *app;

	(void)fd;
	(void)cond;
	app = (HopApp *)data;
	disarm_demand(app);
	if (!start_satellite(app, &error)) {
		/* the client is left waiting; nothing better can be done for
		 * it, so say why once, loudly */
		g_printerr("gowl-hop: an X client connected to :%d, but %s\n",
		           app->x11_display, error->message);
	}
	return G_SOURCE_REMOVE;
}

static void
arm_demand(
	HopApp *app
){
	gint i;

	disarm_demand(app);
	for (i = 0; i < 2; i++)
		if (app->x11_fds[i] >= 0)
			app->x11_watch[i] = g_unix_fd_add(app->x11_fds[i], G_IO_IN,
			                                  on_x11_knock, app);
}

/**
 * hop_x11_open:
 * @app: the process
 * @mode: %HOP_X11_DEMAND or %HOP_X11_ALWAYS
 * @error: return location for an error
 *
 * Claims a free X display for the program and either starts its server
 * now (%HOP_X11_ALWAYS) or when the first X client connects
 * (%HOP_X11_DEMAND).  app->x11_display is the display's number.
 *
 * Returns: TRUE on success.
 */
gboolean
hop_x11_open(
	HopApp     *app,
	HopX11Mode  mode,
	GError    **error
){
	gint n;

	g_return_val_if_fail(mode != HOP_X11_NEVER, FALSE);
	if (hop_x11_satellite_program() == NULL) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_FAILED,
		            "xwayland-satellite is not installed");
		return FALSE;
	}
	/* /tmp/.X11-unix is normally there; a fresh container may lack it */
	if (mkdir(HOP_X11_SOCKET_DIR, 01777) == 0)
		chmod(HOP_X11_SOCKET_DIR, 01777);

	for (n = HOP_X11_FIRST_DISPLAY; n <= HOP_X11_LAST_DISPLAY; n++)
		if (claim(app, n))
			break;
	if (n > HOP_X11_LAST_DISPLAY) {
		g_set_error(error, HOP_ERROR, HOP_ERROR_FAILED,
		            "no free X display between :%d and :%d",
		            HOP_X11_FIRST_DISPLAY, HOP_X11_LAST_DISPLAY);
		return FALSE;
	}
	app->x11_mode = mode;
	if (mode == HOP_X11_ALWAYS) {
		if (!start_satellite(app, error)) {
			hop_x11_close(app);
			return FALSE;
		}
	} else
		arm_demand(app);
	hop_log("%s: X display :%d (%s)\n", app->id, n,
	        mode == HOP_X11_ALWAYS ? "always" : "on demand");
	return TRUE;
}

/**
 * hop_x11_stop:
 * @app: the process
 *
 * Asks the X server to go, when there is one.  The program is going
 * too, so nothing restarts it.
 */
void
hop_x11_stop(
	HopApp *app
){
	disarm_demand(app);
	if (app->satellite_pid > 0 && !app->satellite_exited)
		kill(app->satellite_pid, SIGTERM);
}

/**
 * hop_x11_close:
 * @app: the process
 *
 * Gives the display back: the sockets closed, the socket file and the
 * lock removed.  Safe to call when there is no display.
 */
void
hop_x11_close(
	HopApp *app
){
	g_autofree gchar *lock = NULL;
	g_autofree gchar *sock = NULL;
	gint i;

	disarm_demand(app);
	for (i = 0; i < 2; i++)
		if (app->x11_fds[i] >= 0) {
			close(app->x11_fds[i]);
			app->x11_fds[i] = -1;
		}
	if (app->x11_display < 0)
		return;
	sock = socket_path(app->x11_display);
	lock = lock_path(app->x11_display);
	unlink(sock);
	unlink(lock);
	app->x11_display = -1;
}
