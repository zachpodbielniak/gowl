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
 * Window swallowing, end to end: the real swallow.so, a "terminal" (a
 * window of this test process, app_id foot, through the macro rig's
 * client) and a program started from it (hop-test-client, spawned by
 * this process, so its pid descends from the terminal's).
 *
 *  - the program takes the terminal's place: tags, slot in the tiling
 *    order, the keyboard; the terminal is on no tag, still a client;
 *  - the program going brings the terminal back in its place, focused;
 *  - nothing is swallowed for a fullscreen terminal, a `no-swallow'
 *    window, or with the module switched off;
 *  - the terminal exiting first leaves the program as it is, pointing
 *    at nothing;
 *  - switching the module off brings the terminal back beside it;
 *  - the only output unplugged and plugged again keeps the terminal
 *    hidden, and it comes back when the program goes;
 *  - the compositor torn down mid-swallow is clean.
 */

#include <signal.h>
#include <sys/wait.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/multi.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

#include "macro-test-client.h"
#include "module/gowl-module.h"
#include "module/gowl-module-manager.h"

typedef struct {
	Rig         r;
	GPid        child;
	GowlClient *prog;
} Fx;

static gboolean
fx_up(Fx *f)
{
	static const gchar *const titles[] = { "term", "bystander", NULL };
	static const gchar *const apps[] = { "foot", "bystander", NULL };
	static const gchar *const modules[] = {
		GOWL_TEST_MODULE_DIR "/swallow.so", NULL
	};

	memset(f, 0, sizeof *f);
	if (!g_file_test(GOWL_TEST_BIN_DIR "/hop-test-client",
	                 G_FILE_TEST_IS_EXECUTABLE)) {
		g_test_skip("hop-test-client not built");
		return FALSE;
	}
	g_atomic_int_set(&rig_destroy_on_close, 1);
	if (!rig_up(&f->r, titles, apps, modules))
		return FALSE;
	focus_window(&f->r, 0);
	return TRUE;
}

static GowlClient *
client_with_app(Rig *r, const gchar *app)
{
	GList *l;

	for (l = gowl_compositor_get_clients(r->compositor); l; l = l->next)
		if (g_strcmp0(gowl_client_get_app_id(l->data), app) == 0
		    && gowl_client_get_wlr_surface(l->data) != NULL)
			return l->data;
	return NULL;
}

/* Starts the program from "the terminal" (this process) and waits for
 * its window. */
static void
start_program(Fx *f)
{
	gchar *argv[] = { (gchar *)GOWL_TEST_BIN_DIR "/hop-test-client",
	                  (gchar *)"--app-id", (gchar *)"mpv", NULL };
	g_auto(GStrv) env = g_get_environ();
	gint i;

	env = g_environ_setenv(env, "WAYLAND_DISPLAY",
	                       gowl_compositor_get_socket_name(f->r.compositor),
	                       TRUE);
	g_assert_true(g_spawn_async(NULL, argv, env, G_SPAWN_DO_NOT_REAP_CHILD
	                            | G_SPAWN_STDOUT_TO_DEV_NULL,
	                            NULL, NULL, &f->child, NULL));
	for (i = 0; i < 500 && f->prog == NULL; i++) {
		pump(&f->r, 10);
		f->prog = client_with_app(&f->r, "mpv");
	}
	g_assert_nonnull(f->prog);
	pump(&f->r, 50);
}

/* Ends the program and waits for its window to go. */
static void
stop_program(Fx *f)
{
	gint status, i;

	if (f->child == 0)
		return;
	kill(f->child, SIGKILL);
	waitpid(f->child, &status, 0);
	g_spawn_close_pid(f->child);
	f->child = 0;
	if (f->r.compositor == NULL)
		return;
	for (i = 0; i < 300 && client_with_app(&f->r, "mpv") != NULL; i++)
		pump(&f->r, 10);
	g_assert_null(client_with_app(&f->r, "mpv"));
	f->prog = NULL;
	pump(&f->r, 30);
}

static void
fx_down(Fx *f)
{
	stop_program(f);
	g_atomic_int_set(&rig_destroy_on_close, 0);
	rig_down(&f->r);
}

static gint
index_of(Rig *r, GowlClient *c)
{
	return g_list_index(gowl_compositor_get_clients(r->compositor), c);
}

static gboolean
shown(GowlClient *c)
{
	return c->scene != NULL && c->scene->node.enabled && c->tags != 0;
}

/* The program takes the terminal's place; the terminal comes back in
 * the program's when it goes. */
static void
test_swallow_and_restore(void)
{
	Fx f;
	GowlClient *term, *by;
	guint32 tags;
	gint slot;

	if (!fx_up(&f)) {
		fx_down(&f);
		return;
	}
	term = f.r.win[0];
	tags = term->tags;
	slot = index_of(&f.r, term);

	start_program(&f);
	g_assert_true(term->isswallowed);
	g_assert_cmpuint(term->tags, ==, 0);
	g_assert_false(term->scene->node.enabled);
	g_assert_true(shown(f.prog));
	g_assert_cmpuint(f.prog->tags, ==, tags);
	g_assert_true(f.prog->mon == term->mon);
	/* In the terminal's slot: just before it, where the terminal was. */
	g_assert_cmpint(index_of(&f.r, f.prog), ==, slot);
	g_assert_cmpint(index_of(&f.r, term), ==, slot + 1);
	g_assert_true(gowl_compositor_get_focused_client(f.r.compositor)
	              == f.prog);
	by = gowl_compositor_get_swallowed_by(f.r.compositor, term);
	g_assert_true(by == f.prog);
	g_object_unref(by);
	/* Still a client. */
	g_assert_nonnull(g_list_find(
		gowl_compositor_get_clients(f.r.compositor), term));

	stop_program(&f);
	g_assert_false(term->isswallowed);
	g_assert_true(shown(term));
	g_assert_cmpuint(term->tags, ==, tags);
	g_assert_cmpint(index_of(&f.r, term), ==, slot);
	g_assert_true(gowl_compositor_get_focused_client(f.r.compositor)
	              == term);
	g_assert_true(focused_now(&f.r) == 0);
	fx_down(&f);
}

/* No swallow for a fullscreen terminal, for a `no-swallow' window, or
 * with the module switched off. */
static void
test_exclusions(void)
{
	Fx f;
	GowlClient *term;
	GowlModule *mod;

	if (!fx_up(&f)) {
		fx_down(&f);
		return;
	}
	term = f.r.win[0];

	gowl_compositor_set_client_fullscreen(f.r.compositor, term, TRUE);
	pump(&f.r, 30);
	start_program(&f);
	g_assert_false(term->isswallowed);
	stop_program(&f);
	gowl_compositor_set_client_fullscreen(f.r.compositor, term, FALSE);
	pump(&f.r, 30);

	term->rule_flags |= GOWL_CLIENT_RULE_NO_SWALLOW;
	start_program(&f);
	g_assert_false(term->isswallowed);
	g_assert_true(shown(term));
	stop_program(&f);
	term->rule_flags &= ~(guint)GOWL_CLIENT_RULE_NO_SWALLOW;

	mod = gowl_module_manager_find_module(f.r.modules, "swallow");
	g_assert_nonnull(mod);
	gowl_module_deactivate(mod);
	start_program(&f);
	g_assert_false(term->isswallowed);
	stop_program(&f);
	g_assert_true(gowl_module_activate(mod));

	/* And with it back, it swallows again. */
	focus_window(&f.r, 0);
	start_program(&f);
	g_assert_true(term->isswallowed);
	fx_down(&f);
}

/* The terminal exits while swallowed: the program stays as it is. */
static void
test_terminal_dies_first(void)
{
	Fx f;
	GowlClient *term;
	gint i;

	if (!fx_up(&f)) {
		fx_down(&f);
		return;
	}
	term = g_object_ref(f.r.win[0]);
	start_program(&f);
	g_assert_true(term->isswallowed);

	gowl_client_close(term);   /* the rig's client destroys it */
	for (i = 0; i < 300 && !gowl_client_is_destroyed(term); i++)
		pump(&f.r, 10);
	g_assert_true(gowl_client_is_destroyed(term));
	g_assert_true(shown(f.prog));
	g_assert_null(gowl_compositor_get_swallowed_by(f.r.compositor, term));
	g_object_unref(term);

	stop_program(&f);   /* nothing to bring back, nothing dangling */
	fx_down(&f);
}

/* Switching the module off brings the terminal back beside the
 * program, which stays. */
static void
test_disable_restores(void)
{
	Fx f;
	GowlClient *term;
	GowlModule *mod;

	if (!fx_up(&f)) {
		fx_down(&f);
		return;
	}
	term = f.r.win[0];
	start_program(&f);
	g_assert_true(term->isswallowed);

	mod = gowl_module_manager_find_module(f.r.modules, "swallow");
	gowl_module_deactivate(mod);
	pump(&f.r, 30);
	g_assert_false(term->isswallowed);
	g_assert_true(shown(term));
	g_assert_true(shown(f.prog));
	g_assert_null(gowl_compositor_get_swallowed_by(f.r.compositor, term));
	g_assert_true(gowl_module_activate(mod));
	fx_down(&f);
}

/* A swallowed terminal is hidden by being on no tag; nothing may bring
 * it back while it is still swallowed.  Going to it (dock, switcher,
 * window.focus all use show_client) goes to the program in its place,
 * and writing tags to it only changes the tags it returns to. */
static void
test_hidden_terminal_stays_hidden(void)
{
	Fx f;
	GowlClient *term;
	guint32 tags;

	if (!fx_up(&f)) {
		fx_down(&f);
		return;
	}
	term = f.r.win[0];
	tags = term->tags;
	start_program(&f);
	g_assert_true(term->isswallowed);

	/* Focus elsewhere first, so a refocus of the program is seen. */
	gowl_compositor_focus_client(f.r.compositor, f.r.win[1], TRUE);
	gowl_compositor_show_client(f.r.compositor, term);
	pump(&f.r, 30);
	g_assert_true(gowl_compositor_get_focused_client(f.r.compositor)
	              == f.prog);
	g_assert_false(shown(term));

	gowl_compositor_move_client(f.r.compositor, term, NULL, tags << 1);
	pump(&f.r, 30);
	g_assert_true(term->isswallowed);
	g_assert_cmpuint(term->tags, ==, 0);
	g_assert_cmpuint(term->swallow_tags, ==, tags << 1);
	g_assert_false(term->scene->node.enabled);
	fx_down(&f);
}

/* A pinned (sticky floating) terminal is hidden by a swallow too --
 * a pin used to keep it on every tag, drawn under the program -- and a
 * program that leaves fullscreen by exiting gives the terminal its own
 * box back, not the output's. */
static void
test_pinned_floating_terminal(void)
{
	Fx f;
	GowlClient *term;
	struct wlr_box box;

	if (!fx_up(&f)) {
		fx_down(&f);
		return;
	}
	term = f.r.win[0];
	gowl_compositor_set_client_floating(f.r.compositor, term, TRUE);
	gowl_compositor_resize_client(f.r.compositor, term,
		term->mon->w.x + 40, term->mon->w.y + 30, 400, 300);
	gowl_client_set_sticky(term, TRUE);
	pump(&f.r, 30);
	box = term->geom;
	g_assert_cmpint(box.width, <, term->mon->m.width);

	start_program(&f);
	g_assert_true(term->isswallowed);
	g_assert_false(term->scene->node.enabled);
	g_assert_false(gowl_client_is_pinned(term));

	gowl_compositor_set_client_fullscreen(f.r.compositor, f.prog, TRUE);
	pump(&f.r, 30);
	stop_program(&f);
	g_assert_false(term->isswallowed);
	g_assert_true(term->isfloating);
	g_assert_cmpint(term->geom.width, ==, box.width);
	g_assert_cmpint(term->geom.height, ==, box.height);
	fx_down(&f);
}

static struct wlr_backend *found;
static void
find_headless(struct wlr_backend *b, void *d)
{
	Rig *r = d;

	if (wlr_backend_is_headless(b) && b != r->compositor->stage_backend
	    && found == NULL)
		found = b;
}

/* The only output goes and comes back mid-swallow: the terminal stays
 * hidden, and the program going still brings it back. */
static void
test_survives_unplug(void)
{
	Fx f;
	GowlClient *term;

	if (!fx_up(&f)) {
		fx_down(&f);
		return;
	}
	term = f.r.win[0];
	start_program(&f);
	g_assert_true(term->isswallowed);

	wlr_output_destroy(f.r.compositor->selmon->wlr_output);
	pump(&f.r, 50);
	found = NULL;
	wlr_multi_for_each_backend(f.r.compositor->backend, find_headless,
	                           &f.r);
	g_assert_nonnull(found);
	g_assert_nonnull(wlr_headless_add_output(found, 1280, 720));
	pump(&f.r, 100);
	g_assert_true(term->isswallowed);
	g_assert_cmpuint(term->tags, ==, 0);
	g_assert_true(shown(f.prog));

	stop_program(&f);
	g_assert_false(term->isswallowed);
	g_assert_true(shown(term));
	fx_down(&f);
}

/* The compositor stopped while a terminal is swallowed. */
static void
test_teardown_mid_swallow(void)
{
	Fx f;

	if (!fx_up(&f)) {
		fx_down(&f);
		return;
	}
	start_program(&f);
	g_assert_true(f.r.win[0]->isswallowed);
	if (f.r.thread != NULL) {
		g_atomic_int_set(&f.r.client.stop, 1);
		g_thread_join(f.r.thread);
		f.r.thread = NULL;
	}
	gowl_module_manager_dispatch_shutdown(f.r.modules, f.r.compositor);
	g_clear_object(&f.r.compositor);
	stop_program(&f);
	fx_down(&f);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/swallow/swallow-and-restore",
	                test_swallow_and_restore);
	g_test_add_func("/swallow/exclusions", test_exclusions);
	g_test_add_func("/swallow/terminal-dies-first",
	                test_terminal_dies_first);
	g_test_add_func("/swallow/disable-restores", test_disable_restores);
	g_test_add_func("/swallow/survives-unplug", test_survives_unplug);
	g_test_add_func("/swallow/hidden-terminal-stays-hidden",
	                test_hidden_terminal_stays_hidden);
	g_test_add_func("/swallow/pinned-floating-terminal",
	                test_pinned_floating_terminal);
	g_test_add_func("/swallow/teardown-mid-swallow",
	                test_teardown_mid_swallow);
	return g_test_run();
}
