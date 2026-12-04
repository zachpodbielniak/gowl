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
 * gowl-sticker-manifest.c - libresticker manifests, read and written.
 *
 * The readers are strict in the same places libresticker is strict,
 * because a pack gowl accepts and the app refuses (or the reverse)
 * would make the two disagree about what a valid pack is: a pack needs
 * a name and at least one sticker, a sticker needs a file, and no path
 * may be absolute or climb with `..'.  Every error names the field.
 */

#include "gowl-sticker-manifest.h"

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Entries and manifests                                              */
/* ------------------------------------------------------------------ */

/**
 * gowl_sticker_entry_new:
 * @file: (nullable): the image path
 *
 * Returns: (transfer full): an empty entry for @file
 */
GowlStickerEntry *
gowl_sticker_entry_new(
	const gchar *file
){
	GowlStickerEntry *entry;

	entry = g_new0(GowlStickerEntry, 1);
	entry->file = g_strdup(file);
	return entry;
}

/**
 * gowl_sticker_entry_copy:
 * @entry: an entry
 *
 * Returns: (transfer full): a deep copy of @entry
 */
GowlStickerEntry *
gowl_sticker_entry_copy(
	const GowlStickerEntry *entry
){
	GowlStickerEntry *copy;

	g_return_val_if_fail(entry != NULL, NULL);

	copy = gowl_sticker_entry_new(entry->file);
	copy->key = g_strdup(entry->key);
	copy->name = g_strdup(entry->name);
	copy->tags = g_strdupv(entry->tags);
	copy->mood = g_strdup(entry->mood);
	copy->sha256 = g_strdup(entry->sha256);
	copy->mime = g_strdup(entry->mime);
	copy->width = entry->width;
	copy->height = entry->height;
	copy->size = entry->size;
	return copy;
}

/**
 * gowl_sticker_entry_free:
 * @entry: (nullable): an entry
 *
 * Frees @entry and its strings.
 */
void
gowl_sticker_entry_free(
	GowlStickerEntry *entry
){
	if (entry == NULL)
		return;
	g_free(entry->file);
	g_free(entry->key);
	g_free(entry->name);
	g_strfreev(entry->tags);
	g_free(entry->mood);
	g_free(entry->sha256);
	g_free(entry->mime);
	g_free(entry);
}

/**
 * gowl_sticker_manifest_new:
 * @name: (nullable): the pack's name
 *
 * Returns: (transfer full): a manifest with no entries
 */
GowlStickerManifest *
gowl_sticker_manifest_new(
	const gchar *name
){
	GowlStickerManifest *m;

	m = g_new0(GowlStickerManifest, 1);
	m->name = g_strdup(name);
	m->entries = g_ptr_array_new_with_free_func(
		(GDestroyNotify)gowl_sticker_entry_free);
	return m;
}

/**
 * gowl_sticker_manifest_free:
 * @manifest: (nullable): a manifest
 *
 * Frees @manifest and its entries.
 */
void
gowl_sticker_manifest_free(
	GowlStickerManifest *manifest
){
	if (manifest == NULL)
		return;
	g_free(manifest->id);
	g_free(manifest->name);
	g_free(manifest->author);
	g_ptr_array_unref(manifest->entries);
	g_free(manifest);
}

/* ------------------------------------------------------------------ */
/* Paths and ids                                                      */
/* ------------------------------------------------------------------ */

/**
 * gowl_sticker_path_is_safe:
 * @path: a path from a manifest or an archive
 *
 * libresticker's rule, applied to every path gowl reads out of a pack:
 * relative, no `..' component, no backslash (a Windows separator that
 * would be a `..' on another reader), no empty component.
 *
 * Returns: %TRUE when @path may be joined under a pack folder
 */
gboolean
gowl_sticker_path_is_safe(
	const gchar *path
){
	g_auto(GStrv) parts = NULL;
	guint i;

	if (path == NULL || path[0] == '\0' || path[0] == '/')
		return FALSE;
	if (strchr(path, '\\') != NULL || strlen(path) > 1024)
		return FALSE;

	parts = g_strsplit(path, "/", -1);
	for (i = 0; parts[i] != NULL; i++) {
		/* A trailing slash leaves one empty last part; that is a
		 * folder, not a file, and is refused like any empty part. */
		if (parts[i][0] == '\0' || strcmp(parts[i], "..") == 0)
			return FALSE;
	}
	return TRUE;
}

/**
 * gowl_sticker_slugify:
 * @text: (nullable): a name
 *
 * Folds @text to libresticker's id alphabet: lower-case `a-z', `0-9'
 * and `-', runs of anything else collapsed to one `-', no leading or
 * trailing `-'.  Non-ASCII letters are transliterated where GLib can.
 *
 * Returns: (transfer full): the id; "pack" when nothing survives
 */
gchar *
gowl_sticker_slugify(
	const gchar *text
){
	g_autofree gchar *ascii = NULL;
	GString *out;
	gboolean dash;
	const gchar *p;

	if (text == NULL)
		return g_strdup("pack");

	ascii = g_str_to_ascii(text, NULL);
	out = g_string_new(NULL);
	dash = FALSE;
	for (p = ascii; *p != '\0'; p++) {
		gchar c;

		c = g_ascii_tolower(*p);
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
			if (dash && out->len > 0)
				g_string_append_c(out, '-');
			g_string_append_c(out, c);
			dash = FALSE;
		} else {
			dash = TRUE;
		}
	}
	if (out->len == 0)
		g_string_append(out, "pack");
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------ */
/* Reading                                                            */
/* ------------------------------------------------------------------ */

/*
 * parse_root:
 *
 * Parses @json and returns its root object, or sets @error.  The
 * parser is returned too, since it owns the tree.
 */
static JsonObject *
parse_root(
	const gchar  *json,
	gssize        len,
	JsonParser  **parser_out,
	GError      **error
){
	JsonParser *parser;
	JsonNode *root;

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json, len, error)) {
		g_object_unref(parser);
		return NULL;
	}
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "manifest is not a JSON object");
		g_object_unref(parser);
		return NULL;
	}
	*parser_out = parser;
	return json_node_get_object(root);
}

/*
 * get_string:
 *
 * A member as a string, or %NULL when absent, null or not a string.
 */
static const gchar *
get_string(
	JsonObject  *obj,
	const gchar *member
){
	JsonNode *node;

	node = json_object_get_member(obj, member);
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/*
 * get_tags:
 *
 * A JSON array of strings as a NULL-terminated vector; non-strings are
 * skipped.  %NULL when the member is absent or empty.
 */
static gchar **
get_tags(
	JsonObject  *obj,
	const gchar *member
){
	JsonNode *node;
	JsonArray *arr;
	GPtrArray *out;
	guint i;

	node = json_object_get_member(obj, member);
	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return NULL;
	arr = json_node_get_array(node);
	out = g_ptr_array_new();
	for (i = 0; i < json_array_get_length(arr); i++) {
		JsonNode *el;

		el = json_array_get_element(arr, i);
		if (JSON_NODE_HOLDS_VALUE(el) &&
		    json_node_get_value_type(el) == G_TYPE_STRING &&
		    json_node_get_string(el)[0] != '\0')
			g_ptr_array_add(out, g_strdup(json_node_get_string(el)));
	}
	if (out->len == 0) {
		g_ptr_array_free(out, TRUE);
		return NULL;
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/*
 * parse_sticker_list:
 *
 * The `stickers' array shared by PACK and EXPORT.  @where names the
 * pack in error messages; @require_nonempty is TRUE for PACK, where an
 * empty pack is an error, and FALSE for EXPORT, where it is allowed.
 */
