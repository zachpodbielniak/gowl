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
 * gowl-sticker-store.c - The sticker library: load, search, author.
 *
 * Layout of the store root:
 *
 *   <collection>/collection.yaml      optional: name, description, source
 *   <collection>/<pack>/pack.json     libresticker's pack manifest
 *   <collection>/<pack>/pack.gowl.yaml  moods, favourites, image cache
 *   <collection>/<pack>/<images>
 *   .incoming/  .trash/               the importer's staging, the fallback bin
 *
 * Anything whose name starts with a dot is the store's own and is never
 * read as a collection.
 *
 * pack.json stays pure libresticker so that a pack folder zipped up is
 * a pack the Android app imports.  Everything only gowl cares about
 * goes in the sidecar, whose image cache (hash, MIME, size, keyed by
 * the file's size and mtime) is what makes a reload cheap: an unchanged
 * image is never read again.
 *
 * Locking: one mutex guards the whole store.  Every public function
 * takes it; the _locked helpers expect it held.  Nothing here calls
 * back into the caller with the lock held.
 */

#include "gowl-sticker-store.h"
#include "gowl-sticker-private.h"
#include "gowl-sticker-manifest.h"
#include "gowl-sticker-image.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <yaml-glib.h>
#include <sys/stat.h>
#include <errno.h>
#include <unistd.h>
#include <string.h>
#include <math.h>

#define PACK_MANIFEST     "pack.json"
#define PACK_SIDECAR      "pack.gowl.yaml"
#define COLLECTION_FILE   "collection.yaml"
#define REFRESH_INTERVAL_US (G_USEC_PER_SEC)

/*
 * StatRec:
 *
 * One line of sticker-stats.tsv: how often, and when last, a sticker
 * was used.
 */
typedef struct {
	guint  count;
	gint64 last;
} StatRec;

/*
 * SideRec:
 *
 * One sticker's entry in pack.gowl.yaml.  The cache fields (sha256 to
 * animated) are trusted only while @bytes and @mtime match the file;
 * @mood and @favorite are the user's and are always kept.
 */
typedef struct {
	gchar   *sha256;
	gchar   *mime;
	guint    width;
	guint    height;
	gboolean animated;
	guint64  bytes;
	gint64   mtime;
	gchar   *mood;
	gboolean favorite;
} SideRec;

struct _GowlStickerStore {
	GObject     parent_instance;

	GMutex      lock;
	gchar      *root;
	gchar      *state_dir;
	gchar      *cache_dir;

	gboolean    loaded;
	GPtrArray  *collections;   /* GowlStickerCollection */
	GHashTable *by_id;         /* id -> GowlSticker (borrowed) */
	GPtrArray  *problems;      /* gchar* */
	gchar      *signature;
	gint64      last_check;
	guint64     generation;

	gboolean    stats_loaded;
	GHashTable *stats;         /* id -> StatRec* */
};

G_DEFINE_FINAL_TYPE(GowlStickerStore, gowl_sticker_store, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static void
side_rec_free(SideRec *r)
{
	if (r == NULL)
		return;
	g_free(r->sha256);
	g_free(r->mime);
	g_free(r->mood);
	g_free(r);
}

/*
 * file_mtime_ns:
 *
 * A path's mtime in nanoseconds and its size, or FALSE when it does not
 * exist.  stat() rather than g_stat(): GStatBuf has only seconds, and
 * two edits in one second must still look different.
 */
static gboolean
file_mtime_ns(
	const gchar *path,
	gint64      *mtime,
	guint64     *size
){
	struct stat st;

	if (stat(path, &st) != 0)
		return FALSE;
	if (mtime != NULL)
		*mtime = (gint64)st.st_mtim.tv_sec * G_GINT64_CONSTANT(1000000000) +
		         (gint64)st.st_mtim.tv_nsec;
	if (size != NULL)
		*size = (guint64)st.st_size;
	return TRUE;
}

/*
 * yaml_quote:
 *
 * Appends @s as a YAML double-quoted scalar.  Escapes the quote, the
 * backslash and every control character, which is all double-quoted
 * YAML needs; UTF-8 passes through.
 */
static void
yaml_quote(
	GString     *out,
	const gchar *s
){
	const guchar *p;

	g_string_append_c(out, '"');
	for (p = (const guchar *)(s ? s : ""); *p != '\0'; p++) {
		if (*p == '"' || *p == '\\') {
			g_string_append_c(out, '\\');
			g_string_append_c(out, (gchar)*p);
		} else if (*p < 0x20 || *p == 0x7F) {
			g_string_append_printf(out, "\\x%02X", (guint)*p);
		} else {
			g_string_append_c(out, (gchar)*p);
		}
	}
	g_string_append_c(out, '"');
}

/*
 * map_scalar:
 *
 * A member of a YAML mapping as its raw scalar text, or NULL.
 */
static const gchar *
map_scalar(
	YamlMapping *map,
	const gchar *key
){
	YamlNode *node;

	if (map == NULL || !yaml_mapping_has_member(map, key))
		return NULL;
	node = yaml_mapping_get_member(map, key);
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return NULL;
	return yaml_node_get_scalar(node);
}

static gboolean
scalar_true(const gchar *s)
{
	return s != NULL && (g_ascii_strcasecmp(s, "true") == 0 ||
	                     g_ascii_strcasecmp(s, "yes") == 0 ||
	                     strcmp(s, "1") == 0);
}

/*
 * write_atomic:
 *
 * g_file_set_contents() is already write-then-rename; this only adds
 * creating the parent folder.
 */
static gboolean
write_atomic(
	const gchar  *path,
	const gchar  *text,
	GError      **error
){
	g_autofree gchar *dir = NULL;

	dir = g_path_get_dirname(path);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
		            "%s: cannot create folder", dir);
		return FALSE;
	}
	return g_file_set_contents(path, text, -1, error);
}

/*
 * unique_child:
 *
 * The first of "<base>", "<base>-2", ... (with @ext appended, when
 * given) that does not exist in @dir.
 */
static gchar *
unique_child(
	const gchar *dir,
	const gchar *base,
	const gchar *ext
){
	guint n;

	for (n = 1; n < 100000; n++) {
		g_autofree gchar *name = NULL;
		g_autofree gchar *path = NULL;

		if (n == 1)
			name = ext ? g_strdup_printf("%s.%s", base, ext) : g_strdup(base);
		else
			name = ext ? g_strdup_printf("%s-%u.%s", base, n, ext)
			           : g_strdup_printf("%s-%u", base, n);
		path = g_build_filename(dir, name, NULL);
		if (!g_file_test(path, G_FILE_TEST_EXISTS))
			return g_steal_pointer(&name);
	}
	return g_strdup_printf("%s-%" G_GINT64_FORMAT, base, g_get_real_time());
}

/*
 * id_is_valid:
 *
 * A collection or pack id names a folder directly under another, so it
 * must be one plain path component that is not the store's own.
 */
static gboolean
id_is_valid(const gchar *id)
{
	return id != NULL && id[0] != '\0' && id[0] != '.' &&
	       strchr(id, '/') == NULL && strchr(id, '\\') == NULL;
}

/* ------------------------------------------------------------------ */
/* The sidecar                                                        */
/* ------------------------------------------------------------------ */

/*
 * sidecar_read:
 *
 * pack.gowl.yaml as file -> SideRec.  A missing or unreadable sidecar
 * is an empty table: everything in it can be rebuilt but the moods and
 * favourites, and those are not worth refusing a pack over.
 */
static GHashTable *
sidecar_read(const gchar *pack_dir)
{
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) err = NULL;
	GHashTable *out;
	YamlNode *root;
	YamlMapping *stickers;
	guint i;

	out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                            (GDestroyNotify)side_rec_free);
	path = g_build_filename(pack_dir, PACK_SIDECAR, NULL);
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return out;

	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &err)) {
		g_warning("stickers: %s: %s", path, err->message);
		return out;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return out;
	stickers = yaml_mapping_get_mapping_member(yaml_node_get_mapping(root),
	                                           "stickers");
	if (stickers == NULL)
		return out;

	for (i = 0; i < yaml_mapping_get_size(stickers); i++) {
		const gchar *file;
		YamlNode *vn;
		YamlMapping *m;
		SideRec *r;
		const gchar *s;

		file = yaml_mapping_get_key(stickers, i);
		vn = yaml_mapping_get_value(stickers, i);
		if (file == NULL || vn == NULL ||
		    yaml_node_get_node_type(vn) != YAML_NODE_MAPPING)
			continue;
		m = yaml_node_get_mapping(vn);
		r = g_new0(SideRec, 1);
		r->sha256 = g_strdup(map_scalar(m, "sha256"));
		r->mime = g_strdup(map_scalar(m, "mime"));
		s = map_scalar(m, "width");
		r->width = s ? (guint)g_ascii_strtoull(s, NULL, 10) : 0;
		s = map_scalar(m, "height");
		r->height = s ? (guint)g_ascii_strtoull(s, NULL, 10) : 0;
		r->animated = scalar_true(map_scalar(m, "animated"));
		s = map_scalar(m, "bytes");
		r->bytes = s ? g_ascii_strtoull(s, NULL, 10) : 0;
		s = map_scalar(m, "mtime");
		r->mtime = s ? g_ascii_strtoll(s, NULL, 10) : 0;
		s = map_scalar(m, "mood");
		r->mood = (s != NULL && s[0] != '\0') ? g_strdup(s) : NULL;
		r->favorite = scalar_true(map_scalar(m, "favorite"));
		g_hash_table_replace(out, g_strdup(file), r);
	}
	return out;
}

/*
 * sidecar_write:
 *
 * Writes @recs for the files in @order (the pack.json order, so the
 * sidecar reads in the same order as the pack).  Records for files no
 * longer listed are dropped.
 */
static gboolean
sidecar_write(
	const gchar  *pack_dir,
	GHashTable   *recs,
	GPtrArray    *order,
	GError      **error
){
	g_autoptr(GString) out = NULL;
	g_autofree gchar *path = NULL;
	guint i;

	out = g_string_new("# gowl sticker metadata.  pack.json is the pack;\n"
	                   "# this file holds what only gowl keeps: moods,\n"
	                   "# favourites, and a cache of each image.\n"
	                   "version: 1\n"
	                   "stickers:\n");
	for (i = 0; i < order->len; i++) {
		const gchar *file;
		SideRec *r;

		file = g_ptr_array_index(order, i);
		r = g_hash_table_lookup(recs, file);
		if (r == NULL)
			continue;
		g_string_append(out, "  ");
		yaml_quote(out, file);
		g_string_append(out, ":\n");
		if (r->sha256 != NULL) {
			g_string_append(out, "    sha256: ");
			yaml_quote(out, r->sha256);
			g_string_append_c(out, '\n');
		}
		if (r->mime != NULL) {
			g_string_append(out, "    mime: ");
			yaml_quote(out, r->mime);
			g_string_append_c(out, '\n');
		}
		g_string_append_printf(out,
			"    width: %u\n    height: %u\n    animated: %s\n"
			"    bytes: %" G_GUINT64_FORMAT "\n"
			"    mtime: %" G_GINT64_FORMAT "\n",
			r->width, r->height, r->animated ? "true" : "false",
			r->bytes, r->mtime);
		if (r->mood != NULL) {
			g_string_append(out, "    mood: ");
			yaml_quote(out, r->mood);
			g_string_append_c(out, '\n');
		}
		if (r->favorite)
			g_string_append(out, "    favorite: true\n");
	}
	path = g_build_filename(pack_dir, PACK_SIDECAR, NULL);
	return write_atomic(path, out->str, error);
}

