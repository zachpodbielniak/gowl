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
 * test-stickers.c - The sticker library in libgowl.
 *
 * Three groups:
 *
 *   /stickers/image/...     the header sniffer, on images built here
 *                           (no fixture files, so nothing can go stale)
 *   /stickers/manifest/...  libresticker's three manifests, both ways,
 *                           including every refusal the app makes
 *   /stickers/store/...     a store in a temporary folder: authoring,
 *                           search, favourites, usage, refresh
 *
 * Every store test runs with GOWL_STICKER_TRASH=store so a removal goes
 * to the store's own bin and never to the user's trash.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <string.h>

#include "gowl.h"

/* ------------------------------------------------------------------ */
/* Images built in memory                                             */
/* ------------------------------------------------------------------ */

/*
 * make_png:
 *
 * A solid-colour PNG of the given size.  @rgb varies the bytes, so two
 * calls with different colours hash differently.
 */
static GBytes *
make_png(
	gint    w,
	gint    h,
	guint32 rgb
){
	g_autoptr(GdkPixbuf) pix = NULL;
	gchar *buf;
	gsize len;

	pix = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, w, h);
	gdk_pixbuf_fill(pix, (rgb << 8) | 0xFF);
	g_assert_true(gdk_pixbuf_save_to_buffer(pix, &buf, &len, "png", NULL, NULL));
	return g_bytes_new_take(buf, len);
}

/* A 1x1 GIF with two frames: two image descriptors. */
static const guint8 gif_two_frames[] = {
	'G', 'I', 'F', '8', '9', 'a', 0x01, 0x00, 0x01, 0x00, 0x80, 0x00, 0x00,
	0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF,
	0x21, 0xF9, 0x04, 0x00, 0x0A, 0x00, 0x00, 0x00,
	0x2C, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
	0x02, 0x02, 0x44, 0x01, 0x00,
	0x21, 0xF9, 0x04, 0x00, 0x0A, 0x00, 0x00, 0x00,
	0x2C, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
	0x02, 0x02, 0x44, 0x01, 0x00,
	0x3B
};

/* The same GIF with one frame. */
static const guint8 gif_one_frame[] = {
	'G', 'I', 'F', '8', '9', 'a', 0x01, 0x00, 0x01, 0x00, 0x80, 0x00, 0x00,
	0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF,
	0x2C, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
	0x02, 0x02, 0x44, 0x01, 0x00,
	0x3B
};

/* An animated WebP's header: RIFF, WEBP, a VP8X chunk with the
 * animation flag and a 300x200 canvas. */
static const guint8 webp_anim[] = {
	'R', 'I', 'F', 'F', 0x16, 0x00, 0x00, 0x00, 'W', 'E', 'B', 'P',
	'V', 'P', '8', 'X', 0x0A, 0x00, 0x00, 0x00,
	0x02, 0x00, 0x00, 0x00,
	0x2B, 0x01, 0x00,       /* width - 1 = 299 */
	0xC7, 0x00, 0x00        /* height - 1 = 199 */
};

static void
test_image_png(void)
{
	g_autoptr(GBytes) png = NULL;
	GowlStickerImageInfo info;
	const guint8 *d;
	gsize len;

	png = make_png(40, 30, 0x336699);
	d = g_bytes_get_data(png, &len);
	g_assert_true(gowl_sticker_image_sniff(d, len, &info));
	g_assert_cmpstr(info.mime, ==, "image/png");
	g_assert_cmpstr(info.extension, ==, "png");
	g_assert_cmpuint(info.width, ==, 40);
	g_assert_cmpuint(info.height, ==, 30);
	g_assert_false(info.animated);
}

static void
test_image_gif(void)
{
	GowlStickerImageInfo info;

	g_assert_true(gowl_sticker_image_sniff(gif_two_frames,
	                                       sizeof(gif_two_frames), &info));
	g_assert_cmpstr(info.mime, ==, "image/gif");
	g_assert_cmpuint(info.width, ==, 1);
	g_assert_true(info.animated);

	g_assert_true(gowl_sticker_image_sniff(gif_one_frame,
	                                       sizeof(gif_one_frame), &info));
	g_assert_false(info.animated);
}

static void
test_image_webp(void)
{
	GowlStickerImageInfo info;

	g_assert_true(gowl_sticker_image_sniff(webp_anim, sizeof(webp_anim), &info));
	g_assert_cmpstr(info.mime, ==, "image/webp");
	g_assert_cmpuint(info.width, ==, 300);
	g_assert_cmpuint(info.height, ==, 200);
	g_assert_true(info.animated);
}

/*
 * test_image_refuses:
 *
 * Not-images and truncated headers answer FALSE and never read past
 * the buffer (ASan builds catch a read past it).
 */
static void
test_image_refuses(void)
{
	GowlStickerImageInfo info;
	static const guint8 text[] = "hello, this is not an image at all";

	g_assert_false(gowl_sticker_image_sniff(text, sizeof(text), &info));
	g_assert_null(info.mime);
	g_assert_false(gowl_sticker_image_sniff(gif_two_frames, 5, &info));
	/* A GIF cut mid-frame still sniffs as a GIF, without crashing. */
	g_assert_true(gowl_sticker_image_sniff(gif_two_frames, 30, &info));
	g_assert_false(gowl_sticker_image_sniff(NULL, 0, &info));
}

