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
 * gowl-sticker-private.h - The sticker objects' fields, for the store.
 *
 * Only gowl-sticker.c and gowl-sticker-store.c see these.  Everyone
 * else reads through the getters, which is what lets the store treat
 * a built object as immutable.
 */

#ifndef GOWL_STICKER_PRIVATE_H
#define GOWL_STICKER_PRIVATE_H

#include "gowl-sticker.h"

G_BEGIN_DECLS

struct _GowlSticker {
	GObject  parent_instance;

	gchar   *id;            /* "<collection>/<pack>/<file>" */
	gchar   *collection_id;
	gchar   *collection_name;
	gchar   *pack_id;
	gchar   *pack_name;
	gchar   *file;          /* relative to the pack folder */
	gchar   *path;          /* absolute */
	gchar   *name;
	gchar  **tags;
	gchar   *mood;
	gchar   *sha256;
	const gchar *mime;      /* static, from the sniffer */
	guint    width;
	guint    height;
	guint64  size;
	gboolean animated;
	gint     favorite;      /* atomic */
};

struct _GowlStickerPack {
	GObject    parent_instance;

	gchar     *id;
	gchar     *collection_id;
	gchar     *name;
	gchar     *author;
	gchar     *dir;
	GPtrArray *stickers;    /* GowlSticker, owned */
};

struct _GowlStickerCollection {
	GObject    parent_instance;

	gchar     *id;
	gchar     *name;
	gchar     *description;
	gchar     *source_kind;
	gchar     *source_file;
	gchar     *imported;
	gchar     *dir;
	GPtrArray *packs;       /* GowlStickerPack, owned */
};

G_END_DECLS

#endif /* GOWL_STICKER_PRIVATE_H */