/* ------------------------------------------------------------------ */
/* Loading                                                            */
/* ------------------------------------------------------------------ */

static void
add_problem(
	GowlStickerStore *self,
	const gchar      *fmt,
	...
) G_GNUC_PRINTF(2, 3);

static void
add_problem(
	GowlStickerStore *self,
	const gchar      *fmt,
	...
){
	va_list ap;
	gchar *msg;

	va_start(ap, fmt);
	msg = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	g_ptr_array_add(self->problems, msg);
}

/*
 * file_stem:
 *
 * "art/dance.gif" -> "dance": a sticker's name when the pack gives none,
 * as libresticker does.
 */
static gchar *
file_stem(const gchar *file)
{
	gchar *base;
	gchar *dot;

	base = g_path_get_basename(file);
	dot = strrchr(base, '.');
	if (dot != NULL && dot != base)
		*dot = '\0';
	return base;
}

/*
 * load_pack:
 *
 * Builds one pack from its folder.  A sticker whose file is missing or
 * is not an image is left out and reported; it does not cost the pack.
 */
static GowlStickerPack *
load_pack(
	GowlStickerStore      *self,
	GowlStickerCollection *col,
	const gchar           *pack_id
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *mpath = NULL;
	g_autofree gchar *json = NULL;
	g_autoptr(GError) err = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;
	g_autoptr(GHashTable) side = NULL;
	g_autoptr(GHashTable) seen = NULL;
	g_autoptr(GPtrArray) order = NULL;
	GowlStickerPack *pack;
	gboolean dirty;
	gsize len;
	guint i;

	dir = g_build_filename(col->dir, pack_id, NULL);
	mpath = g_build_filename(dir, PACK_MANIFEST, NULL);
	if (!g_file_get_contents(mpath, &json, &len, &err)) {
		add_problem(self, "%s/%s: %s", col->id, pack_id, err->message);
		return NULL;
	}
	m = gowl_sticker_manifest_parse_pack_full(json, (gssize)len, TRUE, &err);
	if (m == NULL) {
		add_problem(self, "%s/%s: %s", col->id, pack_id, err->message);
		return NULL;
	}

	pack = g_object_new(GOWL_TYPE_STICKER_PACK, NULL);
	pack->id = g_strdup(pack_id);
	pack->collection_id = g_strdup(col->id);
	pack->name = g_strdup(m->name);
	pack->author = g_strdup(m->author);
	pack->dir = g_strdup(dir);

	side = sidecar_read(dir);
	seen = g_hash_table_new(g_str_hash, g_str_equal);
	order = g_ptr_array_new();
	dirty = FALSE;

	for (i = 0; i < m->entries->len; i++) {
		GowlStickerEntry *e;
		g_autofree gchar *path = NULL;
		GowlSticker *s;
		SideRec *r;
		gint64 mtime;
		guint64 size;

		e = g_ptr_array_index(m->entries, i);
		if (g_hash_table_contains(seen, e->file)) {
			add_problem(self, "%s/%s: `%s' is listed twice",
			            col->id, pack_id, e->file);
			continue;
		}
		path = g_build_filename(dir, e->file, NULL);
		if (!file_mtime_ns(path, &mtime, &size) ||
		    !g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
			add_problem(self, "%s/%s: `%s' is listed but missing",
			            col->id, pack_id, e->file);
			continue;
		}

		r = g_hash_table_lookup(side, e->file);
		if (r == NULL || r->sha256 == NULL || r->mime == NULL ||
		    r->bytes != size || r->mtime != mtime) {
			GowlStickerImageInfo info;
			g_autofree gchar *sha = NULL;
			g_autoptr(GError) ierr = NULL;

			/* The cache is stale or absent: read the file. */
			if (!gowl_sticker_image_sniff_file(path, &info, &sha, &ierr)) {
				add_problem(self, "%s/%s: %s", col->id, pack_id,
				            ierr->message);
				continue;
			}
			if (r == NULL) {
				r = g_new0(SideRec, 1);
				g_hash_table_replace(side, g_strdup(e->file), r);
			}
			g_free(r->sha256);
			r->sha256 = g_steal_pointer(&sha);
			g_free(r->mime);
			r->mime = g_strdup(info.mime);
			r->width = info.width;
			r->height = info.height;
			r->animated = info.animated;
			r->bytes = size;
			r->mtime = mtime;
			dirty = TRUE;
		}

		s = g_object_new(GOWL_TYPE_STICKER, NULL);
		s->collection_id = g_strdup(col->id);
		s->collection_name = g_strdup(col->name);
		s->pack_id = g_strdup(pack_id);
		s->pack_name = g_strdup(pack->name);
		s->file = g_strdup(e->file);
		s->path = g_strdup(path);
		s->id = g_strdup_printf("%s/%s/%s", col->id, pack_id, e->file);
		s->name = (e->name != NULL && e->name[0] != '\0')
			? g_strdup(e->name) : file_stem(e->file);
		s->tags = g_strdupv(e->tags);
		/* pack.json is libresticker's; a mood there (from an export)
		 * is the fallback for the sidecar's. */
		s->mood = g_strdup(r->mood != NULL ? r->mood : e->mood);
		s->sha256 = g_strdup(r->sha256);
		s->mime = g_intern_string(r->mime);
		s->width = r->width;
		s->height = r->height;
		s->size = size;
		s->animated = r->animated;
		s->favorite = r->favorite ? 1 : 0;

		g_ptr_array_add(pack->stickers, s);
		g_hash_table_add(seen, s->file);
		g_ptr_array_add(order, s->file);
	}

	/* Records for files the pack no longer lists make it dirty too. */
	if (g_hash_table_size(side) != order->len)
		dirty = TRUE;
	if (dirty) {
		g_autoptr(GError) werr = NULL;

		if (!sidecar_write(dir, side, order, &werr))
			g_debug("stickers: %s: %s", dir, werr->message);
	}
	return pack;
}

/*
 * compare_strings:
 *
 * qsort-style comparator for a GPtrArray of gchar*.
 */
static gint
compare_strings(
	gconstpointer a,
	gconstpointer b
){
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/*
 * list_subdirs:
 *
 * The non-hidden folders in @dir, sorted.
 */
static GPtrArray *
list_subdirs(const gchar *dir)
{
	g_autoptr(GDir) d = NULL;
	GPtrArray *out;
	const gchar *name;

	out = g_ptr_array_new_with_free_func(g_free);
	d = g_dir_open(dir, 0, NULL);
	if (d == NULL)
		return out;
	while ((name = g_dir_read_name(d)) != NULL) {
		g_autofree gchar *path = NULL;

		if (name[0] == '.')
			continue;
		path = g_build_filename(dir, name, NULL);
		if (g_file_test(path, G_FILE_TEST_IS_DIR))
			g_ptr_array_add(out, g_strdup(name));
	}
	g_ptr_array_sort(out, compare_strings);
	return out;
}

/*
 * read_collection_yaml:
 *
 * Fills a collection's name, description and source from its
 * collection.yaml, and returns its `order:' list (pack ids), if any.
 */
static GPtrArray *
read_collection_yaml(
	GowlStickerStore      *self,
	GowlStickerCollection *col
){
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) err = NULL;
	YamlNode *root;
	YamlMapping *map;
	YamlMapping *src;
	YamlSequence *seq;
	GPtrArray *order;
	guint i;

	order = g_ptr_array_new_with_free_func(g_free);
	path = g_build_filename(col->dir, COLLECTION_FILE, NULL);
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return order;

	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &err)) {
		add_problem(self, "%s/%s: %s", col->id, COLLECTION_FILE, err->message);
		return order;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return order;
	map = yaml_node_get_mapping(root);

	if (map_scalar(map, "name") != NULL && map_scalar(map, "name")[0] != '\0') {
		g_free(col->name);
		col->name = g_strdup(map_scalar(map, "name"));
	}
	col->description = g_strdup(map_scalar(map, "description"));
	src = yaml_mapping_get_mapping_member(map, "source");
	if (src != NULL) {
		if (map_scalar(src, "kind") != NULL) {
			g_free(col->source_kind);
			col->source_kind = g_strdup(map_scalar(src, "kind"));
		}
		col->source_file = g_strdup(map_scalar(src, "file"));
		col->imported = g_strdup(map_scalar(src, "imported"));
	}
	seq = yaml_mapping_get_sequence_member(map, "order");
	if (seq != NULL) {
		for (i = 0; i < yaml_sequence_get_length(seq); i++) {
			const gchar *s;

			s = yaml_sequence_get_string_element(seq, i);
			if (s != NULL)
				g_ptr_array_add(order, g_strdup(s));
		}
	}
	return order;
}

/*
 * load_collection:
 *
 * One collection folder.  Packs come in the collection.yaml `order:'
 * first, then the rest by name.
 */
static GowlStickerCollection *
load_collection(
	GowlStickerStore *self,
	const gchar      *col_id
){
	GowlStickerCollection *col;
	g_autoptr(GPtrArray) order = NULL;
	g_autoptr(GPtrArray) dirs = NULL;
	g_autoptr(GHashTable) done = NULL;
	guint i;

	col = g_object_new(GOWL_TYPE_STICKER_COLLECTION, NULL);
	col->id = g_strdup(col_id);
	col->name = g_strdup(col_id);
	col->source_kind = g_strdup("local");
	col->dir = g_build_filename(self->root, col_id, NULL);

	order = read_collection_yaml(self, col);
	dirs = list_subdirs(col->dir);
	done = g_hash_table_new(g_str_hash, g_str_equal);

	/* Ordered packs first. */
	for (i = 0; i < order->len; i++) {
		const gchar *pid;
		GowlStickerPack *p;
		g_autofree gchar *mpath = NULL;

		pid = g_ptr_array_index(order, i);
		if (!id_is_valid(pid) || g_hash_table_contains(done, pid))
			continue;
		mpath = g_build_filename(col->dir, pid, PACK_MANIFEST, NULL);
		if (!g_file_test(mpath, G_FILE_TEST_IS_REGULAR))
			continue;
		p = load_pack(self, col, pid);
		g_hash_table_add(done, (gpointer)pid);
		if (p != NULL)
			g_ptr_array_add(col->packs, p);
	}
	/* Then everything else that holds a pack.json. */
	for (i = 0; i < dirs->len; i++) {
		const gchar *pid;
		GowlStickerPack *p;
		g_autofree gchar *mpath = NULL;

		pid = g_ptr_array_index(dirs, i);
		if (g_hash_table_contains(done, pid))
			continue;
		mpath = g_build_filename(col->dir, pid, PACK_MANIFEST, NULL);
		if (!g_file_test(mpath, G_FILE_TEST_IS_REGULAR))
			continue;
		p = load_pack(self, col, pid);
		if (p != NULL)
			g_ptr_array_add(col->packs, p);
	}
	return col;
}

/*
 * compute_signature:
 *
 * A digest of every mtime that a change to the library moves: the
 * root, each collection folder and its collection.yaml, each pack
 * folder and its pack.json.  Adding or removing a file changes its
 * folder's mtime; editing pack.json changes its own.  The sidecar is
 * left out on purpose -- the store writes it itself, and counting it
 * would make every load schedule another.
 */
