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
 * gowl-sticker-image.h - What a sticker image is, read from its bytes.
 *
 * libresticker decides an image's type from its bytes, never from the
 * file name, and so does gowl: a pack made on a phone may well name a
 * WebP `happy.png'.  This reads the four formats a pack may carry
 * (PNG, GIF, WebP, JPEG) far enough to know the type, the size and
 * whether it moves -- without decoding a pixel, so indexing a few
 * thousand stickers costs a few thousand small reads.
 */

#ifndef GOWL_STICKER_IMAGE_H
#define GOWL_STICKER_IMAGE_H

#include <glib.h>

G_BEGIN_DECLS

/**
 * GOWL_STICKER_MAX_IMAGE_BYTES:
 *
 * The largest image a pack may carry: libresticker's 32 MB limit.
 */
#define GOWL_STICKER_MAX_IMAGE_BYTES ((gsize)32 * 1024 * 1024)

/**
 * GOWL_STICKER_MAX_ARCHIVE_BYTES:
 *
 * The most an imported archive may unpack to: libresticker's 512 MB
 * limit for an export zip, applied to every archive.
 */
#define GOWL_STICKER_MAX_ARCHIVE_BYTES ((guint64)512 * 1024 * 1024)

/**
 * GOWL_STICKER_AUTHOR_MAX_SIDE:
 *
 * The long side, in pixels, a still image is scaled down to when it is
 * added to a pack: libresticker's rule for the packs it ships.
 */
#define GOWL_STICKER_AUTHOR_MAX_SIDE (512)

/**
 * GowlStickerImageInfo:
 * @mime: (nullable): "image/png", "image/gif", "image/webp" or
 *   "image/jpeg"; %NULL when the bytes are none of them
 * @extension: (nullable): the matching extension without a dot
 * @width: width in pixels, 0 when the header did not say
 * @height: height in pixels, 0 when the header did not say
 * @animated: %TRUE for an animated GIF, WebP or APNG
 *
 * What the header of an image says.  A plain struct; the strings are
 * static.
 */
typedef struct {
	const gchar *mime;
	const gchar *extension;
	guint        width;
	guint        height;
	gboolean     animated;
} GowlStickerImageInfo;

gboolean
gowl_sticker_image_sniff(
	const guint8         *data,
	gsize                 len,
	GowlStickerImageInfo *info
);

gboolean
gowl_sticker_image_sniff_file(
	const gchar          *path,
	GowlStickerImageInfo *info,
	gchar               **sha256,
	GError              **error
);

gchar *
gowl_sticker_image_sha256(
	const guint8 *data,
	gsize         len
);

const gchar *
gowl_sticker_image_mime_for_extension(
	const gchar *path
);

G_END_DECLS

#endif /* GOWL_STICKER_IMAGE_H */
