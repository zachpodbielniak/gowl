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
 * gowl-emoji.c - The emoji index: the compiled-in Unicode table, your
 * own entries, and use counts shared with every other program.
 *
 * THREE LAYERS.
 *
 *   1. The table (gowl-emoji-data.inc): static, the same in every
 *      process.  What it takes work to search -- each name and keyword
 *      case-folded, the toned forms of each emoji, text -> row and
 *      name -> row maps -- is derived once per process (table_init())
 *      and never changes again, so it needs no lock.
 *
 *   2. Your entries (emoji.yaml): kaomoji, symbols, anything that is
 *      text; and extra keywords for any emoji.  Per index, under its
 *      lock, re-read when the file's mtime moves.
 *
 *   3. Use counts (emoji-stats.tsv): one line per emoji you used,
 *      keyed by its UNTONED text, so changing your skin tone keeps
 *      your history.  The compositor, the gowl-emoji command and cmacs
 *      all read and write the same file; each re-reads it when its
 *      mtime moves, which is what makes recents shared.
 *
 * A "ref" below is an int: 0..N-1 a row of the table, N.. one of your
 * entries (N + its index in self->custom).
 */

#include "gowl-emoji.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <yaml-glib.h>
#include <sys/stat.h>
#include <errno.h>
#include <string.h>

/* How often, at most, the index looks at its two files' mtimes. */
#define REFRESH_INTERVAL_US (G_USEC_PER_SEC)

/* Points a use count is worth, and the most uses that still add some. */
#define SCORE_PER_USE   (3)
#define SCORE_USE_CAP   (50)
#define SCORE_FAVORITE  (15)

/*
 * GowlEmojiEntry:
 *
 * One row of the generated table.  @keywords is CLDR's, joined by
 * `|'; @tone is 0 for an untoned emoji, 1..5 for one skin tone, 6 for
 * a sequence that mixes tones; @base is the untoned row of a toned
 * one, or -1.
 */
typedef struct {
	const gchar *text;
	const gchar *name;
	const gchar *keywords;
	guint8       group;
	guint8       subgroup;
	guint8       tone;
	gint16       base;
} GowlEmojiEntry;

#include "gowl-emoji-data.inc"

#define N_ENTRIES ((gint)GOWL_EMOJI_DATA_N_ENTRIES)

/* ------------------------------------------------------------------ */
/* The table, derived once per process                                */
/* ------------------------------------------------------------------ */

typedef struct {
	gchar     ***name_words;   /* [N] folded name, split into words */
	gchar      **names;        /* [N] folded name, whole */
	gchar     ***keywords;     /* [N] folded keywords */
	gint16      *toned;        /* [N * 5] row of each tone, or -1 */
	guint       *group_size;   /* [groups] untoned rows per group */
	GHashTable  *by_text;      /* text without U+FE0F -> row + 1 */
	GHashTable  *by_name;      /* folded name -> row + 1 */
} Table;

static Table table;

/*
 * strip_fe0f:
 *
 * @text without U+FE0F (EF B8 8F), the emoji presentation selector.
 * Some programs send it and some do not, so every lookup compares
 * without it.
 */
static gchar *
strip_fe0f(const gchar *text)
{
	GString *out;
	const gchar *p;

	out = g_string_new(NULL);
	for (p = text; *p != '\0'; p++) {
		if ((guchar)p[0] == 0xEF && (guchar)p[1] == 0xB8 &&
		    (guchar)p[2] == 0x8F) {
			p += 2;
			continue;
		}
		g_string_append_c(out, *p);
	}
	return g_string_free(out, FALSE);
}

/*
 * fold:
 *
 * Case-folded and normalised, so `Café' finds `cafe'... almost: NFKD
 * then dropping combining marks takes the accents off, which is what a
 * person typing on a plain keyboard expects.
 */
static gchar *
fold(const gchar *s)
{
	g_autofree gchar *norm = NULL;
	g_autofree gchar *folded = NULL;
	GString *out;
	const gchar *p;

	if (s == NULL)
		return g_strdup("");
	norm = g_utf8_normalize(s, -1, G_NORMALIZE_NFKD);
	if (norm == NULL)
		return g_utf8_casefold(s, -1);
	folded = g_utf8_casefold(norm, -1);
	out = g_string_new(NULL);
	for (p = folded; *p != '\0'; p = g_utf8_next_char(p)) {
		gunichar c;

		c = g_utf8_get_char(p);
		if (g_unichar_ismark(c))
			continue;
		g_string_append_unichar(out, c);
	}
	return g_string_free(out, FALSE);
}

/* Words of a folded name: split on space, colon, comma, hyphen. */
static gchar **
split_words(const gchar *folded)
{
	return g_strsplit_set(folded, " :,-", -1);
}

static void
table_init(void)
{
	static gsize done = 0;
	gint i;

	if (!g_once_init_enter(&done))
		return;

	table.name_words = g_new0(gchar **, N_ENTRIES);
	table.names = g_new0(gchar *, N_ENTRIES);
	table.keywords = g_new0(gchar **, N_ENTRIES);
	table.toned = g_new(gint16, N_ENTRIES * 5);
	table.group_size = g_new0(guint, GOWL_EMOJI_DATA_N_GROUPS);
	table.by_text = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                      g_free, NULL);
	table.by_name = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                      g_free, NULL);
	for (i = 0; i < N_ENTRIES * 5; i++)
		table.toned[i] = -1;

	for (i = 0; i < N_ENTRIES; i++) {
		const GowlEmojiEntry *e;
		gchar *key;

		e = &gowl_emoji_data[i];
		table.names[i] = fold(e->name);
		table.name_words[i] = split_words(table.names[i]);
		if (e->keywords[0] != '\0') {
			g_autofree gchar *kw = NULL;

			kw = fold(e->keywords);
			table.keywords[i] = g_strsplit(kw, "|", -1);
		} else {
			table.keywords[i] = g_new0(gchar *, 1);
		}

		key = strip_fe0f(e->text);
		if (!g_hash_table_contains(table.by_text, key))
			g_hash_table_insert(table.by_text, key,
			                    GINT_TO_POINTER(i + 1));
		else
			g_free(key);

		if (e->tone == 0) {
			table.group_size[e->group]++;
			if (!g_hash_table_contains(table.by_name, table.names[i]))
				g_hash_table_insert(table.by_name,
				                    g_strdup(table.names[i]),
				                    GINT_TO_POINTER(i + 1));
		} else if (e->tone <= 5 && e->base >= 0) {
			gint slot;

			slot = e->base * 5 + (e->tone - 1);
			if (table.toned[slot] < 0)
				table.toned[slot] = (gint16)i;
		}
	}
	g_once_init_leave(&done, 1);
}

