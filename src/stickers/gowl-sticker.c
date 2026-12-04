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
 * gowl-sticker.c - The sticker, pack and collection snapshot objects.
 *
 * Plain getters over fields the store fills in once.  No properties
 * and no signals: a snapshot that never changes has nothing to notify.
 */

#include "gowl-sticker-private.h"

G_DEFINE_FINAL_TYPE(GowlSticker, gowl_sticker, G_TYPE_OBJECT)
G_DEFINE_FINAL_TYPE(GowlStickerPack, gowl_sticker_pack, G_TYPE_OBJECT)
G_DEFINE_FINAL_TYPE(GowlStickerCollection, gowl_sticker_collection, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* GowlSticker                                                        */
/* ------------------------------------------------------------------ */

static void
gowl_sticker_finalize(GObject *object)
{
	GowlSticker *self;

	self = GOWL_STICKER(object);
	g_free(self->id);
	g_free(self->collection_id);
	g_free(self->collection_name);
	g_free(self->pack_id);
	g_free(self->pack_name);
	g_free(self->file);
	g_free(self->path);
	g_free(self->name);
	g_strfreev(self->tags);
	g_free(self->mood);
	g_free(self->sha256);
	G_OBJECT_CLASS(gowl_sticker_parent_class)->finalize(object);
}

static void
gowl_sticker_class_init(GowlStickerClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = gowl_sticker_finalize;
}

static void
gowl_sticker_init(GowlSticker *self)
{
}

/**
 * gowl_sticker_get_id:
 * @self: a sticker
 *
 * The sticker's id, "<collection>/<pack>/<file>": unique in the store
 * and stable for as long as the file is not moved or renamed.  The menu,
 * IPC and the usage counts all key on it.
 *
 * Returns: (transfer none): the id
 */
const gchar *
gowl_sticker_get_id(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->id;
}

/**
 * gowl_sticker_get_collection_id:
 * @self: a sticker
 *
 * Returns: (transfer none): the id of the collection holding it
 */
const gchar *
gowl_sticker_get_collection_id(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->collection_id;
}

/**
 * gowl_sticker_get_collection_name:
 * @self: a sticker
 *
 * Returns: (transfer none): the display name of its collection
 */
const gchar *
gowl_sticker_get_collection_name(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->collection_name;
}

/**
 * gowl_sticker_get_pack_id:
 * @self: a sticker
 *
 * Returns: (transfer none): the id of the pack holding it
 */
const gchar *
gowl_sticker_get_pack_id(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->pack_id;
}

/**
 * gowl_sticker_get_pack_name:
 * @self: a sticker
 *
 * Returns: (transfer none): the display name of its pack
 */
const gchar *
gowl_sticker_get_pack_name(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->pack_name;
}

/**
 * gowl_sticker_get_file:
 * @self: a sticker
 *
 * Returns: (transfer none): the image's path relative to its pack
 */
const gchar *
gowl_sticker_get_file(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->file;
}

/**
 * gowl_sticker_get_path:
 * @self: a sticker
 *
 * Returns: (transfer none): the image's absolute path
 */
const gchar *
gowl_sticker_get_path(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->path;
}

/**
 * gowl_sticker_get_name:
 * @self: a sticker
 *
 * Returns: (transfer none): the display name; the file name without
 *   its extension when the pack gives none
 */
const gchar *
gowl_sticker_get_name(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->name;
}

/**
 * gowl_sticker_get_tags:
 * @self: a sticker
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): the
 *   search words
 */
const gchar * const *
gowl_sticker_get_tags(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return (const gchar * const *)self->tags;
}

/**
 * gowl_sticker_get_mood:
 * @self: a sticker
 *
 * Returns: (transfer none) (nullable): libresticker's mood, if set
 */
const gchar *
gowl_sticker_get_mood(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->mood;
}

/**
 * gowl_sticker_get_sha256:
 * @self: a sticker
 *
 * Returns: (transfer none): lower-case hex SHA-256 of the image
 */
const gchar *
gowl_sticker_get_sha256(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->sha256;
}

/**
 * gowl_sticker_get_mime:
 * @self: a sticker
 *
 * Returns: (transfer none): the MIME type read from the image's bytes
 */
const gchar *
gowl_sticker_get_mime(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), NULL);
	return self->mime;
}