static gchar *
compute_signature(const gchar *root)
{
	g_autoptr(GChecksum) sum = NULL;
	g_autoptr(GPtrArray) cols = NULL;
	gint64 mt;
	guint64 sz;
	guint i;

	sum = g_checksum_new(G_CHECKSUM_SHA1);
	if (!file_mtime_ns(root, &mt, &sz))
		return g_strdup("absent");
	g_checksum_update(sum, (const guchar *)&mt, sizeof(mt));

	cols = list_subdirs(root);
	for (i = 0; i < cols->len; i++) {
		g_autofree gchar *cdir = NULL;
		g_autofree gchar *cyaml = NULL;
		g_autoptr(GPtrArray) packs = NULL;
		guint j;

		cdir = g_build_filename(root, g_ptr_array_index(cols, i), NULL);
		g_checksum_update(sum, (const guchar *)g_ptr_array_index(cols, i), -1);
		if (file_mtime_ns(cdir, &mt, NULL))
			g_checksum_update(sum, (const guchar *)&mt, sizeof(mt));
		cyaml = g_build_filename(cdir, COLLECTION_FILE, NULL);
		if (file_mtime_ns(cyaml, &mt, NULL))
			g_checksum_update(sum, (const guchar *)&mt, sizeof(mt));

		packs = list_subdirs(cdir);
		for (j = 0; j < packs->len; j++) {
			g_autofree gchar *pdir = NULL;
			g_autofree gchar *pjson = NULL;

			pdir = g_build_filename(cdir, g_ptr_array_index(packs, j), NULL);
			g_checksum_update(sum, (const guchar *)g_ptr_array_index(packs, j), -1);
			if (file_mtime_ns(pdir, &mt, NULL))
				g_checksum_update(sum, (const guchar *)&mt, sizeof(mt));
			pjson = g_build_filename(pdir, PACK_MANIFEST, NULL);
			if (file_mtime_ns(pjson, &mt, &sz)) {
				g_checksum_update(sum, (const guchar *)&mt, sizeof(mt));
				g_checksum_update(sum, (const guchar *)&sz, sizeof(sz));
			}
		}
	}
	return g_strdup(g_checksum_get_string(sum));
}

/*
 * reload_locked:
 *
 * Rebuilds the whole tree.  The signature is taken BEFORE reading, so a
 * change that lands mid-load is seen by the next refresh rather than
 * folded silently into a half-old snapshot.
 */
static void
reload_locked(GowlStickerStore *self)
{
	g_autoptr(GPtrArray) cols = NULL;
	guint i;

	g_free(self->signature);
	self->signature = compute_signature(self->root);
	self->last_check = g_get_monotonic_time();

	g_ptr_array_set_size(self->collections, 0);
	g_hash_table_remove_all(self->by_id);
	g_ptr_array_set_size(self->problems, 0);

	cols = list_subdirs(self->root);
	for (i = 0; i < cols->len; i++) {
		GowlStickerCollection *col;
		guint j;

		col = load_collection(self, g_ptr_array_index(cols, i));
		g_ptr_array_add(self->collections, col);
		for (j = 0; j < col->packs->len; j++) {
			GowlStickerPack *p;
			guint k;

			p = g_ptr_array_index(col->packs, j);
			for (k = 0; k < p->stickers->len; k++) {
				GowlSticker *s;

				s = g_ptr_array_index(p->stickers, k);
				g_hash_table_replace(self->by_id, s->id, s);
			}
		}
	}
	self->loaded = TRUE;
	self->generation++;
}

/*
 * ensure_loaded_locked:
 *
 * Loads on first use, so constructing a store costs nothing.
 */
static void
ensure_loaded_locked(GowlStickerStore *self)
{
	if (!self->loaded)
		reload_locked(self);
}

/* ------------------------------------------------------------------ */
/* Usage counts                                                       */
/* ------------------------------------------------------------------ */

static gchar *
stats_path(GowlStickerStore *self)
{
	return g_build_filename(self->state_dir, "sticker-stats.tsv", NULL);
}

/*
 * stats_load_locked:
 *
 * sticker-stats.tsv: "<id>\t<count>\t<last-used unix seconds>" per
 * line.  Ids hold no tab or newline (they are paths of files the store
 * itself names), so the format needs no escaping.
 */
static void
stats_load_locked(GowlStickerStore *self)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	if (self->stats_loaded)
		return;
	self->stats_loaded = TRUE;

	path = stats_path(self);
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return;
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_auto(GStrv) f = NULL;
		StatRec *r;

		f = g_strsplit(lines[i], "\t", 3);
		if (g_strv_length(f) != 3 || f[0][0] == '\0')
			continue;
		r = g_new0(StatRec, 1);
		r->count = (guint)g_ascii_strtoull(f[1], NULL, 10);
		r->last = g_ascii_strtoll(f[2], NULL, 10);
		g_hash_table_replace(self->stats, g_strdup(f[0]), r);
	}
}

static void
stats_save_locked(GowlStickerStore *self)
{
	g_autoptr(GString) out = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GError) err = NULL;
	GHashTableIter it;
	gpointer k;
	gpointer v;

	out = g_string_new(NULL);
	g_hash_table_iter_init(&it, self->stats);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		StatRec *r;

		r = v;
		g_string_append_printf(out, "%s\t%u\t%" G_GINT64_FORMAT "\n",
		                       (const gchar *)k, r->count, r->last);
	}
	path = stats_path(self);
	if (!write_atomic(path, out->str, &err))
		g_debug("stickers: %s: %s", path, err->message);
}

/* ------------------------------------------------------------------ */
/* GObject                                                            */
/* ------------------------------------------------------------------ */

static void
gowl_sticker_store_finalize(GObject *object)
{
	GowlStickerStore *self;

	self = GOWL_STICKER_STORE(object);
	g_mutex_clear(&self->lock);
	g_free(self->root);
	g_free(self->state_dir);
	g_free(self->cache_dir);
	g_ptr_array_unref(self->collections);
	g_hash_table_unref(self->by_id);
	g_ptr_array_unref(self->problems);
	g_free(self->signature);
	g_hash_table_unref(self->stats);
	G_OBJECT_CLASS(gowl_sticker_store_parent_class)->finalize(object);
}

static void
gowl_sticker_store_class_init(GowlStickerStoreClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = gowl_sticker_store_finalize;
}

static void
gowl_sticker_store_init(GowlStickerStore *self)
{
	g_mutex_init(&self->lock);
	self->collections = g_ptr_array_new_with_free_func(g_object_unref);
	self->by_id = g_hash_table_new(g_str_hash, g_str_equal);
	self->problems = g_ptr_array_new_with_free_func(g_free);
	self->stats = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

/**
 * gowl_sticker_store_new:
 * @root: (nullable): the library folder; %NULL for the default,
 *   $GOWL_STICKER_DIR or $XDG_DATA_HOME/gowl/stickers
 * @state_dir: (nullable): where sticker-stats.tsv lives; %NULL for
 *   $XDG_STATE_HOME/gowl, or `<root>/.state' when @root was given
 * @cache_dir: (nullable): where thumbnails go; %NULL for
 *   $XDG_CACHE_HOME/gowl/stickers, or `<root>/.cache' when @root was given
 *
 * Makes a store over @root.  Nothing is read until it is first asked.
 * An explicit @root keeps its state and cache beside it, so a test (or
 * a second library) never touches the user's.
 *
 * Returns: (transfer full): the store
 */
GowlStickerStore *
gowl_sticker_store_new(
	const gchar *root,
	const gchar *state_dir,
	const gchar *cache_dir
){
	GowlStickerStore *self;
	const gchar *env;

	self = g_object_new(GOWL_TYPE_STICKER_STORE, NULL);
	env = g_getenv("GOWL_STICKER_DIR");
	if (root != NULL) {
		self->root = g_strdup(root);
		self->state_dir = state_dir ? g_strdup(state_dir)
			: g_build_filename(root, ".state", NULL);
		self->cache_dir = cache_dir ? g_strdup(cache_dir)
			: g_build_filename(root, ".cache", NULL);
	} else {
		self->root = (env != NULL && env[0] != '\0') ? g_strdup(env)
			: g_build_filename(g_get_user_data_dir(), "gowl", "stickers", NULL);
		self->state_dir = state_dir ? g_strdup(state_dir)
			: g_build_filename(g_get_user_state_dir(), "gowl", NULL);
		self->cache_dir = cache_dir ? g_strdup(cache_dir)
			: g_build_filename(g_get_user_cache_dir(), "gowl", "stickers", NULL);
	}
	return self;
}

/**
 * gowl_sticker_store_get_default:
 *
 * The process's store over the default folder.  Made on first call
 * and kept for the life of the process.
 *
 * Returns: (transfer none): the default store
 */
GowlStickerStore *
gowl_sticker_store_get_default(void)
{
	static GowlStickerStore *store = NULL;

	if (g_once_init_enter(&store)) {
		GowlStickerStore *s;

		s = gowl_sticker_store_new(NULL, NULL, NULL);
		g_once_init_leave(&store, s);
	}
	return store;
}

/**
 * gowl_sticker_store_get_root:
 * @self: a store
 *
 * Returns: (transfer none): the library folder
 */
const gchar *
gowl_sticker_store_get_root(GowlStickerStore *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);
	return self->root;
}

/**
 * gowl_sticker_store_reload:
 * @self: a store
 * @error: return location for a #GError
 *
 * Reads the whole library again, now.  Problems with single packs do
 * not fail it; they are listed by gowl_sticker_store_get_problems().
 *
 * Returns: %TRUE (an absent library is an empty one)
 */
gboolean
gowl_sticker_store_reload(
	GowlStickerStore  *self,
	GError           **error
){
	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);

	g_mutex_lock(&self->lock);
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return TRUE;
}

/**
 * gowl_sticker_store_refresh:
 * @self: a store
 *
 * Reloads when the library changed on disk.  The check is a walk of
 * folder mtimes and runs at most once a second, so calling this every
 * time the menu opens is cheap.
 *
 * Returns: %TRUE when the store reloaded
 */
gboolean
gowl_sticker_store_refresh(GowlStickerStore *self)
{
	gboolean reloaded;
	gint64 now;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);

	reloaded = FALSE;
	g_mutex_lock(&self->lock);
	now = g_get_monotonic_time();
	if (!self->loaded) {
		reload_locked(self);
		reloaded = TRUE;
	} else if (now - self->last_check >= REFRESH_INTERVAL_US) {
		g_autofree gchar *sig = NULL;

		self->last_check = now;
		sig = compute_signature(self->root);
		if (g_strcmp0(sig, self->signature) != 0) {
			reload_locked(self);
			reloaded = TRUE;
		}
	}
	g_mutex_unlock(&self->lock);
	return reloaded;
}

/**
 * gowl_sticker_store_get_generation:
 * @self: a store
 *
 * A counter bumped by every reload: a cache keyed on it (the menu's
 * rows, an Emacs buffer) knows when it is stale.
 *
 * Returns: the generation
 */
guint64
gowl_sticker_store_get_generation(GowlStickerStore *self)
{
	guint64 g;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), 0);
	g_mutex_lock(&self->lock);
	g = self->generation;
	g_mutex_unlock(&self->lock);
	return g;
}

/**
 * gowl_sticker_store_list_collections:
 * @self: a store
 *
 * Returns: (transfer container) (element-type GowlStickerCollection):
 *   the collections, by id
 */
GPtrArray *
gowl_sticker_store_list_collections(GowlStickerStore *self)
{
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);

	out = g_ptr_array_new_with_free_func(g_object_unref);
	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	for (i = 0; i < self->collections->len; i++)
		g_ptr_array_add(out, g_object_ref(g_ptr_array_index(self->collections, i)));
	g_mutex_unlock(&self->lock);
	return out;
}