static gboolean
parse_sticker_list(
	JsonObject           *pack,
	GowlStickerManifest  *m,
	const gchar          *where,
	gboolean              require_nonempty,
	GError              **error
){
	JsonNode *node;
	JsonArray *arr;
	guint i;

	node = json_object_get_member(pack, "stickers");
	if (node == NULL || JSON_NODE_HOLDS_NULL(node)) {
		if (require_nonempty) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "%s: no `stickers'", where);
			return FALSE;
		}
		return TRUE;
	}
	if (!JSON_NODE_HOLDS_ARRAY(node)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s: `stickers' is not a list", where);
		return FALSE;
	}
	arr = json_node_get_array(node);
	if (require_nonempty && json_array_get_length(arr) == 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "%s: `stickers' is empty", where);
		return FALSE;
	}

	for (i = 0; i < json_array_get_length(arr); i++) {
		JsonNode *el;
		JsonObject *s;
		const gchar *file;
		GowlStickerEntry *e;

		el = json_array_get_element(arr, i);
		if (!JSON_NODE_HOLDS_OBJECT(el)) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "%s: sticker %u is not an object", where, i + 1);
			return FALSE;
		}
		s = json_node_get_object(el);
		file = get_string(s, "file");
		if (file == NULL || file[0] == '\0') {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "%s: sticker %u has no `file'", where, i + 1);
			return FALSE;
		}
		if (!gowl_sticker_path_is_safe(file)) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "%s: sticker %u: unsafe path `%s'",
			            where, i + 1, file);
			return FALSE;
		}
		e = gowl_sticker_entry_new(file);
		e->name = g_strdup(get_string(s, "name"));
		e->tags = get_tags(s, "tags");
		e->mood = g_strdup(get_string(s, "mood"));
		e->sha256 = g_ascii_strdown(get_string(s, "sha256") ?
		                            get_string(s, "sha256") : "", -1);
		if (e->sha256[0] == '\0')
			g_clear_pointer(&e->sha256, g_free);
		g_ptr_array_add(m->entries, e);
	}
	return TRUE;
}