/**
 * gowl_sticker_get_width:
 * @self: a sticker
 *
 * Returns: the width in pixels, 0 when the header did not say
 */
guint
gowl_sticker_get_width(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), 0);
	return self->width;
}

/**
 * gowl_sticker_get_height:
 * @self: a sticker
 *
 * Returns: the height in pixels, 0 when the header did not say
 */
guint
gowl_sticker_get_height(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), 0);
	return self->height;
}

/**
 * gowl_sticker_get_size:
 * @self: a sticker
 *
 * Returns: the image's size in bytes
 */
guint64
gowl_sticker_get_size(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), 0);
	return self->size;
}

/**
 * gowl_sticker_get_animated:
 * @self: a sticker
 *
 * Returns: %TRUE for an animated GIF, WebP or APNG
 */
gboolean
gowl_sticker_get_animated(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), FALSE);
	return self->animated;
}

/**
 * gowl_sticker_get_favorite:
 * @self: a sticker
 *
 * Returns: %TRUE when the sticker is a favourite
 */
gboolean
gowl_sticker_get_favorite(GowlSticker *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER(self), FALSE);
	return g_atomic_int_get(&self->favorite) != 0;
}

/* ------------------------------------------------------------------ */
/* GowlStickerPack                                                    */
/* ------------------------------------------------------------------ */

static void
gowl_sticker_pack_finalize(GObject *object)
{
	GowlStickerPack *self;

	self = GOWL_STICKER_PACK(object);
	g_free(self->id);
	g_free(self->collection_id);
	g_free(self->name);
	g_free(self->author);
	g_free(self->dir);
	g_ptr_array_unref(self->stickers);
	G_OBJECT_CLASS(gowl_sticker_pack_parent_class)->finalize(object);
}

static void
gowl_sticker_pack_class_init(GowlStickerPackClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = gowl_sticker_pack_finalize;
}

static void
gowl_sticker_pack_init(GowlStickerPack *self)
{
	self->stickers = g_ptr_array_new_with_free_func(g_object_unref);
}

/**
 * gowl_sticker_pack_get_id:
 * @self: a pack
 *
 * Returns: (transfer none): the pack's id, its folder name
 */
const gchar *
gowl_sticker_pack_get_id(GowlStickerPack *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_PACK(self), NULL);
	return self->id;
}

/**
 * gowl_sticker_pack_get_collection_id:
 * @self: a pack
 *
 * Returns: (transfer none): the id of the collection holding it
 */
const gchar *
gowl_sticker_pack_get_collection_id(GowlStickerPack *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_PACK(self), NULL);
	return self->collection_id;
}

/**
 * gowl_sticker_pack_get_name:
 * @self: a pack
 *
 * Returns: (transfer none): the pack.json `name'
 */
const gchar *
gowl_sticker_pack_get_name(GowlStickerPack *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_PACK(self), NULL);
	return self->name;
}

/**
 * gowl_sticker_pack_get_author:
 * @self: a pack
 *
 * Returns: (transfer none) (nullable): the pack.json `author'
 */
const gchar *
gowl_sticker_pack_get_author(GowlStickerPack *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_PACK(self), NULL);
	return self->author;
}

/**
 * gowl_sticker_pack_get_dir:
 * @self: a pack
 *
 * Returns: (transfer none): the pack's folder
 */
const gchar *
gowl_sticker_pack_get_dir(GowlStickerPack *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_PACK(self), NULL);
	return self->dir;
}

/**
 * gowl_sticker_pack_get_stickers:
 * @self: a pack
 *
 * Returns: (transfer none) (element-type GowlSticker): the stickers in
 *   pack.json order
 */
GPtrArray *
gowl_sticker_pack_get_stickers(GowlStickerPack *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_PACK(self), NULL);
	return self->stickers;
}

/**
 * gowl_sticker_pack_get_cover:
 * @self: a pack
 *
 * The pack's face in a list: its first sticker.  libresticker packs
 * have no tray icon, so order is the cover rule (reorder to change it).
 *
 * Returns: (transfer none) (nullable): the first sticker
 */
