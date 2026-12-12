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

#include "core/gowl-core-private.h"
#include "core/gowl-layout-registry.h"
#include "module/gowl-module-manager.h"
#include "interfaces/gowl-layout-provider.h"
#include <string.h>
#include "../modules/monocle/gowl-layout-monocle.h"
#include "../modules/float/gowl-layout-float.h"

/* ---- Tile layout tests ----
 *
 * These drive gowl_compositor_layout_tile(), the function the tile
 * module actually arranges with.  They used to test a pure helper
 * (gowl_layout_tile) that nothing called and that had already diverged
 * from it: no gaps, no vsplit, no portrait, and a different answer for
 * nmaster 0.  Placement is the one thing intercepted, so the geometry
 * read back is exactly what the layout asked for. */

void gowl_compositor_layout_tile(GowlCompositor *self, GowlMonitor *m);

/* Stands in for the compositor's placement (which needs a scene); this
 * executable is linked with --export-dynamic, so tile.so binds to it. */
void
gowl_compositor_place_client(GowlCompositor *self, GowlClient *client,
                             gint x, gint y, gint width, gint height)
{
	(void)self;
	client->geom = (struct wlr_box){x, y, width, height};
}

typedef struct {
	GowlCompositor *comp;
	GowlMonitor    *mon;
	GowlClient      clients[4];
} TileFixture;

/* @n tiled clients on a monitor whose usable area is @area. */
static void
tile_setup(TileFixture *f, gint n, gint nmaster, gfloat mfact,
           struct wlr_box area)
{
	gint i;

	memset(f, 0, sizeof(*f));
	f->comp = gowl_compositor_new();
	f->mon = g_object_new(GOWL_TYPE_MONITOR, NULL);
	f->mon->compositor = f->comp;
	f->mon->m = f->mon->w = area;
	f->mon->tagset[0] = 1;
	f->mon->nmaster = nmaster;
	f->mon->mfact = mfact;
	for (i = 0; i < n; i++) {
		f->clients[i].mon = f->mon;
		f->clients[i].tags = 1;
		f->clients[i].compositor = f->comp;
		f->comp->clients = g_list_append(f->comp->clients, &f->clients[i]);
	}
	gowl_compositor_layout_tile(f->comp, f->mon);
}

static void
tile_teardown(TileFixture *f)
{
	g_list_free(f->comp->clients);
	f->comp->clients = NULL;
	g_object_unref(f->mon);
	g_object_unref(f->comp);
}

static void
assert_geom(GowlClient *c, gint x, gint y, gint w, gint h)
{
	g_assert_cmpint(c->geom.x, ==, x);
	g_assert_cmpint(c->geom.y, ==, y);
	g_assert_cmpint(c->geom.width, ==, w);
	g_assert_cmpint(c->geom.height, ==, h);
}

static void
test_tile_single_client(void)
{
	TileFixture f;

	tile_setup(&f, 1, 1, 0.55f, (struct wlr_box){0, 0, 1920, 1080});
	/* Alone, the master takes the whole area, mfact or not. */
	assert_geom(&f.clients[0], 0, 0, 1920, 1080);
	tile_teardown(&f);
}

static void
test_tile_two_clients(void)
{
	TileFixture f;

	tile_setup(&f, 2, 1, 0.55f, (struct wlr_box){0, 0, 1000, 1000});
	assert_geom(&f.clients[0], 0, 0, 550, 1000);
	assert_geom(&f.clients[1], 550, 0, 450, 1000);
	tile_teardown(&f);
}

static void
test_tile_three_clients(void)
{
	TileFixture f;

	tile_setup(&f, 3, 1, 0.5f, (struct wlr_box){0, 0, 1000, 1000});
	assert_geom(&f.clients[0], 0, 0, 500, 1000);
	/* The stack splits its column top to bottom. */
	assert_geom(&f.clients[1], 500, 0, 500, 500);
	assert_geom(&f.clients[2], 500, 500, 500, 500);
	tile_teardown(&f);
}

static void
test_tile_two_masters(void)
{
	TileFixture f;

	tile_setup(&f, 3, 2, 0.5f, (struct wlr_box){0, 0, 1000, 1000});
	assert_geom(&f.clients[0], 0, 0, 500, 500);
	assert_geom(&f.clients[1], 0, 500, 500, 500);
	assert_geom(&f.clients[2], 500, 0, 500, 1000);
	tile_teardown(&f);
}