/**
 * gowl_sticker_manifest_detect:
 * @json: a JSON document
 * @len: its length, or -1 when NUL-terminated
 *
 * Tells the three manifests apart by shape, not by file name: an
 * export has `format' = "libresticker-stickers", an MSC2545 pack has an
 * `images' object, and a libresticker pack has a `stickers' list.
 *
 * Returns: which manifest @json is
 */
GowlStickerManifestKind
gowl_sticker_manifest_detect(
	const gchar *json,
	gssize       len
){
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *root;
	JsonNode *node;
	const gchar *format;

	root = parse_root(json, len, &parser, NULL);
	if (root == NULL)
		return GOWL_STICKER_MANIFEST_UNKNOWN;

	format = get_string(root, "format");
	if (format != NULL && strcmp(format, GOWL_STICKER_EXPORT_FORMAT) == 0)
		return GOWL_STICKER_MANIFEST_EXPORT;

	node = json_object_get_member(root, "images");
	if (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
		return GOWL_STICKER_MANIFEST_MATRIX;

	node = json_object_get_member(root, "stickers");
	if (node != NULL && JSON_NODE_HOLDS_ARRAY(node))
		return GOWL_STICKER_MANIFEST_PACK;

	return GOWL_STICKER_MANIFEST_UNKNOWN;
}

/**
 * gowl_sticker_manifest_parse_pack:
 * @json: a libresticker `pack.json'
 * @len: its length, or -1 when NUL-terminated
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the pack, or %NULL on @error
 */
GowlStickerManifest *
gowl_sticker_manifest_parse_pack(
	const gchar  *json,
	gssize        len,
	GError      **error
){
	return gowl_sticker_manifest_parse_pack_full(json, len, FALSE, error);
}

/**
 * gowl_sticker_manifest_parse_pack_full:
 * @json: a libresticker `pack.json'
 * @len: its length, or -1 when NUL-terminated
 * @allow_empty: accept a pack with no stickers
 * @error: return location for a #GError
 *
 * As gowl_sticker_manifest_parse_pack(), except that @allow_empty lets
 * a pack with an empty `stickers' list through.  The store needs that:
 * a pack you have just created has no stickers yet.  The archive
 * importer and exporter never pass it, so what crosses to or from
 * libresticker obeys the app's rule.
 *
 * Returns: (transfer full) (nullable): the pack, or %NULL on @error
 */
GowlStickerManifest *
gowl_sticker_manifest_parse_pack_full(
	const gchar  *json,
	gssize        len,
	gboolean      allow_empty,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;
	JsonObject *root;
	const gchar *name;

	root = parse_root(json, len, &parser, error);
	if (root == NULL)
		return NULL;

	name = get_string(root, "name");
	if (name == NULL || name[0] == '\0') {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "pack.json: no `name'");
		return NULL;
	}
	m = gowl_sticker_manifest_new(name);
	m->author = g_strdup(get_string(root, "author"));
	m->id = g_strdup(get_string(root, "id"));
	if (!parse_sticker_list(root, m, "pack.json", !allow_empty, error))
		return NULL;
	return g_steal_pointer(&m);
}

