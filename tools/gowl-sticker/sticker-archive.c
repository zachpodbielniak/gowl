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
 * sticker-archive.c - Import and export sticker zips.
 *
 * Import, in four stages, of which only the last touches the library:
 *
 *   1. EXTRACT every regular file into a private staging folder under
 *      the library's `.incoming', with our own writes (never
 *      archive_read_extract(), which would honour the archive's idea of
 *      paths, links and permissions).  Unsafe paths, links and devices
 *      refuse the archive; the size caps are counted on the bytes
 *      actually inflated, so a lying header cannot get past them.
 *   2. FIND what the zip is, by its manifest.
 *   3. PLAN every pack: each sticker's source file, checked to exist
 *      and to be an image.  Any failure refuses the whole archive.
 *   4. WRITE the packs in staging, make the collection, and rename the
 *      packs into it.
 *
 * The staging folder is removed however it ends.
 */

#include "sticker-archive.h"

#include <archive.h>
#include <archive_entry.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <unistd.h>

#include "stickers/gowl-sticker.h"
#include "stickers/gowl-sticker-image.h"
#include "stickers/gowl-sticker-manifest.h"

#define MAX_MANIFEST_BYTES ((gsize)4 * 1024 * 1024)

void
sticker_import_result_free(StickerImportResult *result)
{
	if (result == NULL)
		return;
	g_free(result->collection_id);
	g_free(result->kind);
	if (result->notes != NULL)
		g_ptr_array_unref(result->notes);
	g_free(result);
}

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

/*
 * rm_tree:
 *
 * Removes the staging folder.  Only ever called on a folder this file
 * made under `.incoming', never on anything in the library proper.
 */
static void
rm_tree(const gchar *path)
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
		g_autofree gchar *child = NULL;

		child = g_build_filename(path, name, NULL);
		rm_tree(child);
	}
	g_rmdir(path);
}

/*
 * skip_member:
 *
 * Files every archiver on one platform or another adds that are never
 * part of a pack: macOS resource forks and Finder state, Windows
 * thumbnail caches.
 */
static gboolean
skip_member(const gchar *path)
{
	g_autofree gchar *base = NULL;

	if (g_str_has_prefix(path, "__MACOSX/"))
		return TRUE;
	base = g_path_get_basename(path);
	return g_str_has_prefix(base, "._") || g_strcmp0(base, ".DS_Store") == 0 ||
	       g_ascii_strcasecmp(base, "Thumbs.db") == 0;
}

/*
 * file_stem:
 *
 * "dir/happy.png" -> "happy".
 */
static gchar *
file_stem(const gchar *path)
{
	gchar *base;
	gchar *dot;

	base = g_path_get_basename(path);
	dot = strrchr(base, '.');
	if (dot != NULL && dot != base)
		*dot = '\0';
	return base;
}

/**
 * sticker_archive_collection_name:
 * @archive_path: a zip
 *
 * The name a zip's collection gets: its file name, without `.zip' and
 * without libresticker's `-matrix' suffix, dashes as spaces, the first
 * letter capitalised -- `wonton-lawyer-matrix.zip' is "Wonton lawyer",
 * and the app's `libresticker-2026-12-01.zip' "LibreSticker backup
 * 2026-12-01".
 *
 * Returns: (transfer full): the name
 */
gchar *
sticker_archive_collection_name(const gchar *archive_path)
{
	g_autofree gchar *stem = NULL;
	gchar *p;

	stem = file_stem(archive_path);
	/* The app's backups are `libresticker-YYYY-MM-DD.zip'. */
	if (g_regex_match_simple("^libresticker-[0-9]{4}-[0-9]{2}-[0-9]{2}$",
	                         stem, 0, 0))
		return g_strdup_printf("LibreSticker backup %s", stem + 13);
	if (g_str_has_suffix(stem, "-matrix"))
		stem[strlen(stem) - 7] = '\0';
	for (p = stem; *p != '\0'; p++)
		if (*p == '-' || *p == '_')
			*p = ' ';
	g_strstrip(stem);
	if (stem[0] == '\0')
		return g_strdup("Imported stickers");
	stem[0] = g_ascii_toupper(stem[0]);
	return g_strdup(stem);
}

/* ------------------------------------------------------------------ */
/* 1. Extract                                                         */
/* ------------------------------------------------------------------ */

/*
 * extract:
 *
 * Every regular file of @archive_path into @raw, at its own relative
 * path; the list of those paths into @files.
 */
