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
 * gowl-sticker-image.c - Image type, size and motion from the header.
 *
 * Every reader here is bounds-checked against @len before it touches a
 * byte: these bytes come out of zip files people download, and a
 * truncated or hostile header must answer "not an image", never read
 * past the buffer.
 */

#include "gowl-sticker-image.h"

#include <glib/gstdio.h>
#include <string.h>

/* Big-endian and little-endian readers.  Callers check the bounds. */
static guint32
be32(const guint8 *p)
{
	return ((guint32)p[0] << 24) | ((guint32)p[1] << 16) |
	       ((guint32)p[2] << 8) | (guint32)p[3];
}

static guint16
be16(const guint8 *p)
{
	return (guint16)(((guint16)p[0] << 8) | (guint16)p[1]);
}

static guint16
le16(const guint8 *p)
{
	return (guint16)((guint16)p[0] | ((guint16)p[1] << 8));
}

static guint32
le24(const guint8 *p)
{
	return (guint32)p[0] | ((guint32)p[1] << 8) | ((guint32)p[2] << 16);
}

/*
 * sniff_png:
 *
 * PNG: the IHDR chunk is first and holds the size.  An APNG says so
 * with an `acTL' chunk somewhere before the first `IDAT', so the
 * chunk list is walked until IDAT (or the end of the buffer).
 */
static gboolean
sniff_png(
	const guint8         *d,
	gsize                 len,
	GowlStickerImageInfo *info
){
	gsize off;

	if (len < 24 || memcmp(d + 12, "IHDR", 4) != 0)
		return FALSE;

	info->mime = "image/png";
	info->extension = "png";
	info->width = be32(d + 16);
	info->height = be32(d + 20);

	/* Walk chunks: length(4) type(4) data(length) crc(4). */
	off = 8;
	while (off + 8 <= len) {
		guint32 clen;

		clen = be32(d + off);
		if (memcmp(d + off + 4, "acTL", 4) == 0) {
			info->animated = TRUE;
			break;
		}
		if (memcmp(d + off + 4, "IDAT", 4) == 0)
			break;
		/* Guard the addition: a hostile length must not wrap. */
		if ((guint64)clen + 12 > (guint64)(len - off))
			break;
		off += (gsize)clen + 12;
	}
	return TRUE;
}

/*
 * gif_skip_subblocks:
 *
 * GIF data sub-blocks: a size byte then that many bytes, until a zero
 * size.  Returns the offset after the terminator, or 0 when the buffer
 * ends first.
 */
static gsize
gif_skip_subblocks(
	const guint8 *d,
	gsize         len,
	gsize         off
){
	while (off < len) {
		guint8 n;

		n = d[off];
		off++;
		if (n == 0)
			return off;
		if ((gsize)n > len - off)
			return 0;
		off += n;
	}
	return 0;
}

/*
 * sniff_gif:
 *
 * GIF: the logical screen holds the size.  A GIF moves when it holds
 * more than one image descriptor, which takes walking the blocks: the
 * descriptor byte 0x2C may also appear inside compressed data, so a
 * plain byte search would count wrong.
 */
static gboolean
sniff_gif(
	const guint8         *d,
	gsize                 len,
	GowlStickerImageInfo *info
){
	gsize off;
	guint frames;

	if (len < 13)
		return FALSE;

	info->mime = "image/gif";
	info->extension = "gif";
	info->width = le16(d + 6);
	info->height = le16(d + 8);

	off = 13;
	/* A global colour table follows the screen descriptor when flagged. */
	if (d[10] & 0x80)
		off += (gsize)3 << ((d[10] & 0x07) + 1);

	frames = 0;
	while (off < len && frames < 2) {
		guint8 tag;

		tag = d[off];
		if (tag == 0x3B)
			break;
		if (tag == 0x21) {
			/* Extension: introducer, label, then sub-blocks. */
			if (off + 2 > len)
				break;
			off = gif_skip_subblocks(d, len, off + 2);
			if (off == 0)
				break;
		} else if (tag == 0x2C) {
			/* Image descriptor: 10 bytes, optional local table,
			 * the LZW minimum code size, then sub-blocks. */
			if (off + 10 > len)
				break;
			frames++;
			{
				guint8 flags;

				flags = d[off + 9];
				off += 10;
				if (flags & 0x80)
					off += (gsize)3 << ((flags & 0x07) + 1);
			}
			if (off >= len)
				break;
			off = gif_skip_subblocks(d, len, off + 1);
			if (off == 0)
				break;
		} else {
			break;
		}
	}
	info->animated = (frames > 1);
	return TRUE;
}