/**
 * gowl_sticker_manifest_parse_export:
 * @json: a `libresticker-stickers.json'
 * @len: its length, or -1 when NUL-terminated
 * @error: return location for a #GError
 *
 * Every pack in a libresticker export.  Entry files are relative to the
 * archive root, as the manifest gives them.
 *
 * Returns: (transfer full) (element-type GowlStickerManifest) (nullable):
 *   the packs, or %NULL on @error
 */
GPtrArray *
gowl_sticker_manifest_parse_export(
	const gchar  *json,
	gssize        len,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GPtrArray) out = NULL;
	JsonObject *root;
	JsonNode *node;
	JsonArray *packs;
	const gchar *format;
	gint64 version;
	guint i;

	root = parse_root(json, len, &parser, error);
	if (root == NULL)
		return NULL;

	format = get_string(root, "format");
	if (format == NULL || strcmp(format, GOWL_STICKER_EXPORT_FORMAT) != 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "export: `format' is not \"%s\"",
		            GOWL_STICKER_EXPORT_FORMAT);
		return NULL;
	}
	version = json_object_has_member(root, "version")
		? json_object_get_int_member(root, "version") : 0;
	if (version != GOWL_STICKER_EXPORT_VERSION) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
		            "export: version %" G_GINT64_FORMAT
		            " (gowl reads version %d)",
		            version, GOWL_STICKER_EXPORT_VERSION);
		return NULL;
	}

	node = json_object_get_member(root, "packs");
	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "export: no `packs' list");
		return NULL;
	}
	packs = json_node_get_array(node);
	out = g_ptr_array_new_with_free_func(
		(GDestroyNotify)gowl_sticker_manifest_free);

	for (i = 0; i < json_array_get_length(packs); i++) {
		JsonNode *el;
		JsonObject *p;
		const gchar *name;
		g_autofree gchar *where = NULL;
		g_autoptr(GowlStickerManifest) m = NULL;

		el = json_array_get_element(packs, i);
		where = g_strdup_printf("export: pack %u", i + 1);
		if (!JSON_NODE_HOLDS_OBJECT(el)) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "%s is not an object", where);
			return NULL;
		}
		p = json_node_get_object(el);
		name = get_string(p, "name");
		if (name == NULL || name[0] == '\0') {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "%s has no `name'", where);
			return NULL;
		}
		m = gowl_sticker_manifest_new(name);
		m->author = g_strdup(get_string(p, "author"));
		/* An export id may be a number (the app's row id). */
		if (json_object_has_member(p, "id")) {
			JsonNode *idn;

			idn = json_object_get_member(p, "id");
			if (JSON_NODE_HOLDS_VALUE(idn) &&
			    json_node_get_value_type(idn) == G_TYPE_STRING)
				m->id = g_strdup(json_node_get_string(idn));
			else if (JSON_NODE_HOLDS_VALUE(idn) &&
			         json_node_get_value_type(idn) == G_TYPE_INT64)
				m->id = g_strdup_printf("%" G_GINT64_FORMAT,
				                        json_node_get_int(idn));
		}
		if (!parse_sticker_list(p, m, where, FALSE, error))
			return NULL;
		g_ptr_array_add(out, g_steal_pointer(&m));
	}
	return g_steal_pointer(&out);
}