static gboolean
extract(
	const gchar  *archive_path,
	const gchar  *raw,
	GPtrArray    *files,
	GError      **error
){
	struct archive *a;
	struct archive_entry *entry;
	guint64 total;
	gint r;
	gboolean ok;

	a = archive_read_new();
	archive_read_support_format_all(a);
	archive_read_support_filter_all(a);
	if (archive_read_open_filename(a, archive_path, 65536) != ARCHIVE_OK) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s: not an archive (%s)", archive_path,
		            archive_error_string(a));
		archive_read_free(a);
		return FALSE;
	}

	total = 0;
	ok = TRUE;
	while (ok && (r = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
		const gchar *name;
		g_autofree gchar *path = NULL;
		g_autofree gchar *dest = NULL;
		g_autofree gchar *dir = NULL;
		const gchar *rel;
		mode_t type;
		FILE *out;
		gchar buf[65536];
		la_ssize_t n;
		guint64 this_size;

		name = archive_entry_pathname(entry);
		type = archive_entry_filetype(entry);
		if (name == NULL)
			continue;
		rel = name;
		while (g_str_has_prefix(rel, "./"))
			rel += 2;
		if (type == AE_IFDIR || rel[0] == '\0')
			continue;
		if (skip_member(rel))
			continue;
		if (type != AE_IFREG || archive_entry_hardlink(entry) != NULL) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "`%s' is a link or a device, not a file", rel);
			ok = FALSE;
			break;
		}
		if (!gowl_sticker_path_is_safe(rel)) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "`%s': a path may not be absolute or contain `..'", rel);
			ok = FALSE;
			break;
		}

		dest = g_build_filename(raw, rel, NULL);
		dir = g_path_get_dirname(dest);
		if (g_mkdir_with_parents(dir, 0700) != 0) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
			            "%s: cannot create", dir);
			ok = FALSE;
			break;
		}
		out = g_fopen(dest, "wbx");
		if (out == NULL) {
			/* Exists already: the archive lists one path twice. */
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "`%s' appears twice in the archive", rel);
			ok = FALSE;
			break;
		}

		/* Counted on what inflates, not on what the header claims. */
		this_size = 0;
		while ((n = archive_read_data(a, buf, sizeof(buf))) > 0) {
			this_size += (guint64)n;
			total += (guint64)n;
			if (this_size > GOWL_STICKER_MAX_IMAGE_BYTES) {
				g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
				            "`%s' is larger than 32 MB", rel);
				ok = FALSE;
				break;
			}
			if (total > GOWL_STICKER_MAX_ARCHIVE_BYTES) {
				g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
				            "the archive unpacks to more than 512 MB");
				ok = FALSE;
				break;
			}
			if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) {
				g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
				            "%s: write failed", dest);
				ok = FALSE;
				break;
			}
		}
		if (ok && n < 0) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "`%s': %s", rel, archive_error_string(a));
			ok = FALSE;
		}
		if (fclose(out) != 0 && ok) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
			            "%s: write failed", dest);
			ok = FALSE;
		}
		path = g_strdup(rel);
		g_ptr_array_add(files, g_steal_pointer(&path));
	}
	if (ok && r != ARCHIVE_EOF && r != ARCHIVE_OK) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s: %s", archive_path, archive_error_string(a));
		ok = FALSE;
	}
	archive_read_free(a);
	if (ok && files->len == 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s: the archive is empty", archive_path);
		ok = FALSE;
	}
	return ok;
}

/* ------------------------------------------------------------------ */
/* 2 and 3. Find and plan                                             */
/* ------------------------------------------------------------------ */

/*
 * Planned:
 *
 * One pack, ready to write: the manifest with each entry's @file
 * already its destination name in the pack, and the source of each in
 * @sources (same order).
 */
typedef struct {
	GowlStickerManifest *manifest;
	GPtrArray           *sources;     /* absolute paths */
} Planned;

static void
planned_free(Planned *p)
{
	if (p == NULL)
		return;
	gowl_sticker_manifest_free(p->manifest);
	g_ptr_array_unref(p->sources);
	g_free(p);
}

static Planned *
planned_new(GowlStickerManifest *m)
{
	Planned *p;

	p = g_new0(Planned, 1);
	p->manifest = m;
	p->sources = g_ptr_array_new_with_free_func(g_free);
	return p;
}

static gchar *
read_small(
	const gchar  *path,
	gsize        *len,
	GError      **error
){
	GStatBuf st;
	gchar *text;

	if (g_stat(path, &st) == 0 && (gsize)st.st_size > MAX_MANIFEST_BYTES) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s: a manifest larger than 4 MB", path);
		return NULL;
	}
	if (!g_file_get_contents(path, &text, len, error))
		return NULL;
	return text;
}

/*
 * dest_name:
 *
 * A file name in the pack folder for @src, unique among @used: the
 * source's base name, `-2', `-3' ... on a clash.  Flattening is what
 * EXPORT and MATRIX packs need (their files live elsewhere in the zip).
 */
static gchar *
dest_name(
	GHashTable  *used,
	const gchar *src
){
	g_autofree gchar *base = NULL;
	g_autofree gchar *stem = NULL;
	const gchar *dot;
	gchar *name;
	guint n;

	base = g_path_get_basename(src);
	stem = file_stem(base);
	dot = strrchr(base, '.');
	name = g_strdup(base);
	for (n = 2; g_hash_table_contains(used, name); n++) {
		g_free(name);
		name = dot != NULL ? g_strdup_printf("%s-%u%s", stem, n, dot)
		                   : g_strdup_printf("%s-%u", stem, n);
	}
	g_hash_table_add(used, g_strdup(name));
	return name;
}