/**
 * gowl_sticker_store_get_problems:
 * @self: a store
 *
 * What the last load could not use: packs whose pack.json is broken,
 * listed files that are missing or are not images.
 *
 * Returns: (transfer full) (element-type utf8): the messages
 */
GPtrArray *
gowl_sticker_store_get_problems(GowlStickerStore *self)
{
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);

	out = g_ptr_array_new_with_free_func(g_free);
	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	for (i = 0; i < self->problems->len; i++)
		g_ptr_array_add(out, g_strdup(g_ptr_array_index(self->problems, i)));
	g_mutex_unlock(&self->lock);
	return out;
}

static GowlStickerCollection *
find_collection_locked(
	GowlStickerStore *self,
	const gchar      *id
){
	guint i;

	for (i = 0; i < self->collections->len; i++) {
		GowlStickerCollection *c;

		c = g_ptr_array_index(self->collections, i);
		if (g_strcmp0(c->id, id) == 0)
			return c;
	}
	return NULL;
}

static GowlStickerPack *
find_pack_locked(
	GowlStickerStore *self,
	const gchar      *col_id,
	const gchar      *pack_id
){
	GowlStickerCollection *c;
	guint i;

	c = find_collection_locked(self, col_id);
	if (c == NULL)
		return NULL;
	for (i = 0; i < c->packs->len; i++) {
		GowlStickerPack *p;

		p = g_ptr_array_index(c->packs, i);
		if (g_strcmp0(p->id, pack_id) == 0)
			return p;
	}
	return NULL;
}

/**
 * gowl_sticker_store_lookup_collection:
 * @self: a store
 * @collection_id: a collection id
 *
 * Returns: (transfer full) (nullable): the collection
 */
GowlStickerCollection *
gowl_sticker_store_lookup_collection(
	GowlStickerStore *self,
	const gchar      *collection_id
){
	GowlStickerCollection *c;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);
	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	c = find_collection_locked(self, collection_id);
	if (c != NULL)
		g_object_ref(c);
	g_mutex_unlock(&self->lock);
	return c;
}

/**
 * gowl_sticker_store_lookup_pack:
 * @self: a store
 * @collection_id: a collection id
 * @pack_id: a pack id in it
 *
 * Returns: (transfer full) (nullable): the pack
 */
GowlStickerPack *
gowl_sticker_store_lookup_pack(
	GowlStickerStore *self,
	const gchar      *collection_id,
	const gchar      *pack_id
){
	GowlStickerPack *p;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);
	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	p = find_pack_locked(self, collection_id, pack_id);
	if (p != NULL)
		g_object_ref(p);
	g_mutex_unlock(&self->lock);
	return p;
}

/**
 * gowl_sticker_store_lookup:
 * @self: a store
 * @sticker_id: "<collection>/<pack>/<file>"
 *
 * Returns: (transfer full) (nullable): the sticker
 */
GowlSticker *
gowl_sticker_store_lookup(
	GowlStickerStore *self,
	const gchar      *sticker_id
){
	GowlSticker *s;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);
	if (sticker_id == NULL)
		return NULL;
	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	s = g_hash_table_lookup(self->by_id, sticker_id);
	if (s != NULL)
		g_object_ref(s);
	g_mutex_unlock(&self->lock);
	return s;
}

/**
 * gowl_sticker_store_count:
 * @self: a store
 *
 * Returns: how many stickers the library holds
 */
guint
gowl_sticker_store_count(GowlStickerStore *self)
{
	guint n;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), 0);
	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	n = g_hash_table_size(self->by_id);
	g_mutex_unlock(&self->lock);
	return n;
}

/* ------------------------------------------------------------------ */
/* Search                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
	GowlSticker *sticker;
	gdouble      score;
	guint        order;
} Hit;

/*
 * word_prefix:
 *
 * TRUE when @needle starts a word of @hay: at its start, or after a
 * space, `-' or `_'.
 */