/**
 * gowl_sticker_matrix_split_body:
 * @body: an MSC2545 `body', e.g. "Objection (objection, point)"
 * @name: (out) (transfer full): the name before the parentheses
 * @tags: (out) (transfer full) (array zero-terminated=1) (nullable):
 *   the comma-separated words inside them, or %NULL
 *
 * libresticker writes a sticker's tags into the Matrix `body' because
 * MSC2545 has no tags field.  This undoes it.  A body with no trailing
 * parenthesised list is all name.
 */
void
gowl_sticker_matrix_split_body(
	const gchar  *body,
	gchar       **name,
	gchar      ***tags
){
	const gchar *open;
	gsize blen;

	*name = NULL;
	*tags = NULL;
	if (body == NULL)
		return;

	blen = strlen(body);
	open = strrchr(body, '(');
	if (open == NULL || blen == 0 || body[blen - 1] != ')' || open == body) {
		*name = g_strstrip(g_strdup(body));
		return;
	}

	*name = g_strstrip(g_strndup(body, (gsize)(open - body)));
	{
		g_autofree gchar *inner = NULL;
		g_auto(GStrv) parts = NULL;
		GPtrArray *out;
		guint i;

		inner = g_strndup(open + 1, (gsize)(body + blen - 1 - (open + 1)));
		parts = g_strsplit(inner, ",", -1);
		out = g_ptr_array_new();
		for (i = 0; parts[i] != NULL; i++) {
			g_strstrip(parts[i]);
			if (parts[i][0] != '\0')
				g_ptr_array_add(out, g_strdup(parts[i]));
		}
		if (out->len == 0) {
			g_ptr_array_free(out, TRUE);
		} else {
			g_ptr_array_add(out, NULL);
			*tags = (gchar **)g_ptr_array_free(out, FALSE);
		}
	}
}

/**
 * gowl_sticker_manifest_parse_matrix:
 * @json: an MSC2545 image pack
 * @len: its length, or -1 when NUL-terminated
 * @error: return location for a #GError
 *
 * Reads an MSC2545 pack such as libresticker's `*-matrix.zip' files
 * carry.  An image's file is its `org.libresticker.file' when present;
 * otherwise @file is %NULL and @key (the shortcode) is what the
 * importer matches against the archive's file names.
 *
 * Returns: (transfer full) (nullable): the pack, or %NULL on @error
 */
