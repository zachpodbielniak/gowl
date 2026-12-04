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
 * test-stickers-menu.c - Stickers in the Super+space menu model.
 *
 * The `:' search and the `stickers' providers read the default store,
 * so $GOWL_STICKER_DIR points it at a library built here before
 * anything asks for it.  Rows must carry the image's path as their
 * icon (that is what the card draws) and a `sticker:' route or a
 * `sticker-paste' action (that is what pastes).
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <string.h>

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "menu/gowl-menu.h"
#include "module/gowl-module-manager.h"

static gchar *library = NULL;

static GBytes *
make_png(guint32 rgb)
{
	g_autoptr(GdkPixbuf) pix = NULL;
	gchar *buf;
	gsize len;

	pix = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 16, 16);
	gdk_pixbuf_fill(pix, (rgb << 8) | 0xFF);
	g_assert_true(gdk_pixbuf_save_to_buffer(pix, &buf, &len, "png", NULL, NULL));
	return g_bytes_new_take(buf, len);
}

/*
 * build_library:
 *
 * Two packs: `Cats' in `mine', `Dogs' in a collection `Pets'.
 */
static void
build_library(void)
{
	g_autoptr(GowlStickerStore) s = NULL;
	g_autoptr(GBytes) a = NULL;
	g_autoptr(GBytes) b = NULL;
	g_autoptr(GBytes) c = NULL;
	g_autofree gchar *cats = NULL;
	g_autofree gchar *pets = NULL;
	g_autofree gchar *dogs = NULL;
	const gchar *cat_tags[] = { "cat", NULL };

	s = gowl_sticker_store_new(library, NULL, NULL);
	cats = gowl_sticker_store_create_pack(s, NULL, "Cats", NULL, NULL);
	a = make_png(0x110000);
	b = make_png(0x220000);
	c = make_png(0x330000);
	g_free(gowl_sticker_store_add_bytes(s, NULL, cats, a, "Happy", cat_tags,
	                                    FALSE, NULL));
	g_free(gowl_sticker_store_add_bytes(s, NULL, cats, b, "Grumpy", cat_tags,
	                                    FALSE, NULL));
	pets = gowl_sticker_store_create_collection(s, "Pets", NULL, NULL, NULL, NULL);
	dogs = gowl_sticker_store_create_pack(s, pets, "Dogs", NULL, NULL);
	g_free(gowl_sticker_store_add_bytes(s, pets, dogs, c, "Wave", NULL,
	                                    FALSE, NULL));
}

static GowlCompositor *
bare_compositor(void)
{
	GowlCompositor *c = gowl_compositor_new();

	c->module_mgr = gowl_module_manager_new();
	return c;
}

static const gchar *TREE =
	"menu:\n"
	"  - id: stickers\n"
	"    label: Stickers\n"
	"    items:\n"
	"      - id: all\n"
	"        label: All\n"
	"        provider: stickers\n"
	"      - id: dogs\n"
	"        label: Dogs\n"
	"        provider: \"stickers:pets/dogs\"\n";

/*
 * test_colon_search:
 *
 * `:' searches the library; nothing else in the tree is mixed in.
 */
static void
test_colon_search(void)
{
	g_autoptr(GowlMenu) menu = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GPtrArray) none = NULL;
	GowlMenuRow *r;

	menu = gowl_menu_new();
	g_assert_true(gowl_menu_load_data(menu, TREE, FALSE, NULL));

	rows = gowl_menu_search(menu, NULL, ":grump");
	g_assert_cmpuint(rows->len, ==, 1);
	r = g_ptr_array_index(rows, 0);
	g_assert_cmpstr(r->label, ==, "Grumpy");
	g_assert_cmpstr(r->route, ==, "sticker:mine/cats/grumpy.png");
	g_assert_true(g_str_has_suffix(r->icon_name, "/mine/cats/grumpy.png"));
	g_assert_true(g_path_is_absolute(r->icon_name));
	g_assert_false(r->disabled);

	/* A miss says so, disabled, rather than showing nothing. */
	none = gowl_menu_search(menu, NULL, ":zebra");
	g_assert_cmpuint(none->len, ==, 1);
	g_assert_true(((GowlMenuRow *)g_ptr_array_index(none, 0))->disabled);
}

/*
 * test_providers:
 *
 * `stickers' lists the library; `stickers:COLLECTION/PACK' one pack.
 */
static void
test_providers(void)
{
	g_autoptr(GowlMenu) menu = NULL;
	g_autoptr(GowlCompositor) comp = NULL;
	g_autoptr(GPtrArray) all = NULL;
	g_autoptr(GPtrArray) dogs = NULL;
	GowlMenuRow *r;

	menu = gowl_menu_new();
	g_assert_true(gowl_menu_load_data(menu, TREE, FALSE, NULL));
	comp = bare_compositor();

	all = gowl_menu_list(menu, comp, "stickers.all");
	g_assert_cmpuint(all->len, ==, 3);
	dogs = gowl_menu_list(menu, comp, "stickers.dogs");
	g_assert_cmpuint(dogs->len, ==, 1);
	r = g_ptr_array_index(dogs, 0);
	g_assert_cmpstr(r->label, ==, "Wave");
	g_assert_nonnull(strstr(r->detail, "Pets"));
	g_assert_true(r->runnable);
}

int
main(
	int    argc,
	char **argv
){
	gint rc;

	library = g_dir_make_tmp("gowl-stickers-menu-XXXXXX", NULL);
	g_setenv("GOWL_STICKER_DIR", library, TRUE);
	g_setenv("GOWL_MENU_NO_HISTORY", "1", TRUE);
	build_library();

	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/stickers-menu/colon-search", test_colon_search);
	g_test_add_func("/stickers-menu/providers", test_providers);
	rc = g_test_run();
	g_free(library);
	return rc;
}