/* The row of @text in the table, or -1. */
static gint
table_row(const gchar *text)
{
	g_autofree gchar *key = NULL;

	key = strip_fe0f(text);
	return GPOINTER_TO_INT(g_hash_table_lookup(table.by_text, key)) - 1;
}

/* The untoned row of row @i (itself when it is untoned). */
static gint
table_base(gint i)
{
	if (i < 0)
		return -1;
	if (gowl_emoji_data[i].tone != 0 && gowl_emoji_data[i].base >= 0)
		return gowl_emoji_data[i].base;
	return i;
}

/* ------------------------------------------------------------------ */
/* GowlEmoji: a snapshot of one entry                                 */
/* ------------------------------------------------------------------ */

struct _GowlEmoji {
	GObject   parent_instance;
	gchar    *text;
	gchar    *base_text;
	gchar    *name;
	gchar    *group;
	gchar    *group_slug;
	gchar    *subgroup;
	gchar   **keywords;
	gboolean  custom;
	gboolean  favorite;
	guint     use_count;
	gint64    last_used;
};

G_DEFINE_FINAL_TYPE(GowlEmoji, gowl_emoji, G_TYPE_OBJECT)

static void
gowl_emoji_finalize(GObject *object)
{
	GowlEmoji *self;

	self = GOWL_EMOJI(object);
	g_free(self->text);
	g_free(self->base_text);
	g_free(self->name);
	g_free(self->group);
	g_free(self->group_slug);
	g_free(self->subgroup);
	g_strfreev(self->keywords);
	G_OBJECT_CLASS(gowl_emoji_parent_class)->finalize(object);
}

static void
gowl_emoji_class_init(GowlEmojiClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = gowl_emoji_finalize;
}

static void
gowl_emoji_init(GowlEmoji *self)
{
	(void)self;
}

/**
 * gowl_emoji_get_text:
 * @self: an emoji
 *
 * The text to insert: the emoji in the index's skin tone when it has
 * one, else the emoji itself (or your entry's text).
 *
 * Returns: (transfer none): UTF-8 text
 */
const gchar *
gowl_emoji_get_text(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), NULL);
	return self->text;
}

/**
 * gowl_emoji_get_base_text:
 * @self: an emoji
 *
 * The emoji without a skin tone -- what its use count is kept under.
 *
 * Returns: (transfer none): UTF-8 text
 */
const gchar *
gowl_emoji_get_base_text(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), NULL);
	return self->base_text;
}

/**
 * gowl_emoji_get_name:
 * @self: an emoji
 *
 * Returns: (transfer none): its Unicode name (`thumbs up'), or the
 *   name you gave your entry
 */
const gchar *
gowl_emoji_get_name(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), NULL);
	return self->name;
}

/**
 * gowl_emoji_get_group:
 * @self: an emoji
 *
 * Returns: (transfer none): its group (`Smileys & Emotion', or
 *   %GOWL_EMOJI_CUSTOM_GROUP / your entry's own group)
 */
const gchar *
gowl_emoji_get_group(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), NULL);
	return self->group;
}

/**
 * gowl_emoji_get_group_slug:
 * @self: an emoji
 *
 * Returns: (transfer none): its group as a short id (`smileys')
 */
const gchar *
gowl_emoji_get_group_slug(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), NULL);
	return self->group_slug;
}

/**
 * gowl_emoji_get_subgroup:
 * @self: an emoji
 *
 * Returns: (transfer none): its Unicode subgroup (`face-smiling'), or
 *   an empty string for your entries
 */
const gchar *
gowl_emoji_get_subgroup(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), NULL);
	return self->subgroup;
}

/**
 * gowl_emoji_get_keywords:
 * @self: an emoji
 *
 * CLDR's keywords for it, then yours (emoji.yaml), case-folded.
 *
 * Returns: (transfer none) (array zero-terminated=1): the keywords
 */
const gchar * const *
gowl_emoji_get_keywords(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), NULL);
	return (const gchar * const *)self->keywords;
}

/**
 * gowl_emoji_get_custom:
 * @self: an emoji
 *
 * Returns: %TRUE for one of your own entries (emoji.yaml)
 */
gboolean
gowl_emoji_get_custom(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), FALSE);
	return self->custom;
}

/**
 * gowl_emoji_get_favorite:
 * @self: an emoji
 *
 * Returns: %TRUE when it is marked a favourite
 */
gboolean
gowl_emoji_get_favorite(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), FALSE);
	return self->favorite;
}

/**
 * gowl_emoji_get_use_count:
 * @self: an emoji
 *
 * Returns: how many times it was inserted, by any program sharing the
 *   stats file
 */
guint
gowl_emoji_get_use_count(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), 0);
	return self->use_count;
}

/**
 * gowl_emoji_get_last_used:
 * @self: an emoji
 *
 * Returns: when it was last inserted, in Unix seconds, or 0
 */
gint64
gowl_emoji_get_last_used(GowlEmoji *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI(self), 0);
	return self->last_used;
}

/* ------------------------------------------------------------------ */
/* Tables and helpers                                                 */
/* ------------------------------------------------------------------ */

static const gchar *const tone_names[] = {
	"none", "light", "medium-light", "medium", "medium-dark", "dark"
};

/**
 * gowl_emoji_unicode_version:
 *
 * Returns: (transfer none): the Unicode emoji version the compiled-in
 *   table was generated from (`17.0')
 */
const gchar *
gowl_emoji_unicode_version(void)
{
	return GOWL_EMOJI_DATA_UNICODE_VERSION;
}

/**
 * gowl_emoji_tone_from_string:
 * @name: (nullable): `none', `light', `medium-light', `medium',
 *   `medium-dark' or `dark' (an underscore works for the hyphen, and
 *   0..5 as well); %NULL or empty is `none'
 * @tone: (out): the tone
 *
 * Returns: %FALSE when @name is none of them (@tone is then `none')
 */