GowlStickerManifest *
gowl_sticker_manifest_parse_matrix(
	const gchar  *json,
	gssize        len,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GowlStickerManifest) m = NULL;
	JsonObject *root;
	JsonObject *pack;
	JsonObject *images;
	JsonNode *node;
	GList *members;
	GList *l;
	const gchar *name;

	root = parse_root(json, len, &parser, error);
	if (root == NULL)
		return NULL;

	node = json_object_get_member(root, "images");
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "matrix pack: no `images' object");
		return NULL;
	}
	images = json_node_get_object(node);

	pack = NULL;
	node = json_object_get_member(root, "pack");
	if (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
		pack = json_node_get_object(node);
	name = pack != NULL ? get_string(pack, "display_name") : NULL;

	m = gowl_sticker_manifest_new(name);
	if (pack != NULL)
		m->author = g_strdup(get_string(pack, "attribution"));

	/* json-glib returns members in document order. */
	members = json_object_get_members(images);
	if (members == NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "matrix pack: `images' is empty");
		return NULL;
	}
	for (l = members; l != NULL; l = l->next) {
		const gchar *key;
		JsonNode *in;
		JsonObject *img;
		const gchar *file;
		const gchar *s;
		GowlStickerEntry *e;

		key = l->data;
		in = json_object_get_member(images, key);
		if (!JSON_NODE_HOLDS_OBJECT(in))
			continue;
		img = json_node_get_object(in);

		/* A shortcode that would be a path is refused like one. */
		if (!gowl_sticker_path_is_safe(key) || strchr(key, '/') != NULL) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "matrix pack: unsafe shortcode `%s'", key);
			g_list_free(members);
			return NULL;
		}

		file = get_string(img, "org.libresticker.file");
		if (file != NULL && !gowl_sticker_path_is_safe(file)) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "matrix pack: `%s': unsafe path `%s'", key, file);
			g_list_free(members);
			return NULL;
		}

		e = gowl_sticker_entry_new(file);
		e->key = g_strdup(key);
		gowl_sticker_matrix_split_body(get_string(img, "body"),
		                               &e->name, &e->tags);
		s = get_string(img, "org.libresticker.sha256");
		if (s != NULL)
			e->sha256 = g_ascii_strdown(s, -1);

		/* The pack id comes from the first image that names it. */
		s = get_string(img, "org.libresticker.pack");
		if (m->id == NULL && s != NULL)
			m->id = g_strdup(s);

		node = json_object_get_member(img, "info");
		if (node != NULL && JSON_NODE_HOLDS_OBJECT(node)) {
			JsonObject *info;

			info = json_node_get_object(node);
			e->mime = g_strdup(get_string(info, "mimetype"));
			if (json_object_has_member(info, "w"))
				e->width = (guint)json_object_get_int_member(info, "w");
			if (json_object_has_member(info, "h"))
				e->height = (guint)json_object_get_int_member(info, "h");
			if (json_object_has_member(info, "size"))
				e->size = (guint64)json_object_get_int_member(info, "size");
		}
		g_ptr_array_add(m->entries, e);
	}
	g_list_free(members);

	if (m->entries->len == 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "matrix pack: no images");
		return NULL;
	}
	if (m->name == NULL || m->name[0] == '\0') {
		g_free(m->name);
		m->name = g_strdup(m->id != NULL ? m->id : "Matrix pack");
	}
	return g_steal_pointer(&m);
}

/* ------------------------------------------------------------------ */
/* Writing                                                            */
/* ------------------------------------------------------------------ */

/*
 * to_text:
 *
 * Pretty JSON with two-space indent, the way libresticker writes it.
 */
static gchar *
to_text(
	JsonBuilder *builder
){
	g_autoptr(JsonGenerator) gen = NULL;
	g_autoptr(JsonNode) root = NULL;

	root = json_builder_get_root(builder);
	gen = json_generator_new();
	json_generator_set_pretty(gen, TRUE);
	json_generator_set_indent(gen, 2);
	json_generator_set_root(gen, root);
	return json_generator_to_data(gen, NULL);
}

/*
 * add_tags:
 *
 * Adds `tags' as a list when @tags has any.
 */
static void
add_tags(
	JsonBuilder  *b,
	gchar       **tags
){
	guint i;

	if (tags == NULL || tags[0] == NULL)
		return;
	json_builder_set_member_name(b, "tags");
	json_builder_begin_array(b);
	for (i = 0; tags[i] != NULL; i++)
		json_builder_add_string_value(b, tags[i]);
	json_builder_end_array(b);
}

/**
 * gowl_sticker_manifest_to_pack_json:
 * @manifest: a pack
 *
 * Writes @manifest as a libresticker `pack.json'.  Only the fields the
 * format defines are written, so the app reads the result as it would
 * one of its own.
 *
 * Returns: (transfer full): the JSON text
 */