/* ------------------------------------------------------------------ */
/* Manifests                                                          */
/* ------------------------------------------------------------------ */

static void
test_manifest_pack(void)
{
	g_autoptr(GowlStickerManifest) m = NULL;
	g_autoptr(GError) err = NULL;
	GowlStickerEntry *e;
	static const gchar *json =
		"{ \"name\": \"Cats\", \"author\": \"Ben\", \"stickers\": ["
		"  { \"file\": \"happy.png\", \"name\": \"Happy cat\","
		"    \"tags\": [\"cat\", \"happy\"] },"
		"  { \"file\": \"art/dance.gif\", \"name\": \"Dancing\" } ] }";

	g_assert_cmpint(gowl_sticker_manifest_detect(json, -1), ==,
	                GOWL_STICKER_MANIFEST_PACK);
	m = gowl_sticker_manifest_parse_pack(json, -1, &err);
	g_assert_no_error(err);
	g_assert_cmpstr(m->name, ==, "Cats");
	g_assert_cmpstr(m->author, ==, "Ben");
	g_assert_cmpuint(m->entries->len, ==, 2);
	e = g_ptr_array_index(m->entries, 0);
	g_assert_cmpstr(e->file, ==, "happy.png");
	g_assert_cmpstr(e->tags[1], ==, "happy");
	e = g_ptr_array_index(m->entries, 1);
	g_assert_cmpstr(e->file, ==, "art/dance.gif");
	g_assert_null(e->tags);
}

/*
 * test_manifest_pack_refusals:
 *
 * Every refusal libresticker's import documents, in the same places.
 */
static void
test_manifest_pack_refusals(void)
{
	static const gchar *bad[] = {
		"not json",
		"{ \"stickers\": [ { \"file\": \"a.png\" } ] }",               /* no name */
		"{ \"name\": \"x\" }",                                         /* no stickers */
		"{ \"name\": \"x\", \"stickers\": [] }",                       /* empty */
		"{ \"name\": \"x\", \"stickers\": [ { \"name\": \"a\" } ] }",  /* no file */
		"{ \"name\": \"x\", \"stickers\": [ { \"file\": \"/etc/passwd\" } ] }",
		"{ \"name\": \"x\", \"stickers\": [ { \"file\": \"../a.png\" } ] }",
		"{ \"name\": \"x\", \"stickers\": [ { \"file\": \"a/../../b.png\" } ] }",
		"{ \"name\": \"x\", \"stickers\": [ { \"file\": \"a\\\\b.png\" } ] }",
		NULL
	};
	guint i;

	for (i = 0; bad[i] != NULL; i++) {
		g_autoptr(GError) err = NULL;
		g_autoptr(GowlStickerManifest) m = NULL;

		m = gowl_sticker_manifest_parse_pack(bad[i], -1, &err);
		g_assert_null(m);
		g_assert_nonnull(err);
	}
}

static void
test_manifest_export(void)
{
	g_autoptr(GPtrArray) packs = NULL;
	g_autoptr(GError) err = NULL;
	GowlStickerManifest *m;
	GowlStickerEntry *e;
	static const gchar *json =
		"{ \"format\": \"libresticker-stickers\", \"version\": 1,"
		"  \"app\": \"0.6.1\", \"packs\": ["
		"  { \"id\": 3, \"name\": \"Mine\", \"stickers\": ["
		"    { \"file\": \"stickers/3/1.png\", \"name\": \"Wave\","
		"      \"tags\": [\"hi\"], \"mood\": \"happy\","
		"      \"sha256\": \"ABCDEF\" } ] },"
		"  { \"name\": \"Empty\" } ] }";

	g_assert_cmpint(gowl_sticker_manifest_detect(json, -1), ==,
	                GOWL_STICKER_MANIFEST_EXPORT);
	packs = gowl_sticker_manifest_parse_export(json, -1, &err);
	g_assert_no_error(err);
	g_assert_cmpuint(packs->len, ==, 2);
	m = g_ptr_array_index(packs, 0);
	g_assert_cmpstr(m->id, ==, "3");
	e = g_ptr_array_index(m->entries, 0);
	g_assert_cmpstr(e->file, ==, "stickers/3/1.png");
	g_assert_cmpstr(e->mood, ==, "happy");
	g_assert_cmpstr(e->sha256, ==, "abcdef");
	m = g_ptr_array_index(packs, 1);
	g_assert_cmpuint(m->entries->len, ==, 0);
}