GowlSticker *
gowl_sticker_pack_get_cover(GowlStickerPack *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_PACK(self), NULL);
	return self->stickers->len > 0 ? g_ptr_array_index(self->stickers, 0) : NULL;
}

/* ------------------------------------------------------------------ */
/* GowlStickerCollection                                              */
/* ------------------------------------------------------------------ */

static void
gowl_sticker_collection_finalize(GObject *object)
{
	GowlStickerCollection *self;

	self = GOWL_STICKER_COLLECTION(object);
	g_free(self->id);
	g_free(self->name);
	g_free(self->description);
	g_free(self->source_kind);
	g_free(self->source_file);
	g_free(self->imported);
	g_free(self->dir);
	g_ptr_array_unref(self->packs);
	G_OBJECT_CLASS(gowl_sticker_collection_parent_class)->finalize(object);
}

static void
gowl_sticker_collection_class_init(GowlStickerCollectionClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = gowl_sticker_collection_finalize;
}

static void
gowl_sticker_collection_init(GowlStickerCollection *self)
{
	self->packs = g_ptr_array_new_with_free_func(g_object_unref);
}

/**
 * gowl_sticker_collection_get_id:
 * @self: a collection
 *
 * Returns: (transfer none): the collection's id, its folder name
 */
const gchar *
gowl_sticker_collection_get_id(GowlStickerCollection *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_COLLECTION(self), NULL);
	return self->id;
}

/**
 * gowl_sticker_collection_get_name:
 * @self: a collection
 *
 * Returns: (transfer none): the display name
 */
const gchar *
gowl_sticker_collection_get_name(GowlStickerCollection *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_COLLECTION(self), NULL);
	return self->name;
}

/**
 * gowl_sticker_collection_get_description:
 * @self: a collection
 *
 * Returns: (transfer none) (nullable): the description
 */
const gchar *
gowl_sticker_collection_get_description(GowlStickerCollection *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_COLLECTION(self), NULL);
	return self->description;
}

/**
 * gowl_sticker_collection_get_source_kind:
 * @self: a collection
 *
 * Returns: (transfer none): "pack", "export", "matrix" (an imported
 *   zip of that shape) or "local"
 */
const gchar *
gowl_sticker_collection_get_source_kind(GowlStickerCollection *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_COLLECTION(self), NULL);
	return self->source_kind;
}

/**
 * gowl_sticker_collection_get_source_file:
 * @self: a collection
 *
 * Returns: (transfer none) (nullable): the zip it was imported from
 */
const gchar *
gowl_sticker_collection_get_source_file(GowlStickerCollection *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_COLLECTION(self), NULL);
	return self->source_file;
}

/**
 * gowl_sticker_collection_get_imported:
 * @self: a collection
 *
 * Returns: (transfer none) (nullable): when it was imported, ISO 8601
 */
const gchar *
gowl_sticker_collection_get_imported(GowlStickerCollection *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_COLLECTION(self), NULL);
	return self->imported;
}

/**
 * gowl_sticker_collection_get_dir:
 * @self: a collection
 *
 * Returns: (transfer none): the collection's folder
 */
const gchar *
gowl_sticker_collection_get_dir(GowlStickerCollection *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_COLLECTION(self), NULL);
	return self->dir;
}

/**
 * gowl_sticker_collection_get_packs:
 * @self: a collection
 *
 * Returns: (transfer none) (element-type GowlStickerPack): the packs
 */
GPtrArray *
gowl_sticker_collection_get_packs(GowlStickerCollection *self)
{
	g_return_val_if_fail(GOWL_IS_STICKER_COLLECTION(self), NULL);
	return self->packs;
}

/**
 * gowl_sticker_collection_count_stickers:
 * @self: a collection
 *
 * Returns: the number of stickers in all its packs
 */
guint
gowl_sticker_collection_count_stickers(GowlStickerCollection *self)
{
	guint i;
	guint n;

	g_return_val_if_fail(GOWL_IS_STICKER_COLLECTION(self), 0);

	n = 0;
	for (i = 0; i < self->packs->len; i++)
		n += GOWL_STICKER_PACK(g_ptr_array_index(self->packs, i))->stickers->len;
	return n;
}