gboolean
gowl_emoji_tone_from_string(
	const gchar   *name,
	GowlEmojiTone *tone
){
	g_autofree gchar *n = NULL;
	guint i;

	*tone = GOWL_EMOJI_TONE_NONE;
	if (name == NULL || name[0] == '\0')
		return TRUE;
	n = g_ascii_strdown(name, -1);
	g_strdelimit(n, "_", '-');
	for (i = 0; i < G_N_ELEMENTS(tone_names); i++) {
		gchar digit[2];

		digit[0] = (gchar)('0' + i);
		digit[1] = '\0';
		if (g_strcmp0(n, tone_names[i]) == 0 || g_strcmp0(n, digit) == 0) {
			*tone = (GowlEmojiTone)i;
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * gowl_emoji_tone_to_string:
 * @tone: a tone
 *
 * Returns: (transfer none): its name, as gowl_emoji_tone_from_string()
 *   reads it
 */
const gchar *
gowl_emoji_tone_to_string(GowlEmojiTone tone)
{
	if ((guint)tone >= G_N_ELEMENTS(tone_names))
		return tone_names[0];
	return tone_names[tone];
}

/**
 * gowl_emoji_group_slug:
 * @group: a group name
 *
 * A short id for @group: the part before ` & ', lower-cased, with
 * anything that is not a letter or digit turned into `-'.  `Smileys &
 * Emotion' is `smileys', `Food & Drink' `food', `My Stuff' `my-stuff'.
 *
 * Returns: (transfer full): the slug
 */
gchar *
gowl_emoji_group_slug(const gchar *group)
{
	g_autofree gchar *head = NULL;
	const gchar *amp;
	GString *out;
	const gchar *p;
	gboolean dash;

	if (group == NULL)
		return g_strdup("");
	amp = strstr(group, " & ");
	head = amp ? g_strndup(group, (gsize)(amp - group)) : g_strdup(group);
	out = g_string_new(NULL);
	dash = FALSE;
	for (p = head; *p != '\0'; p++) {
		if (g_ascii_isalnum(*p)) {
			if (dash && out->len > 0)
				g_string_append_c(out, '-');
			g_string_append_c(out, g_ascii_tolower(*p));
			dash = FALSE;
		} else {
			dash = TRUE;
		}
	}
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------ */
/* GowlEmojiIndex                                                     */
/* ------------------------------------------------------------------ */

/* One line of emoji-stats.tsv. */
typedef struct {
	guint    count;
	gint64   last;
	gboolean fav;
} StatRec;

/* One of your entries. */
typedef struct {
	gchar  *text;
	gchar  *name;
	gchar  *group;
	gchar  *folded_name;
	gchar **name_words;
	gchar **keywords;       /* folded */
} CustomEntry;

static void
custom_entry_free(gpointer p)
{
	CustomEntry *c;

	c = p;
	g_free(c->text);
	g_free(c->name);
	g_free(c->group);
	g_free(c->folded_name);
	g_strfreev(c->name_words);
	g_strfreev(c->keywords);
	g_free(c);
}

struct _GowlEmojiIndex {
	GObject        parent_instance;
	GMutex         lock;
	gchar         *state_dir;
	gchar         *stats_path;
	gchar         *custom_file;
	GowlEmojiTone  tone;
	gint64         last_check;      /* monotonic usec */
	gboolean       loaded;
	gint64         stats_mtime;     /* ns, 0 when absent */
	gint64         custom_mtime;
	GHashTable    *stats;           /* key -> StatRec* */
	GPtrArray     *custom;          /* CustomEntry* */
	GHashTable    *extra_kw;        /* text without FE0F -> GStrv */
	gchar         *problem;
};

G_DEFINE_FINAL_TYPE(GowlEmojiIndex, gowl_emoji_index, G_TYPE_OBJECT)

static void
gowl_emoji_index_finalize(GObject *object)
{
	GowlEmojiIndex *self;

	self = GOWL_EMOJI_INDEX(object);
	g_mutex_clear(&self->lock);
	g_free(self->state_dir);
	g_free(self->stats_path);
	g_free(self->custom_file);
	g_hash_table_unref(self->stats);
	g_ptr_array_unref(self->custom);
	g_hash_table_unref(self->extra_kw);
	g_free(self->problem);
	G_OBJECT_CLASS(gowl_emoji_index_parent_class)->finalize(object);
}

static void
gowl_emoji_index_class_init(GowlEmojiIndexClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = gowl_emoji_index_finalize;
}

static void
gowl_emoji_index_init(GowlEmojiIndex *self)
{
	g_mutex_init(&self->lock);
	self->stats = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                    g_free, g_free);
	self->custom = g_ptr_array_new_with_free_func(custom_entry_free);
	self->extra_kw = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                       g_free,
	                                       (GDestroyNotify)g_strfreev);
}

/**
 * gowl_emoji_index_new:
 * @state_dir: (nullable): where emoji-stats.tsv lives; %NULL for
 *   $XDG_STATE_HOME/gowl
 * @custom_file: (nullable): your entries; %NULL for
 *   $XDG_CONFIG_HOME/gowl/emoji.yaml
 *
 * Makes an index.  Nothing is read until it is first asked.
 *
 * Returns: (transfer full): the index
 */
GowlEmojiIndex *
gowl_emoji_index_new(
	const gchar *state_dir,
	const gchar *custom_file
){
	GowlEmojiIndex *self;

	table_init();
	self = g_object_new(GOWL_TYPE_EMOJI_INDEX, NULL);
	self->state_dir = state_dir ? g_strdup(state_dir)
		: g_build_filename(g_get_user_state_dir(), "gowl", NULL);
	self->stats_path = g_build_filename(self->state_dir,
	                                    "emoji-stats.tsv", NULL);
	self->custom_file = custom_file ? g_strdup(custom_file)
		: g_build_filename(g_get_user_config_dir(), "gowl",
		                   "emoji.yaml", NULL);
	return self;
}

/**
 * gowl_emoji_index_get_default:
 *
 * The process's index over the default files.  Made on first call and
 * kept for the life of the process.
 *
 * Returns: (transfer none): the default index
 */
GowlEmojiIndex *
gowl_emoji_index_get_default(void)
{
	static GowlEmojiIndex *index = NULL;

	if (g_once_init_enter(&index)) {
		GowlEmojiIndex *x;

		x = gowl_emoji_index_new(NULL, NULL);
		g_once_init_leave(&index, x);
	}
	return index;
}

/**
 * gowl_emoji_index_get_stats_path:
 * @self: an index
 *
 * Returns: (transfer none): the use-count file
 */
const gchar *
gowl_emoji_index_get_stats_path(GowlEmojiIndex *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), NULL);
	return self->stats_path;
}

/**
 * gowl_emoji_index_get_custom_file:
 * @self: an index
 *
 * Returns: (transfer none): the file your entries are read from
 */
const gchar *
gowl_emoji_index_get_custom_file(GowlEmojiIndex *self)
{
	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), NULL);
	return self->custom_file;
}

/* --- Files --------------------------------------------------------- */

/* The mtime of @path in nanoseconds, or 0 when it is not there. */
static gint64
file_mtime(const gchar *path)
{
	struct stat st;

	if (g_stat(path, &st) != 0)
		return 0;
	return (gint64)st.st_mtim.tv_sec * G_GINT64_CONSTANT(1000000000)
	       + (gint64)st.st_mtim.tv_nsec;
}