static void
test_manifest_export_refusals(void)
{
	g_autoptr(GError) e1 = NULL;
	g_autoptr(GError) e2 = NULL;
	g_autoptr(GPtrArray) p1 = NULL;
	g_autoptr(GPtrArray) p2 = NULL;

	p1 = gowl_sticker_manifest_parse_export(
		"{ \"format\": \"libresticker-stickers\", \"version\": 2, \"packs\": [] }",
		-1, &e1);
	g_assert_null(p1);
	g_assert_error(e1, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);

	p2 = gowl_sticker_manifest_parse_export(
		"{ \"format\": \"libresticker-stickers\", \"version\": 1, \"packs\": ["
		"  { \"name\": \"x\", \"stickers\": [ { \"file\": \"../x.png\" } ] } ] }",
		-1, &e2);
	g_assert_null(p2);
	g_assert_nonnull(e2);
}

static void
test_manifest_matrix(void)
{
	g_autoptr(GowlStickerManifest) m = NULL;
	g_autoptr(GError) err = NULL;
	GowlStickerEntry *e;
	static const gchar *json =
		"{ \"pack\": { \"display_name\": \"Wonton Lawyer\","
		"    \"avatar_url\": \"\", \"usage\": [\"sticker\"] },"
		"  \"images\": {"
		"    \"wonton-lawyer-objection\": { \"url\": \"\","
		"      \"body\": \"Objection (objection, point, shout)\","
		"      \"info\": { \"w\": 512, \"h\": 480, \"mimetype\": \"image/png\","
		"                \"size\": 1234 },"
		"      \"usage\": [\"sticker\"],"
		"      \"org.libresticker.pack\": \"wonton-lawyer\","
		"      \"org.libresticker.file\": \"objection.png\","
		"      \"org.libresticker.sha256\": \"00FF\" },"
		"    \"wonton-lawyer-rest\": { \"url\": \"\", \"body\": \"Rest\" } } }";

	g_assert_cmpint(gowl_sticker_manifest_detect(json, -1), ==,
	                GOWL_STICKER_MANIFEST_MATRIX);
	m = gowl_sticker_manifest_parse_matrix(json, -1, &err);
	g_assert_no_error(err);
	g_assert_cmpstr(m->name, ==, "Wonton Lawyer");
	g_assert_cmpstr(m->id, ==, "wonton-lawyer");
	g_assert_cmpuint(m->entries->len, ==, 2);
	e = g_ptr_array_index(m->entries, 0);
	g_assert_cmpstr(e->key, ==, "wonton-lawyer-objection");
	g_assert_cmpstr(e->file, ==, "objection.png");
	g_assert_cmpstr(e->name, ==, "Objection");
	g_assert_cmpuint(g_strv_length(e->tags), ==, 3);
	g_assert_cmpstr(e->tags[2], ==, "shout");
	g_assert_cmpuint(e->width, ==, 512);
	g_assert_cmpstr(e->sha256, ==, "00ff");
	e = g_ptr_array_index(m->entries, 1);
	g_assert_null(e->file);
	g_assert_cmpstr(e->name, ==, "Rest");
	g_assert_null(e->tags);
}

static void
test_manifest_split_body(void)
{
	gchar *name;
	gchar **tags;

	gowl_sticker_matrix_split_body("Just a name", &name, &tags);
	g_assert_cmpstr(name, ==, "Just a name");
	g_assert_null(tags);
	g_free(name);

	gowl_sticker_matrix_split_body("Odd (one) out (a,  b ,)", &name, &tags);
	g_assert_cmpstr(name, ==, "Odd (one) out");
	g_assert_cmpuint(g_strv_length(tags), ==, 2);
	g_assert_cmpstr(tags[1], ==, "b");
	g_free(name);
	g_strfreev(tags);
}

/*
 * test_manifest_round_trip:
 *
 * Each writer's output reads back as what went in -- the property that
 * makes gowl -> libresticker -> gowl lossless.
 */
static void
test_manifest_round_trip(void)
{
	g_autoptr(GowlStickerManifest) m = NULL;
	g_autoptr(GowlStickerManifest) back = NULL;
	g_autoptr(GowlStickerManifest) mback = NULL;
	g_autoptr(GPtrArray) all = NULL;
	g_autoptr(GPtrArray) eback = NULL;
	g_autofree gchar *pack_json = NULL;
	g_autofree gchar *export_json = NULL;
	g_autofree gchar *matrix_json = NULL;
	GowlStickerEntry *e;
	GowlStickerEntry *b;
	gchar *tags[] = { "cat", "wave", NULL };

	m = gowl_sticker_manifest_new("Cats \"&\" dogs");
	m->author = g_strdup("Zach");
	e = gowl_sticker_entry_new("wave.png");
	e->name = g_strdup("Wave");
	e->tags = g_strdupv(tags);
	e->mood = g_strdup("happy");
	e->sha256 = g_strdup("abc123");
	e->mime = g_strdup("image/png");
	e->width = 64;
	e->height = 32;
	e->size = 99;
	g_ptr_array_add(m->entries, e);

	pack_json = gowl_sticker_manifest_to_pack_json(m);
	back = gowl_sticker_manifest_parse_pack(pack_json, -1, NULL);
	g_assert_nonnull(back);
	g_assert_cmpstr(back->name, ==, m->name);
	g_assert_cmpstr(back->author, ==, "Zach");
	b = g_ptr_array_index(back->entries, 0);
	g_assert_cmpstr(b->name, ==, "Wave");
	g_assert_cmpstr(b->tags[1], ==, "wave");
	/* pack.json holds only libresticker's fields. */
	g_assert_null(strstr(pack_json, "mood"));

	all = g_ptr_array_new();
	g_ptr_array_add(all, m);
	export_json = gowl_sticker_manifest_to_export_json(all, "gowl-test");
	eback = gowl_sticker_manifest_parse_export(export_json, -1, NULL);
	g_assert_nonnull(eback);
	b = g_ptr_array_index(((GowlStickerManifest *)g_ptr_array_index(eback, 0))->entries, 0);
	g_assert_cmpstr(b->mood, ==, "happy");
	g_assert_cmpstr(b->sha256, ==, "abc123");

	matrix_json = gowl_sticker_manifest_to_matrix_json(m, "cats");
	g_assert_cmpint(gowl_sticker_manifest_detect(matrix_json, -1), ==,
	                GOWL_STICKER_MANIFEST_MATRIX);
	mback = gowl_sticker_manifest_parse_matrix(matrix_json, -1, NULL);
	g_assert_nonnull(mback);
	b = g_ptr_array_index(mback->entries, 0);
	g_assert_cmpstr(b->key, ==, "cats-wave");
	g_assert_cmpstr(b->file, ==, "wave.png");
	g_assert_cmpstr(b->name, ==, "Wave");
	g_assert_cmpstr(b->tags[0], ==, "cat");
	g_assert_cmpuint(b->width, ==, 64);
	g_assert_cmpstr(mback->id, ==, "cats");
}