/*
 * check_image:
 *
 * A planned source must exist and be one of the four image formats --
 * libresticker refuses the pack otherwise, so gowl does too.
 */
static gboolean
check_image(
	const gchar  *src,
	const gchar  *as,
	GError      **error
){
	GowlStickerImageInfo info;
	g_autoptr(GError) err = NULL;

	if (!g_file_test(src, G_FILE_TEST_IS_REGULAR)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "`%s' is listed but not in the archive", as);
		return FALSE;
	}
	if (!gowl_sticker_image_sniff_file(src, &info, NULL, &err)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "`%s' is not a PNG, GIF, WebP or JPEG image", as);
		return FALSE;
	}
	return TRUE;
}

/*
 * plan_pack_json:
 *
 * A libresticker `pack.json' at @dir_rel (relative to @raw; "" for the
 * root).  Paths stay as the pack gives them, relative to its folder.
 */
static Planned *
plan_pack_json(
	const gchar  *raw,
	const gchar  *dir_rel,
	GError      **error
){
	g_autofree gchar *mpath = NULL;
	g_autofree gchar *json = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;
	Planned *p;
	gsize len;
	guint i;

	mpath = g_build_filename(raw, dir_rel, "pack.json", NULL);
	json = read_small(mpath, &len, error);
	if (json == NULL)
		return NULL;
	m = gowl_sticker_manifest_parse_pack(json, (gssize)len, error);
	if (m == NULL)
		return NULL;

	p = planned_new(g_steal_pointer(&m));
	for (i = 0; i < p->manifest->entries->len; i++) {
		GowlStickerEntry *e;
		gchar *src;

		e = g_ptr_array_index(p->manifest->entries, i);
		src = g_build_filename(raw, dir_rel, e->file, NULL);
		g_ptr_array_add(p->sources, src);
		if (!check_image(src, e->file, error)) {
			planned_free(p);
			return NULL;
		}
	}
	return p;
}

/*
 * find_by_stem:
 *
 * A file in @dir whose name without its extension is @stem: how an
 * MSC2545 image without `org.libresticker.file' is found by shortcode.
 */
static gchar *
find_by_stem(
	const gchar *dir,
	const gchar *stem
){
	g_autoptr(GDir) d = NULL;
	const gchar *name;

	d = g_dir_open(dir, 0, NULL);
	while (d != NULL && (name = g_dir_read_name(d)) != NULL) {
		g_autofree gchar *s = NULL;

		s = file_stem(name);
		if (g_strcmp0(s, stem) == 0 && g_strcmp0(name, "pack.json") != 0)
			return g_strdup(name);
	}
	return NULL;
}

/*
 * plan_matrix:
 *
 * An MSC2545 pack.json at @dir_rel.  Each image is the file its
 * `org.libresticker.file' names; failing that, a file named after its
 * shortcode; failing that, a file named after its shortcode without
 * the pack-id prefix.
 */
static Planned *
plan_matrix(
	const gchar  *raw,
	const gchar  *dir_rel,
	GError      **error
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *mpath = NULL;
	g_autofree gchar *json = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;
	g_autoptr(GHashTable) used = NULL;
	Planned *p;
	gsize len;
	guint i;

	dir = g_build_filename(raw, dir_rel, NULL);
	mpath = g_build_filename(dir, "pack.json", NULL);
	json = read_small(mpath, &len, error);
	if (json == NULL)
		return NULL;
	m = gowl_sticker_manifest_parse_matrix(json, (gssize)len, error);
	if (m == NULL)
		return NULL;

	used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	p = planned_new(g_steal_pointer(&m));
	for (i = 0; i < p->manifest->entries->len; i++) {
		GowlStickerEntry *e;
		g_autofree gchar *rel = NULL;
		gchar *src;

		e = g_ptr_array_index(p->manifest->entries, i);
		if (e->file != NULL) {
			rel = g_strdup(e->file);
		} else {
			rel = find_by_stem(dir, e->key);
			if (rel == NULL && p->manifest->id != NULL &&
			    g_str_has_prefix(e->key, p->manifest->id) &&
			    e->key[strlen(p->manifest->id)] == '-')
				rel = find_by_stem(dir, e->key + strlen(p->manifest->id) + 1);
		}
		if (rel == NULL) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
			            "matrix pack: no image file for `%s'", e->key);
			planned_free(p);
			return NULL;
		}
		src = g_build_filename(dir, rel, NULL);
		g_ptr_array_add(p->sources, src);
		if (!check_image(src, rel, error)) {
			planned_free(p);
			return NULL;
		}
		g_free(e->file);
		e->file = dest_name(used, rel);
	}
	return p;
}

/*
 * plan_export:
 *
 * libresticker's export: every pack, files relative to the archive
 * root.  An empty pack in the export is skipped (the app allows one;
 * a library has no use for it) with a note.
 */
