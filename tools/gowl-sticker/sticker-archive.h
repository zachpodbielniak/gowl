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
 * sticker-archive.h - Sticker zips in and out of the library.
 *
 * Kept out of libgowl so that the compositor, and everything else
 * linking it, never links an archive library: only the programs that
 * import and export (gowl-sticker, gowl-sticker-manager) compile this.
 *
 * IMPORT reads any of libresticker's zips -- a `pack.json' pack, the
 * app's `libresticker-stickers.json' export, an MSC2545 `*-matrix.zip'
 * -- plus two shapes of its own: a zip of several pack folders, and a
 * Google Takeout export of photo albums (libresticker reads those too).
 * Every zip becomes ONE NEW COLLECTION.  Nothing is written to the
 * library until the whole archive has been read and checked: a path
 * that climbs out, a link, an image over 32 MB, more than 512 MB in
 * all, a listed file that is missing or is not an image -- any of them
 * refuses the archive and leaves the library as it was.
 *
 * EXPORT writes the three libresticker shapes back out.
 */

#ifndef STICKER_ARCHIVE_H
#define STICKER_ARCHIVE_H

#include <glib.h>

#include "stickers/gowl-sticker-store.h"

G_BEGIN_DECLS

/**
 * StickerImportResult:
 * @collection_id: the collection the zip became
 * @kind: "pack", "export", "matrix", "packs" or "takeout"
 * @packs: how many packs were written
 * @stickers: how many stickers
 * @duplicates: images left out because the pack already had them
 * @notes: (element-type utf8): what else is worth telling the user
 */
typedef struct {
	gchar     *collection_id;
	gchar     *kind;
	guint      packs;
	guint      stickers;
	guint      duplicates;
	GPtrArray *notes;
} StickerImportResult;

/**
 * StickerExportFormat:
 * @STICKER_EXPORT_PACK: one pack, `pack.json' and its images
 * @STICKER_EXPORT_APP: libresticker's own export, any number of packs
 * @STICKER_EXPORT_MATRIX: one pack as an MSC2545 image pack
 */
typedef enum {
	STICKER_EXPORT_PACK = 0,
	STICKER_EXPORT_APP,
	STICKER_EXPORT_MATRIX
} StickerExportFormat;

void
sticker_import_result_free(
	StickerImportResult *result
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(StickerImportResult, sticker_import_result_free)

gchar *
sticker_archive_collection_name(
	const gchar *archive_path
);

StickerImportResult *
sticker_archive_import(
	GowlStickerStore  *store,
	const gchar       *archive_path,
	const gchar       *collection_name,
	GError           **error
);

gboolean
sticker_archive_export(
	GowlStickerStore     *store,
	StickerExportFormat   format,
	GPtrArray            *packs,
	const gchar          *out_path,
	GError              **error
);

G_END_DECLS

#endif /* STICKER_ARCHIVE_H */