static void
test_path_and_slug(void)
{
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *c = NULL;

	g_assert_true(gowl_sticker_path_is_safe("a.png"));
	g_assert_true(gowl_sticker_path_is_safe("art/dance.gif"));
	g_assert_true(gowl_sticker_path_is_safe("a..b.png"));
	g_assert_false(gowl_sticker_path_is_safe(""));
	g_assert_false(gowl_sticker_path_is_safe("/a"));
	g_assert_false(gowl_sticker_path_is_safe(".."));
	g_assert_false(gowl_sticker_path_is_safe("a//b"));
	g_assert_false(gowl_sticker_path_is_safe("a/"));

	a = gowl_sticker_slugify("Wonton Lawyer!");
	b = gowl_sticker_slugify("  --Ça va?? ");
	c = gowl_sticker_slugify("!!!");
	g_assert_cmpstr(a, ==, "wonton-lawyer");
	g_assert_cmpstr(b, ==, "ca-va");
	g_assert_cmpstr(c, ==, "pack");
}

/* ------------------------------------------------------------------ */
/* Store                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
	gchar            *root;
	GowlStickerStore *store;
} Fixture;

static void
fixture_set_up(
	Fixture       *f,
	gconstpointer  data
){
	f->root = g_dir_make_tmp("gowl-stickers-XXXXXX", NULL);
	g_assert_nonnull(f->root);
	f->store = gowl_sticker_store_new(f->root, NULL, NULL);
}

static void
rm_rf(const gchar *path)
{
	g_autoptr(GDir) d = NULL;
	const gchar *name;

	if (!g_file_test(path, G_FILE_TEST_IS_DIR) ||
	    g_file_test(path, G_FILE_TEST_IS_SYMLINK)) {
		g_unlink(path);
		return;
	}
	d = g_dir_open(path, 0, NULL);
	while (d != NULL && (name = g_dir_read_name(d)) != NULL) {
		g_autofree gchar *child = NULL;

		child = g_build_filename(path, name, NULL);
		rm_rf(child);
	}
	g_rmdir(path);
}

static void
fixture_tear_down(
	Fixture       *f,
	gconstpointer  data
){
	g_clear_object(&f->store);
	rm_rf(f->root);
	g_free(f->root);
}

/*
 * test_store_empty:
 *
 * A store over a folder that does not exist is an empty library, not
 * an error.
 */
static void
test_store_empty(void)
{
	g_autoptr(GowlStickerStore) s = NULL;
	g_autoptr(GPtrArray) cols = NULL;
	g_autoptr(GPtrArray) hits = NULL;

	s = gowl_sticker_store_new("/nonexistent/gowl-stickers-test", NULL, NULL);
	cols = gowl_sticker_store_list_collections(s);
	g_assert_cmpuint(cols->len, ==, 0);
	hits = gowl_sticker_store_search(s, "cat", 0);
	g_assert_cmpuint(hits->len, ==, 0);
	g_assert_cmpuint(gowl_sticker_store_count(s), ==, 0);
}