static GPtrArray *
plan_export(
	const gchar  *raw,
	const gchar  *dir_rel,
	GPtrArray    *notes,
	GError      **error
){
	g_autofree gchar *mpath = NULL;
	g_autofree gchar *json = NULL;
	g_autoptr(GPtrArray) packs = NULL;
	GPtrArray *out;
	gsize len;
	guint i;
	guint j;

	mpath = g_build_filename(raw, dir_rel, "libresticker-stickers.json", NULL);
	json = read_small(mpath, &len, error);
	if (json == NULL)
		return NULL;
	packs = gowl_sticker_manifest_parse_export(json, (gssize)len, error);
	if (packs == NULL)
		return NULL;

	out = g_ptr_array_new_with_free_func((GDestroyNotify)planned_free);
	for (i = 0; i < packs->len; i++) {
		GowlStickerManifest *m;
		g_autoptr(GHashTable) used = NULL;
		Planned *p;

		/* Taken out of @packs (its slot left NULL, which the free
		 * function ignores): the plan owns it from here. */
		m = g_ptr_array_index(packs, i);
		packs->pdata[i] = NULL;
		if (m->entries->len == 0) {
			g_ptr_array_add(notes, g_strdup_printf(
				"pack `%s' is empty and was left out", m->name));
			gowl_sticker_manifest_free(m);
			continue;
		}
		used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
		p = planned_new(m);
		for (j = 0; j < m->entries->len; j++) {
			GowlStickerEntry *e;
			gchar *src;

			e = g_ptr_array_index(m->entries, j);
			src = g_build_filename(raw, dir_rel, e->file, NULL);
			g_ptr_array_add(p->sources, src);
			if (!check_image(src, e->file, error)) {
				planned_free(p);
				g_ptr_array_unref(out);
				return NULL;
			}
			{
				gchar *dn;

				dn = dest_name(used, e->file);
				g_free(e->file);
				e->file = dn;
			}
		}
		g_ptr_array_add(out, p);
	}
	return out;
}

/*
 * takeout_title:
 *
 * The `title' of a Google Takeout metadata JSON, or NULL.
 */
static gchar *
takeout_title(const gchar *json_path)
{
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonObject *obj;

	if (!g_file_test(json_path, G_FILE_TEST_IS_REGULAR))
		return NULL;
	parser = json_parser_new();
	if (!json_parser_load_from_file(parser, json_path, NULL))
		return NULL;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return NULL;
	obj = json_node_get_object(root);
	if (!json_object_has_member(obj, "title"))
		return NULL;
	return g_strdup(json_object_get_string_member(obj, "title"));
}

/*
 * plan_takeout:
 *
 * No manifest at all: libresticker reads such a zip as a Google
 * Takeout of Google Photos, every folder of images an album, so gowl
 * does the same.  Album names come from `metadata.json', sticker names
 * from the `<image>.json' beside each image.
 */
static GPtrArray *
plan_takeout(
	const gchar  *raw,
	GPtrArray    *files,
	GError      **error
){
	g_autoptr(GHashTable) by_dir = NULL;
	g_autoptr(GList) dirs = NULL;
	GPtrArray *out;
	GList *l;
	guint i;

	by_dir = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                               (GDestroyNotify)g_ptr_array_unref);
	for (i = 0; i < files->len; i++) {
		const gchar *rel;
		g_autofree gchar *src = NULL;
		gchar *dir;
		GPtrArray *list;
		GowlStickerImageInfo info;

		rel = g_ptr_array_index(files, i);
		src = g_build_filename(raw, rel, NULL);
		if (!gowl_sticker_image_sniff_file(src, &info, NULL, NULL))
			continue;
		dir = g_path_get_dirname(rel);
		list = g_hash_table_lookup(by_dir, dir);
		if (list == NULL) {
			list = g_ptr_array_new_with_free_func(g_free);
			g_hash_table_insert(by_dir, g_strdup(dir), list);
		}
		g_ptr_array_add(list, g_strdup(rel));
		g_free(dir);
	}
	if (g_hash_table_size(by_dir) == 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "no pack.json, no libresticker-stickers.json and no "
		            "images: this is not a sticker archive");
		return NULL;
	}

	out = g_ptr_array_new_with_free_func((GDestroyNotify)planned_free);
	dirs = g_hash_table_get_keys(by_dir);
	dirs = g_list_sort(dirs, (GCompareFunc)g_strcmp0);
	for (l = dirs; l != NULL; l = l->next) {
		const gchar *dir;
		GPtrArray *list;
		g_autofree gchar *meta = NULL;
		g_autofree gchar *title = NULL;
		g_autoptr(GHashTable) used = NULL;
		Planned *p;

		dir = l->data;
		list = g_hash_table_lookup(by_dir, dir);
		g_ptr_array_sort(list, (GCompareFunc)g_strcmp0);
		meta = g_build_filename(raw, dir, "metadata.json", NULL);
		title = takeout_title(meta);
		if (title == NULL)
			title = g_strcmp0(dir, ".") == 0 ? g_strdup("Album")
			                                 : g_path_get_basename(dir);
		p = planned_new(gowl_sticker_manifest_new(title));
		used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
		for (i = 0; i < list->len; i++) {
			const gchar *rel;
			g_autofree gchar *side = NULL;
			GowlStickerEntry *e;

			rel = g_ptr_array_index(list, i);
			e = gowl_sticker_entry_new(NULL);
			e->file = dest_name(used, rel);
			side = g_strdup_printf("%s/%s.json", raw, rel);
			e->name = takeout_title(side);
			if (e->name != NULL) {
				gchar *stem;

				/* Takeout titles are file names: drop the extension. */
				stem = file_stem(e->name);
				g_free(e->name);
				e->name = stem;
			}
			g_ptr_array_add(p->manifest->entries, e);
			g_ptr_array_add(p->sources, g_build_filename(raw, rel, NULL));
		}
		g_ptr_array_add(out, p);
	}
	return out;
}