/*
 * stats_load_locked:
 *
 * emoji-stats.tsv: "<text>\t<count>\t<last-used unix seconds>\t<0|1>"
 * per line, the last field the favourite flag.  Text with a tab or a
 * newline is never stored (note_used refuses it), so there is nothing
 * to escape.
 */
static void
stats_load_locked(GowlEmojiIndex *self)
{
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	g_hash_table_remove_all(self->stats);
	self->stats_mtime = file_mtime(self->stats_path);
	if (!g_file_get_contents(self->stats_path, &text, NULL, NULL))
		return;
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_auto(GStrv) f = NULL;
		StatRec *r;

		f = g_strsplit(lines[i], "\t", 4);
		if (g_strv_length(f) < 3 || f[0][0] == '\0')
			continue;
		r = g_new0(StatRec, 1);
		r->count = (guint)g_ascii_strtoull(f[1], NULL, 10);
		r->last = g_ascii_strtoll(f[2], NULL, 10);
		r->fav = f[3] != NULL && f[3][0] == '1';
		g_hash_table_replace(self->stats, g_strdup(f[0]), r);
	}
}

static void
stats_save_locked(GowlEmojiIndex *self)
{
	g_autoptr(GString) out = NULL;
	g_autoptr(GError) err = NULL;
	GHashTableIter it;
	gpointer k;
	gpointer v;

	out = g_string_new(NULL);
	g_hash_table_iter_init(&it, self->stats);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		StatRec *r;

		r = v;
		if (r->count == 0 && !r->fav)
			continue;
		g_string_append_printf(out, "%s\t%u\t%" G_GINT64_FORMAT "\t%d\n",
		                       (const gchar *)k, r->count, r->last,
		                       r->fav ? 1 : 0);
	}
	if (g_mkdir_with_parents(self->state_dir, 0755) != 0) {
		g_debug("%s: cannot create folder: %s", self->state_dir,
		        g_strerror(errno));
		return;
	}
	if (!g_file_set_contents(self->stats_path, out->str, -1, &err)) {
		g_debug("%s: %s", self->stats_path, err->message);
		return;
	}
	/* Our own write is not news: remember its mtime. */
	self->stats_mtime = file_mtime(self->stats_path);
}

/* A YAML node as a list of folded strings: a scalar or a sequence. */
static gchar **
yaml_folded_list(YamlNode *node)
{
	GPtrArray *out;

	out = g_ptr_array_new();
	if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
		g_ptr_array_add(out, fold(yaml_node_get_scalar(node)));
	} else if (node != NULL &&
	           yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
		YamlSequence *seq;
		guint i;

		seq = yaml_node_get_sequence(node);
		for (i = 0; i < yaml_sequence_get_length(seq); i++) {
			const gchar *s;

			s = yaml_sequence_get_string_element(seq, i);
			if (s != NULL && s[0] != '\0')
				g_ptr_array_add(out, fold(s));
		}
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

static const gchar *
map_string(
	YamlMapping *map,
	const gchar *key
){
	YamlNode *node;

	if (!yaml_mapping_has_member(map, key))
		return NULL;
	node = yaml_mapping_get_member(map, key);
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return NULL;
	return yaml_node_get_scalar(node);
}

/*
 * custom_load_locked:
 *
 * Reads emoji.yaml:
 *
 *   entries:
 *     - text: "¯\_(ツ)_/¯"
 *       name: shrug
 *       keywords: [kaomoji, whatever]
 *       group: Kaomoji          # optional; Custom otherwise
 *   keywords:
 *     "🔥": [lit, hot]
 *
 * A missing file is no entries and no problem.  A file that does not
 * parse leaves no entries and says why in self->problem, which
 * `emoji-status' and the CLI show; an entry without text is skipped
 * and named there too.  Returns FALSE with @error set when the file
 * exists and could not be read as YAML.
 */
static gboolean
custom_load_locked(
	GowlEmojiIndex  *self,
	GError         **error
){
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) err = NULL;
	g_autoptr(GString) problems = NULL;
	YamlNode *root;
	YamlMapping *map;
	YamlSequence *entries;
	YamlMapping *kw;
	guint i;

	g_ptr_array_set_size(self->custom, 0);
	g_hash_table_remove_all(self->extra_kw);
	g_clear_pointer(&self->problem, g_free);
	self->custom_mtime = file_mtime(self->custom_file);
	if (self->custom_mtime == 0)
		return TRUE;

	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, self->custom_file, &err)) {
		self->problem = g_strdup_printf("%s: %s", self->custom_file,
		                                err->message);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s",
		            self->problem);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL)
		return TRUE;
	if (yaml_node_get_node_type(root) != YAML_NODE_MAPPING) {
		self->problem = g_strdup_printf("%s: the top level must be a "
		                                "mapping (entries:, keywords:)",
		                                self->custom_file);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s",
		            self->problem);
		return FALSE;
	}
	map = yaml_node_get_mapping(root);
	problems = g_string_new(NULL);

	/* Your entries. */
	entries = yaml_mapping_has_member(map, "entries")
		? yaml_mapping_get_sequence_member(map, "entries") : NULL;
	for (i = 0; entries != NULL && i < yaml_sequence_get_length(entries); i++) {
		YamlMapping *m;
		const gchar *text;
		const gchar *name;
		const gchar *group;
		CustomEntry *c;

		m = yaml_sequence_get_mapping_element(entries, i);
		text = m ? map_string(m, "text") : NULL;
		if (text == NULL || text[0] == '\0' || strpbrk(text, "\t\n") != NULL) {
			g_string_append_printf(problems, "%sentries[%u] has no "
			                       "usable text", problems->len ? "; " : "",
			                       i);
			continue;
		}
		name = map_string(m, "name");
		group = map_string(m, "group");
		c = g_new0(CustomEntry, 1);
		c->text = g_strdup(text);
		c->name = g_strdup(name ? name : text);
		c->group = g_strdup(group && group[0] ? group
		                                      : GOWL_EMOJI_CUSTOM_GROUP);
		c->folded_name = fold(c->name);
		c->name_words = split_words(c->folded_name);
		c->keywords = yaml_folded_list(yaml_mapping_has_member(m, "keywords")
			? yaml_mapping_get_member(m, "keywords") : NULL);
		g_ptr_array_add(self->custom, c);
	}

	/* Extra keywords for existing emoji. */
	kw = yaml_mapping_has_member(map, "keywords")
		? yaml_mapping_get_mapping_member(map, "keywords") : NULL;
	for (i = 0; kw != NULL && i < yaml_mapping_get_size(kw); i++) {
		const gchar *key;

		key = yaml_mapping_get_key(kw, i);
		if (key == NULL || key[0] == '\0')
			continue;
		g_hash_table_replace(self->extra_kw, strip_fe0f(key),
		                     yaml_folded_list(yaml_mapping_get_value(kw, i)));
	}

	if (problems->len > 0)
		self->problem = g_strdup_printf("%s: %s", self->custom_file,
		                                problems->str);
	return TRUE;
}