static void
test_store_author(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) err = NULL;
	g_autofree gchar *pack = NULL;
	g_autofree gchar *id1 = NULL;
	g_autofree gchar *id2 = NULL;
	g_autofree gchar *dup = NULL;
	g_autoptr(GBytes) red = NULL;
	g_autoptr(GBytes) big = NULL;
	g_autoptr(GBytes) gif = NULL;
	g_autoptr(GowlSticker) s = NULL;
	g_autoptr(GowlSticker) s2 = NULL;
	g_autoptr(GowlStickerPack) p = NULL;
	g_autoptr(GowlStickerCollection) c = NULL;
	g_autofree gchar *pjson = NULL;
	g_autofree gchar *text = NULL;
	const gchar *tags[] = { "cat", "wave", NULL };

	/* A pack in `mine', which springs into being. */
	pack = gowl_sticker_store_create_pack(f->store, NULL, "My Cats", "Zach", &err);
	g_assert_no_error(err);
	g_assert_cmpstr(pack, ==, "my-cats");

	red = make_png(64, 64, 0xFF0000);
	id1 = gowl_sticker_store_add_bytes(f->store, NULL, pack, red, "Waving cat",
	                                   tags, TRUE, &err);
	g_assert_no_error(err);
	g_assert_cmpstr(id1, ==, "mine/my-cats/waving-cat.png");

	/* The same image again is refused. */
	dup = gowl_sticker_store_add_bytes(f->store, NULL, pack, red, "again",
	                                   NULL, TRUE, &err);
	g_assert_null(dup);
	g_assert_error(err, G_IO_ERROR, G_IO_ERROR_EXISTS);
	g_clear_error(&err);

	/* A big still image is scaled to 512 on its long side. */
	big = make_png(1024, 256, 0x00FF00);
	id2 = gowl_sticker_store_add_bytes(f->store, NULL, pack, big, "Wide",
	                                   NULL, TRUE, &err);
	g_assert_no_error(err);
	s2 = gowl_sticker_store_lookup(f->store, id2);
	g_assert_nonnull(s2);
	g_assert_cmpuint(gowl_sticker_get_width(s2), ==, 512);
	g_assert_cmpuint(gowl_sticker_get_height(s2), ==, 128);

	/* An animated GIF is kept as it is. */
	gif = g_bytes_new_static(gif_two_frames, sizeof(gif_two_frames));
	g_free(gowl_sticker_store_add_bytes(f->store, NULL, pack, gif, "Blink",
	                                    NULL, TRUE, &err));
	g_assert_no_error(err);

	s = gowl_sticker_store_lookup(f->store, id1);
	g_assert_nonnull(s);
	g_assert_cmpstr(gowl_sticker_get_name(s), ==, "Waving cat");
	g_assert_cmpstr(gowl_sticker_get_pack_name(s), ==, "My Cats");
	g_assert_cmpstr(gowl_sticker_get_collection_name(s), ==, "My stickers");
	g_assert_cmpstr(gowl_sticker_get_mime(s), ==, "image/png");

	p = gowl_sticker_store_lookup_pack(f->store, "mine", pack);
	g_assert_cmpuint(gowl_sticker_pack_get_stickers(p)->len, ==, 3);
	c = gowl_sticker_store_lookup_collection(f->store, "mine");
	g_assert_cmpstr(gowl_sticker_collection_get_source_kind(c), ==, "local");

	/* pack.json on disk is a pack libresticker reads. */
	pjson = g_build_filename(f->root, "mine", pack, "pack.json", NULL);
	g_assert_true(g_file_get_contents(pjson, &text, NULL, NULL));
	{
		g_autoptr(GowlStickerManifest) m = NULL;

		m = gowl_sticker_manifest_parse_pack(text, -1, &err);
		g_assert_no_error(err);
		g_assert_cmpuint(m->entries->len, ==, 3);
	}
}

static void
test_store_search(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) err = NULL;
	g_autofree gchar *col = NULL;
	g_autofree gchar *pack = NULL;
	g_autofree gchar *cat = NULL;
	g_autofree gchar *dog = NULL;
	g_autoptr(GBytes) a = NULL;
	g_autoptr(GBytes) b = NULL;
	g_autoptr(GPtrArray) hits = NULL;
	g_autoptr(GPtrArray) none = NULL;
	g_autoptr(GPtrArray) both = NULL;
	g_autoptr(GPtrArray) recent = NULL;
	const gchar *cat_tags[] = { "kitty", "happy", NULL };
	const gchar *dog_tags[] = { "puppy", "happy", NULL };

	col = gowl_sticker_store_create_collection(f->store, "Pets", "Animals",
	                                           NULL, NULL, &err);
	g_assert_no_error(err);
	pack = gowl_sticker_store_create_pack(f->store, col, "Friends", NULL, &err);
	g_assert_no_error(err);
	a = make_png(8, 8, 0x111111);
	b = make_png(8, 8, 0x222222);
	cat = gowl_sticker_store_add_bytes(f->store, col, pack, a, "Cat",
	                                   cat_tags, FALSE, &err);
	dog = gowl_sticker_store_add_bytes(f->store, col, pack, b, "Dog",
	                                   dog_tags, FALSE, &err);
	g_assert_no_error(err);

	hits = gowl_sticker_store_search(f->store, "KITTY", 0);
	g_assert_cmpuint(hits->len, ==, 1);
	g_assert_cmpstr(gowl_sticker_get_id(g_ptr_array_index(hits, 0)), ==, cat);

	/* Every word must match. */
	none = gowl_sticker_store_search(f->store, "kitty puppy", 0);
	g_assert_cmpuint(none->len, ==, 0);

	/* A shared tag finds both; use ranks the used one first. */
	gowl_sticker_store_note_used(f->store, dog);
	gowl_sticker_store_note_used(f->store, dog);
	both = gowl_sticker_store_search(f->store, "happy", 0);
	g_assert_cmpuint(both->len, ==, 2);
	g_assert_cmpstr(gowl_sticker_get_id(g_ptr_array_index(both, 0)), ==, dog);
	g_assert_cmpuint(gowl_sticker_store_get_use_count(f->store, dog), ==, 2);

	recent = gowl_sticker_store_recent(f->store, 10);
	g_assert_cmpuint(recent->len, ==, 1);

	/* Pack and collection names match too, a little. */
	{
		g_autoptr(GPtrArray) by_pack = NULL;

		by_pack = gowl_sticker_store_search(f->store, "friends", 0);
		g_assert_cmpuint(by_pack->len, ==, 2);
	}
}