static void
test_tile_with_offset(void)
{
	TileFixture f;

	/* The monitor's own place in the layout, not (0, 0). */
	tile_setup(&f, 1, 1, 0.55f, (struct wlr_box){100, 50, 800, 600});
	assert_geom(&f.clients[0], 100, 50, 800, 600);
	tile_teardown(&f);
}

static void
test_tile_more_masters_than_clients(void)
{
	TileFixture f;

	/* nmaster above the count: every window is a master, and the
	 * master column is the whole width -- no empty stack column. */
	tile_setup(&f, 2, 3, 0.55f, (struct wlr_box){0, 0, 1000, 1000});
	assert_geom(&f.clients[0], 0, 0, 1000, 500);
	assert_geom(&f.clients[1], 0, 500, 1000, 500);
	tile_teardown(&f);
}

static void
test_tile_no_masters(void)
{
	TileFixture f;

	/* nmaster 0: no master column at all, not an empty mfact-wide
	 * one (which is what the old pure helper gave). */
	tile_setup(&f, 2, 0, 0.55f, (struct wlr_box){0, 0, 1000, 1000});
	assert_geom(&f.clients[0], 0, 0, 1000, 500);
	assert_geom(&f.clients[1], 0, 500, 1000, 500);
	tile_teardown(&f);
}

static void
test_tile_portrait(void)
{
	TileFixture f;

	/* A tall output turns the layout: master row on top. */
	tile_setup(&f, 2, 1, 0.5f, (struct wlr_box){0, 0, 800, 1200});
	assert_geom(&f.clients[0], 0, 0, 800, 600);
	assert_geom(&f.clients[1], 0, 600, 800, 600);
	tile_teardown(&f);
}

static void
test_tile_zero_clients(void)
{
	TileFixture f;

	/* Nothing to place: must not crash or divide by zero. */
	tile_setup(&f, 0, 1, 0.55f, (struct wlr_box){0, 0, 1920, 1080});
	tile_teardown(&f);
}

static void
test_tile_symbol(void)
{
	GowlCompositor *comp = gowl_compositor_new();
	gchar *path;

	comp->module_mgr = gowl_module_manager_new();
	path = g_strdup_printf("%s/tile.so", GOWL_TEST_LAYOUT_MODULE_DIR);
	g_assert_true(gowl_module_manager_load_module(comp->module_mgr, path,
	                                              NULL));
	g_free(path);
	g_assert_cmpstr(gowl_layout_provider_get_symbol(GOWL_LAYOUT_PROVIDER(
		gowl_module_manager_find_module(comp->module_mgr, "tile"))),
		==, "[]=");
	g_clear_object(&comp->module_mgr);
	g_object_unref(comp);
}

/* ---- Monocle layout tests ---- */

static void
test_monocle_single(void)
{
	gint pos[4];

	gowl_layout_monocle(1, 0, 0, 1920, 1080, pos);

	g_assert_cmpint(pos[0], ==, 0);
	g_assert_cmpint(pos[1], ==, 0);
	g_assert_cmpint(pos[2], ==, 1920);
	g_assert_cmpint(pos[3], ==, 1080);
}

static void
test_monocle_multiple(void)
{
	gint pos[12];

	gowl_layout_monocle(3, 10, 20, 800, 600, pos);

	/* All clients get the same geometry */
	g_assert_cmpint(pos[0], ==, 10);
	g_assert_cmpint(pos[1], ==, 20);
	g_assert_cmpint(pos[2], ==, 800);
	g_assert_cmpint(pos[3], ==, 600);

	g_assert_cmpint(pos[4], ==, 10);
	g_assert_cmpint(pos[5], ==, 20);
	g_assert_cmpint(pos[6], ==, 800);
	g_assert_cmpint(pos[7], ==, 600);

	g_assert_cmpint(pos[8], ==, 10);
	g_assert_cmpint(pos[9], ==, 20);
	g_assert_cmpint(pos[10], ==, 800);
	g_assert_cmpint(pos[11], ==, 600);
}

static void
test_monocle_symbol(void)
{
	g_assert_cmpstr(gowl_layout_monocle_symbol(), ==, "[M]");
}

/* ---- Float layout tests ---- */

static void
test_float_symbol(void)
{
	g_assert_cmpstr(gowl_layout_float_symbol(), ==, "><>");
}

static void
layout_changed_count(GowlMonitor *monitor, gpointer data)
{
 guint *count = data;
 (*count)++;
}