static gboolean
word_prefix(
	const gchar *hay,
	const gchar *needle
){
	const gchar *p;
	gsize n;

	n = strlen(needle);
	for (p = hay; p != NULL && *p != '\0'; p++) {
		if ((p == hay || p[-1] == ' ' || p[-1] == '-' || p[-1] == '_') &&
		    strncmp(p, needle, n) == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * score_token:
 *
 * How well one query word matches a sticker; 0 for not at all.  Names
 * outrank tags, tags outrank moods, and the pack and collection names
 * only count a little -- so `cat' finds the cat stickers first and a
 * whole pack called Cats after them.
 */
static gdouble
score_token(
	GowlSticker *s,
	const gchar *tok,
	const gchar *name,
	gchar      **tags,
	const gchar *pack,
	const gchar *col
){
	gdouble best;
	guint i;

	best = 0.0;
	if (strcmp(name, tok) == 0)
		best = 100.0;
	else if (g_str_has_prefix(name, tok))
		best = 60.0;
	else if (word_prefix(name, tok))
		best = 50.0;
	else if (strstr(name, tok) != NULL)
		best = 30.0;

	for (i = 0; tags != NULL && tags[i] != NULL; i++) {
		if (strcmp(tags[i], tok) == 0)
			best = MAX(best, 45.0);
		else if (g_str_has_prefix(tags[i], tok))
			best = MAX(best, 35.0);
		else if (strstr(tags[i], tok) != NULL)
			best = MAX(best, 15.0);
	}
	if (s->mood != NULL && g_ascii_strcasecmp(s->mood, tok) == 0)
		best = MAX(best, 25.0);
	if (strstr(pack, tok) != NULL)
		best = MAX(best, 10.0);
	if (strstr(col, tok) != NULL)
		best = MAX(best, 5.0);
	return best;
}

static gint
compare_hits(
	gconstpointer a,
	gconstpointer b
){
	const Hit *x;
	const Hit *y;

	x = a;
	y = b;
	if (x->score > y->score)
		return -1;
	if (x->score < y->score)
		return 1;
	return (x->order < y->order) ? -1 : (x->order > y->order) ? 1 : 0;
}

/*
 * usage_bonus_locked:
 *
 * A sticker you use often sorts first among equals, on a log scale so
 * one favourite never buries a better match; a favourite gets a flat
 * lift on top.
 */
static gdouble
usage_bonus_locked(
	GowlStickerStore *self,
	GowlSticker      *s
){
	StatRec *r;
	gdouble bonus;

	bonus = g_atomic_int_get(&s->favorite) ? 20.0 : 0.0;
	r = g_hash_table_lookup(self->stats, s->id);
	if (r != NULL)
		bonus += log2((gdouble)r->count + 1.0) * 8.0;
	return bonus;
}

/**
 * gowl_sticker_store_search:
 * @self: a store
 * @query: (nullable): space-separated words; every word must match
 * @limit: at most this many results, 0 for no limit
 *
 * Finds stickers by name, tag, mood, pack and collection, case-folded.
 * An empty @query lists favourites and recent stickers first, then the
 * library in order.
 *
 * Returns: (transfer container) (element-type GowlSticker): matches,
 *   best first
 */
GPtrArray *
gowl_sticker_store_search(
	GowlStickerStore *self,
	const gchar      *query,
	guint             limit
){
	g_autoptr(GArray) hits = NULL;
	g_auto(GStrv) toks = NULL;
	g_autofree gchar *folded = NULL;
	GPtrArray *out;
	guint order;
	guint ntok;
	guint i;
	guint j;
	guint k;
	guint t;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);

	folded = g_utf8_casefold(query ? query : "", -1);
	g_strstrip(folded);
	toks = g_strsplit_set(folded, " \t", -1);
	ntok = 0;
	for (i = 0; toks[i] != NULL; i++)
		if (toks[i][0] != '\0')
			ntok++;

	hits = g_array_new(FALSE, FALSE, sizeof(Hit));
	out = g_ptr_array_new_with_free_func(g_object_unref);

	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	stats_load_locked(self);

	order = 0;
	for (i = 0; i < self->collections->len; i++) {
		GowlStickerCollection *c;
		g_autofree gchar *cname = NULL;

		c = g_ptr_array_index(self->collections, i);
		cname = g_utf8_casefold(c->name, -1);
		for (j = 0; j < c->packs->len; j++) {
			GowlStickerPack *p;
			g_autofree gchar *pname = NULL;

			p = g_ptr_array_index(c->packs, j);
			pname = g_utf8_casefold(p->name, -1);
			for (k = 0; k < p->stickers->len; k++) {
				GowlSticker *s;
				g_autofree gchar *sname = NULL;
				g_auto(GStrv) stags = NULL;
				gdouble total;
				gboolean all;
				Hit h;

				s = g_ptr_array_index(p->stickers, k);
				order++;
				total = 0.0;
				all = TRUE;

				if (ntok > 0) {
					sname = g_utf8_casefold(s->name, -1);
					if (s->tags != NULL) {
						guint n;

						n = g_strv_length(s->tags);
						stags = g_new0(gchar *, n + 1);
						for (t = 0; t < n; t++)
							stags[t] = g_utf8_casefold(s->tags[t], -1);
					}
					for (t = 0; toks[t] != NULL; t++) {
						gdouble sc;

						if (toks[t][0] == '\0')
							continue;
						sc = score_token(s, toks[t], sname, stags, pname, cname);
						if (sc <= 0.0) {
							all = FALSE;
							break;
						}
						total += sc;
					}
					if (!all)
						continue;
				} else {
					/* No query: recency and favourites order it. */
					StatRec *r;

					r = g_hash_table_lookup(self->stats, s->id);
					if (r != NULL)
						total = 1000.0 + (gdouble)r->last / 1e10;
				}
				h.sticker = s;
				h.score = total + usage_bonus_locked(self, s);
				h.order = order;
				g_array_append_val(hits, h);
			}
		}
	}

	g_array_sort(hits, compare_hits);
	for (i = 0; i < hits->len && (limit == 0 || i < limit); i++)
		g_ptr_array_add(out, g_object_ref(g_array_index(hits, Hit, i).sticker));
	g_mutex_unlock(&self->lock);
	return out;
}

typedef struct {
	const gchar *id;
	gint64       last;
} Recent;

static gint
compare_recent(
	gconstpointer a,
	gconstpointer b
){
	const Recent *x;
	const Recent *y;

	x = a;
	y = b;
	return (x->last > y->last) ? -1 : (x->last < y->last) ? 1 : 0;
}

/**
 * gowl_sticker_store_recent:
 * @self: a store
 * @limit: at most this many, 0 for no limit
 *
 * Returns: (transfer container) (element-type GowlSticker): stickers
 *   by when they were last used, newest first
 */
GPtrArray *
gowl_sticker_store_recent(
	GowlStickerStore *self,
	guint             limit
){
	g_autoptr(GArray) rec = NULL;
	GPtrArray *out;
	GHashTableIter it;
	gpointer k;
	gpointer v;
	guint i;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);

	out = g_ptr_array_new_with_free_func(g_object_unref);
	rec = g_array_new(FALSE, FALSE, sizeof(Recent));
	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	stats_load_locked(self);
	g_hash_table_iter_init(&it, self->stats);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		Recent r;

		if (!g_hash_table_contains(self->by_id, k))
			continue;
		r.id = k;
		r.last = ((StatRec *)v)->last;
		g_array_append_val(rec, r);
	}
	g_array_sort(rec, compare_recent);
	for (i = 0; i < rec->len && (limit == 0 || i < limit); i++)
		g_ptr_array_add(out, g_object_ref(
			g_hash_table_lookup(self->by_id, g_array_index(rec, Recent, i).id)));
	g_mutex_unlock(&self->lock);
	return out;
}

/**
 * gowl_sticker_store_favorites:
 * @self: a store
 * @limit: at most this many, 0 for no limit
 *
 * Returns: (transfer container) (element-type GowlSticker): the
 *   favourites, in library order
 */
GPtrArray *
gowl_sticker_store_favorites(
	GowlStickerStore *self,
	guint             limit
){
	GPtrArray *out;
	guint i;
	guint j;
	guint k;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);

	out = g_ptr_array_new_with_free_func(g_object_unref);
	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	for (i = 0; i < self->collections->len; i++) {
		GowlStickerCollection *c;

		c = g_ptr_array_index(self->collections, i);
		for (j = 0; j < c->packs->len; j++) {
			GowlStickerPack *p;

			p = g_ptr_array_index(c->packs, j);
			for (k = 0; k < p->stickers->len; k++) {
				GowlSticker *s;

				s = g_ptr_array_index(p->stickers, k);
				if (limit != 0 && out->len >= limit)
					break;
				if (g_atomic_int_get(&s->favorite))
					g_ptr_array_add(out, g_object_ref(s));
			}
		}
	}
	g_mutex_unlock(&self->lock);
	return out;
}

/**
 * gowl_sticker_store_get_use_count:
 * @self: a store
 * @sticker_id: a sticker id
 *
 * Returns: how many times the sticker was inserted or copied
 */
guint
gowl_sticker_store_get_use_count(
	GowlStickerStore *self,
	const gchar      *sticker_id
){
	StatRec *r;
	guint n;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), 0);
	g_mutex_lock(&self->lock);
	stats_load_locked(self);
	r = sticker_id ? g_hash_table_lookup(self->stats, sticker_id) : NULL;
	n = r ? r->count : 0;
	g_mutex_unlock(&self->lock);
	return n;
}

/**
 * gowl_sticker_store_note_used:
 * @self: a store
 * @sticker_id: a sticker id
 *
 * Counts one use, for ranking and the recent list, and saves the counts.
 */
void
gowl_sticker_store_note_used(
	GowlStickerStore *self,
	const gchar      *sticker_id
){
	StatRec *r;

	g_return_if_fail(GOWL_IS_STICKER_STORE(self));
	if (sticker_id == NULL || strchr(sticker_id, '\t') != NULL ||
	    strchr(sticker_id, '\n') != NULL)
		return;

	g_mutex_lock(&self->lock);
	stats_load_locked(self);
	r = g_hash_table_lookup(self->stats, sticker_id);
	if (r == NULL) {
		r = g_new0(StatRec, 1);
		g_hash_table_replace(self->stats, g_strdup(sticker_id), r);
	}
	r->count++;
	r->last = g_get_real_time() / G_USEC_PER_SEC;
	stats_save_locked(self);
	g_mutex_unlock(&self->lock);
}

/* ------------------------------------------------------------------ */
/* Pack files, for authoring                                          */
/* ------------------------------------------------------------------ */

/*
 * manifest_load:
 *
 * A pack folder's pack.json, empty packs allowed.
 */
static GowlStickerManifest *
manifest_load(
	const gchar  *pack_dir,
	GError      **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *json = NULL;
	gsize len;

	path = g_build_filename(pack_dir, PACK_MANIFEST, NULL);
	if (!g_file_get_contents(path, &json, &len, error))
		return NULL;
	return gowl_sticker_manifest_parse_pack_full(json, (gssize)len, TRUE, error);
}

static gboolean
manifest_save(
	const gchar               *pack_dir,
	const GowlStickerManifest *m,
	GError                   **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;

	path = g_build_filename(pack_dir, PACK_MANIFEST, NULL);
	text = gowl_sticker_manifest_to_pack_json(m);
	return write_atomic(path, text, error);
}

/*
 * manifest_find:
 *
 * The index of @file in @m, or -1.
 */
static gint
manifest_find(
	GowlStickerManifest *m,
	const gchar         *file
){
	guint i;

	for (i = 0; i < m->entries->len; i++) {
		GowlStickerEntry *e;

		e = g_ptr_array_index(m->entries, i);
		if (g_strcmp0(e->file, file) == 0)
			return (gint)i;
	}
	return -1;
}

/*
 * sidecar_order:
 *
 * The file list of @m, for sidecar_write().  Borrowed strings.
 */
static GPtrArray *
sidecar_order(GowlStickerManifest *m)
{
	GPtrArray *order;
	guint i;

	order = g_ptr_array_new();
	for (i = 0; i < m->entries->len; i++)
		g_ptr_array_add(order,
			((GowlStickerEntry *)g_ptr_array_index(m->entries, i))->file);
	return order;
}

/*
 * split_sticker_id:
 *
 * "<collection>/<pack>/<file>" into its three parts.
 */
static gboolean
split_sticker_id(
	const gchar  *id,
	gchar       **col,
	gchar       **pack,
	gchar       **file
){
	g_auto(GStrv) parts = NULL;

	if (id == NULL)
		return FALSE;
	parts = g_strsplit(id, "/", 3);
	if (g_strv_length(parts) != 3 || !id_is_valid(parts[0]) ||
	    !id_is_valid(parts[1]) || !gowl_sticker_path_is_safe(parts[2]))
		return FALSE;
	*col = g_strdup(parts[0]);
	*pack = g_strdup(parts[1]);
	*file = g_strdup(parts[2]);
	return TRUE;
}

/*
 * trash_path:
 *
 * Moves @path to the desktop trash, so a removal can be undone from
 * any file manager (or `gio trash --restore').  Where there is no trash
 * (a tmpfs, a container) it goes to the store's own `.trash' instead --
 * never a plain delete.
 */
static gboolean
trash_path(
	GowlStickerStore  *self,
	const gchar       *path,
	GError           **error
){
	g_autoptr(GFile) f = NULL;
	g_autoptr(GError) err = NULL;
	g_autofree gchar *bin = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *dest = NULL;

	/* GOWL_STICKER_TRASH=store keeps removals in the store's own bin:
	 * the tests set it, so they never fill the user's trash. */
	f = g_file_new_for_path(path);
	if (g_strcmp0(g_getenv("GOWL_STICKER_TRASH"), "store") == 0)
		g_set_error_literal(&err, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "");
	else if (g_file_trash(f, NULL, &err))
		return TRUE;
	if (!g_error_matches(err, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED)) {
		g_propagate_error(error, g_steal_pointer(&err));
		return FALSE;
	}

	bin = g_build_filename(self->root, ".trash", NULL);
	g_mkdir_with_parents(bin, 0755);
	base = g_path_get_basename(path);
	dest = g_strdup_printf("%s/%" G_GINT64_FORMAT "-%s", bin,
	                       g_get_real_time(), base);
	if (g_rename(path, dest) != 0) {
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
		            "%s: cannot move to %s", path, bin);
		return FALSE;
	}
	return TRUE;
}

/*
 * write_collection_yaml:
 *
 * Writes collection.yaml.  @imported NULL means "now" for an imported
 * collection and nothing for a local one.
 */
static gboolean
write_collection_yaml(
	const gchar  *dir,
	const gchar  *name,
	const gchar  *description,
	const gchar  *source_kind,
	const gchar  *source_file,
	const gchar  *imported,
	GError      **error
){
	g_autoptr(GString) out = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *now = NULL;

	out = g_string_new("# gowl sticker collection\nversion: 1\nname: ");
	yaml_quote(out, name);
	g_string_append_c(out, '\n');
	if (description != NULL && description[0] != '\0') {
		g_string_append(out, "description: ");
		yaml_quote(out, description);
		g_string_append_c(out, '\n');
	}
	g_string_append(out, "source:\n  kind: ");
	yaml_quote(out, source_kind ? source_kind : "local");
	g_string_append_c(out, '\n');
	if (source_file != NULL) {
		g_string_append(out, "  file: ");
		yaml_quote(out, source_file);
		g_string_append_c(out, '\n');
	}
	if (imported == NULL && g_strcmp0(source_kind, "local") != 0 &&
	    source_kind != NULL) {
		g_autoptr(GDateTime) dt = NULL;

		dt = g_date_time_new_now_local();
		now = g_date_time_format_iso8601(dt);
		imported = now;
	}
	if (imported != NULL) {
		g_string_append(out, "  imported: ");
		yaml_quote(out, imported);
		g_string_append_c(out, '\n');
	}
	path = g_build_filename(dir, COLLECTION_FILE, NULL);
	return write_atomic(path, out->str, error);
}

/* ------------------------------------------------------------------ */
/* Authoring                                                          */
/* ------------------------------------------------------------------ */

/**
 * gowl_sticker_store_create_collection:
 * @self: a store
 * @name: display name; the id is made from it
 * @description: (nullable): a description
 * @source_kind: (nullable): "local" (the default), or the kind of zip
 *   it is imported from: "pack", "export", "matrix"
 * @source_file: (nullable): the zip's file name
 * @error: return location for a #GError
 *
 * Makes a new, empty collection.  Its id is @name folded to
 * `[a-z0-9-]' and made unique, so importing the same zip twice gives
 * two collections rather than mixing them.
 *
 * Returns: (transfer full) (nullable): the new collection's id
 */
gchar *
gowl_sticker_store_create_collection(
	GowlStickerStore  *self,
	const gchar       *name,
	const gchar       *description,
	const gchar       *source_kind,
	const gchar       *source_file,
	GError           **error
){
	g_autofree gchar *slug = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *dir = NULL;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);
	g_return_val_if_fail(name != NULL, NULL);

	g_mutex_lock(&self->lock);
	if (g_mkdir_with_parents(self->root, 0755) != 0) {
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
		            "%s: cannot create the sticker folder", self->root);
		g_mutex_unlock(&self->lock);
		return NULL;
	}
	slug = gowl_sticker_slugify(name);
	id = unique_child(self->root, slug, NULL);
	dir = g_build_filename(self->root, id, NULL);
	if (g_mkdir(dir, 0755) != 0) {
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
		            "%s: cannot create", dir);
		g_mutex_unlock(&self->lock);
		return NULL;
	}
	if (!write_collection_yaml(dir, name, description, source_kind,
	                           source_file, NULL, error)) {
		g_rmdir(dir);
		g_mutex_unlock(&self->lock);
		return NULL;
	}
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return g_steal_pointer(&id);
}

/*
 * ensure_local_collection_locked:
 *
 * `mine' springs into being the first time you add a sticker without
 * naming a collection.
 */
static gboolean
ensure_local_collection_locked(
	GowlStickerStore  *self,
	GError           **error
){
	g_autofree gchar *dir = NULL;

	dir = g_build_filename(self->root, GOWL_STICKER_LOCAL_COLLECTION, NULL);
	if (g_file_test(dir, G_FILE_TEST_IS_DIR))
		return TRUE;
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
		            "%s: cannot create", dir);
		return FALSE;
	}
	return write_collection_yaml(dir, "My stickers",
	                             "Stickers made on this machine",
	                             "local", NULL, NULL, error);
}

/*
 * collection_dir_locked:
 *
 * The folder of @col_id, which must exist; NULL (`mine') is created.
 */
