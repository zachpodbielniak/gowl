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
 * gowl-file-transfer.h - Hand files to sandboxed applications.
 *
 * A file put on the clipboard as text/uri-list names a path, and a
 * Flatpak application cannot open a path outside its sandbox: it gets
 * the file's NAME and none of its bytes -- a 0-byte `sticker-14.webp'
 * attachment.  The document portal's FileTransfer interface is how a
 * file crosses that line: the sender registers the files and gets a
 * key, offers the key under GOWL_FILE_TRANSFER_MIME, and the receiver
 * trades the key for paths it can read.  GTK does exactly this for its
 * own copies and drags; GTK, Qt, Firefox and Chromium read it.
 *
 * gowl_file_transfer_start() BLOCKS on D-Bus: call it from a worker
 * thread, never the compositor's.  It uses a private session-bus
 * connection, so it never touches GLib's default main context and a
 * lost bus never exits the process.
 */

#ifndef GOWL_FILE_TRANSFER_H
#define GOWL_FILE_TRANSFER_H

#include <glib.h>

G_BEGIN_DECLS

/* The MIME type a transfer key is offered under, and the older name
   some readers still ask for.  The data is the key with its NUL, as
   GTK writes it. */
#define GOWL_FILE_TRANSFER_MIME        "application/vnd.portal.filetransfer"
#define GOWL_FILE_TRANSFER_MIME_LEGACY "application/vnd.portal.files"

/* How many transfers stay live; starting one more stops the oldest. */
#define GOWL_FILE_TRANSFER_KEEP (8)

gchar *
gowl_file_transfer_start(
	const gchar * const  *paths,
	GError              **error
);

void
gowl_file_transfer_stop_all(void);

/*
 * For tests only: the private connection in use now, or NULL.  Transfer
 * none, and only meaningful while no transfer is in flight.
 */
gpointer
gowl_file_transfer_peek_connection(void);

G_END_DECLS

#endif /* GOWL_FILE_TRANSFER_H */
