/* test-fx-sheet-hold.c -- what an effect sheet puts back when it goes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A GowlFxSheet covers an output for the length of an effect, and takes
 * down by hand the two kinds of window gowl stacks ABOVE it: fullscreen
 * windows and embedder-pinned ones.  It used to put every one of them
 * back on when it went, whatever had happened to them meanwhile:
 *
 *   - the overview picks another tag while its sheet is up, and the
 *     fullscreen window of the tag it left came back over the new one,
 *     taking the pointer with it;
 *   - cmacs hides an embedded window whose buffer left the screen during
 *     a transition, and the window came back over a buffer that no
 *     longer showed it;
 *   - and arrange() during the effect saw the held window as "visible
 *     but off", switched it on and fired a reveal, so it popped over the
 *     running transition.
 *
 * Also the hand-over: a sheet going while another is still up on the
 * output gives its held windows to that one rather than showing them
 * over it.
 *
 * And the claim an effect makes on a switch it animates itself (the
 * overview's zoom): no tag transition runs for that switch, and the next
 * switch is everybody's again.
 *
 * A headless compositor on the pixman renderer: a sheet needs buffers
 * but no GL.  The windows are scene trees dressed as clients, which is
 * all the sheet and arrange() look at.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>

#include <wlr/types/wlr_scene.h>

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "config/gowl-config.h"
#include "fx/gowl-fx.h"

typedef struct {
	gchar          *runtime;
	gchar          *parent;
	GowlConfig     *config;
	GowlCompositor *compositor;
	GowlMonitor    *m;
	GList          *made;   /* GowlClient*, ours to take down */
} Rig;

static gboolean
rig_up(Rig *r)
{
	const gchar *parent;
	GError      *error = NULL;

	memset(r, 0, sizeof(*r));
	g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_FATAL_MASK);

	/* Nothing may reach the session this runs in. */
	r->parent = g_strdup(g_getenv("XDG_RUNTIME_DIR"));
	parent = r->parent;
	if (parent == NULL || !g_file_test(parent, G_FILE_TEST_IS_DIR))
		parent = g_get_tmp_dir();
	r->runtime = g_build_filename(parent, "gowl-sheet-hold-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);

	r->config = gowl_config_new();
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_clear_error(&error);
		return FALSE;
	}
	r->m = r->compositor->selmon;
	return r->m != NULL;
}

static void
rig_down(Rig *r)
{
	GList *l;

	for (l = r->made; l != NULL; l = l->next) {
		GowlClient *c = l->data;

		r->compositor->clients = g_list_remove(r->compositor->clients, c);
		if (c->scene != NULL)
			wlr_scene_node_destroy(&c->scene->node);
		c->scene = NULL;
		c->mon = NULL;
		g_object_unref(c);
	}
	g_list_free(r->made);
	g_clear_object(&r->compositor);
	g_clear_object(&r->config);
	if (r->runtime != NULL)
		g_rmdir(r->runtime);
	if (r->parent != NULL)
		g_setenv("XDG_RUNTIME_DIR", r->parent, TRUE);
	else
		g_unsetenv("XDG_RUNTIME_DIR");
	g_free(r->parent);
	g_free(r->runtime);
}

/*
 * A window on @tags in the fullscreen layer.  Floating rather than
 * fullscreen in the flag: the sheet decides by the LAYER, and a
 * fullscreen flag would have arrange() resize a client that has no
 * surface.  Floating keeps every layout off it too.
 */
static GowlClient *
fullscreen_window(Rig *r, guint32 tags)
{
	GowlClient *c = gowl_client_new();

	c->compositor = r->compositor;
	c->mon = r->m;
	c->tags = tags;
	c->isfloating = TRUE;
	c->scene = wlr_scene_tree_create(
		r->compositor->layers[GOWL_SCENE_LAYER_FS]);
	wlr_scene_node_set_enabled(&c->scene->node,
	                           (tags & r->m->tagset[r->m->seltags]) != 0);
	r->compositor->clients = g_list_prepend(r->compositor->clients, c);
	r->made = g_list_prepend(r->made, c);
	return c;
}

