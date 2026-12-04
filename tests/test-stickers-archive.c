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
 * test-stickers-archive.c - Importing and exporting sticker zips.
 *
 * Every zip is written here with libarchive, so the hostile ones can
 * carry what no well-behaved zip tool would write: a `../' path, an
 * absolute path, a symlink, a member over 32 MB.  Each refusal must
 * leave the library exactly as it was -- no collection, no staging
 * folder left behind.
 */

#include <archive.h>
#include <archive_entry.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <string.h>

#include "gowl.h"
/* The archive code is the gowl-sticker tool's, not libgowl's: compiled in. */
#include "../tools/gowl-sticker/sticker-archive.c"

typedef struct {
	const gchar *name;
	GBytes      *data;      /* NULL with @link */
	const gchar *link;      /* a symlink target */
} Member;

static GBytes *
make_png(guint32 rgb)
{
	g_autoptr(GdkPixbuf) pix = NULL;
	gchar *buf;
	gsize len;

	pix = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 12, 12);
	gdk_pixbuf_fill(pix, (rgb << 8) | 0xFF);
	g_assert_true(gdk_pixbuf_save_to_buffer(pix, &buf, &len, "png", NULL, NULL));
	return g_bytes_new_take(buf, len);
}

static GBytes *
text(const gchar *s)
{
	return g_bytes_new(s, strlen(s));
}

/* Writes a zip of @members (NULL name ends the list) to @path. */
static void
write_zip(
	const gchar *path,
	Member      *members
){
	struct archive *w;
	guint i;

	w = archive_write_new();
	archive_write_set_format_zip(w);
	g_assert_cmpint(archive_write_open_filename(w, path), ==, ARCHIVE_OK);
	for (i = 0; members[i].name != NULL; i++) {
		struct archive_entry *e;
		gsize len;
		gconstpointer d;

		e = archive_entry_new();
		archive_entry_set_pathname(e, members[i].name);
		archive_entry_set_perm(e, 0644);
		if (members[i].link != NULL) {
			archive_entry_set_filetype(e, AE_IFLNK);
			archive_entry_set_symlink(e, members[i].link);
			archive_entry_set_size(e, 0);
			g_assert_cmpint(archive_write_header(w, e), ==, ARCHIVE_OK);
		} else {
			d = g_bytes_get_data(members[i].data, &len);
			archive_entry_set_filetype(e, AE_IFREG);
			archive_entry_set_size(e, (la_int64_t)len);
			g_assert_cmpint(archive_write_header(w, e), ==, ARCHIVE_OK);
			g_assert_cmpint(archive_write_data(w, d, len), ==, (la_ssize_t)len);
		}
		archive_entry_free(e);
	}
	archive_write_close(w);
	archive_write_free(w);
}

typedef struct {
	gchar            *dir;
	gchar            *root;
	GowlStickerStore *store;
} Fixture;

static void
rm_rf(const gchar *path)
{
	g_autoptr(GDir) d = NULL;
	const gchar *name;

	if (g_file_test(path, G_FILE_TEST_IS_SYMLINK) ||
	    !g_file_test(path, G_FILE_TEST_IS_DIR)) {
		g_unlink(path);
		return;
	}
	d = g_dir_open(path, 0, NULL);
	while (d != NULL && (name = g_dir_read_name(d)) != NULL) {
		g_autofree gchar *child = g_build_filename(path, name, NULL);

		rm_rf(child);
	}
	g_rmdir(path);
}

static void
set_up(
	Fixture       *f,
	gconstpointer  data
){
	f->dir = g_dir_make_tmp("gowl-stickers-zip-XXXXXX", NULL);
	f->root = g_build_filename(f->dir, "library", NULL);
	f->store = gowl_sticker_store_new(f->root, NULL, NULL);
}

static void
tear_down(
	Fixture       *f,
	gconstpointer  data
){
	g_clear_object(&f->store);
	rm_rf(f->dir);
	g_free(f->dir);
	g_free(f->root);
}

static gchar *
zip_path(
	Fixture     *f,
	const gchar *name
){
	return g_build_filename(f->dir, name, NULL);
}

/* The library holds exactly @n collections, and no staging folder. */
static void
assert_collections(
	Fixture *f,
	guint    n
){
	g_autoptr(GPtrArray) cols = NULL;
	g_autofree gchar *incoming = NULL;

	gowl_sticker_store_reload(f->store, NULL);
	cols = gowl_sticker_store_list_collections(f->store);
	g_assert_cmpuint(cols->len, ==, n);
	incoming = g_build_filename(f->root, ".incoming", NULL);
	g_assert_false(g_file_test(incoming, G_FILE_TEST_EXISTS));
}

static void
test_import_pack(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *zip = zip_path(f, "cute-cats.zip");
	g_autoptr(GBytes) a = make_png(0x101010);
	g_autoptr(GBytes) b = make_png(0x202020);
	g_autoptr(GBytes) m = text(
		"{\"name\":\"Cats\",\"author\":\"Ben\",\"stickers\":["
		"{\"file\":\"happy.png\",\"name\":\"Happy\",\"tags\":[\"cat\"]},"
		"{\"file\":\"art/dance.png\"},"
		"{\"file\":\"copy.png\",\"name\":\"Same image\"}]}");
	Member members[] = {
		{ "cats/pack.json", m, NULL },
		{ "cats/happy.png", a, NULL },
		{ "cats/art/dance.png", b, NULL },
		{ "cats/copy.png", a, NULL },
		{ "__MACOSX/cats/._happy.png", b, NULL },
		{ NULL, NULL, NULL }
	};
	g_autoptr(GError) err = NULL;
	g_autoptr(StickerImportResult) r = NULL;
	g_autoptr(GowlSticker) s = NULL;
	g_autoptr(GowlStickerCollection) c = NULL;

	write_zip(zip, members);
	r = sticker_archive_import(f->store, zip, NULL, &err);
	g_assert_no_error(err);
	g_assert_cmpstr(r->kind, ==, "pack");
	g_assert_cmpstr(r->collection_id, ==, "cute-cats");
	g_assert_cmpuint(r->packs, ==, 1);
	g_assert_cmpuint(r->stickers, ==, 2);
	g_assert_cmpuint(r->duplicates, ==, 1);

	/* A pack.json pack keeps its folders. */
	s = gowl_sticker_store_lookup(f->store, "cute-cats/cats/art/dance.png");
	g_assert_nonnull(s);
	c = gowl_sticker_store_lookup_collection(f->store, "cute-cats");
	g_assert_cmpstr(gowl_sticker_collection_get_name(c), ==, "Cute cats");
	g_assert_cmpstr(gowl_sticker_collection_get_source_kind(c), ==, "pack");
	g_assert_cmpstr(gowl_sticker_collection_get_source_file(c), ==, "cute-cats.zip");
	assert_collections(f, 1);

	/* The same zip again is a second collection, not a merge. */
	g_clear_pointer(&r, sticker_import_result_free);
	r = sticker_archive_import(f->store, zip, NULL, &err);
	g_assert_no_error(err);
	g_assert_cmpstr(r->collection_id, ==, "cute-cats-2");
	assert_collections(f, 2);
}

static void
test_import_export_zip(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *zip = zip_path(f, "libresticker-2026-12-01.zip");
	g_autoptr(GBytes) a = make_png(0x303030);
	g_autoptr(GBytes) b = make_png(0x404040);
	g_autoptr(GBytes) m = text(
		"{\"format\":\"libresticker-stickers\",\"version\":1,\"packs\":["
		"{\"id\":7,\"name\":\"Mine\",\"stickers\":["
		"{\"file\":\"stickers/7/1.png\",\"name\":\"Wave\",\"mood\":\"happy\"}]},"
		"{\"name\":\"Other\",\"stickers\":[{\"file\":\"stickers/8/1.png\"}]},"
		"{\"name\":\"Nothing\"}]}");
	Member members[] = {
		{ "libresticker-stickers.json", m, NULL },
		{ "stickers/7/1.png", a, NULL },
		{ "stickers/8/1.png", b, NULL },
		{ NULL, NULL, NULL }
	};
	g_autoptr(GError) err = NULL;
	g_autoptr(StickerImportResult) r = NULL;
	g_autoptr(GowlSticker) s = NULL;
	g_autoptr(GowlStickerCollection) c = NULL;

	write_zip(zip, members);
	r = sticker_archive_import(f->store, zip, NULL, &err);
	g_assert_no_error(err);
	g_assert_cmpstr(r->kind, ==, "export");
	g_assert_cmpuint(r->packs, ==, 2);
	g_assert_cmpuint(r->notes->len, ==, 1);
	c = gowl_sticker_store_lookup_collection(f->store, r->collection_id);
	g_assert_cmpstr(gowl_sticker_collection_get_name(c), ==,
	                "LibreSticker backup 2026-12-01");
	/* Files are flattened into each pack; the mood is kept. */
	s = gowl_sticker_store_lookup(f->store, "libresticker-backup-2026-12-01/mine/1.png");
	g_assert_nonnull(s);
	g_assert_cmpstr(gowl_sticker_get_mood(s), ==, "happy");
	g_assert_cmpstr(gowl_sticker_get_name(s), ==, "Wave");
}

static void
test_import_matrix(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *zip = zip_path(f, "wonton-lawyer-matrix.zip");
	g_autoptr(GBytes) a = make_png(0x505050);
	g_autoptr(GBytes) b = make_png(0x606060);
	g_autoptr(GBytes) m = text(
		"{\"pack\":{\"display_name\":\"Wonton Lawyer\"},\"images\":{"
		"\"wonton-lawyer-objection\":{\"url\":\"\",\"body\":\"Objection (court, no)\","
		"\"org.libresticker.pack\":\"wonton-lawyer\","
		"\"org.libresticker.file\":\"objection.png\"},"
		"\"wonton-lawyer-rest\":{\"url\":\"\",\"body\":\"Rest\"}}}");
	Member members[] = {
		{ "pack.json", m, NULL },
		{ "objection.png", a, NULL },
		{ "rest.png", b, NULL },        /* found by shortcode minus pack id */
		{ NULL, NULL, NULL }
	};
	g_autoptr(GError) err = NULL;
	g_autoptr(StickerImportResult) r = NULL;
	g_autoptr(GowlSticker) s = NULL;

	write_zip(zip, members);
	r = sticker_archive_import(f->store, zip, NULL, &err);
	g_assert_no_error(err);
	g_assert_cmpstr(r->kind, ==, "matrix");
	g_assert_cmpstr(r->collection_id, ==, "wonton-lawyer");
	g_assert_cmpuint(r->stickers, ==, 2);
	s = gowl_sticker_store_lookup(f->store, "wonton-lawyer/wonton-lawyer/objection.png");
	g_assert_nonnull(s);
	g_assert_cmpstr(gowl_sticker_get_tags(s)[0], ==, "court");
}

/*
 * test_refusals:
 *
 * Each hostile archive is refused, and leaves nothing behind.
 */
static void
test_refusals(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GBytes) png = make_png(0x707070);
	g_autoptr(GBytes) big = NULL;
	g_autoptr(GBytes) ok_manifest = text(
		"{\"name\":\"x\",\"stickers\":[{\"file\":\"a.png\"}]}");
	g_autoptr(GBytes) not_image = text("this is text, not a picture");
	Member climb[] = {
		{ "pack.json", ok_manifest, NULL },
		{ "../a.png", png, NULL },
		{ NULL, NULL, NULL }
	};
	Member absolute[] = {
		{ "pack.json", ok_manifest, NULL },
		{ "/tmp/a.png", png, NULL },
		{ NULL, NULL, NULL }
	};
	Member link[] = {
		{ "pack.json", ok_manifest, NULL },
		{ "a.png", NULL, "/etc/passwd" },
		{ NULL, NULL, NULL }
	};
	Member text_as_image[] = {
		{ "pack.json", ok_manifest, NULL },
		{ "a.png", not_image, NULL },
		{ NULL, NULL, NULL }
	};
	Member missing[] = {
		{ "pack.json", ok_manifest, NULL },
		{ "b.png", png, NULL },
		{ NULL, NULL, NULL }
	};
	Member huge[] = {
		{ "pack.json", ok_manifest, NULL },
		{ "a.png", NULL, NULL },
		{ NULL, NULL, NULL }
	};
	Member *cases[] = { climb, absolute, link, text_as_image, missing, huge, NULL };
	guint i;

	/* 33 MB of zeros: compresses to almost nothing, inflates past 32 MB. */
	big = g_bytes_new_take(g_malloc0(33 * 1024 * 1024), 33 * 1024 * 1024);
	huge[1].data = big;

	for (i = 0; cases[i] != NULL; i++) {
		g_autofree gchar *name = g_strdup_printf("bad-%u.zip", i);
		g_autofree gchar *zip = zip_path(f, name);
		g_autoptr(GError) err = NULL;
		g_autoptr(StickerImportResult) r = NULL;

		write_zip(zip, cases[i]);
		r = sticker_archive_import(f->store, zip, NULL, &err);
		g_assert_null(r);
		g_assert_nonnull(err);
		assert_collections(f, 0);
	}
}

/*
 * test_round_trip:
 *
 * A pack of our own goes out in each format and comes back the same.
 */
static void
test_round_trip(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *pack = NULL;
	g_autoptr(GBytes) a = make_png(0x808080);
	g_autoptr(GBytes) b = make_png(0x909090);
	g_autoptr(GowlStickerPack) p = NULL;
	g_autoptr(GPtrArray) packs = NULL;
	g_autoptr(GError) err = NULL;
	const gchar *tags[] = { "wave", "hi", NULL };
	const gchar *outs[] = { "rt-pack.zip", "rt-export.zip", "rt-matrix.zip" };
	StickerExportFormat fmts[] = {
		STICKER_EXPORT_PACK, STICKER_EXPORT_APP, STICKER_EXPORT_MATRIX
	};
	guint i;

	pack = gowl_sticker_store_create_pack(f->store, NULL, "Mine", "Me", &err);
	g_free(gowl_sticker_store_add_bytes(f->store, NULL, pack, a, "Wave", tags,
	                                    FALSE, &err));
	g_free(gowl_sticker_store_add_bytes(f->store, NULL, pack, b, "Other", NULL,
	                                    FALSE, &err));
	g_assert_no_error(err);
	p = gowl_sticker_store_lookup_pack(f->store, "mine", pack);
	packs = g_ptr_array_new();
	g_ptr_array_add(packs, p);

	for (i = 0; i < G_N_ELEMENTS(fmts); i++) {
		g_autofree gchar *zip = zip_path(f, outs[i]);
		g_autoptr(StickerImportResult) r = NULL;
		g_autofree gchar *id = NULL;
		g_autoptr(GowlSticker) s = NULL;

		g_assert_true(sticker_archive_export(f->store, fmts[i], packs, zip, &err));
		g_assert_no_error(err);
		r = sticker_archive_import(f->store, zip, NULL, &err);
		g_assert_no_error(err);
		g_assert_cmpuint(r->stickers, ==, 2);
		id = g_strdup_printf("%s/mine/wave.png", r->collection_id);
		s = gowl_sticker_store_lookup(f->store, id);
		g_assert_nonnull(s);
		g_assert_cmpstr(gowl_sticker_get_name(s), ==, "Wave");
		g_assert_cmpstr(gowl_sticker_get_tags(s)[1], ==, "hi");
	}

	/* An empty pack is refused, as libresticker refuses one. */
	{
		g_autofree gchar *empty = NULL;
		g_autoptr(GowlStickerPack) ep = NULL;
		g_autoptr(GPtrArray) one = g_ptr_array_new();
		g_autofree gchar *zip = zip_path(f, "empty.zip");
		g_autoptr(GError) e2 = NULL;

		empty = gowl_sticker_store_create_pack(f->store, NULL, "Empty", NULL, NULL);
		ep = gowl_sticker_store_lookup_pack(f->store, "mine", empty);
		g_ptr_array_add(one, ep);
		g_assert_false(sticker_archive_export(f->store, STICKER_EXPORT_PACK,
		                                      one, zip, &e2));
		g_assert_nonnull(e2);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_setenv("GOWL_STICKER_TRASH", "store", TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add("/stickers-archive/import-pack", Fixture, NULL, set_up,
	           test_import_pack, tear_down);
	g_test_add("/stickers-archive/import-export-zip", Fixture, NULL, set_up,
	           test_import_export_zip, tear_down);
	g_test_add("/stickers-archive/import-matrix", Fixture, NULL, set_up,
	           test_import_matrix, tear_down);
	g_test_add("/stickers-archive/refusals", Fixture, NULL, set_up,
	           test_refusals, tear_down);
	g_test_add("/stickers-archive/round-trip", Fixture, NULL, set_up,
	           test_round_trip, tear_down);
	return g_test_run();
}