/*
 * refresh_locked:
 *
 * Reads whichever of the two files changed since last time.  With
 * @force, looks now; otherwise at most once a second.  Returns TRUE
 * when anything was re-read.
 */
static gboolean
refresh_locked(
	GowlEmojiIndex *self,
	gboolean        force
){
	gint64 now;
	gboolean changed;

	now = g_get_monotonic_time();
	if (self->loaded && !force && now - self->last_check < REFRESH_INTERVAL_US)
		return FALSE;
	self->last_check = now;
	changed = FALSE;
	if (!self->loaded || file_mtime(self->stats_path) != self->stats_mtime) {
		stats_load_locked(self);
		changed = TRUE;
	}
	if (!self->loaded || file_mtime(self->custom_file) != self->custom_mtime) {
		custom_load_locked(self, NULL);
		changed = TRUE;
	}
	self->loaded = TRUE;
	return changed;
}

/**
 * gowl_emoji_index_set_custom_file:
 * @self: an index
 * @path: (nullable): your entries file; %NULL for the default
 *
 * Reads from another file from now on.
 */
void
gowl_emoji_index_set_custom_file(
	GowlEmojiIndex *self,
	const gchar    *path
){
	g_return_if_fail(GOWL_IS_EMOJI_INDEX(self));
	g_mutex_lock(&self->lock);
	g_free(self->custom_file);
	self->custom_file = (path != NULL && path[0] != '\0') ? g_strdup(path)
		: g_build_filename(g_get_user_config_dir(), "gowl",
		                   "emoji.yaml", NULL);
	custom_load_locked(self, NULL);
	g_mutex_unlock(&self->lock);
}

/**
 * gowl_emoji_index_set_tone:
 * @self: an index
 * @tone: the skin tone to show toned emoji in
 */
void
gowl_emoji_index_set_tone(
	GowlEmojiIndex *self,
	GowlEmojiTone   tone
){
	g_return_if_fail(GOWL_IS_EMOJI_INDEX(self));
	g_mutex_lock(&self->lock);
	self->tone = ((guint)tone <= GOWL_EMOJI_TONE_DARK) ? tone
	                                                   : GOWL_EMOJI_TONE_NONE;
	g_mutex_unlock(&self->lock);
}

/**
 * gowl_emoji_index_get_tone:
 * @self: an index
 *
 * Returns: the skin tone toned emoji are shown in
 */
GowlEmojiTone
gowl_emoji_index_get_tone(GowlEmojiIndex *self)
{
	GowlEmojiTone tone;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), GOWL_EMOJI_TONE_NONE);
	g_mutex_lock(&self->lock);
	tone = self->tone;
	g_mutex_unlock(&self->lock);
	return tone;
}

/**
 * gowl_emoji_index_refresh:
 * @self: an index
 *
 * Re-reads emoji.yaml and emoji-stats.tsv when either changed -- at
 * most once a second, so it is cheap to call before every question.
 *
 * Returns: %TRUE when something was re-read
 */
gboolean
gowl_emoji_index_refresh(GowlEmojiIndex *self)
{
	gboolean r;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), FALSE);
	g_mutex_lock(&self->lock);
	r = refresh_locked(self, FALSE);
	g_mutex_unlock(&self->lock);
	return r;
}

/**
 * gowl_emoji_index_reload:
 * @self: an index
 * @error: (out) (optional): why emoji.yaml could not be read
 *
 * Re-reads both files now.
 *
 * Returns: %FALSE when emoji.yaml exists and does not parse
 */
gboolean
gowl_emoji_index_reload(
	GowlEmojiIndex  *self,
	GError         **error
){
	gboolean ok;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), FALSE);
	g_mutex_lock(&self->lock);
	stats_load_locked(self);
	ok = custom_load_locked(self, error);
	self->loaded = TRUE;
	self->last_check = g_get_monotonic_time();
	g_mutex_unlock(&self->lock);
	return ok;
}

/**
 * gowl_emoji_index_dup_problem:
 * @self: an index
 *
 * What was wrong with emoji.yaml when it was last read.
 *
 * Returns: (transfer full) (nullable): the problem, or %NULL
 */
gchar *
gowl_emoji_index_dup_problem(GowlEmojiIndex *self)
{
	gchar *p;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), NULL);
	g_mutex_lock(&self->lock);
	refresh_locked(self, FALSE);
	p = g_strdup(self->problem);
	g_mutex_unlock(&self->lock);
	return p;
}

/**
 * gowl_emoji_index_count:
 * @self: an index
 *
 * Returns: how many emoji it can show: the table's untoned ones plus
 *   your entries
 */
guint
gowl_emoji_index_count(GowlEmojiIndex *self)
{
	guint n;
	guint i;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), 0);
	n = 0;
	for (i = 0; i < GOWL_EMOJI_DATA_N_GROUPS; i++)
		n += table.group_size[i];
	return n + gowl_emoji_index_count_custom(self);
}

/**
 * gowl_emoji_index_count_custom:
 * @self: an index
 *
 * Returns: how many entries emoji.yaml has
 */
guint
gowl_emoji_index_count_custom(GowlEmojiIndex *self)
{
	guint n;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), 0);
	g_mutex_lock(&self->lock);
	refresh_locked(self, FALSE);
	n = self->custom->len;
	g_mutex_unlock(&self->lock);
	return n;
}

/* --- Refs and snapshots -------------------------------------------- */

/* The stats key of ref @r: its untoned text, without U+FE0F. */
static gchar *
ref_key(
	GowlEmojiIndex *self,
	gint            r
){
	if (r < N_ENTRIES)
		return strip_fe0f(gowl_emoji_data[table_base(r)].text);
	return g_strdup(((CustomEntry *)g_ptr_array_index(self->custom,
	                                                  r - N_ENTRIES))->text);
}

static StatRec *
ref_stat(
	GowlEmojiIndex *self,
	gint            r
){
	g_autofree gchar *key = NULL;

	key = ref_key(self, r);
	return g_hash_table_lookup(self->stats, key);
}

/* The row of @base in @tone, or @base when it has no such form. */
static gint
toned_row(
	gint          base,
	GowlEmojiTone tone
){
	gint t;

	if (tone == GOWL_EMOJI_TONE_NONE || base < 0)
		return base;
	t = table.toned[base * 5 + ((gint)tone - 1)];
	return t >= 0 ? t : base;
}