gchar *
gowl_sticker_manifest_to_pack_json(
	const GowlStickerManifest *manifest
){
	g_autoptr(JsonBuilder) b = NULL;
	guint i;

	g_return_val_if_fail(manifest != NULL, NULL);

	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, manifest->name ? manifest->name : "");
	if (manifest->author != NULL && manifest->author[0] != '\0') {
		json_builder_set_member_name(b, "author");
		json_builder_add_string_value(b, manifest->author);
	}
	json_builder_set_member_name(b, "stickers");
	json_builder_begin_array(b);
	for (i = 0; i < manifest->entries->len; i++) {
		GowlStickerEntry *e;

		e = g_ptr_array_index(manifest->entries, i);
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "file");
		json_builder_add_string_value(b, e->file ? e->file : "");
		if (e->name != NULL) {
			json_builder_set_member_name(b, "name");
			json_builder_add_string_value(b, e->name);
		}
		add_tags(b, e->tags);
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_end_object(b);
	return to_text(b);
}

/**
 * gowl_sticker_manifest_to_export_json:
 * @manifests: (element-type GowlStickerManifest): packs whose entry
 *   files are already their paths in the archive
 * @app: (nullable): the writer, for the `app' field
 *
 * Writes a libresticker export manifest, version 1.
 *
 * Returns: (transfer full): the JSON text
 */
gchar *
gowl_sticker_manifest_to_export_json(
	GPtrArray   *manifests,
	const gchar *app
){
	g_autoptr(JsonBuilder) b = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *created = NULL;
	guint i;
	guint j;

	g_return_val_if_fail(manifests != NULL, NULL);

	now = g_date_time_new_now_utc();
	created = g_date_time_format_iso8601(now);

	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "format");
	json_builder_add_string_value(b, GOWL_STICKER_EXPORT_FORMAT);
	json_builder_set_member_name(b, "version");
	json_builder_add_int_value(b, GOWL_STICKER_EXPORT_VERSION);
	if (app != NULL) {
		json_builder_set_member_name(b, "app");
		json_builder_add_string_value(b, app);
	}
	json_builder_set_member_name(b, "created");
	json_builder_add_string_value(b, created);
	json_builder_set_member_name(b, "packs");
	json_builder_begin_array(b);
	for (i = 0; i < manifests->len; i++) {
		GowlStickerManifest *m;

		m = g_ptr_array_index(manifests, i);
		json_builder_begin_object(b);
		if (m->id != NULL) {
			json_builder_set_member_name(b, "id");
			json_builder_add_string_value(b, m->id);
		}
		json_builder_set_member_name(b, "name");
		json_builder_add_string_value(b, m->name ? m->name : "");
		if (m->author != NULL) {
			json_builder_set_member_name(b, "author");
			json_builder_add_string_value(b, m->author);
		}
		json_builder_set_member_name(b, "stickers");
		json_builder_begin_array(b);
		for (j = 0; j < m->entries->len; j++) {
			GowlStickerEntry *e;

			e = g_ptr_array_index(m->entries, j);
			json_builder_begin_object(b);
			json_builder_set_member_name(b, "file");
			json_builder_add_string_value(b, e->file ? e->file : "");
			if (e->name != NULL) {
				json_builder_set_member_name(b, "name");
				json_builder_add_string_value(b, e->name);
			}
			add_tags(b, e->tags);
			if (e->mood != NULL) {
				json_builder_set_member_name(b, "mood");
				json_builder_add_string_value(b, e->mood);
			}
			if (e->sha256 != NULL) {
				json_builder_set_member_name(b, "sha256");
				json_builder_add_string_value(b, e->sha256);
			}
			json_builder_end_object(b);
		}
		json_builder_end_array(b);
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_end_object(b);
	return to_text(b);
}

/**
 * gowl_sticker_manifest_to_matrix_json:
 * @manifest: a pack whose entry files are their paths in the archive
 * @pack_id: the shortcode prefix
 *
 * Writes an MSC2545 image pack the way libresticker's
 * `matrix-pack-export' does: `url' left empty for the importer to
 * fill, tags folded into `body', and the `org.libresticker.*' keys that
 * let either side's importer find the file again.
 *
 * Returns: (transfer full): the JSON text
 */