static void
test_store_edit(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) err = NULL;
	g_autofree gchar *pack = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *id2 = NULL;
	g_autoptr(GBytes) a = NULL;
	g_autoptr(GBytes) b = NULL;
	g_autoptr(GowlSticker) s = NULL;
	g_autoptr(GowlStickerPack) p = NULL;
	g_autoptr(GowlStickerPack) q = NULL;
	g_autoptr(GPtrArray) favs = NULL;
	const gchar *tags[] = { "new", NULL };
	const gchar *none[] = { NULL };

	pack = gowl_sticker_store_create_pack(f->store, NULL, "One", NULL, &err);
	other = gowl_sticker_store_create_pack(f->store, NULL, "Two", NULL, &err);
	g_assert_no_error(err);
	a = make_png(8, 8, 0x010203);
	b = make_png(8, 8, 0x040506);
	id = gowl_sticker_store_add_bytes(f->store, NULL, pack, a, "First", NULL,
	                                  FALSE, &err);
	id2 = gowl_sticker_store_add_bytes(f->store, NULL, pack, b, "Second", NULL,
	                                   FALSE, &err);
	g_assert_no_error(err);

	/* Rename, retag, mood: the id is kept. */
	g_assert_true(gowl_sticker_store_update_sticker(f->store, id, "Renamed",
	                                                tags, "smug", &err));
	g_assert_no_error(err);
	s = gowl_sticker_store_lookup(f->store, id);
	g_assert_cmpstr(gowl_sticker_get_name(s), ==, "Renamed");
	g_assert_cmpstr(gowl_sticker_get_tags(s)[0], ==, "new");
	g_assert_cmpstr(gowl_sticker_get_mood(s), ==, "smug");
	g_clear_object(&s);

	/* Clearing tags and mood. */
	g_assert_true(gowl_sticker_store_update_sticker(f->store, id, NULL,
	                                                none, "", &err));
	s = gowl_sticker_store_lookup(f->store, id);
	g_assert_null(gowl_sticker_get_tags(s));
	g_assert_null(gowl_sticker_get_mood(s));
	g_clear_object(&s);

	/* Favourite, then reload from disk: it is kept. */
	g_assert_true(gowl_sticker_store_set_favorite(f->store, id, TRUE, &err));
	g_assert_true(gowl_sticker_store_reload(f->store, NULL));
	favs = gowl_sticker_store_favorites(f->store, 0);
	g_assert_cmpuint(favs->len, ==, 1);

	/* Reorder: the second becomes the cover. */
	g_assert_true(gowl_sticker_store_move_sticker(f->store, id2, NULL, NULL,
	                                              0, &err));
	p = gowl_sticker_store_lookup_pack(f->store, "mine", pack);
	g_assert_cmpstr(gowl_sticker_get_id(gowl_sticker_pack_get_cover(p)), ==, id2);
	g_clear_object(&p);

	/* Move to the other pack, keeping the favourite. */
	g_assert_true(gowl_sticker_store_move_sticker(f->store, id, "mine", other,
	                                              -1, &err));
	g_assert_no_error(err);
	q = gowl_sticker_store_lookup_pack(f->store, "mine", other);
	g_assert_cmpuint(gowl_sticker_pack_get_stickers(q)->len, ==, 1);
	g_assert_true(gowl_sticker_get_favorite(gowl_sticker_pack_get_cover(q)));
	g_assert_null(gowl_sticker_store_lookup(f->store, id));

	/* Remove goes to the store's bin, never a plain delete. */
	g_assert_true(gowl_sticker_store_remove_sticker(f->store, id2, &err));
	g_assert_no_error(err);
	p = gowl_sticker_store_lookup_pack(f->store, "mine", pack);
	g_assert_cmpuint(gowl_sticker_pack_get_stickers(p)->len, ==, 0);
	{
		g_autofree gchar *bin = NULL;

		bin = g_build_filename(f->root, ".trash", NULL);
		g_assert_true(g_file_test(bin, G_FILE_TEST_IS_DIR));
	}

	/* Rename a pack, move it, remove it. */
	g_assert_true(gowl_sticker_store_rename_pack(f->store, "mine", other,
	                                             "Second pack", "Me", &err));
	g_assert_no_error(err);
	{
		g_autofree gchar *dest = NULL;
		g_autoptr(GowlStickerPack) moved = NULL;

		dest = gowl_sticker_store_create_collection(f->store, "Archive", NULL,
		                                            NULL, NULL, &err);
		g_assert_true(gowl_sticker_store_move_pack(f->store, "mine", other,
		                                           dest, &err));
		moved = gowl_sticker_store_lookup_pack(f->store, dest, other);
		g_assert_nonnull(moved);
		g_assert_cmpstr(gowl_sticker_pack_get_name(moved), ==, "Second pack");
		g_assert_true(gowl_sticker_store_rename_collection(f->store, dest,
		                                                   "Old stuff", "", &err));
		g_assert_true(gowl_sticker_store_remove_collection(f->store, dest, &err));
		g_assert_null(gowl_sticker_store_lookup_collection(f->store, dest));
	}
}

