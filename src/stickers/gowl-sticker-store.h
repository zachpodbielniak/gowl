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
 * gowl-sticker-store.h - The sticker library on disk.
 *
 * One store is one folder, by default $XDG_DATA_HOME/gowl/stickers
 * ($GOWL_STICKER_DIR overrides it).  Usage counts live beside the
 * other per-user state, in $XDG_STATE_HOME/gowl/sticker-stats.tsv,
 * and thumbnails in $XDG_CACHE_HOME/gowl/stickers/thumbs.
 *
 * The store never watches the folder.  A GFileMonitor would deliver on
 * GLib's default main context, which under cmacs is Emacs's thread and
 * standalone is a context nobody runs (tests/test-glib-context-guard.sh).
 * Instead gowl_sticker_store_refresh() compares the folders' mtimes,
 * at most once a second, and reloads when they moved -- so a pack you
 * drop in by hand, or one another program imports, shows up the next
 * time anything asks.
 *
 * Every function is thread-safe; the objects it returns are snapshots.
 */

#ifndef GOWL_STICKER_STORE_H
#define GOWL_STICKER_STORE_H

#include <glib-object.h>

#include "gowl-sticker.h"

G_BEGIN_DECLS

#define GOWL_TYPE_STICKER_STORE (gowl_sticker_store_get_type())
G_DECLARE_FINAL_TYPE(GowlStickerStore, gowl_sticker_store, GOWL, STICKER_STORE, GObject)

/**
 * GOWL_STICKER_LOCAL_COLLECTION:
 *
 * The collection stickers you make yourself go to by default.
 */
#define GOWL_STICKER_LOCAL_COLLECTION "mine"

GowlStickerStore *
gowl_sticker_store_new(
	const gchar *root,
	const gchar *state_dir,
	const gchar *cache_dir
);

GowlStickerStore *
gowl_sticker_store_get_default(void);

const gchar *
gowl_sticker_store_get_root(
	GowlStickerStore *self
);

gboolean
gowl_sticker_store_reload(
	GowlStickerStore  *self,
	GError           **error
);

gboolean
gowl_sticker_store_refresh(
	GowlStickerStore *self
);

guint64
gowl_sticker_store_get_generation(
	GowlStickerStore *self
);

GPtrArray *
gowl_sticker_store_list_collections(
	GowlStickerStore *self
);

GPtrArray *
gowl_sticker_store_get_problems(
	GowlStickerStore *self
);

GowlStickerCollection *
gowl_sticker_store_lookup_collection(
	GowlStickerStore *self,
	const gchar      *collection_id
);

GowlStickerPack *
gowl_sticker_store_lookup_pack(
	GowlStickerStore *self,
	const gchar      *collection_id,
	const gchar      *pack_id
);

GowlSticker *
gowl_sticker_store_lookup(
	GowlStickerStore *self,
	const gchar      *sticker_id
);

guint
gowl_sticker_store_count(
	GowlStickerStore *self
);

GPtrArray *
gowl_sticker_store_search(
	GowlStickerStore *self,
	const gchar      *query,
	guint             limit
);

GPtrArray *
gowl_sticker_store_recent(
	GowlStickerStore *self,
	guint             limit
);

GPtrArray *
gowl_sticker_store_favorites(
	GowlStickerStore *self,
	guint             limit
);

guint
gowl_sticker_store_get_use_count(
	GowlStickerStore *self,
	const gchar      *sticker_id
);

void
gowl_sticker_store_note_used(
	GowlStickerStore *self,
	const gchar      *sticker_id
);

gboolean
gowl_sticker_store_set_favorite(
	GowlStickerStore  *self,
	const gchar       *sticker_id,
	gboolean           favorite,
	GError           **error
);

gchar *
gowl_sticker_store_thumbnail(
	GowlStickerStore  *self,
	GowlSticker       *sticker,
	guint              size,
	GError           **error
);

gchar *
gowl_sticker_store_png_twin(
	GowlStickerStore  *self,
	GowlSticker       *sticker,
	GError           **error
);

/* --- authoring --- */

gchar *
gowl_sticker_store_create_collection(
	GowlStickerStore  *self,
	const gchar       *name,
	const gchar       *description,
	const gchar       *source_kind,
	const gchar       *source_file,
	GError           **error
);

gchar *
gowl_sticker_store_create_pack(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *name,
	const gchar       *author,
	GError           **error
);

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
);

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
);

gboolean
gowl_sticker_store_update_sticker(
	GowlStickerStore  *self,
	const gchar       *sticker_id,
	const gchar       *name,
	const gchar * const *tags,
	const gchar       *mood,
	GError           **error
);

gboolean
gowl_sticker_store_move_sticker(
	GowlStickerStore  *self,
	const gchar       *sticker_id,
	const gchar       *collection_id,
	const gchar       *pack_id,
	gint               position,
	GError           **error
);

gboolean
gowl_sticker_store_remove_sticker(
	GowlStickerStore  *self,
	const gchar       *sticker_id,
	GError           **error
);

gboolean
gowl_sticker_store_rename_pack(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *pack_id,
	const gchar       *name,
	const gchar       *author,
	GError           **error
);

gboolean
gowl_sticker_store_move_pack(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *pack_id,
	const gchar       *dest_collection_id,
	GError           **error
);

gboolean
gowl_sticker_store_remove_pack(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *pack_id,
	GError           **error
);

gboolean
gowl_sticker_store_rename_collection(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	const gchar       *name,
	const gchar       *description,
	GError           **error
);

gboolean
gowl_sticker_store_remove_collection(
	GowlStickerStore  *self,
	const gchar       *collection_id,
	GError           **error
);

gboolean
gowl_sticker_store_write_pack_sidecar(
	GowlStickerStore  *self,
	const gchar       *pack_dir,
	GPtrArray         *entries,
	GError           **error
);

G_END_DECLS

#endif /* GOWL_STICKER_STORE_H */
