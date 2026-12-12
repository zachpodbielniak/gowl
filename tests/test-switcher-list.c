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
 * test-switcher-list.c -- the switcher's `switcher-list' reply, parsed
 * the way its one consumer (cmacs-gowl-switch-window) parses it.
 *
 * The reply once carried a literal backslash-t and backslash-n instead of
 * a tab and a line feed, so a reader that split on the real characters
 * found one field per reply and no candidates: the Emacs picker the
 * command exists for always said "No windows to switch to".  The
 * formatter is taken from the real switcher.so.
 *
 * Also here: which windows get a card at all (staged agent windows
 * never do, even with switcher-all-tags).
 */

#include <gmodule.h>
#include <string.h>
#include <wlr/types/wlr_scene.h>

#include "core/gowl-core-private.h"

typedef gchar *(*FormatFunc)(GowlClient **clients, gint count);
typedef gboolean (*CandidateFunc)(GowlCompositor *self, GowlMonitor *m,
                                  GowlClient *c, gboolean all_tags);

static gpointer
switcher_symbol(const gchar *name)
{
	g_autofree gchar *exe = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *so = NULL;
	GModule *module;
	gpointer symbol;

	exe = g_file_read_link("/proc/self/exe", NULL);
	dir = exe != NULL ? g_path_get_dirname(exe) : g_strdup("build/release");
	so = g_build_filename(dir, "modules", "switcher.so", NULL);
	module = g_module_open(so, G_MODULE_BIND_LAZY);
	if (module == NULL)
		return NULL;
	g_module_make_resident(module);
	if (!g_module_symbol(module, name, &symbol))
		return NULL;
	return symbol;
}

static FormatFunc
format_func(void)
{
	return (FormatFunc)switcher_symbol("gowl_module_switcher_format_list");
}

/* Every line splits on real tabs into INDEX, APP-ID and TITLE, and a
 * title with its own line break or tab stays one card of three fields. */
static void
test_list_parses(void)
{
	FormatFunc   fn;
	GowlClient  *c[3];
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	fn = format_func();
	if (fn == NULL) {
		g_test_skip("switcher.so did not load");
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(c); i++)
		c[i] = gowl_client_new();
	c[0]->app_id = g_strdup("foot");
	c[0]->title = g_strdup("term");
	c[1]->app_id = g_strdup("firefox");
	c[1]->title = g_strdup("line one\nline two\tand a tab");
	/* c[2] has neither: still a card, with empty fields. */

	text = fn(c, (gint)G_N_ELEMENTS(c));
	g_assert_null(strstr(text, "\\t"));
	g_assert_null(strstr(text, "\\n"));

	lines = g_strsplit(text, "\n", -1);
	/* Three lines and the empty string after the last line feed. */
	g_assert_cmpuint(g_strv_length(lines), ==, 4);
	g_assert_cmpstr(lines[3], ==, "");
	for (i = 0; i < 3; i++) {
		g_auto(GStrv) fields = g_strsplit(lines[i], "\t", -1);
		g_autofree gchar *index = g_strdup_printf("%u", i);

		g_assert_cmpuint(g_strv_length(fields), ==, 3);
		g_assert_cmpstr(fields[0], ==, index);
	}
	g_assert_cmpstr(lines[0], ==, "0\tfoot\tterm");
	g_assert_cmpstr(lines[1], ==, "1\tfirefox\tline one line two and a tab");
	g_assert_cmpstr(lines[2], ==, "2\t\t");

	for (i = 0; i < G_N_ELEMENTS(c); i++)
		g_object_unref(c[i]);
}

/* With switcher-all-tags on, windows of every tag get a card -- but not
 * the ones on no tag that nothing shows: a staged agent window above all
 * (stage.org: never on the user's screen until the person presents it),
 * a swallowed terminal, a hidden overlay.  A minimized window still
 * does, since committing restores it. */
static void
test_candidates_leave_out_unshown_windows(void)
{
	CandidateFunc      fn;
	GowlCompositor    *comp;
	GowlMonitor       *m;
	GowlClient        *c;
	struct wlr_scene  *scene;

	fn = (CandidateFunc)switcher_symbol("gowl_module_switcher_candidate");
	if (fn == NULL) {
		g_test_skip("switcher.so did not load");
		return;
	}
	comp = gowl_compositor_new();
	m = g_object_new(GOWL_TYPE_MONITOR, NULL);
	m->tagset[m->seltags] = 1;
	scene = wlr_scene_create();
	c = gowl_client_new();
	c->mon = m;
	c->scene = wlr_scene_tree_create(&scene->tree);

	/* On another tag: a card with all tags, none without. */
	c->tags = 2;
	g_assert_true(fn(comp, m, c, TRUE));
	g_assert_false(fn(comp, m, c, FALSE));

	/* Staged: on no tag, embedded-or-not, never a card. */
	c->tags = 0;
	c->isstaged = TRUE;
	g_assert_false(fn(comp, m, c, TRUE));
	c->isstaged = FALSE;

	/* Swallowed. */
	c->isswallowed = TRUE;
	g_assert_false(fn(comp, m, c, TRUE));
	c->isswallowed = FALSE;

	/* Some other window on no tag. */
	g_assert_false(fn(comp, m, c, TRUE));

	/* Minimized: still one, with all tags. */
	c->isminimized = TRUE;
	g_assert_true(fn(comp, m, c, TRUE));
	c->isminimized = FALSE;

	wlr_scene_node_destroy(&c->scene->node);
	c->scene = NULL;
	c->mon = NULL;
	g_object_unref(c);
	wlr_scene_node_destroy(&scene->tree.node);
	g_object_unref(m);
	g_object_unref(comp);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/switcher/list-parses", test_list_parses);
	g_test_add_func("/switcher/candidates-leave-out-unshown-windows",
	                test_candidates_leave_out_unshown_windows);
	return g_test_run();
}