/*
 * test_store_refresh_and_problems:
 *
 * A pack dropped in by hand appears on refresh; a broken one is
 * reported and does not cost the rest.
 */
static void
test_store_refresh_and_problems(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GPtrArray) problems = NULL;
	g_autoptr(GBytes) png = NULL;
	g_autofree gchar *good = NULL;
	g_autofree gchar *bad = NULL;
	g_autofree gchar *img = NULL;
	g_autofree gchar *pj = NULL;
	g_autofree gchar *bj = NULL;
	gconstpointer d;
	gsize len;

	g_assert_cmpuint(gowl_sticker_store_count(f->store), ==, 0);

	good = g_build_filename(f->root, "dropped", "pack", NULL);
	bad = g_build_filename(f->root, "dropped", "broken", NULL);
	g_assert_cmpint(g_mkdir_with_parents(good, 0755), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(bad, 0755), ==, 0);
	png = make_png(4, 4, 0xABCDEF);
	d = g_bytes_get_data(png, &len);
	img = g_build_filename(good, "a.webp", NULL);   /* misnamed on purpose */
	g_assert_true(g_file_set_contents(img, d, (gssize)len, NULL));
	pj = g_build_filename(good, "pack.json", NULL);
	g_assert_true(g_file_set_contents(pj,
		"{\"name\":\"Dropped\",\"stickers\":[{\"file\":\"a.webp\"},"
		"{\"file\":\"missing.png\"}]}", -1, NULL));
	bj = g_build_filename(bad, "pack.json", NULL);
	g_assert_true(g_file_set_contents(bj, "{ nope", -1, NULL));

	/* Refresh runs at most once a second: force it with reload. */
	gowl_sticker_store_reload(f->store, NULL);
	g_assert_cmpuint(gowl_sticker_store_count(f->store), ==, 1);
	{
		g_autoptr(GowlSticker) s = NULL;

		/* The bytes decide the type, not the name. */
		s = gowl_sticker_store_lookup(f->store, "dropped/pack/a.webp");
		g_assert_cmpstr(gowl_sticker_get_mime(s), ==, "image/png");
		g_assert_cmpstr(gowl_sticker_get_name(s), ==, "a");
	}
	problems = gowl_sticker_store_get_problems(f->store);
	g_assert_cmpuint(problems->len, ==, 2);

	/* The sidecar cache now exists and the next load uses it. */
	{
		g_autofree gchar *side = NULL;

		side = g_build_filename(good, "pack.gowl.yaml", NULL);
		g_assert_true(g_file_test(side, G_FILE_TEST_IS_REGULAR));
	}
}

static void
test_store_thumbnail(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) err = NULL;
	g_autofree gchar *pack = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *thumb = NULL;
	g_autoptr(GBytes) png = NULL;
	g_autoptr(GowlSticker) s = NULL;
	g_autoptr(GdkPixbuf) pix = NULL;

	pack = gowl_sticker_store_create_pack(f->store, NULL, "T", NULL, &err);
	png = make_png(200, 100, 0x123456);
	id = gowl_sticker_store_add_bytes(f->store, NULL, pack, png, "Big", NULL,
	                                  FALSE, &err);
	g_assert_no_error(err);
	s = gowl_sticker_store_lookup(f->store, id);
	thumb = gowl_sticker_store_thumbnail(f->store, s, 64, &err);
	g_assert_no_error(err);
	g_assert_nonnull(thumb);
	pix = gdk_pixbuf_new_from_file(thumb, &err);
	g_assert_no_error(err);
	g_assert_cmpint(gdk_pixbuf_get_width(pix), ==, 64);
	g_assert_cmpint(gdk_pixbuf_get_height(pix), ==, 32);
}

/*
 * test_store_png_twin_race:
 *
 * Paste workers make a sticker's PNG twin on their own threads, and two
 * can make the same one at once.  Every one of them must get a whole
 * PNG, and none may leave a temporary file behind.  The temporary name
 * was PATH.PID.tmp -- the same for every thread -- so racing workers
 * wrote into one file and the cache kept a broken twin for good.  (A
 * race: a run of the old code fails only sometimes, so this tries many
 * rounds.)
 */
