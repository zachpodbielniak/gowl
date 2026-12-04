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
 * gowl-emoji.h - Every Unicode emoji, searchable, plus your own.
 *
 * The table is compiled in (src/emoji/gowl-emoji-data.inc, generated
 * from the Unicode emoji-test.txt and CLDR's English keywords that are
 * vendored under data/emoji), so nothing has to be installed and no
 * file is read to search it.  Two files are read, both optional:
 *
 *   $XDG_CONFIG_HOME/gowl/emoji.yaml   your own entries (kaomoji,
 *                                      symbols) and extra keywords
 *   $XDG_STATE_HOME/gowl/emoji-stats.tsv
 *                                      use counts, last use and
 *                                      favourites -- SHARED by the
 *                                      compositor, gowl-emoji and
 *                                      cmacs, so recents follow you
 *
 * Like the sticker store, the index never watches a file: a
 * GFileMonitor would deliver on GLib's default main context.  It
 * compares the two files' mtimes, at most once a second, whenever it
 * is asked something (gowl_emoji_index_refresh()).
 *
 * Every function is thread-safe; the GowlEmoji objects it returns are
 * snapshots.
 */

#ifndef GOWL_EMOJI_H
#define GOWL_EMOJI_H

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * GowlEmojiTone:
 * @GOWL_EMOJI_TONE_NONE: the default yellow
 * @GOWL_EMOJI_TONE_LIGHT: U+1F3FB
 * @GOWL_EMOJI_TONE_MEDIUM_LIGHT: U+1F3FC
 * @GOWL_EMOJI_TONE_MEDIUM: U+1F3FD
 * @GOWL_EMOJI_TONE_MEDIUM_DARK: U+1F3FE
 * @GOWL_EMOJI_TONE_DARK: U+1F3FF
 *
 * The skin tone the index shows an emoji that has toned forms in.
 */
typedef enum {
	GOWL_EMOJI_TONE_NONE = 0,
	GOWL_EMOJI_TONE_LIGHT,
	GOWL_EMOJI_TONE_MEDIUM_LIGHT,
	GOWL_EMOJI_TONE_MEDIUM,
	GOWL_EMOJI_TONE_MEDIUM_DARK,
	GOWL_EMOJI_TONE_DARK
} GowlEmojiTone;

/**
 * GOWL_EMOJI_CUSTOM_GROUP:
 *
 * The group your own entries (emoji.yaml) are listed under.
 */
#define GOWL_EMOJI_CUSTOM_GROUP "Custom"

#define GOWL_TYPE_EMOJI (gowl_emoji_get_type())
G_DECLARE_FINAL_TYPE(GowlEmoji, gowl_emoji, GOWL, EMOJI, GObject)

#define GOWL_TYPE_EMOJI_INDEX (gowl_emoji_index_get_type())
G_DECLARE_FINAL_TYPE(GowlEmojiIndex, gowl_emoji_index, GOWL, EMOJI_INDEX, GObject)

/* --- GowlEmoji: one entry, as the index showed it ------------------ */

const gchar *
gowl_emoji_get_text(
	GowlEmoji *self
);

const gchar *
gowl_emoji_get_base_text(
	GowlEmoji *self
);

const gchar *
gowl_emoji_get_name(
	GowlEmoji *self
);

const gchar *
gowl_emoji_get_group(
	GowlEmoji *self
);

const gchar *
gowl_emoji_get_group_slug(
	GowlEmoji *self
);

const gchar *
gowl_emoji_get_subgroup(
	GowlEmoji *self
);

const gchar * const *
gowl_emoji_get_keywords(
	GowlEmoji *self
);

gboolean
gowl_emoji_get_custom(
	GowlEmoji *self
);

gboolean
gowl_emoji_get_favorite(
	GowlEmoji *self
);

guint
gowl_emoji_get_use_count(
	GowlEmoji *self
);

gint64
gowl_emoji_get_last_used(
	GowlEmoji *self
);

/* --- Tables and helpers -------------------------------------------- */

const gchar *
gowl_emoji_unicode_version(void);

gboolean
gowl_emoji_tone_from_string(
	const gchar   *name,
	GowlEmojiTone *tone
);

const gchar *
gowl_emoji_tone_to_string(
	GowlEmojiTone tone
);

gchar *
gowl_emoji_group_slug(
	const gchar *group
);

/* --- GowlEmojiIndex ------------------------------------------------ */

GowlEmojiIndex *
gowl_emoji_index_new(
	const gchar *state_dir,
	const gchar *custom_file
);

GowlEmojiIndex *
gowl_emoji_index_get_default(void);

const gchar *
gowl_emoji_index_get_stats_path(
	GowlEmojiIndex *self
);

const gchar *
gowl_emoji_index_get_custom_file(
	GowlEmojiIndex *self
);

void
gowl_emoji_index_set_custom_file(
	GowlEmojiIndex *self,
	const gchar    *path
);

void
gowl_emoji_index_set_tone(
	GowlEmojiIndex *self,
	GowlEmojiTone   tone
);

GowlEmojiTone
gowl_emoji_index_get_tone(
	GowlEmojiIndex *self
);

gboolean
gowl_emoji_index_refresh(
	GowlEmojiIndex *self
);

gboolean
gowl_emoji_index_reload(
	GowlEmojiIndex  *self,
	GError         **error
);

gchar *
gowl_emoji_index_dup_problem(
	GowlEmojiIndex *self
);

guint
gowl_emoji_index_count(
	GowlEmojiIndex *self
);

guint
gowl_emoji_index_count_custom(
	GowlEmojiIndex *self
);

GPtrArray *
gowl_emoji_index_search(
	GowlEmojiIndex *self,
	const gchar    *query,
	guint           limit
);

GPtrArray *
gowl_emoji_index_recent(
	GowlEmojiIndex *self,
	guint           limit
);

GPtrArray *
gowl_emoji_index_favorites(
	GowlEmojiIndex *self
);

gchar **
gowl_emoji_index_list_groups(
	GowlEmojiIndex *self
);

GPtrArray *
gowl_emoji_index_list_group(
	GowlEmojiIndex *self,
	const gchar    *group
);

GowlEmoji *
gowl_emoji_index_lookup(
	GowlEmojiIndex *self,
	const gchar    *text_or_name
);

gchar *
gowl_emoji_index_apply_tone(
	GowlEmojiIndex *self,
	const gchar    *text,
	GowlEmojiTone   tone
);

void
gowl_emoji_index_note_used(
	GowlEmojiIndex *self,
	const gchar    *text
);

gboolean
gowl_emoji_index_set_favorite(
	GowlEmojiIndex *self,
	const gchar    *text,
	gboolean        favorite
);

G_END_DECLS

#endif /* GOWL_EMOJI_H */