/* The ref of @text (a table emoji in any tone, or your entry), or -1. */
static gint
resolve_text_locked(
	GowlEmojiIndex *self,
	const gchar    *text
){
	gint row;
	guint i;

	row = table_row(text);
	if (row >= 0)
		return row;
	for (i = 0; i < self->custom->len; i++) {
		CustomEntry *c;

		c = g_ptr_array_index(self->custom, i);
		if (g_strcmp0(c->text, text) == 0)
			return N_ENTRIES + (gint)i;
	}
	return -1;
}

static GowlEmoji *
snapshot_locked(
	GowlEmojiIndex *self,
	gint            r
){
	GowlEmoji *e;
	StatRec *st;
	GPtrArray *kw;
	gchar **extra;
	guint i;

	e = g_object_new(GOWL_TYPE_EMOJI, NULL);
	kw = g_ptr_array_new();
	if (r < N_ENTRIES) {
		const GowlEmojiEntry *row;
		g_autofree gchar *key = NULL;
		gint base;

		base = table_base(r);
		row = &gowl_emoji_data[base];
		/* A toned row asked for by its own text stays in that tone. */
		e->text = g_strdup(gowl_emoji_data[r != base ? r
			: toned_row(base, self->tone)].text);
		e->base_text = g_strdup(row->text);
		e->name = g_strdup(row->name);
		e->group = g_strdup(gowl_emoji_data_groups[row->group]);
		e->subgroup = g_strdup(gowl_emoji_data_subgroups[row->subgroup]);
		for (i = 0; table.keywords[base][i] != NULL; i++)
			g_ptr_array_add(kw, g_strdup(table.keywords[base][i]));
		key = strip_fe0f(row->text);
		extra = g_hash_table_lookup(self->extra_kw, key);
	} else {
		CustomEntry *c;

		c = g_ptr_array_index(self->custom, r - N_ENTRIES);
		e->text = g_strdup(c->text);
		e->base_text = g_strdup(c->text);
		e->name = g_strdup(c->name);
		e->group = g_strdup(c->group);
		e->subgroup = g_strdup("");
		e->custom = TRUE;
		for (i = 0; c->keywords[i] != NULL; i++)
			g_ptr_array_add(kw, g_strdup(c->keywords[i]));
		extra = g_hash_table_lookup(self->extra_kw, c->text);
	}
	for (i = 0; extra != NULL && extra[i] != NULL; i++)
		g_ptr_array_add(kw, g_strdup(extra[i]));
	g_ptr_array_add(kw, NULL);
	e->keywords = (gchar **)g_ptr_array_free(kw, FALSE);
	e->group_slug = gowl_emoji_group_slug(e->group);
	st = ref_stat(self, r);
	if (st != NULL) {
		e->favorite = st->fav;
		e->use_count = st->count;
		e->last_used = st->last;
	}
	return e;
}

/* --- Search -------------------------------------------------------- */

static gboolean
words_have(
	gchar      **words,
	const gchar *w,
	gboolean     prefix
){
	guint i;

	for (i = 0; words != NULL && words[i] != NULL; i++) {
		if (words[i][0] == '\0')
			continue;
		if (prefix ? g_str_has_prefix(words[i], w)
		           : g_strcmp0(words[i], w) == 0)
			return TRUE;
	}
	return FALSE;
}

static gboolean
words_contain(
	gchar      **words,
	const gchar *w
){
	guint i;

	for (i = 0; words != NULL && words[i] != NULL; i++)
		if (strstr(words[i], w) != NULL)
			return TRUE;
	return FALSE;
}

/*
 * word_score:
 *
 * How well one query word @w matches an emoji: a word of its name
 * beats a keyword, whole beats a prefix, and a prefix beats somewhere
 * in the middle (which counts only from three letters, or `a' would
 * match half the table).  0 is no match.
 */
static gint
word_score(
	gchar      **name_words,
	const gchar *name,
	gchar      **keywords,
	gchar      **extra,
	const gchar *w
){
	if (words_have(name_words, w, FALSE))
		return 70;
	if (words_have(name_words, w, TRUE))
		return 50;
	if (words_have(keywords, w, FALSE) || words_have(extra, w, FALSE))
		return 45;
	if (words_have(keywords, w, TRUE) || words_have(extra, w, TRUE))
		return 30;
	if (strlen(w) >= 3 && strstr(name, w) != NULL)
		return 15;
	if (strlen(w) >= 3 && (words_contain(keywords, w) ||
	                       words_contain(extra, w)))
		return 8;
	return 0;
}

typedef struct {
	gint r;
	gint score;
} Hit;

static gint
hit_cmp(
	gconstpointer a,
	gconstpointer b
){
	const Hit *x;
	const Hit *y;

	x = a;
	y = b;
	if (x->score != y->score)
		return y->score - x->score;
	return x->r - y->r;
}

/*
 * query_words:
 *
 * The query as folded words.  `:thumbs_up:' (the shortcode habit) is
 * `thumbs up'.
 */