/* A window cmacs placed over one of its buffers: shown and hidden by
 * the embedder, never by tag. */
static GowlClient *
embedded_window(Rig *r)
{
	GowlClient *c = gowl_client_new();

	c->compositor = r->compositor;
	c->mon = r->m;
	c->isembedded = TRUE;
	c->isfloating = TRUE;
	c->scene = wlr_scene_tree_create(
		r->compositor->layers[GOWL_SCENE_LAYER_OVERLAY]);
	r->compositor->clients = g_list_prepend(r->compositor->clients, c);
	r->made = g_list_prepend(r->made, c);
	return c;
}

static gboolean
shown(GowlClient *c)
{
	return c->scene != NULL && c->scene->node.enabled;
}

/* The overview's case: another tag is picked while the sheet is up. */
static void
test_a_window_from_a_tag_left_stays_hidden(void)
{
	Rig          r;
	GowlClient  *f;
	GowlFxSheet *sheet;

	if (!rig_up(&r)) {
		rig_down(&r);
		g_test_skip("no headless compositor here");
		return;
	}
	f = fullscreen_window(&r, 1);
	g_assert_true(shown(f));

	sheet = gowl_fx_sheet_new(r.compositor, r.m, GOWL_FX_SHEET_NONE);
	g_assert_nonnull(sheet);
	g_assert_false(shown(f));

	gowl_compositor_view_tags(r.compositor, r.m, 2);
	g_assert_false(shown(f));

	gowl_fx_sheet_free(sheet);
	/* Tag 2 is on screen; the window is on tag 1. */
	g_assert_false(shown(f));

	/* And it comes back with its tag, as before. */
	gowl_compositor_view_tags(r.compositor, r.m, 1);
	g_assert_true(shown(f));

	rig_down(&r);
}

/* Nothing changed under the sheet: the window comes back. */
static void
test_an_untouched_window_comes_back(void)
{
	Rig          r;
	GowlClient  *f;
	GowlFxSheet *sheet;

	if (!rig_up(&r)) {
		rig_down(&r);
		g_test_skip("no headless compositor here");
		return;
	}
	f = fullscreen_window(&r, 1);
	sheet = gowl_fx_sheet_new(r.compositor, r.m, GOWL_FX_SHEET_NONE);
	g_assert_nonnull(sheet);
	g_assert_false(shown(f));
	gowl_fx_sheet_free(sheet);
	g_assert_true(shown(f));

	/* KEEP_FULLSCREEN leaves it alone throughout. */
	sheet = gowl_fx_sheet_new(r.compositor, r.m,
	                          GOWL_FX_SHEET_KEEP_FULLSCREEN);
	g_assert_nonnull(sheet);
	g_assert_true(shown(f));
	gowl_fx_sheet_free(sheet);
	g_assert_true(shown(f));

	rig_down(&r);
}

/* arrange() during the effect must not switch the held window on. */
static void
test_arrange_does_not_pop_a_held_window(void)
{
	Rig          r;
	GowlClient  *f;
	GowlFxSheet *a, *b;

	if (!rig_up(&r)) {
		rig_down(&r);
		g_test_skip("no headless compositor here");
		return;
	}
	f = fullscreen_window(&r, 1);
	a = gowl_fx_sheet_new(r.compositor, r.m, GOWL_FX_SHEET_NONE);
	g_assert_nonnull(a);

	gowl_compositor_arrange(r.compositor, r.m);
	g_assert_false(shown(f));

	/* A second effect takes the output while the first is up, and the
	 * first goes: the window is the second one's to hold now. */
	b = gowl_fx_sheet_new(r.compositor, r.m, GOWL_FX_SHEET_NONE);
	g_assert_nonnull(b);
	gowl_fx_sheet_free(a);
	g_assert_false(shown(f));
	gowl_compositor_arrange(r.compositor, r.m);
	g_assert_false(shown(f));

	gowl_fx_sheet_free(b);
	g_assert_true(shown(f));

	rig_down(&r);
}