static gchar *
collection_dir_locked(
	GowlStickerStore  *self,
	const gchar       *col_id,
	GError           **error
){
	g_autofree gchar *dir = NULL;

	if (col_id == NULL) {
		if (!ensure_local_collection_locked(self, error))
			return NULL;
		col_id = GOWL_STICKER_LOCAL_COLLECTION;
	}
	if (!id_is_valid(col_id)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		            "`%s' is not a collection id", col_id);
		return NULL;
	}
	dir = g_build_filename(self->root, col_id, NULL);
	if (!g_file_test(dir, G_FILE_TEST_IS_DIR)) {
		if (strcmp(col_id, GOWL_STICKER_LOCAL_COLLECTION) == 0) {
			if (!ensure_local_collection_locked(self, error))
				return NULL;
		} else {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
			            "no collection `%s'", col_id);
			return NULL;
		}
	}
	return g_steal_pointer(&dir);
}

/*
 * pack_dir_locked:
 *
 * The folder of an existing pack.
 */
static gchar *
pack_dir_locked(
	GowlStickerStore  *self,
	const gchar       *col_id,
	const gchar       *pack_id,
	GError           **error
){
	g_autofree gchar *cdir = NULL;
	g_autofree gchar *pdir = NULL;
	g_autofree gchar *mpath = NULL;

	cdir = collection_dir_locked(self, col_id, error);
	if (cdir == NULL)
		return NULL;
	if (!id_is_valid(pack_id)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		            "`%s' is not a pack id", pack_id ? pack_id : "(null)");
		return NULL;
	}
	pdir = g_build_filename(cdir, pack_id, NULL);
	mpath = g_build_filename(pdir, PACK_MANIFEST, NULL);
	if (!g_file_test(mpath, G_FILE_TEST_IS_REGULAR)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "no pack `%s' in `%s'", pack_id,
		            col_id ? col_id : GOWL_STICKER_LOCAL_COLLECTION);
		return NULL;
	}
	return g_steal_pointer(&pdir);
}

/**
 * gowl_sticker_store_create_pack:
 * @self: a store
 * @collection_id: (nullable): the collection; %NULL for `mine'
 * @name: the pack's name; its id is made from it
 * @author: (nullable): who made it
 * @error: return location for a #GError
 *
 * Makes a new, empty pack: a folder holding a pack.json with no
 * stickers.  libresticker refuses an empty pack, so export refuses one
 * too; add stickers first.
 *
 * Returns: (transfer full) (nullable): the new pack's id
 */
gchar *
gowl_sticker_store_create_pack(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *name,
	const gchar       *author,
	GError           **error
){
	g_autofree gchar *cdir = NULL;
	g_autofree gchar *slug = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *pdir = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);
	g_return_val_if_fail(name != NULL && name[0] != '\0', NULL);

	g_mutex_lock(&self->lock);
	cdir = collection_dir_locked(self, collection_id, error);
	if (cdir == NULL) {
		g_mutex_unlock(&self->lock);
		return NULL;
	}
	slug = gowl_sticker_slugify(name);
	id = unique_child(cdir, slug, NULL);
	pdir = g_build_filename(cdir, id, NULL);
	if (g_mkdir(pdir, 0755) != 0) {
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
		            "%s: cannot create", pdir);
		g_mutex_unlock(&self->lock);
		return NULL;
	}
	m = gowl_sticker_manifest_new(name);
	m->author = g_strdup(author);
	if (!manifest_save(pdir, m, error)) {
		g_rmdir(pdir);
		g_mutex_unlock(&self->lock);
		return NULL;
	}
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return g_steal_pointer(&id);
}

/*
 * scale_down:
 *
 * A still image larger than GOWL_STICKER_AUTHOR_MAX_SIDE on its long
 * side, re-encoded as PNG at that size.  NULL (and no error) when it
 * is small enough already.
 */
static GBytes *
scale_down(
	GBytes                     *bytes,
	const GowlStickerImageInfo *info,
	GError                    **error
){
	g_autoptr(GdkPixbufLoader) loader = NULL;
	g_autoptr(GdkPixbuf) scaled = NULL;
	GdkPixbuf *pix;
	gchar *buf;
	gsize len;
	gint w;
	gint h;
	gdouble f;

	if (info->animated ||
	    (info->width <= GOWL_STICKER_AUTHOR_MAX_SIDE &&
	     info->height <= GOWL_STICKER_AUTHOR_MAX_SIDE && info->width > 0))
		return NULL;

	loader = gdk_pixbuf_loader_new();
	if (!gdk_pixbuf_loader_write_bytes(loader, bytes, error) ||
	    !gdk_pixbuf_loader_close(loader, error))
		return NULL;
	pix = gdk_pixbuf_loader_get_pixbuf(loader);
	if (pix == NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "image could not be decoded");
		return NULL;
	}
	w = gdk_pixbuf_get_width(pix);
	h = gdk_pixbuf_get_height(pix);
	if (w <= GOWL_STICKER_AUTHOR_MAX_SIDE && h <= GOWL_STICKER_AUTHOR_MAX_SIDE)
		return NULL;
	f = (gdouble)GOWL_STICKER_AUTHOR_MAX_SIDE / (gdouble)MAX(w, h);
	scaled = gdk_pixbuf_scale_simple(pix, MAX(1, (gint)(w * f + 0.5)),
	                                 MAX(1, (gint)(h * f + 0.5)),
	                                 GDK_INTERP_HYPER);
	if (!gdk_pixbuf_save_to_buffer(scaled, &buf, &len, "png", error, NULL))
		return NULL;
	return g_bytes_new_take(buf, len);
}

/**
 * gowl_sticker_store_add_bytes:
 * @self: a store
 * @collection_id: (nullable): the collection; %NULL for `mine'
 * @pack_id: the pack, which must exist
 * @bytes: a PNG, GIF, WebP or JPEG
 * @name: (nullable): the sticker's name; also its file name
 * @tags: (nullable) (array zero-terminated=1): search words
 * @scale: scale a still image down to 512 px on its long side
 * @error: return location for a #GError
 *
 * Adds an image to a pack: writes the file and appends it to pack.json.
 * An image already in the pack (same SHA-256) is refused with
 * %G_IO_ERROR_EXISTS, as libresticker skips one.
 *
 * Returns: (transfer full) (nullable): the new sticker's id
 */
gchar *
gowl_sticker_store_add_bytes(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *pack_id,
	GBytes            *bytes,
	const gchar       *name,
	const gchar * const *tags,
	gboolean           scale,
	GError           **error
){
	g_autofree gchar *pdir = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;
	g_autoptr(GBytes) scaled = NULL;
	g_autoptr(GHashTable) side = NULL;
	g_autoptr(GPtrArray) order = NULL;
	g_autofree gchar *sha = NULL;
	g_autofree gchar *stem = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *id = NULL;
	GowlStickerImageInfo info;
	GowlStickerEntry *e;
	const guint8 *data;
	gsize len;
	guint i;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);
	g_return_val_if_fail(bytes != NULL, NULL);

	data = g_bytes_get_data(bytes, &len);
	if (len > GOWL_STICKER_MAX_IMAGE_BYTES) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "image is larger than 32 MB");
		return NULL;
	}
	if (!gowl_sticker_image_sniff(data, len, &info)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "not a PNG, GIF, WebP or JPEG image");
		return NULL;
	}

	/* Scale before hashing, so the hash is of what is stored. */
	if (scale) {
		GError *serr = NULL;

		scaled = scale_down(bytes, &info, &serr);
		if (serr != NULL) {
			g_propagate_error(error, serr);
			return NULL;
		}
		if (scaled != NULL) {
			data = g_bytes_get_data(scaled, &len);
			gowl_sticker_image_sniff(data, len, &info);
		}
	}
	sha = gowl_sticker_image_sha256(data, len);

	g_mutex_lock(&self->lock);
	pdir = pack_dir_locked(self, collection_id, pack_id, error);
	if (pdir == NULL)
		goto fail;
	m = manifest_load(pdir, error);
	if (m == NULL)
		goto fail;

	/* The same image twice in one pack is refused. */
	side = sidecar_read(pdir);
	for (i = 0; i < m->entries->len; i++) {
		GowlStickerEntry *x;
		SideRec *r;

		x = g_ptr_array_index(m->entries, i);
		r = g_hash_table_lookup(side, x->file);
		if (r != NULL && g_strcmp0(r->sha256, sha) == 0) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
			            "this image is already in the pack as `%s'", x->file);
			goto fail;
		}
	}

	stem = gowl_sticker_slugify(name != NULL ? name : "sticker");
	file = unique_child(pdir, stem, info.extension);
	path = g_build_filename(pdir, file, NULL);
	if (!g_file_set_contents(path, (const gchar *)data, (gssize)len, error))
		goto fail;

	e = gowl_sticker_entry_new(file);
	e->name = g_strdup(name);
	e->tags = (tags != NULL && tags[0] != NULL) ? g_strdupv((gchar **)tags) : NULL;
	g_ptr_array_add(m->entries, e);
	if (!manifest_save(pdir, m, error)) {
		g_unlink(path);
		goto fail;
	}

	/* Record the new image in the sidecar straight away. */
	{
		SideRec *r;
		gint64 mt;
		guint64 sz;

		r = g_new0(SideRec, 1);
		r->sha256 = g_strdup(sha);
		r->mime = g_strdup(info.mime);
		r->width = info.width;
		r->height = info.height;
		r->animated = info.animated;
		if (file_mtime_ns(path, &mt, &sz)) {
			r->mtime = mt;
			r->bytes = sz;
		}
		g_hash_table_replace(side, g_strdup(file), r);
		order = sidecar_order(m);
		sidecar_write(pdir, side, order, NULL);
	}

	id = g_strdup_printf("%s/%s/%s",
	                     collection_id ? collection_id : GOWL_STICKER_LOCAL_COLLECTION,
	                     pack_id, file);
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return g_steal_pointer(&id);

fail:
	g_mutex_unlock(&self->lock);
	return NULL;
}

/**
 * gowl_sticker_store_add_file:
 * @self: a store
 * @collection_id: (nullable): the collection; %NULL for `mine'
 * @pack_id: the pack, which must exist
 * @source_path: an image file
 * @name: (nullable): the sticker's name; %NULL for the file's own
 * @tags: (nullable) (array zero-terminated=1): search words
 * @scale: scale a still image down to 512 px on its long side
 * @error: return location for a #GError
 *
 * As gowl_sticker_store_add_bytes(), from a file.  The file is copied;
 * the original is left where it was.
 *
 * Returns: (transfer full) (nullable): the new sticker's id
 */
gchar *
gowl_sticker_store_add_file(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *pack_id,
	const gchar       *source_path,
	const gchar       *name,
	const gchar * const *tags,
	gboolean           scale,
	GError           **error
){
	g_autofree gchar *data = NULL;
	g_autofree gchar *stem = NULL;
	g_autoptr(GBytes) bytes = NULL;
	guint64 size;
	gsize len;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);
	g_return_val_if_fail(source_path != NULL, NULL);

	if (!file_mtime_ns(source_path, NULL, &size)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "%s: no such file", source_path);
		return NULL;
	}
	if (size > GOWL_STICKER_MAX_IMAGE_BYTES) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s: larger than 32 MB", source_path);
		return NULL;
	}
	if (!g_file_get_contents(source_path, &data, &len, error))
		return NULL;
	bytes = g_bytes_new_take(g_steal_pointer(&data), len);
	if (name == NULL)
		stem = file_stem(source_path);
	return gowl_sticker_store_add_bytes(self, collection_id, pack_id, bytes,
	                                    name ? name : stem, tags, scale, error);
}