/*
 * find_and_plan:
 *
 * What the archive is, by its manifests, and every pack in it.
 */
static GPtrArray *
find_and_plan(
	const gchar  *raw,
	GPtrArray    *files,
	gchar       **kind,
	GPtrArray    *notes,
	GError      **error
){
	g_autoptr(GPtrArray) pack_dirs = NULL;
	GPtrArray *out;
	guint i;

	/* The app's export: at the top, or in the one top folder. */
	for (i = 0; i < files->len; i++) {
		const gchar *rel;
		g_autofree gchar *base = NULL;
		g_autofree gchar *dir = NULL;

		rel = g_ptr_array_index(files, i);
		base = g_path_get_basename(rel);
		dir = g_path_get_dirname(rel);
		if (g_strcmp0(base, "libresticker-stickers.json") == 0 &&
		    strchr(dir, '/') == NULL) {
			*kind = g_strdup("export");
			return plan_export(raw, g_strcmp0(dir, ".") == 0 ? "" : dir,
			                   notes, error);
		}
	}

	/* pack.json files: one is a pack, several a collection of packs. */
	pack_dirs = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < files->len; i++) {
		const gchar *rel;
		g_autofree gchar *base = NULL;
		gchar *dir;

		rel = g_ptr_array_index(files, i);
		base = g_path_get_basename(rel);
		if (g_strcmp0(base, "pack.json") != 0)
			continue;
		dir = g_path_get_dirname(rel);
		if (g_strcmp0(dir, ".") == 0) {
			g_free(dir);
			dir = g_strdup("");
		}
		g_ptr_array_add(pack_dirs, dir);
	}
	if (pack_dirs->len == 0) {
		*kind = g_strdup("takeout");
		return plan_takeout(raw, files, error);
	}
	g_ptr_array_sort(pack_dirs, (GCompareFunc)g_strcmp0);

	out = g_ptr_array_new_with_free_func((GDestroyNotify)planned_free);
	for (i = 0; i < pack_dirs->len; i++) {
		const gchar *dir;
		g_autofree gchar *mpath = NULL;
		g_autofree gchar *json = NULL;
		gsize len;
		Planned *p;
		GowlStickerManifestKind k;

		dir = g_ptr_array_index(pack_dirs, i);
		mpath = g_build_filename(raw, dir, "pack.json", NULL);
		json = read_small(mpath, &len, error);
		if (json == NULL) {
			g_ptr_array_unref(out);
			return NULL;
		}
		k = gowl_sticker_manifest_detect(json, (gssize)len);
		if (k == GOWL_STICKER_MANIFEST_MATRIX) {
			p = plan_matrix(raw, dir, error);
			if (*kind == NULL)
				*kind = g_strdup("matrix");
		} else {
			p = plan_pack_json(raw, dir, error);
			if (*kind == NULL)
				*kind = g_strdup("pack");
		}
		if (p == NULL) {
			g_prefix_error(error, "%s%spack.json: ", dir, *dir ? "/" : "");
			g_ptr_array_unref(out);
			return NULL;
		}
		g_ptr_array_add(out, p);
	}
	if (out->len > 1) {
		g_free(*kind);
		*kind = g_strdup("packs");
	}
	return out;
}

/* ------------------------------------------------------------------ */
/* 4. Write                                                           */
/* ------------------------------------------------------------------ */

/*
 * write_pack:
 *
 * One planned pack into @pack_dir: images copied (duplicates within the
 * pack, by hash, left out), pack.json and the sidecar written.
 */