static void
test_layout_plugins_and_tags(void)
{
 GowlCompositor *comp = gowl_compositor_new();
 GowlMonitor *mon = g_object_new(GOWL_TYPE_MONITOR, NULL);
 const gchar *names[] = { "tile", "monocle", "float", "scrolling" };
 guint i, notifications = 0;
 comp->module_mgr = gowl_module_manager_new();
 comp->selmon = mon;
 mon->tagset[mon->seltags] = 1;
 gowl_layout_registry_init(comp);
 g_assert_null(gowl_layout_get(comp, mon));
 for (i = 0; i < G_N_ELEMENTS(names); i++) {
  gchar *path = g_strdup_printf("%s/%s.so", GOWL_TEST_LAYOUT_MODULE_DIR, names[i]);
  g_assert_true(gowl_module_manager_load_module(comp->module_mgr, path, NULL));
  g_free(path);
 }
 gowl_module_manager_activate_all(comp->module_mgr);
 gowl_layout_adopt_providers(comp);
 g_assert_cmpstr(gowl_layout_get(comp, mon)->name, ==, "tile");
 g_signal_connect(mon, "layout-changed", G_CALLBACK(layout_changed_count), &notifications);
 gowl_layout_apply(comp, mon);
 g_assert_cmpuint(notifications, ==, 0);
 g_assert_true(gowl_layout_set(comp, mon, "scrolling"));
 gowl_layout_apply(comp, mon);
 g_assert_cmpuint(notifications, ==, 1);
 gowl_layout_apply(comp, mon);
 g_assert_cmpuint(notifications, ==, 1);
 mon->scroll_x = 450;
 mon->tagset[mon->seltags] = 2;
 g_assert_cmpstr(gowl_layout_get(comp, mon)->name, ==, "tile");
 g_assert_cmpint(mon->scroll_x, ==, 0);
 g_assert_cmpstr(gowl_layout_cycle(comp, mon, 1), ==, "monocle");
 mon->tagset[mon->seltags] = 1;
 g_assert_cmpstr(gowl_layout_get(comp, mon)->name, ==, "scrolling");
 g_assert_cmpint(mon->scroll_x, ==, 450);
 gowl_module_deactivate(gowl_module_manager_find_module(comp->module_mgr, "scrolling"));
 g_assert_cmpstr(gowl_layout_get(comp, mon)->name, ==, "tile");
 gowl_module_activate(gowl_module_manager_find_module(comp->module_mgr, "scrolling"));
 g_assert_cmpstr(gowl_layout_get(comp, mon)->name, ==, "scrolling");
 g_assert_cmpstr(gowl_layout_cycle(comp, mon, 1), ==, "tile");
 g_assert_cmpstr(gowl_layout_cycle(comp, mon, -1), ==, "scrolling");
 mon->tagset[mon->seltags] = 2;
 g_assert_cmpstr(gowl_layout_get(comp, mon)->name, ==, "monocle");
 gowl_layout_registry_finish(comp);
 g_clear_object(&comp->module_mgr);
 comp->selmon = NULL;
 g_object_unref(mon);
 g_object_unref(comp);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	/* Tile */
	g_test_add_func("/layout/tile/single-client", test_tile_single_client);
	g_test_add_func("/layout/tile/two-clients", test_tile_two_clients);
	g_test_add_func("/layout/tile/three-clients", test_tile_three_clients);
	g_test_add_func("/layout/tile/two-masters", test_tile_two_masters);
	g_test_add_func("/layout/tile/with-offset", test_tile_with_offset);
	g_test_add_func("/layout/tile/more-masters-than-clients",
	                test_tile_more_masters_than_clients);
	g_test_add_func("/layout/tile/no-masters", test_tile_no_masters);
	g_test_add_func("/layout/tile/portrait", test_tile_portrait);
	g_test_add_func("/layout/tile/zero-clients", test_tile_zero_clients);
	g_test_add_func("/layout/tile/symbol", test_tile_symbol);

	/* Monocle */
	g_test_add_func("/layout/monocle/single", test_monocle_single);
	g_test_add_func("/layout/monocle/multiple", test_monocle_multiple);
	g_test_add_func("/layout/monocle/symbol", test_monocle_symbol);

	/* Float */
	g_test_add_func("/layout/float/symbol", test_float_symbol);

	g_test_add_func("/layout/plugins-and-tags", test_layout_plugins_and_tags);
	return g_test_run();
}