/* cmacs hides an embedded window mid-effect: it stays hidden. */
static void
test_an_embedder_hide_is_kept(void)
{
	Rig          r;
	GowlClient  *e;
	GowlFxSheet *sheet;

	if (!rig_up(&r)) {
		rig_down(&r);
		g_test_skip("no headless compositor here");
		return;
	}
	e = embedded_window(&r);
	g_assert_true(shown(e));

	sheet = gowl_fx_sheet_new(r.compositor, r.m, GOWL_FX_SHEET_NONE);
	g_assert_nonnull(sheet);
	g_assert_false(shown(e));

	gowl_client_set_visible(e, FALSE);
	g_assert_false(shown(e));
	gowl_fx_sheet_free(sheet);
	g_assert_false(shown(e));

	/* And a show during the effect waits for the effect to end. */
	gowl_client_set_visible(e, TRUE);
	g_assert_true(shown(e));
	sheet = gowl_fx_sheet_new(r.compositor, r.m, GOWL_FX_SHEET_NONE);
	gowl_client_set_visible(e, FALSE);
	gowl_client_set_visible(e, TRUE);
	g_assert_false(shown(e));
	gowl_fx_sheet_free(sheet);
	g_assert_true(shown(e));

	rig_down(&r);
}

/* The overview's zoom animates its own switch; no transition runs. */
static void
test_a_claimed_switch_runs_no_transition(void)
{
	Rig r;

	if (!rig_up(&r)) {
		rig_down(&r);
		g_test_skip("no headless compositor here");
		return;
	}
	gowl_compositor_register_tag_transition(r.compositor, "fade", "Fade");
	g_assert_true(gowl_compositor_set_tag_transition(r.compositor, "fade"));

	gowl_compositor_view_tags(r.compositor, r.m, 2);
	g_assert_true(gowl_compositor_tag_transition_is(r.compositor, r.m,
	                                                "fade"));

	gowl_compositor_tag_transition_claim(r.compositor, r.m, 4);
	gowl_compositor_view_tags(r.compositor, r.m, 4);
	g_assert_null(gowl_compositor_tag_transition_pick(r.compositor, r.m));
	g_assert_false(gowl_compositor_tag_transition_is(r.compositor, r.m,
	                                                 "fade"));
	/* A registry change re-decides picks; it must not undo a claim. */
	gowl_compositor_register_tag_transition(r.compositor, "slide", "Slide");
	g_assert_null(gowl_compositor_tag_transition_pick(r.compositor, r.m));

	/* The next switch is everybody's again. */
	gowl_compositor_view_tags(r.compositor, r.m, 1);
	g_assert_true(gowl_compositor_tag_transition_is(r.compositor, r.m,
	                                                "fade"));

	/* A claim on what is already shown claims nothing. */
	gowl_compositor_tag_transition_claim(r.compositor, r.m, 1);
	gowl_compositor_view_tags(r.compositor, r.m, 2);
	gowl_compositor_view_tags(r.compositor, r.m, 1);
	g_assert_true(gowl_compositor_tag_transition_is(r.compositor, r.m,
	                                                "fade"));

	rig_down(&r);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/fx-sheet-hold/tag-left-stays-hidden",
	                test_a_window_from_a_tag_left_stays_hidden);
	g_test_add_func("/fx-sheet-hold/untouched-comes-back",
	                test_an_untouched_window_comes_back);
	g_test_add_func("/fx-sheet-hold/arrange-does-not-pop",
	                test_arrange_does_not_pop_a_held_window);
	g_test_add_func("/fx-sheet-hold/embedder-hide-kept",
	                test_an_embedder_hide_is_kept);
	g_test_add_func("/fx-sheet-hold/claimed-switch",
	                test_a_claimed_switch_runs_no_transition);
	return g_test_run();
}