/**
 * gowl_sticker_store_update_sticker:
 * @self: a store
 * @sticker_id: the sticker
 * @name: (nullable): a new name; %NULL keeps it, "" clears it (the file
 *   name shows instead)
 * @tags: (nullable) (array zero-terminated=1): new tags; %NULL keeps
 *   them, an empty list clears them
 * @mood: (nullable): a new mood; %NULL keeps it, "" clears it
 * @error: return location for a #GError
 *
 * Renames, retags or sets the mood of a sticker.  The file keeps its
 * name, so the sticker keeps its id and its usage count.
 *
 * Returns: %TRUE on success
 */
gboolean
gowl_sticker_store_update_sticker(
	GowlStickerStore  *self,
	const gchar       *sticker_id,
	const gchar       *name,
	const gchar * const *tags,
	const gchar       *mood,
	GError           **error
){
	g_autofree gchar *col = NULL;
	g_autofree gchar *pack = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *pdir = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;
	GowlStickerEntry *e;
	gint idx;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);

	if (!split_sticker_id(sticker_id, &col, &pack, &file)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		            "`%s' is not a sticker id", sticker_id ? sticker_id : "");
		return FALSE;
	}

	g_mutex_lock(&self->lock);
	pdir = pack_dir_locked(self, col, pack, error);
	if (pdir == NULL || (m = manifest_load(pdir, error)) == NULL)
		goto fail;
	idx = manifest_find(m, file);
	if (idx < 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "no sticker `%s'", sticker_id);
		goto fail;
	}
	e = g_ptr_array_index(m->entries, idx);
	if (name != NULL) {
		g_free(e->name);
		e->name = name[0] != '\0' ? g_strdup(name) : NULL;
	}
	if (tags != NULL) {
		g_strfreev(e->tags);
		e->tags = tags[0] != NULL ? g_strdupv((gchar **)tags) : NULL;
	}
	if ((name != NULL || tags != NULL) && !manifest_save(pdir, m, error))
		goto fail;

	if (mood != NULL) {
		g_autoptr(GHashTable) side = NULL;
		g_autoptr(GPtrArray) order = NULL;
		SideRec *r;

		side = sidecar_read(pdir);
		r = g_hash_table_lookup(side, file);
		if (r == NULL) {
			r = g_new0(SideRec, 1);
			g_hash_table_replace(side, g_strdup(file), r);
		}
		g_free(r->mood);
		r->mood = mood[0] != '\0' ? g_strdup(mood) : NULL;
		order = sidecar_order(m);
		if (!sidecar_write(pdir, side, order, error))
			goto fail;
	}
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return TRUE;

fail:
	g_mutex_unlock(&self->lock);
	return FALSE;
}

/**
 * gowl_sticker_store_set_favorite:
 * @self: a store
 * @sticker_id: the sticker
 * @favorite: the new flag
 * @error: return location for a #GError
 *
 * Marks or unmarks a favourite.  The flag lives in the pack's sidecar,
 * so it travels with the pack folder.
 *
 * Returns: %TRUE on success
 */
gboolean
gowl_sticker_store_set_favorite(
	GowlStickerStore  *self,
	const gchar       *sticker_id,
	gboolean           favorite,
	GError           **error
){
	g_autofree gchar *col = NULL;
	g_autofree gchar *pack = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *pdir = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;
	g_autoptr(GHashTable) side = NULL;
	g_autoptr(GPtrArray) order = NULL;
	GowlSticker *s;
	SideRec *r;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);

	if (!split_sticker_id(sticker_id, &col, &pack, &file)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		            "`%s' is not a sticker id", sticker_id ? sticker_id : "");
		return FALSE;
	}

	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	pdir = pack_dir_locked(self, col, pack, error);
	if (pdir == NULL || (m = manifest_load(pdir, error)) == NULL)
		goto fail;
	if (manifest_find(m, file) < 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "no sticker `%s'", sticker_id);
		goto fail;
	}
	side = sidecar_read(pdir);
	r = g_hash_table_lookup(side, file);
	if (r == NULL) {
		r = g_new0(SideRec, 1);
		g_hash_table_replace(side, g_strdup(file), r);
	}
	r->favorite = favorite;
	order = sidecar_order(m);
	if (!sidecar_write(pdir, side, order, error))
		goto fail;

	/* The sidecar is not in the signature, so update the live object
	 * rather than reload. */
	s = g_hash_table_lookup(self->by_id, sticker_id);
	if (s != NULL)
		g_atomic_int_set(&s->favorite, favorite ? 1 : 0);
	g_mutex_unlock(&self->lock);
	return TRUE;

fail:
	g_mutex_unlock(&self->lock);
	return FALSE;
}

/**
 * gowl_sticker_store_move_sticker:
 * @self: a store
 * @sticker_id: the sticker
 * @collection_id: (nullable): the destination collection; %NULL for
 *   the sticker's own
 * @pack_id: (nullable): the destination pack; %NULL for its own
 * @position: its index in the destination, -1 for the end
 * @error: return location for a #GError
 *
 * Reorders a sticker within its pack (same pack), or moves it to
 * another one, file, name, tags, mood and favourite together.  Since
 * the first sticker is a pack's cover, moving one to position 0 is how
 * a cover is chosen.
 *
 * Returns: %TRUE on success
 */
gboolean
gowl_sticker_store_move_sticker(
	GowlStickerStore  *self,
	const gchar       *sticker_id,
	const gchar       *collection_id,
	const gchar       *pack_id,
	gint               position,
	GError           **error
){
	g_autofree gchar *col = NULL;
	g_autofree gchar *pack = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *sdir = NULL;
	g_autofree gchar *ddir = NULL;
	g_autoptr(GowlStickerManifest) sm = NULL;
	g_autoptr(GowlStickerManifest) dm = NULL;
	GowlStickerEntry *e;
	const gchar *dcol;
	const gchar *dpack;
	gint idx;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);

	if (!split_sticker_id(sticker_id, &col, &pack, &file)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		            "`%s' is not a sticker id", sticker_id ? sticker_id : "");
		return FALSE;
	}
	dcol = collection_id ? collection_id : col;
	dpack = pack_id ? pack_id : pack;

	g_mutex_lock(&self->lock);
	sdir = pack_dir_locked(self, col, pack, error);
	if (sdir == NULL || (sm = manifest_load(sdir, error)) == NULL)
		goto fail;
	idx = manifest_find(sm, file);
	if (idx < 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "no sticker `%s'", sticker_id);
		goto fail;
	}

	if (strcmp(dcol, col) == 0 && strcmp(dpack, pack) == 0) {
		/* Reorder in place. */
		e = g_ptr_array_steal_index(sm->entries, (guint)idx);
		if (position < 0 || (guint)position > sm->entries->len)
			position = (gint)sm->entries->len;
		g_ptr_array_insert(sm->entries, position, e);
		if (!manifest_save(sdir, sm, error))
			goto fail;
	} else {
		g_autoptr(GHashTable) sside = NULL;
		g_autoptr(GHashTable) dside = NULL;
		g_autoptr(GPtrArray) sorder = NULL;
		g_autoptr(GPtrArray) dorder = NULL;
		g_autofree gchar *stem = NULL;
		g_autofree gchar *ext = NULL;
		g_autofree gchar *dfile = NULL;
		g_autofree gchar *src = NULL;
		g_autofree gchar *dst = NULL;
		const gchar *dot;
		SideRec *r;

		ddir = pack_dir_locked(self, dcol, dpack, error);
		if (ddir == NULL || (dm = manifest_load(ddir, error)) == NULL)
			goto fail;

		/* Keep the file name unless the destination has one already;
		 * the move flattens any sub-folder. */
		stem = file_stem(file);
		dot = strrchr(file, '.');
		ext = dot ? g_strdup(dot + 1) : NULL;
		dfile = unique_child(ddir, stem, ext);
		src = g_build_filename(sdir, file, NULL);
		dst = g_build_filename(ddir, dfile, NULL);
		if (g_rename(src, dst) != 0) {
			g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
			            "cannot move %s to %s", src, dst);
			goto fail;
		}

		e = g_ptr_array_steal_index(sm->entries, (guint)idx);
		g_free(e->file);
		e->file = g_strdup(dfile);
		if (position < 0 || (guint)position > dm->entries->len)
			position = (gint)dm->entries->len;
		g_ptr_array_insert(dm->entries, position, e);

		if (!manifest_save(ddir, dm, error) || !manifest_save(sdir, sm, error)) {
			/* Put the file back; the manifests are as they were
			 * unless the second save failed, which the next load
			 * reports as a missing file rather than losing it. */
			g_rename(dst, src);
			goto fail;
		}

		/* Carry the mood and favourite across. */
		sside = sidecar_read(sdir);
		dside = sidecar_read(ddir);
		{
			gpointer old_key;
			gpointer old_val;

			if (g_hash_table_steal_extended(sside, file, &old_key, &old_val)) {
				g_free(old_key);
				r = old_val;
				g_hash_table_replace(dside, g_strdup(dfile), r);
			}
		}
		sorder = sidecar_order(sm);
		dorder = sidecar_order(dm);
		sidecar_write(sdir, sside, sorder, NULL);
		sidecar_write(ddir, dside, dorder, NULL);
	}
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return TRUE;

fail:
	g_mutex_unlock(&self->lock);
	return FALSE;
}

/**
 * gowl_sticker_store_remove_sticker:
 * @self: a store
 * @sticker_id: the sticker
 * @error: return location for a #GError
 *
 * Takes a sticker out of its pack and moves its file to the trash.
 *
 * Returns: %TRUE on success
 */
gboolean
gowl_sticker_store_remove_sticker(
	GowlStickerStore  *self,
	const gchar       *sticker_id,
	GError           **error
){
	g_autofree gchar *col = NULL;
	g_autofree gchar *pack = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *pdir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;
	gint idx;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);

	if (!split_sticker_id(sticker_id, &col, &pack, &file)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		            "`%s' is not a sticker id", sticker_id ? sticker_id : "");
		return FALSE;
	}

	g_mutex_lock(&self->lock);
	pdir = pack_dir_locked(self, col, pack, error);
	if (pdir == NULL || (m = manifest_load(pdir, error)) == NULL)
		goto fail;
	idx = manifest_find(m, file);
	if (idx < 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "no sticker `%s'", sticker_id);
		goto fail;
	}
	path = g_build_filename(pdir, file, NULL);
	if (g_file_test(path, G_FILE_TEST_EXISTS) && !trash_path(self, path, error))
		goto fail;
	g_ptr_array_remove_index(m->entries, (guint)idx);
	if (!manifest_save(pdir, m, error))
		goto fail;
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return TRUE;

fail:
	g_mutex_unlock(&self->lock);
	return FALSE;
}

/**
 * gowl_sticker_store_rename_pack:
 * @self: a store
 * @collection_id: the collection
 * @pack_id: the pack
 * @name: (nullable): a new name, %NULL to keep it
 * @author: (nullable): a new author, %NULL to keep it, "" to clear it
 * @error: return location for a #GError
 *
 * Changes the name or author in pack.json.  The folder keeps its id.
 *
 * Returns: %TRUE on success
 */
