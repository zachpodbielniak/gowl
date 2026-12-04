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
 * gowl-sticker.h - Stickers, packs and collections.
 *
 * The sticker library is three levels deep, on disk and here:
 *
 *   COLLECTION  a folder under the store root.  Every imported zip
 *               becomes one, named after the zip; stickers you make
 *               yourself land in `mine'.  Optional `collection.yaml'.
 *   PACK        a folder in a collection, holding a libresticker
 *               `pack.json' -- so any pack folder can be zipped and
 *               handed back to the Android app as it is -- plus
 *               gowl's own `pack.gowl.yaml' (moods, favourites, and a
 *               cache of each image's hash and size).
 *   STICKER     an image the pack.json lists.
 *
 * These objects are snapshots the #GowlStickerStore hands out: they
 * never change after they are built (a favourite's flag aside), and a
 * reload builds new ones, so a caller may keep a reference on any
 * thread for as long as it likes.
 */

#ifndef GOWL_STICKER_H
#define GOWL_STICKER_H

#include <glib-object.h>

G_BEGIN_DECLS

#define GOWL_TYPE_STICKER (gowl_sticker_get_type())
G_DECLARE_FINAL_TYPE(GowlSticker, gowl_sticker, GOWL, STICKER, GObject)

#define GOWL_TYPE_STICKER_PACK (gowl_sticker_pack_get_type())
G_DECLARE_FINAL_TYPE(GowlStickerPack, gowl_sticker_pack, GOWL, STICKER_PACK, GObject)

#define GOWL_TYPE_STICKER_COLLECTION (gowl_sticker_collection_get_type())
G_DECLARE_FINAL_TYPE(GowlStickerCollection, gowl_sticker_collection, GOWL,
                     STICKER_COLLECTION, GObject)

/* --- GowlSticker --- */

const gchar *gowl_sticker_get_id(GowlSticker *self);
const gchar *gowl_sticker_get_collection_id(GowlSticker *self);
const gchar *gowl_sticker_get_pack_id(GowlSticker *self);
const gchar *gowl_sticker_get_pack_name(GowlSticker *self);
const gchar *gowl_sticker_get_collection_name(GowlSticker *self);
const gchar *gowl_sticker_get_file(GowlSticker *self);
const gchar *gowl_sticker_get_path(GowlSticker *self);
const gchar *gowl_sticker_get_name(GowlSticker *self);
const gchar * const *gowl_sticker_get_tags(GowlSticker *self);
const gchar *gowl_sticker_get_mood(GowlSticker *self);
const gchar *gowl_sticker_get_sha256(GowlSticker *self);
const gchar *gowl_sticker_get_mime(GowlSticker *self);
guint gowl_sticker_get_width(GowlSticker *self);
guint gowl_sticker_get_height(GowlSticker *self);
guint64 gowl_sticker_get_size(GowlSticker *self);
gboolean gowl_sticker_get_animated(GowlSticker *self);
gboolean gowl_sticker_get_favorite(GowlSticker *self);

/* --- GowlStickerPack --- */

const gchar *gowl_sticker_pack_get_id(GowlStickerPack *self);
const gchar *gowl_sticker_pack_get_collection_id(GowlStickerPack *self);
const gchar *gowl_sticker_pack_get_name(GowlStickerPack *self);
const gchar *gowl_sticker_pack_get_author(GowlStickerPack *self);
const gchar *gowl_sticker_pack_get_dir(GowlStickerPack *self);
GPtrArray *gowl_sticker_pack_get_stickers(GowlStickerPack *self);
GowlSticker *gowl_sticker_pack_get_cover(GowlStickerPack *self);

/* --- GowlStickerCollection --- */

const gchar *gowl_sticker_collection_get_id(GowlStickerCollection *self);
const gchar *gowl_sticker_collection_get_name(GowlStickerCollection *self);
const gchar *gowl_sticker_collection_get_description(GowlStickerCollection *self);
const gchar *gowl_sticker_collection_get_source_kind(GowlStickerCollection *self);
const gchar *gowl_sticker_collection_get_source_file(GowlStickerCollection *self);
const gchar *gowl_sticker_collection_get_imported(GowlStickerCollection *self);
const gchar *gowl_sticker_collection_get_dir(GowlStickerCollection *self);
GPtrArray *gowl_sticker_collection_get_packs(GowlStickerCollection *self);
guint gowl_sticker_collection_count_stickers(GowlStickerCollection *self);

G_END_DECLS

#endif /* GOWL_STICKER_H */