static gboolean
write_pack(
	GowlStickerStore  *store,
	Planned           *p,
	const gchar       *pack_dir,
	guint             *written,
	guint             *duplicates,
	GError           **error
){
	g_autoptr(GowlStickerManifest) out = NULL;
	g_autoptr(GHashTable) hashes = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *mpath = NULL;
	guint i;

	if (g_mkdir_with_parents(pack_dir, 0755) != 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		            "%s: cannot create", pack_dir);
		return FALSE;
	}
	out = gowl_sticker_manifest_new(p->manifest->name);
	out->author = g_strdup(p->manifest->author);
	hashes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for (i = 0; i < p->manifest->entries->len; i++) {
		GowlStickerEntry *e;
		const gchar *src;
		g_autofree gchar *dest = NULL;
		g_autofree gchar *ddir = NULL;
		g_autofree gchar *sha = NULL;
		g_autoptr(GFile) fs = NULL;
		g_autoptr(GFile) fd = NULL;
		GowlStickerImageInfo info;
		GowlStickerEntry *ne;

		e = g_ptr_array_index(p->manifest->entries, i);
		src = g_ptr_array_index(p->sources, i);
		if (!gowl_sticker_image_sniff_file(src, &info, &sha, error))
			return FALSE;
		if (g_hash_table_contains(hashes, sha)) {
			(*duplicates)++;
			continue;
		}
		g_hash_table_add(hashes, g_strdup(sha));

		dest = g_build_filename(pack_dir, e->file, NULL);
		ddir = g_path_get_dirname(dest);
		g_mkdir_with_parents(ddir, 0755);
		fs = g_file_new_for_path(src);
		fd = g_file_new_for_path(dest);
		if (!g_file_copy(fs, fd, G_FILE_COPY_NONE, NULL, NULL, NULL, error))
			return FALSE;

		ne = gowl_sticker_entry_copy(e);
		g_free(ne->sha256);
		ne->sha256 = g_steal_pointer(&sha);
		g_free(ne->mime);
		ne->mime = g_strdup(info.mime);
		ne->width = info.width;
		ne->height = info.height;
		g_ptr_array_add(out->entries, ne);
		(*written)++;
	}

	json = gowl_sticker_manifest_to_pack_json(out);
	mpath = g_build_filename(pack_dir, "pack.json", NULL);
	if (!g_file_set_contents(mpath, json, -1, error))
		return FALSE;
	/* Moods (an export's) and hashes go in gowl's sidecar. */
	return gowl_sticker_store_write_pack_sidecar(store, pack_dir, out->entries,
	                                             error);
}

/**
 * sticker_archive_import:
 * @store: the library
 * @archive_path: a zip (or any archive libarchive reads)
 * @collection_name: (nullable): the new collection's name; %NULL to
 *   name it after the zip
 * @error: return location for a #GError
 *
 * Imports @archive_path as a new collection.  All or nothing.
 *
 * Returns: (transfer full) (nullable): what was imported
 */
StickerImportResult *
sticker_archive_import(
	GowlStickerStore  *store,
	const gchar       *archive_path,
	const gchar       *collection_name,
	GError           **error
){
	g_autofree gchar *incoming = NULL;
	g_autofree gchar *stage = NULL;
	g_autofree gchar *raw = NULL;
	g_autofree gchar *built = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *kind = NULL;
	g_autofree gchar *col_id = NULL;
	g_autofree gchar *col_dir = NULL;
	g_autoptr(GPtrArray) files = NULL;
	g_autoptr(GPtrArray) plan = NULL;
	g_autoptr(GPtrArray) notes = NULL;
	g_autoptr(GPtrArray) pack_ids = NULL;
	g_autoptr(GHashTable) used_ids = NULL;
	StickerImportResult *res;
	guint written;
	guint dups;
	guint i;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(store), NULL);
	g_return_val_if_fail(archive_path != NULL, NULL);

	if (!g_file_test(archive_path, G_FILE_TEST_IS_REGULAR)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "%s: no such file", archive_path);
		return NULL;
	}

	/* Staging lives in the library, so the final step is a rename on
	 * one file system rather than a copy. */
	incoming = g_build_filename(gowl_sticker_store_get_root(store), ".incoming", NULL);
	if (g_mkdir_with_parents(incoming, 0700) != 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		            "%s: cannot create", incoming);
		return NULL;
	}
	{
		g_autofree gchar *tmpl = NULL;

		tmpl = g_build_filename(incoming, "import-XXXXXX", NULL);
		stage = g_mkdtemp_full(g_steal_pointer(&tmpl), 0700);
	}
	if (stage == NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		            "%s: cannot create a staging folder", incoming);
		return NULL;
	}
	raw = g_build_filename(stage, "raw", NULL);
	built = g_build_filename(stage, "packs", NULL);
	files = g_ptr_array_new_with_free_func(g_free);
	notes = g_ptr_array_new_with_free_func(g_free);
	res = NULL;

	/* 1 */
	if (!extract(archive_path, raw, files, error))
		goto out;
	/* 2, 3 */
	plan = find_and_plan(raw, files, &kind, notes, error);
	if (plan == NULL)
		goto out;
	if (plan->len == 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s: no stickers in it", archive_path);
		goto out;
	}

	/* 4: the packs, in staging */
	written = 0;
	dups = 0;
	pack_ids = g_ptr_array_new_with_free_func(g_free);
	used_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (i = 0; i < plan->len; i++) {
		Planned *p;
		g_autofree gchar *slug = NULL;
		gchar *id;
		g_autofree gchar *dir = NULL;
		guint n;

		p = g_ptr_array_index(plan, i);
		slug = gowl_sticker_slugify(p->manifest->id != NULL &&
		                            !g_ascii_isdigit(p->manifest->id[0])
		                            ? p->manifest->id : p->manifest->name);
		id = g_strdup(slug);
		for (n = 2; g_hash_table_contains(used_ids, id); n++) {
			g_free(id);
			id = g_strdup_printf("%s-%u", slug, n);
		}
		g_hash_table_add(used_ids, g_strdup(id));
		g_ptr_array_add(pack_ids, id);
		dir = g_build_filename(built, id, NULL);
		if (!write_pack(store, p, dir, &written, &dups, error))
			goto out;
	}

	/* The collection, then each pack renamed into it. */
	name = collection_name != NULL ? g_strdup(collection_name)
	                               : sticker_archive_collection_name(archive_path);
	base = g_path_get_basename(archive_path);
	col_id = gowl_sticker_store_create_collection(store, name, NULL, kind, base,
	                                              error);
	if (col_id == NULL)
		goto out;
	col_dir = g_build_filename(gowl_sticker_store_get_root(store), col_id, NULL);
	for (i = 0; i < pack_ids->len; i++) {
		g_autofree gchar *from = NULL;
		g_autofree gchar *to = NULL;

		from = g_build_filename(built, g_ptr_array_index(pack_ids, i), NULL);
		to = g_build_filename(col_dir, g_ptr_array_index(pack_ids, i), NULL);
		if (g_rename(from, to) != 0) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
			            "cannot move %s into the library", from);
			/* A half-made collection goes to the trash, not left. */
			gowl_sticker_store_remove_collection(store, col_id, NULL);
			goto out;
		}
	}
	gowl_sticker_store_reload(store, NULL);

	res = g_new0(StickerImportResult, 1);
	res->collection_id = g_steal_pointer(&col_id);
	res->kind = g_steal_pointer(&kind);
	res->packs = pack_ids->len;
	res->stickers = written;
	res->duplicates = dups;
	res->notes = g_steal_pointer(&notes);