gboolean
gowl_sticker_store_rename_pack(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *pack_id,
	const gchar       *name,
	const gchar       *author,
	GError           **error
){
	g_autofree gchar *pdir = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);

	g_mutex_lock(&self->lock);
	pdir = pack_dir_locked(self, collection_id, pack_id, error);
	if (pdir == NULL || (m = manifest_load(pdir, error)) == NULL)
		goto fail;
	if (name != NULL && name[0] != '\0') {
		g_free(m->name);
		m->name = g_strdup(name);
	}
	if (author != NULL) {
		g_free(m->author);
		m->author = author[0] != '\0' ? g_strdup(author) : NULL;
	}
	if (!manifest_save(pdir, m, error))
		goto fail;
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return TRUE;

fail:
	g_mutex_unlock(&self->lock);
	return FALSE;
}

/**
 * gowl_sticker_store_move_pack:
 * @self: a store
 * @collection_id: the pack's collection
 * @pack_id: the pack
 * @dest_collection_id: the collection to move it into
 * @error: return location for a #GError
 *
 * Moves a pack folder to another collection.  Its id changes only when
 * the destination already has one by that name.
 *
 * Returns: %TRUE on success
 */
gboolean
gowl_sticker_store_move_pack(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *pack_id,
	const gchar       *dest_collection_id,
	GError           **error
){
	g_autofree gchar *pdir = NULL;
	g_autofree gchar *ddir = NULL;
	g_autofree gchar *did = NULL;
	g_autofree gchar *dest = NULL;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);

	g_mutex_lock(&self->lock);
	pdir = pack_dir_locked(self, collection_id, pack_id, error);
	if (pdir == NULL)
		goto fail;
	ddir = collection_dir_locked(self, dest_collection_id, error);
	if (ddir == NULL)
		goto fail;
	did = unique_child(ddir, pack_id, NULL);
	dest = g_build_filename(ddir, did, NULL);
	if (g_rename(pdir, dest) != 0) {
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
		            "cannot move %s to %s", pdir, dest);
		goto fail;
	}
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return TRUE;

fail:
	g_mutex_unlock(&self->lock);
	return FALSE;
}

/**
 * gowl_sticker_store_remove_pack:
 * @self: a store
 * @collection_id: the collection
 * @pack_id: the pack
 * @error: return location for a #GError
 *
 * Moves a whole pack folder to the trash.
 *
 * Returns: %TRUE on success
 */
gboolean
gowl_sticker_store_remove_pack(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *pack_id,
	GError           **error
){
	g_autofree gchar *pdir = NULL;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);

	g_mutex_lock(&self->lock);
	pdir = pack_dir_locked(self, collection_id, pack_id, error);
	if (pdir == NULL || !trash_path(self, pdir, error)) {
		g_mutex_unlock(&self->lock);
		return FALSE;
	}
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return TRUE;
}

/**
 * gowl_sticker_store_rename_collection:
 * @self: a store
 * @collection_id: the collection
 * @name: (nullable): a new display name, %NULL to keep it
 * @description: (nullable): a new description, %NULL to keep it, ""
 *   to clear it
 * @error: return location for a #GError
 *
 * Rewrites collection.yaml.  The folder keeps its id.
 *
 * Returns: %TRUE on success
 */
gboolean
gowl_sticker_store_rename_collection(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *name,
	const gchar       *description,
	GError           **error
){
	g_autofree gchar *cdir = NULL;
	GowlStickerCollection *c;
	gboolean ok;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);
	g_return_val_if_fail(collection_id != NULL, FALSE);

	g_mutex_lock(&self->lock);
	ensure_loaded_locked(self);
	cdir = collection_dir_locked(self, collection_id, error);
	c = find_collection_locked(self, collection_id);
	if (cdir == NULL || c == NULL) {
		if (cdir != NULL)
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
			            "no collection `%s'", collection_id);
		g_mutex_unlock(&self->lock);
		return FALSE;
	}
	ok = write_collection_yaml(cdir,
	                           (name != NULL && name[0] != '\0') ? name : c->name,
	                           description != NULL ? description : c->description,
	                           c->source_kind, c->source_file, c->imported,
	                           error);
	if (ok)
		reload_locked(self);
	g_mutex_unlock(&self->lock);
	return ok;
}

/**
 * gowl_sticker_store_remove_collection:
 * @self: a store
 * @collection_id: the collection
 * @error: return location for a #GError
 *
 * Moves a whole collection folder to the trash.
 *
 * Returns: %TRUE on success
 */
gboolean
gowl_sticker_store_remove_collection(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	GError           **error
){
	g_autofree gchar *cdir = NULL;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), FALSE);
	g_return_val_if_fail(collection_id != NULL, FALSE);

	g_mutex_lock(&self->lock);
	cdir = collection_dir_locked(self, collection_id, error);
	if (cdir == NULL || !trash_path(self, cdir, error)) {
		g_mutex_unlock(&self->lock);
		return FALSE;
	}
	reload_locked(self);
	g_mutex_unlock(&self->lock);
	return TRUE;
}

/**
 * gowl_sticker_store_write_pack_sidecar:
 * @self: a store
 * @pack_dir: a pack folder (typically one being imported)
 * @entries: (element-type GowlStickerEntry): the pack's entries, with
 *   whatever of mood, sha256, mime and size the importer knows
 * @error: return location for a #GError
 *
 * Writes pack.gowl.yaml for a pack that does not yet have one: the
 * importer uses it to keep an export's moods, which pack.json has no
 * place for.  An entry whose hash and type are known is recorded with
 * its file's current size and mtime, so the first load trusts it; one
 * without them is read once on that load.
 *
 * Returns: %TRUE on success
 */
gboolean
gowl_sticker_store_write_pack_sidecar(
	GowlStickerStore  *self,
	const gchar       *pack_dir,
	GPtrArray         *entries,
	GError           **error
){
	g_autoptr(GHashTable) side = NULL;
	g_autoptr(GPtrArray) order = NULL;
	guint i;

	g_return_val_if_fail(pack_dir != NULL, FALSE);
	g_return_val_if_fail(entries != NULL, FALSE);

	side = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                             (GDestroyNotify)side_rec_free);
	order = g_ptr_array_new();
	for (i = 0; i < entries->len; i++) {
		GowlStickerEntry *e;
		SideRec *r;

		e = g_ptr_array_index(entries, i);
		if (e->file == NULL)
			continue;
		r = g_new0(SideRec, 1);
		r->sha256 = g_strdup(e->sha256);
		r->mime = g_strdup(e->mime);
		r->width = e->width;
		r->height = e->height;
		r->mood = g_strdup(e->mood);
		/* With the hash and type known, record the file's size and
		 * mtime too, so the first load trusts the cache instead of
		 * reading every image again -- on the compositor's thread,
		 * when it is the menu that loads first. */
		if (e->sha256 != NULL && e->mime != NULL) {
			g_autofree gchar *path = g_build_filename(pack_dir, e->file, NULL);
			gint64 mt;
			guint64 sz;

			if (file_mtime_ns(path, &mt, &sz)) {
				r->mtime = mt;
				r->bytes = sz;
			}
		}
		g_hash_table_replace(side, g_strdup(e->file), r);
		g_ptr_array_add(order, e->file);
	}
	return sidecar_write(pack_dir, side, order, error);
}

/* ------------------------------------------------------------------ */
/* Thumbnails                                                         */
/* ------------------------------------------------------------------ */

/**
 * gowl_sticker_store_thumbnail:
 * @self: a store
 * @sticker: a sticker
 * @size: the thumbnail's long side in pixels
 * @error: return location for a #GError
 *
 * A PNG of @sticker no larger than @size on either side (the first
 * frame of an animation), cached by the image's hash so it survives a
 * rename or a move.  Decoding is slow, so call this off the
 * compositor's thread -- the menu does, in its icon worker.
 *
 * Returns: (transfer full) (nullable): the thumbnail's path
 */
gchar *
gowl_sticker_store_thumbnail(
	GowlStickerStore  *self,
	GowlSticker       *sticker,
	guint              size,
	GError           **error
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *tmp = NULL;
	g_autoptr(GdkPixbuf) pix = NULL;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);
	g_return_val_if_fail(GOWL_IS_STICKER(sticker), NULL);
	g_return_val_if_fail(size > 0 && size <= 2048, NULL);

	dir = g_build_filename(self->cache_dir, "thumbs", NULL);
	name = g_strdup_printf("%s-%u.png", sticker->sha256, size);
	path = g_build_filename(dir, name, NULL);
	if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return g_steal_pointer(&path);

	/* A still PNG that is small enough is its own thumbnail. */
	if (g_strcmp0(sticker->mime, "image/png") == 0 && !sticker->animated &&
	    sticker->width > 0 && sticker->width <= size &&
	    sticker->height > 0 && sticker->height <= size)
		return g_strdup(sticker->path);

	pix = gdk_pixbuf_new_from_file_at_scale(sticker->path, (gint)size,
	                                        (gint)size, TRUE, error);
	if (pix == NULL)
		return NULL;
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
		            "%s: cannot create", dir);
		return NULL;
	}
	/* Write then rename, so a reader never sees half a PNG. */
	tmp = g_strdup_printf("%s.%d.tmp", path, (gint)getpid());
	if (!gdk_pixbuf_save(pix, tmp, "png", error, NULL)) {
		g_unlink(tmp);
		return NULL;
	}
	if (g_rename(tmp, path) != 0) {
		g_unlink(tmp);
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
		            "%s: cannot write", path);
		return NULL;
	}
	return g_steal_pointer(&path);
}

/**
 * gowl_sticker_store_png_twin:
 * @self: a store
 * @sticker: a sticker
 * @error: return location for a #GError
 *
 * A full-size PNG of @sticker (its first frame, for an animation),
 * cached by hash.  Pasting offers it beside the sticker's own bytes,
 * because many applications accept an image only as PNG.  A sticker
 * that is already a still PNG is its own twin.  Decodes; call it off
 * the compositor's thread.
 *
 * Returns: (transfer full) (nullable): the PNG's path
 */
gchar *
gowl_sticker_store_png_twin(
	GowlStickerStore  *self,
	GowlSticker       *sticker,
	GError           **error
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *png = NULL;
	gsize png_len = 0;
	g_autoptr(GdkPixbuf) pix = NULL;

	g_return_val_if_fail(GOWL_IS_STICKER_STORE(self), NULL);
	g_return_val_if_fail(GOWL_IS_STICKER(sticker), NULL);

	if (g_strcmp0(sticker->mime, "image/png") == 0 && !sticker->animated)
		return g_strdup(sticker->path);

	dir = g_build_filename(self->cache_dir, "png", NULL);
	name = g_strdup_printf("%s.png", sticker->sha256);
	path = g_build_filename(dir, name, NULL);
	if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return g_steal_pointer(&path);

	pix = gdk_pixbuf_new_from_file(sticker->path, error);
	if (pix == NULL)
		return NULL;
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
		            "%s: cannot create", dir);
		return NULL;
	}
	/* Encoded in memory, then written through a temporary file with a
	 * name of its own (mkstemp) and renamed over: two paste workers
	 * making the same twin at once each write their own file, and the
	 * rename leaves one whole PNG either way.  The temporary name was
	 * PATH.PID.tmp, the same for every thread of the process, so two
	 * workers wrote into one file, and the cache kept the interleaved
	 * result -- a broken twin for that sticker for good. */
	if (!gdk_pixbuf_save_to_buffer(pix, &png, &png_len, "png", error, NULL))
		return NULL;
	if (!g_file_set_contents_full(path, png, (gssize)png_len,
	                              G_FILE_SET_CONTENTS_CONSISTENT, 0644,
	                              error))
		return NULL;
	return g_steal_pointer(&path);
}