/*
 * sniff_webp:
 *
 * WebP: a RIFF container whose first chunk says which of the three
 * bitstreams follows.  VP8X carries the canvas size and an animation
 * flag; plain VP8 and VP8L are always still.
 */
static gboolean
sniff_webp(
	const guint8         *d,
	gsize                 len,
	GowlStickerImageInfo *info
){
	if (len < 30)
		return FALSE;

	info->mime = "image/webp";
	info->extension = "webp";

	if (memcmp(d + 12, "VP8X", 4) == 0) {
		info->animated = (d[20] & 0x02) != 0;
		info->width = le24(d + 24) + 1;
		info->height = le24(d + 27) + 1;
	} else if (memcmp(d + 12, "VP8L", 4) == 0) {
		guint32 bits;

		if (d[20] != 0x2F)
			return TRUE;
		bits = (guint32)d[21] | ((guint32)d[22] << 8) |
		       ((guint32)d[23] << 16) | ((guint32)d[24] << 24);
		info->width = (bits & 0x3FFF) + 1;
		info->height = ((bits >> 14) & 0x3FFF) + 1;
	} else if (memcmp(d + 12, "VP8 ", 4) == 0) {
		/* Frame tag (3), start code 9d 01 2a, then 14-bit sizes. */
		if (d[23] == 0x9D && d[24] == 0x01 && d[25] == 0x2A) {
			info->width = le16(d + 26) & 0x3FFF;
			info->height = le16(d + 28) & 0x3FFF;
		}
	}
	return TRUE;
}

/*
 * sniff_jpeg:
 *
 * JPEG: walk the marker segments to the first start-of-frame, which
 * holds the size.  C4 (DHT), C8 (JPG) and CC (DAC) share the SOF
 * range and are not frames.
 */
static gboolean
sniff_jpeg(
	const guint8         *d,
	gsize                 len,
	GowlStickerImageInfo *info
){
	gsize off;

	info->mime = "image/jpeg";
	info->extension = "jpg";

	off = 2;
	while (off + 4 <= len) {
		guint8 marker;
		guint16 seglen;

		if (d[off] != 0xFF) {
			off++;
			continue;
		}
		marker = d[off + 1];
		if (marker == 0xFF) {
			off++;
			continue;
		}
		/* Markers with no length. */
		if (marker == 0xD8 || marker == 0x01 ||
		    (marker >= 0xD0 && marker <= 0xD7)) {
			off += 2;
			continue;
		}
		seglen = be16(d + off + 2);
		if (marker >= 0xC0 && marker <= 0xCF &&
		    marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
			if (off + 9 <= len) {
				info->height = be16(d + off + 5);
				info->width = be16(d + off + 7);
			}
			break;
		}
		if (marker == 0xDA)
			break;
		off += 2 + (gsize)seglen;
	}
	return TRUE;
}

/**
 * gowl_sticker_image_sniff:
 * @data: (array length=len): the start of the file; the whole file
 *   for the animation check to see every frame header
 * @len: the number of bytes at @data
 * @info: (out caller-allocates): what the header says
 *
 * Reads the type, size and animation of a PNG, GIF, WebP or JPEG from
 * its bytes.
 *
 * Returns: %TRUE when @data is one of the four formats
 */