static gchar **
query_words(
	const gchar  *query,
	gchar       **whole
){
	g_autofree gchar *q = NULL;
	g_autofree gchar *f = NULL;
	GPtrArray *out;
	gchar **parts;
	guint i;

	q = g_strdup(query);
	g_strstrip(q);
	while (q[0] == ':')
		memmove(q, q + 1, strlen(q));
	while (q[0] != '\0' && q[strlen(q) - 1] == ':')
		q[strlen(q) - 1] = '\0';
	g_strdelimit(q, "_", ' ');
	f = fold(q);
	*whole = g_strdup(f);
	parts = g_strsplit_set(f, " \t", -1);
	out = g_ptr_array_new();
	for (i = 0; parts[i] != NULL; i++) {
		if (parts[i][0] != '\0')
			g_ptr_array_add(out, parts[i]);
		else
			g_free(parts[i]);
	}
	g_free(parts);
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

static gint
use_bonus(StatRec *st)
{
	if (st == NULL)
		return 0;
	return (gint)MIN(st->count, (guint)SCORE_USE_CAP) * SCORE_PER_USE
	       + (st->fav ? SCORE_FAVORITE : 0);
}

/**
 * gowl_emoji_index_search:
 * @self: an index
 * @query: (nullable): words to look for; every one must match the
 *   name, a keyword (CLDR's or yours) or the emoji itself
 * @limit: the most to return; 0 for all
 *
 * Emoji whose name or keywords match every word of @query, best first:
 * a whole word of the name beats a keyword, a keyword beats part of a
 * word, and what you use often or marked a favourite rises.  An empty
 * @query lists everything in Unicode order.
 *
 * Returns: (transfer full) (element-type GowlEmoji): the matches
 */
GPtrArray *
gowl_emoji_index_search(
	GowlEmojiIndex *self,
	const gchar    *query,
	guint           limit
){
	g_auto(GStrv) words = NULL;
	g_autofree gchar *whole = NULL;
	g_autoptr(GArray) hits = NULL;
	GPtrArray *out;
	gint exact;
	gint n;
	gint r;
	guint i;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), NULL);
	out = g_ptr_array_new_with_free_func(g_object_unref);
	hits = g_array_new(FALSE, FALSE, sizeof(Hit));
	words = query_words(query != NULL ? query : "", &whole);

	g_mutex_lock(&self->lock);
	refresh_locked(self, FALSE);
	n = N_ENTRIES + (gint)self->custom->len;

	/* The emoji itself, pasted into the search, comes first. */
	exact = (query != NULL && query[0] != '\0')
		? resolve_text_locked(self, query) : -1;
	if (exact >= 0 && exact < N_ENTRIES)
		exact = table_base(exact);

	for (r = 0; r < n; r++) {
		gchar **name_words;
		const gchar *name;
		gchar **keywords;
		gchar **extra;
		g_autofree gchar *key = NULL;
		Hit h;

		if (r < N_ENTRIES) {
			if (gowl_emoji_data[r].tone != 0)
				continue;
			name_words = table.name_words[r];
			name = table.names[r];
			keywords = table.keywords[r];
		} else {
			CustomEntry *c;

			c = g_ptr_array_index(self->custom, r - N_ENTRIES);
			name_words = c->name_words;
			name = c->folded_name;
			keywords = c->keywords;
		}
		key = ref_key(self, r);
		extra = g_hash_table_lookup(self->extra_kw, key);

		h.r = r;
		h.score = 0;
		if (r == exact) {
			h.score = 1000;
		} else if (words[0] != NULL) {
			for (i = 0; words[i] != NULL; i++) {
				gint s;

				s = word_score(name_words, name, keywords, extra, words[i]);
				if (s == 0)
					break;
				h.score += s;
			}
			if (words[i] != NULL)
				continue;
			if (g_strcmp0(name, whole) == 0)
				h.score += 100;
			/* You wrote it down yourself: on a tie, yours first. */
			if (r >= N_ENTRIES)
				h.score += 5;
		}
		if (words[0] != NULL || r == exact)
			h.score += use_bonus(g_hash_table_lookup(self->stats, key));
		g_array_append_val(hits, h);
	}
	if (words[0] != NULL)
		g_array_sort(hits, hit_cmp);

	for (i = 0; i < hits->len && (limit == 0 || out->len < limit); i++)
		g_ptr_array_add(out, snapshot_locked(self,
		                                     g_array_index(hits, Hit, i).r));
	g_mutex_unlock(&self->lock);
	return out;
}

typedef struct {
	gint    r;
	gint64  last;
	guint   count;
} Use;

static gint
use_by_last(
	gconstpointer a,
	gconstpointer b
){
	const Use *x;
	const Use *y;

	x = a;
	y = b;
	if (x->last != y->last)
		return x->last < y->last ? 1 : -1;
	return x->r - y->r;
}

static gint
use_by_count(
	gconstpointer a,
	gconstpointer b
){
	const Use *x;
	const Use *y;

	x = a;
	y = b;
	if (x->count != y->count)
		return x->count < y->count ? 1 : -1;
	return x->r - y->r;
}

/* Every stats line that still names an emoji, as Use records. */
static GArray *
uses_locked(
	GowlEmojiIndex *self,
	gboolean        favorites_only
){
	GArray *uses;
	GHashTableIter it;
	gpointer k;
	gpointer v;

	uses = g_array_new(FALSE, FALSE, sizeof(Use));
	g_hash_table_iter_init(&it, self->stats);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		StatRec *st;
		Use u;

		st = v;
		if (favorites_only ? !st->fav : st->last <= 0)
			continue;
		u.r = resolve_text_locked(self, k);
		if (u.r < 0)
			continue;
		if (u.r < N_ENTRIES)
			u.r = table_base(u.r);
		u.last = st->last;
		u.count = st->count;
		g_array_append_val(uses, u);
	}
	return uses;
}

/**
 * gowl_emoji_index_recent:
 * @self: an index
 * @limit: the most to return; 0 for all
 *
 * The emoji you used, last first -- in any program that shares the
 * stats file.
 *
 * Returns: (transfer full) (element-type GowlEmoji): the emoji
 */
GPtrArray *
gowl_emoji_index_recent(
	GowlEmojiIndex *self,
	guint           limit
){
	g_autoptr(GArray) uses = NULL;
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), NULL);
	out = g_ptr_array_new_with_free_func(g_object_unref);
	g_mutex_lock(&self->lock);
	refresh_locked(self, FALSE);
	uses = uses_locked(self, FALSE);
	g_array_sort(uses, use_by_last);
	for (i = 0; i < uses->len && (limit == 0 || out->len < limit); i++)
		g_ptr_array_add(out, snapshot_locked(self,
		                                     g_array_index(uses, Use, i).r));
	g_mutex_unlock(&self->lock);
	return out;
}

/**
 * gowl_emoji_index_favorites:
 * @self: an index
 *
 * The emoji marked favourites, the most used first.
 *
 * Returns: (transfer full) (element-type GowlEmoji): the emoji
 */
GPtrArray *
gowl_emoji_index_favorites(GowlEmojiIndex *self)
{
	g_autoptr(GArray) uses = NULL;
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), NULL);
	out = g_ptr_array_new_with_free_func(g_object_unref);
	g_mutex_lock(&self->lock);
	refresh_locked(self, FALSE);
	uses = uses_locked(self, TRUE);
	g_array_sort(uses, use_by_count);
	for (i = 0; i < uses->len; i++)
		g_ptr_array_add(out, snapshot_locked(self,
		                                     g_array_index(uses, Use, i).r));
	g_mutex_unlock(&self->lock);
	return out;
}

/**
 * gowl_emoji_index_list_groups:
 * @self: an index
 *
 * The groups that have something in them: Unicode's, in Unicode's
 * order, then those of your entries.
 *
 * Returns: (transfer full) (array zero-terminated=1): the group names
 */