gchar *
gowl_sticker_manifest_to_matrix_json(
	const GowlStickerManifest *manifest,
	const gchar               *pack_id
){
	g_autoptr(JsonBuilder) b = NULL;
	g_autoptr(GHashTable) used = NULL;
	guint i;

	g_return_val_if_fail(manifest != NULL, NULL);
	g_return_val_if_fail(pack_id != NULL, NULL);

	used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "pack");
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "display_name");
	json_builder_add_string_value(b, manifest->name ? manifest->name : pack_id);
	json_builder_set_member_name(b, "avatar_url");
	json_builder_add_string_value(b, "");
	if (manifest->author != NULL) {
		json_builder_set_member_name(b, "attribution");
		json_builder_add_string_value(b, manifest->author);
	}
	json_builder_set_member_name(b, "usage");
	json_builder_begin_array(b);
	json_builder_add_string_value(b, "sticker");
	json_builder_end_array(b);
	json_builder_end_object(b);

	json_builder_set_member_name(b, "images");
	json_builder_begin_object(b);
	for (i = 0; i < manifest->entries->len; i++) {
		GowlStickerEntry *e;
		g_autofree gchar *base = NULL;
		g_autofree gchar *stem = NULL;
		g_autofree gchar *code = NULL;
		GString *body;
		guint n;

		e = g_ptr_array_index(manifest->entries, i);

		/* Shortcode: pack id, then the sticker's name, unique. */
		if (e->name != NULL) {
			stem = gowl_sticker_slugify(e->name);
		} else {
			gchar *dot;

			base = g_path_get_basename(e->file ? e->file : "sticker");
			dot = strrchr(base, '.');
			if (dot != NULL)
				*dot = '\0';
			stem = gowl_sticker_slugify(base);
		}
		code = g_strdup_printf("%s-%s", pack_id, stem);
		for (n = 2; g_hash_table_contains(used, code); n++) {
			g_free(code);
			code = g_strdup_printf("%s-%s-%u", pack_id, stem, n);
		}
		g_hash_table_add(used, g_strdup(code));

		body = g_string_new(e->name ? e->name : stem);
		if (e->tags != NULL && e->tags[0] != NULL) {
			g_autofree gchar *joined = NULL;

			joined = g_strjoinv(", ", e->tags);
			g_string_append_printf(body, " (%s)", joined);
		}

		json_builder_set_member_name(b, code);
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "url");
		json_builder_add_string_value(b, "");
		json_builder_set_member_name(b, "body");
		json_builder_add_string_value(b, body->str);
		g_string_free(body, TRUE);
		json_builder_set_member_name(b, "info");
		json_builder_begin_object(b);
		if (e->width > 0) {
			json_builder_set_member_name(b, "w");
			json_builder_add_int_value(b, e->width);
		}
		if (e->height > 0) {
			json_builder_set_member_name(b, "h");
			json_builder_add_int_value(b, e->height);
		}
		if (e->mime != NULL) {
			json_builder_set_member_name(b, "mimetype");
			json_builder_add_string_value(b, e->mime);
		}
		if (e->size > 0) {
			json_builder_set_member_name(b, "size");
			json_builder_add_int_value(b, (gint64)e->size);
		}
		json_builder_end_object(b);
		json_builder_set_member_name(b, "usage");
		json_builder_begin_array(b);
		json_builder_add_string_value(b, "sticker");
		json_builder_end_array(b);
		json_builder_set_member_name(b, "org.libresticker.pack");
		json_builder_add_string_value(b, pack_id);
		if (e->file != NULL) {
			json_builder_set_member_name(b, "org.libresticker.file");
			json_builder_add_string_value(b, e->file);
		}
		if (e->sha256 != NULL) {
			json_builder_set_member_name(b, "org.libresticker.sha256");
			json_builder_add_string_value(b, e->sha256);
		}
		json_builder_end_object(b);
	}
	json_builder_end_object(b);
	json_builder_end_object(b);
	return to_text(b);
}