gboolean
gowl_sticker_image_sniff(
	const guint8         *data,
	gsize                 len,
	GowlStickerImageInfo *info
){
	g_return_val_if_fail(info != NULL, FALSE);

	memset(info, 0, sizeof(*info));
	if (data == NULL || len < 12)
		return FALSE;

	if (len >= 8 && memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0)
		return sniff_png(data, len, info);
	if (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0)
		return sniff_gif(data, len, info);
	if (memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0)
		return sniff_webp(data, len, info);
	if (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF)
		return sniff_jpeg(data, len, info);

	memset(info, 0, sizeof(*info));
	return FALSE;
}

/**
 * gowl_sticker_image_sha256:
 * @data: (array length=len): bytes
 * @len: length of @data
 *
 * Returns: (transfer full): the lower-case hex SHA-256 of @data, the
 *   form libresticker's export manifest uses
 */
gchar *
gowl_sticker_image_sha256(
	const guint8 *data,
	gsize         len
){
	return g_compute_checksum_for_data(G_CHECKSUM_SHA256, data, len);
}

/**
 * gowl_sticker_image_sniff_file:
 * @path: an image file
 * @info: (out caller-allocates): what its header says
 * @sha256: (out) (optional) (transfer full): its SHA-256, or %NULL
 * @error: return location for a #GError
 *
 * Reads @path (refusing one over %GOWL_STICKER_MAX_IMAGE_BYTES) and
 * sniffs it.
 *
 * Returns: %TRUE when @path is a PNG, GIF, WebP or JPEG
 */
gboolean
gowl_sticker_image_sniff_file(
	const gchar          *path,
	GowlStickerImageInfo *info,
	gchar               **sha256,
	GError              **error
){
	g_autofree gchar *data = NULL;
	gsize len;
	GStatBuf st;

	g_return_val_if_fail(path != NULL, FALSE);
	g_return_val_if_fail(info != NULL, FALSE);

	memset(info, 0, sizeof(*info));
	if (sha256 != NULL)
		*sha256 = NULL;

	/* Size first, so a huge file is refused before it is read. */
	if (g_stat(path, &st) != 0) {
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT,
		            "%s: cannot stat", path);
		return FALSE;
	}
	if ((guint64)st.st_size > GOWL_STICKER_MAX_IMAGE_BYTES) {
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
		            "%s: larger than 32 MB", path);
		return FALSE;
	}

	if (!g_file_get_contents(path, &data, &len, error))
		return FALSE;

	if (!gowl_sticker_image_sniff((const guint8 *)data, len, info)) {
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
		            "%s: not a PNG, GIF, WebP or JPEG image", path);
		return FALSE;
	}
	if (sha256 != NULL)
		*sha256 = gowl_sticker_image_sha256((const guint8 *)data, len);
	return TRUE;
}

/**
 * gowl_sticker_image_mime_for_extension:
 * @path: a file name
 *
 * The MIME type a file name suggests.  Only a fallback: the bytes are
 * what decide.
 *
 * Returns: (nullable): a static MIME type, or %NULL
 */
const gchar *
gowl_sticker_image_mime_for_extension(
	const gchar *path
){
	const gchar *dot;

	g_return_val_if_fail(path != NULL, NULL);

	dot = strrchr(path, '.');
	if (dot == NULL)
		return NULL;
	dot++;
	if (g_ascii_strcasecmp(dot, "png") == 0)
		return "image/png";
	if (g_ascii_strcasecmp(dot, "gif") == 0)
		return "image/gif";
	if (g_ascii_strcasecmp(dot, "webp") == 0)
		return "image/webp";
	if (g_ascii_strcasecmp(dot, "jpg") == 0 ||
	    g_ascii_strcasecmp(dot, "jpeg") == 0)
		return "image/jpeg";
	return NULL;
}
