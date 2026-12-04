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
 * gowl-sticker-manifest.h - libresticker's three manifests, read and written.
 *
 * libresticker (an Android sticker keyboard) moves packs around in
 * three shapes of zip, and gowl reads and writes all three:
 *
 *   PACK    `pack.json' at the top of the zip (or in its one top
 *           folder): {name, author?, stickers: [{file, name?, tags?}]}.
 *           This is also the file every pack in gowl's store keeps, so
 *           a pack folder can be zipped and handed back to the app.
 *
 *   EXPORT  `libresticker-stickers.json': the app's own backup, many
 *           packs in one zip -- {format: "libresticker-stickers",
 *           version: 1, packs: [{id?, name, author?, stickers: [{file,
 *           name?, tags?, mood?, tagged?, sha256?}]}]}.
 *
 *   MATRIX  `pack.json' in the MSC2545 image-pack shape the release
 *           page's `*-matrix.zip' files use: {pack: {display_name},
 *           images: {SHORTCODE: {url, body, info, usage,
 *           org.libresticker.file, ...}}}.  MSC2545 has no tags, so
 *           libresticker writes them into `body' as "Name (a, b)".
 *
 * Everything here is pure: JSON text in, structs out, and back.  The
 * archive work (libarchive) is the gowl-sticker tool's, so libgowl --
 * and every program that links it -- never needs an archive library.
 */

#ifndef GOWL_STICKER_MANIFEST_H
#define GOWL_STICKER_MANIFEST_H

#include <glib.h>

G_BEGIN_DECLS

/**
 * GowlStickerManifestKind:
 * @GOWL_STICKER_MANIFEST_UNKNOWN: not a manifest gowl knows
 * @GOWL_STICKER_MANIFEST_PACK: libresticker `pack.json'
 * @GOWL_STICKER_MANIFEST_EXPORT: libresticker `libresticker-stickers.json'
 * @GOWL_STICKER_MANIFEST_MATRIX: an MSC2545 image pack
 *
 * Which manifest a JSON document is.
 */
typedef enum {
	GOWL_STICKER_MANIFEST_UNKNOWN = 0,
	GOWL_STICKER_MANIFEST_PACK,
	GOWL_STICKER_MANIFEST_EXPORT,
	GOWL_STICKER_MANIFEST_MATRIX
} GowlStickerManifestKind;

/**
 * GOWL_STICKER_EXPORT_FORMAT:
 *
 * The `format' value of a libresticker export manifest.
 */
#define GOWL_STICKER_EXPORT_FORMAT "libresticker-stickers"

/**
 * GOWL_STICKER_EXPORT_VERSION:
 *
 * The export manifest version gowl reads and writes.
 */
#define GOWL_STICKER_EXPORT_VERSION (1)

/**
 * GowlStickerEntry:
 * @file: path of the image, relative to the manifest's folder (PACK,
 *   MATRIX) or to the archive root (EXPORT); %NULL for a MATRIX image
 *   that names no file
 * @key: (nullable): the MSC2545 shortcode, MATRIX only
 * @name: (nullable): display name; %NULL means "the file name"
 * @tags: (nullable) (array zero-terminated=1): search words
 * @mood: (nullable): one of libresticker's moods
 * @sha256: (nullable): lower-case hex SHA-256 of the image
 * @mime: (nullable): MIME type, when known
 * @width: pixels, 0 when unknown
 * @height: pixels, 0 when unknown
 * @size: bytes, 0 when unknown
 *
 * One sticker as a manifest describes it.
 */
typedef struct {
	gchar   *file;
	gchar   *key;
	gchar   *name;
	gchar  **tags;
	gchar   *mood;
	gchar   *sha256;
	gchar   *mime;
	guint    width;
	guint    height;
	guint64  size;
} GowlStickerEntry;

/**
 * GowlStickerManifest:
 * @id: (nullable): the pack id (EXPORT `id', MATRIX pack prefix)
 * @name: the pack's name
 * @author: (nullable): who made it
 * @entries: (element-type GowlStickerEntry): the stickers, in order
 *
 * One pack as a manifest describes it.
 */
typedef struct {
	gchar     *id;
	gchar     *name;
	gchar     *author;
	GPtrArray *entries;
} GowlStickerManifest;

GowlStickerEntry *
gowl_sticker_entry_new(
	const gchar *file
);

GowlStickerEntry *
gowl_sticker_entry_copy(
	const GowlStickerEntry *entry
);

void
gowl_sticker_entry_free(
	GowlStickerEntry *entry
);

GowlStickerManifest *
gowl_sticker_manifest_new(
	const gchar *name
);

void
gowl_sticker_manifest_free(
	GowlStickerManifest *manifest
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(GowlStickerEntry, gowl_sticker_entry_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GowlStickerManifest, gowl_sticker_manifest_free)

gboolean
gowl_sticker_path_is_safe(
	const gchar *path
);

gchar *
gowl_sticker_slugify(
	const gchar *text
);

GowlStickerManifestKind
gowl_sticker_manifest_detect(
	const gchar *json,
	gssize       len
);

GowlStickerManifest *
gowl_sticker_manifest_parse_pack(
	const gchar  *json,
	gssize        len,
	GError      **error
);

GowlStickerManifest *
gowl_sticker_manifest_parse_pack_full(
	const gchar  *json,
	gssize        len,
	gboolean      allow_empty,
	GError      **error
);

GPtrArray *
gowl_sticker_manifest_parse_export(
	const gchar  *json,
	gssize        len,
	GError      **error
);

GowlStickerManifest *
gowl_sticker_manifest_parse_matrix(
	const gchar  *json,
	gssize        len,
	GError      **error
);

void
gowl_sticker_matrix_split_body(
	const gchar  *body,
	gchar       **name,
	gchar      ***tags
);

gchar *
gowl_sticker_manifest_to_pack_json(
	const GowlStickerManifest *manifest
);

gchar *
gowl_sticker_manifest_to_export_json(
	GPtrArray   *manifests,
	const gchar *app
);

gchar *
gowl_sticker_manifest_to_matrix_json(
	const GowlStickerManifest *manifest,
	const gchar               *pack_id
);

G_END_DECLS

#endif /* GOWL_STICKER_MANIFEST_H */