gchar **
gowl_emoji_index_list_groups(GowlEmojiIndex *self)
{
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), NULL);
	out = g_ptr_array_new();
	for (i = 0; i < GOWL_EMOJI_DATA_N_GROUPS; i++)
		if (table.group_size[i] > 0)
			g_ptr_array_add(out, g_strdup(gowl_emoji_data_groups[i]));
	g_mutex_lock(&self->lock);
	refresh_locked(self, FALSE);
	for (i = 0; i < self->custom->len; i++) {
		CustomEntry *c;
		guint j;
		gboolean seen;

		c = g_ptr_array_index(self->custom, i);
		seen = FALSE;
		for (j = 0; j < out->len; j++)
			if (g_strcmp0(g_ptr_array_index(out, j), c->group) == 0)
				seen = TRUE;
		if (!seen)
			g_ptr_array_add(out, g_strdup(c->group));
	}
	g_mutex_unlock(&self->lock);
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/* @group names @name: the same ignoring case, or its slug. */
static gboolean
group_matches(
	const gchar *name,
	const gchar *group
){
	g_autofree gchar *slug = NULL;

	if (g_ascii_strcasecmp(name, group) == 0)
		return TRUE;
	slug = gowl_emoji_group_slug(name);
	return g_ascii_strcasecmp(slug, group) == 0;
}

/**
 * gowl_emoji_index_list_group:
 * @self: an index
 * @group: a group's name or slug (`Smileys & Emotion' or `smileys';
 *   `custom' for your entries without a group of their own)
 *
 * Returns: (transfer full) (element-type GowlEmoji): the group's emoji,
 *   in Unicode's order (yours in the file's)
 */
GPtrArray *
gowl_emoji_index_list_group(
	GowlEmojiIndex *self,
	const gchar    *group
){
	GPtrArray *out;
	gint r;
	guint i;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), NULL);
	out = g_ptr_array_new_with_free_func(g_object_unref);
	if (group == NULL)
		return out;
	g_mutex_lock(&self->lock);
	refresh_locked(self, FALSE);
	for (r = 0; r < N_ENTRIES; r++) {
		if (gowl_emoji_data[r].tone != 0)
			continue;
		if (group_matches(gowl_emoji_data_groups[gowl_emoji_data[r].group],
		                  group))
			g_ptr_array_add(out, snapshot_locked(self, r));
	}
	for (i = 0; i < self->custom->len; i++) {
		CustomEntry *c;

		c = g_ptr_array_index(self->custom, i);
		if (group_matches(c->group, group))
			g_ptr_array_add(out, snapshot_locked(self,
			                                     N_ENTRIES + (gint)i));
	}
	g_mutex_unlock(&self->lock);
	return out;
}

/**
 * gowl_emoji_index_lookup:
 * @self: an index
 * @text_or_name: an emoji (`🔥', in any tone), one of your entries'
 *   text, or a name (`fire', `thumbs up', `:thumbs_up:')
 *
 * Returns: (transfer full) (nullable): the emoji, or %NULL
 */
GowlEmoji *
gowl_emoji_index_lookup(
	GowlEmojiIndex *self,
	const gchar    *text_or_name
){
	g_auto(GStrv) words = NULL;
	g_autofree gchar *whole = NULL;
	GowlEmoji *e;
	gint r;
	guint i;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), NULL);
	if (text_or_name == NULL || text_or_name[0] == '\0')
		return NULL;
	e = NULL;
	words = query_words(text_or_name, &whole);
	g_mutex_lock(&self->lock);
	refresh_locked(self, FALSE);
	r = resolve_text_locked(self, text_or_name);
	if (r < 0)
		r = GPOINTER_TO_INT(g_hash_table_lookup(table.by_name, whole)) - 1;
	for (i = 0; r < 0 && i < self->custom->len; i++) {
		CustomEntry *c;

		c = g_ptr_array_index(self->custom, i);
		if (g_strcmp0(c->folded_name, whole) == 0)
			r = N_ENTRIES + (gint)i;
	}
	if (r >= 0)
		e = snapshot_locked(self, r);
	g_mutex_unlock(&self->lock);
	return e;
}

/**
 * gowl_emoji_index_apply_tone:
 * @self: an index
 * @text: an emoji
 * @tone: a skin tone
 *
 * @text in @tone: its form with that skin tone when it has one, else
 * itself (untoned, when @text was a toned form of something with no
 * such tone).  Anything that is not a known emoji comes back as it is.
 *
 * Returns: (transfer full): the text
 */
gchar *
gowl_emoji_index_apply_tone(
	GowlEmojiIndex *self,
	const gchar    *text,
	GowlEmojiTone   tone
){
	gint r;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), NULL);
	if (text == NULL)
		return NULL;
	r = table_row(text);
	if (r < 0)
		return g_strdup(text);
	return g_strdup(gowl_emoji_data[toned_row(table_base(r), tone)].text);
}

/*
 * stat_for_locked:
 *
 * The stats line of @text, made when @create.  Re-reads the file
 * first, so a use another program counted a moment ago is kept.
 */
static StatRec *
stat_for_locked(
	GowlEmojiIndex *self,
	const gchar    *text,
	gboolean        create
){
	g_autofree gchar *key = NULL;
	StatRec *st;
	gint r;

	if (text == NULL || text[0] == '\0' || strpbrk(text, "\t\n") != NULL)
		return NULL;
	refresh_locked(self, TRUE);
	r = resolve_text_locked(self, text);
	key = r >= 0 ? ref_key(self, r) : strip_fe0f(text);
	st = g_hash_table_lookup(self->stats, key);
	if (st == NULL && create) {
		st = g_new0(StatRec, 1);
		g_hash_table_replace(self->stats, g_steal_pointer(&key), st);
	}
	return st;
}

/**
 * gowl_emoji_index_note_used:
 * @self: an index
 * @text: the emoji (any tone) or your entry's text that was inserted
 *
 * Counts a use, now, in the shared stats file.
 */
void
gowl_emoji_index_note_used(
	GowlEmojiIndex *self,
	const gchar    *text
){
	StatRec *st;

	g_return_if_fail(GOWL_IS_EMOJI_INDEX(self));
	g_mutex_lock(&self->lock);
	st = stat_for_locked(self, text, TRUE);
	if (st != NULL) {
		st->count++;
		st->last = g_get_real_time() / G_USEC_PER_SEC;
		stats_save_locked(self);
	}
	g_mutex_unlock(&self->lock);
}

/**
 * gowl_emoji_index_set_favorite:
 * @self: an index
 * @text: an emoji (any tone) or your entry's text
 * @favorite: mark it, or unmark it
 *
 * Returns: %FALSE when @text cannot be stored (empty, or holding a tab
 *   or a newline)
 */
gboolean
gowl_emoji_index_set_favorite(
	GowlEmojiIndex *self,
	const gchar    *text,
	gboolean        favorite
){
	StatRec *st;

	g_return_val_if_fail(GOWL_IS_EMOJI_INDEX(self), FALSE);
	g_mutex_lock(&self->lock);
	st = stat_for_locked(self, text, TRUE);
	if (st != NULL) {
		st->fav = favorite;
		stats_save_locked(self);
	}
	g_mutex_unlock(&self->lock);
	return st != NULL;
}