out:
	rm_tree(stage);
	g_rmdir(incoming);
	return res;
}

/* ------------------------------------------------------------------ */
/* Export                                                             */
/* ------------------------------------------------------------------ */

static gboolean
zip_add_bytes(
	struct archive  *w,
	const gchar     *name,
	const void      *data,
	gsize            len,
	GError         **error
){
	struct archive_entry *e;
	gboolean ok;

	e = archive_entry_new();
	archive_entry_set_pathname(e, name);
	archive_entry_set_size(e, (la_int64_t)len);
	archive_entry_set_filetype(e, AE_IFREG);
	archive_entry_set_perm(e, 0644);
	archive_entry_set_mtime(e, (time_t)(g_get_real_time() / G_USEC_PER_SEC), 0);
	ok = archive_write_header(w, e) == ARCHIVE_OK &&
	     (len == 0 || archive_write_data(w, data, len) == (la_ssize_t)len);
	if (!ok)
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s: %s", name,
		            archive_error_string(w));
	archive_entry_free(e);
	return ok;
}

static gboolean
zip_add_file(
	struct archive  *w,
	const gchar     *name,
	const gchar     *path,
	GError         **error
){
	g_autofree gchar *data = NULL;
	gsize len;

	if (!g_file_get_contents(path, &data, &len, error))
		return FALSE;
	return zip_add_bytes(w, name, data, len, error);
}

/*
 * manifest_of:
 *
 * A pack as a manifest.  Each entry's file is its path in the zip:
 * under @prefix when given, flattened to a unique base name when
 * @flatten, else the pack's own relative path.
 */
static GowlStickerManifest *
manifest_of(
	GowlStickerPack *pack,
	const gchar     *prefix,
	gboolean         flatten
){
	GowlStickerManifest *m;
	GPtrArray *st;
	g_autoptr(GHashTable) used = NULL;
	guint i;

	m = gowl_sticker_manifest_new(gowl_sticker_pack_get_name(pack));
	m->author = g_strdup(gowl_sticker_pack_get_author(pack));
	m->id = g_strdup(gowl_sticker_pack_get_id(pack));
	used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	st = gowl_sticker_pack_get_stickers(pack);
	for (i = 0; i < st->len; i++) {
		GowlSticker *s;
		GowlStickerEntry *e;
		g_autofree gchar *stem = NULL;
		g_autofree gchar *file = NULL;
		const gchar * const *tags;

		s = g_ptr_array_index(st, i);
		file = flatten ? dest_name(used, gowl_sticker_get_file(s))
		               : g_strdup(gowl_sticker_get_file(s));
		e = gowl_sticker_entry_new(NULL);
		e->file = prefix != NULL ? g_strdup_printf("%s/%s", prefix, file)
		                         : g_steal_pointer(&file);
		/* A name equal to the file's stem is libresticker's default:
		 * leave it out, as the app does. */
		stem = g_path_get_basename(gowl_sticker_get_file(s));
		{
			gchar *dot;

			dot = strrchr(stem, '.');
			if (dot != NULL)
				*dot = '\0';
		}
		if (g_strcmp0(stem, gowl_sticker_get_name(s)) != 0)
			e->name = g_strdup(gowl_sticker_get_name(s));
		tags = gowl_sticker_get_tags(s);
		e->tags = tags != NULL ? g_strdupv((gchar **)tags) : NULL;
		e->mood = g_strdup(gowl_sticker_get_mood(s));
		e->sha256 = g_strdup(gowl_sticker_get_sha256(s));
		e->mime = g_strdup(gowl_sticker_get_mime(s));
		e->width = gowl_sticker_get_width(s);
		e->height = gowl_sticker_get_height(s);
		e->size = gowl_sticker_get_size(s);
		g_ptr_array_add(m->entries, e);
	}
	return m;
}