typedef struct {
	GowlStickerStore *store;
	GowlSticker      *sticker;
	GMutex            lock;
	GCond             cond;
	gboolean          go;
} TwinRace;

static gpointer
twin_worker(gpointer data)
{
	TwinRace *t = data;
	GError *err = NULL;
	gchar *path;

	g_mutex_lock(&t->lock);
	while (!t->go)
		g_cond_wait(&t->cond, &t->lock);
	g_mutex_unlock(&t->lock);
	path = gowl_sticker_store_png_twin(t->store, t->sticker, &err);
	g_assert_no_error(err);
	return path;
}

static void
test_store_png_twin_race(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) err = NULL;
	g_autofree gchar *pack = NULL;
	g_autofree gchar *id = NULL;
	g_autoptr(GBytes) gif = NULL;
	g_autoptr(GowlSticker) s = NULL;
	TwinRace t;
	guint round, i;

	pack = gowl_sticker_store_create_pack(f->store, NULL, "Race", NULL, &err);
	g_assert_no_error(err);
	gif = g_bytes_new_static(gif_two_frames, sizeof(gif_two_frames));
	id = gowl_sticker_store_add_bytes(f->store, NULL, pack, gif, "Blink",
	                                  NULL, TRUE, &err);
	g_assert_no_error(err);
	s = gowl_sticker_store_lookup(f->store, id);
	g_assert_nonnull(s);

	memset(&t, 0, sizeof t);
	t.store = f->store;
	t.sticker = s;
	g_mutex_init(&t.lock);
	g_cond_init(&t.cond);

	for (round = 0; round < 40; round++) {
		GThread *threads[8];
		gchar *paths[8];
		g_autofree gchar *dir = NULL;
		g_autoptr(GDir) d = NULL;
		const gchar *name;

		t.go = FALSE;
		for (i = 0; i < G_N_ELEMENTS(threads); i++)
			threads[i] = g_thread_new("twin", twin_worker, &t);
		g_mutex_lock(&t.lock);
		t.go = TRUE;
		g_cond_broadcast(&t.cond);
		g_mutex_unlock(&t.lock);
		for (i = 0; i < G_N_ELEMENTS(threads); i++)
			paths[i] = g_thread_join(threads[i]);

		for (i = 0; i < G_N_ELEMENTS(paths); i++) {
			g_autoptr(GdkPixbuf) pix = NULL;

			g_assert_nonnull(paths[i]);
			g_assert_cmpstr(paths[i], ==, paths[0]);
			pix = gdk_pixbuf_new_from_file(paths[i], &err);
			g_assert_no_error(err);
			g_assert_nonnull(pix);
		}
		dir = g_path_get_dirname(paths[0]);
		d = g_dir_open(dir, 0, NULL);
		while (d != NULL && (name = g_dir_read_name(d)) != NULL)
			g_assert_false(g_str_has_suffix(name, ".tmp"));
		/* Next round makes it afresh. */
		g_unlink(paths[0]);
		for (i = 0; i < G_N_ELEMENTS(paths); i++)
			g_free(paths[i]);
	}
	g_mutex_clear(&t.lock);
	g_cond_clear(&t.cond);
}

int
main(
	int    argc,
	char **argv
){
	g_setenv("GOWL_STICKER_TRASH", "store", TRUE);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/stickers/image/png", test_image_png);
	g_test_add_func("/stickers/image/gif", test_image_gif);
	g_test_add_func("/stickers/image/webp", test_image_webp);
	g_test_add_func("/stickers/image/refuses", test_image_refuses);

	g_test_add_func("/stickers/manifest/pack", test_manifest_pack);
	g_test_add_func("/stickers/manifest/pack-refusals", test_manifest_pack_refusals);
	g_test_add_func("/stickers/manifest/export", test_manifest_export);
	g_test_add_func("/stickers/manifest/export-refusals", test_manifest_export_refusals);
	g_test_add_func("/stickers/manifest/matrix", test_manifest_matrix);
	g_test_add_func("/stickers/manifest/split-body", test_manifest_split_body);
	g_test_add_func("/stickers/manifest/round-trip", test_manifest_round_trip);
	g_test_add_func("/stickers/manifest/path-and-slug", test_path_and_slug);

	g_test_add_func("/stickers/store/empty", test_store_empty);
	g_test_add("/stickers/store/author", Fixture, NULL,
	           fixture_set_up, test_store_author, fixture_tear_down);
	g_test_add("/stickers/store/search", Fixture, NULL,
	           fixture_set_up, test_store_search, fixture_tear_down);
	g_test_add("/stickers/store/edit", Fixture, NULL,
	           fixture_set_up, test_store_edit, fixture_tear_down);
	g_test_add("/stickers/store/refresh-and-problems", Fixture, NULL,
	           fixture_set_up, test_store_refresh_and_problems, fixture_tear_down);
	g_test_add("/stickers/store/thumbnail", Fixture, NULL,
	           fixture_set_up, test_store_thumbnail, fixture_tear_down);
	g_test_add("/stickers/store/png-twin-race", Fixture, NULL,
	           fixture_set_up, test_store_png_twin_race, fixture_tear_down);

	return g_test_run();
}