/**
 * sticker_archive_export:
 * @store: the library
 * @format: which zip to write
 * @packs: (element-type GowlStickerPack): the packs; exactly one for
 *   %STICKER_EXPORT_PACK and %STICKER_EXPORT_MATRIX
 * @out_path: the zip to write (replaced atomically)
 * @error: return location for a #GError
 *
 * Writes packs out in a shape libresticker (or a Matrix client)
 * imports.  An empty pack is refused, since the app refuses it.
 *
 * Returns: %TRUE on success
 */
gboolean
sticker_archive_export(
	GowlStickerStore     *store,
	StickerExportFormat   format,
	GPtrArray            *packs,
	const gchar          *out_path,
	GError              **error
){
	g_autofree gchar *tmp = NULL;
	struct archive *w;
	gboolean ok;
	guint i;
	guint j;

	g_return_val_if_fail(packs != NULL, FALSE);
	g_return_val_if_fail(out_path != NULL, FALSE);

	if (packs->len == 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		            "nothing to export");
		return FALSE;
	}
	if (format != STICKER_EXPORT_APP && packs->len != 1) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		            "a pack or Matrix export holds one pack; use the app "
		            "export (--format export) for several");
		return FALSE;
	}
	for (i = 0; i < packs->len; i++) {
		GowlStickerPack *p;

		p = g_ptr_array_index(packs, i);
		if (gowl_sticker_pack_get_stickers(p)->len == 0) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
			            "pack `%s' is empty; libresticker refuses an empty pack",
			            gowl_sticker_pack_get_name(p));
			return FALSE;
		}
	}

	tmp = g_strdup_printf("%s.%d.part", out_path, (gint)getpid());
	w = archive_write_new();
	archive_write_set_format_zip(w);
	if (archive_write_open_filename(w, tmp) != ARCHIVE_OK) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s: %s", out_path,
		            archive_error_string(w));
		archive_write_free(w);
		return FALSE;
	}

	ok = TRUE;
	if (format == STICKER_EXPORT_PACK || format == STICKER_EXPORT_MATRIX) {
		GowlStickerPack *p;
		g_autoptr(GowlStickerManifest) m = NULL;
		g_autofree gchar *json = NULL;
		GPtrArray *st;

		p = g_ptr_array_index(packs, 0);
		/* A Matrix pack is flat; a libresticker pack keeps its
		 * folders, which pack.json may name. */
		m = manifest_of(p, NULL, format == STICKER_EXPORT_MATRIX);
		json = format == STICKER_EXPORT_PACK
			? gowl_sticker_manifest_to_pack_json(m)
			: gowl_sticker_manifest_to_matrix_json(m, gowl_sticker_pack_get_id(p));
		ok = zip_add_bytes(w, "pack.json", json, strlen(json), error);
		st = gowl_sticker_pack_get_stickers(p);
		for (j = 0; ok && j < st->len; j++) {
			GowlStickerEntry *e;

			e = g_ptr_array_index(m->entries, j);
			ok = zip_add_file(w, e->file,
			                  gowl_sticker_get_path(g_ptr_array_index(st, j)),
			                  error);
		}
	} else {
		g_autoptr(GPtrArray) ms = NULL;
		g_autofree gchar *json = NULL;

		ms = g_ptr_array_new_with_free_func((GDestroyNotify)gowl_sticker_manifest_free);
		for (i = 0; i < packs->len; i++) {
			g_autofree gchar *prefix = NULL;

			prefix = g_strdup_printf("stickers/%u", i + 1);
			g_ptr_array_add(ms, manifest_of(g_ptr_array_index(packs, i),
			                                prefix, TRUE));
		}
		json = gowl_sticker_manifest_to_export_json(ms, "gowl " GOWL_VERSION);
		ok = zip_add_bytes(w, "libresticker-stickers.json", json, strlen(json),
		                   error);
		for (i = 0; ok && i < packs->len; i++) {
			GowlStickerManifest *m;
			GPtrArray *st;

			m = g_ptr_array_index(ms, i);
			st = gowl_sticker_pack_get_stickers(g_ptr_array_index(packs, i));
			for (j = 0; ok && j < st->len; j++)
				ok = zip_add_file(w,
				                  ((GowlStickerEntry *)g_ptr_array_index(m->entries, j))->file,
				                  gowl_sticker_get_path(g_ptr_array_index(st, j)),
				                  error);
		}
	}

	if (archive_write_close(w) != ARCHIVE_OK && ok) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s: %s", out_path,
		            archive_error_string(w));
		ok = FALSE;
	}
	archive_write_free(w);
	if (ok && g_rename(tmp, out_path) != 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s: cannot write",
		            out_path);
		ok = FALSE;
	}
	if (!ok)
		g_unlink(tmp);
	(void)store;
	return ok;
}
