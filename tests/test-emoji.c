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
 * test-emoji.c - The emoji index (src/emoji): search ranking, skin
 * tones, your own entries, and the use counts every program shares.
 *
 * Every index here is made over a private folder, so nothing touches
 * the user's emoji-stats.tsv or emoji.yaml.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>

#include "gowl.h"

#define FIRE        "\360\237\224\245"
#define THUMBS      "\360\237\221\215"
#define THUMBS_DOWN "\360\237\221\216"
#define THUMBS_MED  "\360\237\221\215\360\237\217\275"
#define WAVE        "\360\237\221\213"
#define WAVE_DARK   "\360\237\221\213\360\237\217\277"
#define SMILE_FE0F  "\342\230\272\357\270\217"   /* U+263A U+FE0F */
#define SMILE_BARE  "\342\230\272"
#define SHRUG_KAO   "\302\257\\_(\343\203\204)_/\302\257"

typedef struct {
	gchar *dir;
	gchar *custom;
} Fixture;

static void
fixture_set_up(
	Fixture       *fx,
	gconstpointer  data
){
	(void)data;
	fx->dir = g_dir_make_tmp("gowl-emoji-XXXXXX", NULL);
	g_assert_nonnull(fx->dir);
	fx->custom = g_build_filename(fx->dir, "emoji.yaml", NULL);
}

static void
rm_rf(const gchar *path)
{
	GDir *d;
	const gchar *name;

	d = g_dir_open(path, 0, NULL);
	if (d != NULL) {
		while ((name = g_dir_read_name(d)) != NULL) {
			g_autofree gchar *child = NULL;

			child = g_build_filename(path, name, NULL);
			if (g_file_test(child, G_FILE_TEST_IS_DIR))
				rm_rf(child);
			else
				g_unlink(child);
		}
		g_dir_close(d);
	}
	g_rmdir(path);
}

static void
fixture_tear_down(
	Fixture       *fx,
	gconstpointer  data
){
	(void)data;
	rm_rf(fx->dir);
	g_free(fx->dir);
	g_free(fx->custom);
}

static GowlEmojiIndex *
fixture_index(Fixture *fx)
{
	return gowl_emoji_index_new(fx->dir, fx->custom);
}

static const gchar *
first_text(GPtrArray *hits)
{
	g_assert_nonnull(hits);
	g_assert_cmpuint(hits->len, >, 0);
	return gowl_emoji_get_text(g_ptr_array_index(hits, 0));
}

/* The table is there and holds what Unicode says it should. */
static void
test_table(void)
{
	g_autoptr(GowlEmojiIndex) idx = NULL;
	g_auto(GStrv) groups = NULL;
	g_autofree gchar *slug = NULL;

	idx = gowl_emoji_index_new("/nonexistent/gowl-emoji-test", "/nonexistent/x.yaml");
	g_assert_cmpstr(gowl_emoji_unicode_version(), ==, "17.0");
	g_assert_cmpuint(gowl_emoji_index_count(idx), >, 1800);
	groups = gowl_emoji_index_list_groups(idx);
	g_assert_cmpstr(groups[0], ==, "Smileys & Emotion");
	/* Component has nothing fully-qualified: it is not listed. */
	g_assert_false(g_strv_contains((const gchar * const *)groups, "Component"));
	g_assert_true(g_strv_contains((const gchar * const *)groups, "Flags"));
	slug = gowl_emoji_group_slug("Food & Drink");
	g_assert_cmpstr(slug, ==, "food");
	g_free(g_steal_pointer(&slug));
	slug = gowl_emoji_group_slug("My  own stuff!");
	g_assert_cmpstr(slug, ==, "my-own-stuff");
}

/* What people type finds what they mean, first. */
static void
test_search_ranking(Fixture *fx, gconstpointer data)
{
	g_autoptr(GowlEmojiIndex) idx = NULL;
	g_autoptr(GPtrArray) hits = NULL;
	GowlEmoji *e;

	(void)data;
	idx = fixture_index(fx);

	hits = gowl_emoji_index_search(idx, "fire", 10);
	g_assert_cmpstr(first_text(hits), ==, FIRE);
	g_ptr_array_unref(g_steal_pointer(&hits));

	hits = gowl_emoji_index_search(idx, "thumbs up", 10);
	g_assert_cmpstr(first_text(hits), ==, THUMBS);
	e = g_ptr_array_index(hits, 0);
	g_assert_cmpstr(gowl_emoji_get_name(e), ==, "thumbs up");
	g_assert_cmpstr(gowl_emoji_get_group_slug(e), ==, "people");
	g_ptr_array_unref(g_steal_pointer(&hits));

	/* The shortcode habit, and a CLDR keyword. */
	hits = gowl_emoji_index_search(idx, ":thumbs_up:", 3);
	g_assert_cmpstr(first_text(hits), ==, THUMBS);
	g_ptr_array_unref(g_steal_pointer(&hits));
	hits = gowl_emoji_index_search(idx, "+1", 5);
	g_assert_cmpstr(first_text(hits), ==, THUMBS);
	g_ptr_array_unref(g_steal_pointer(&hits));

	/* Every word must match. */
	hits = gowl_emoji_index_search(idx, "fire zebra", 10);
	g_assert_cmpuint(hits->len, ==, 0);
	g_ptr_array_unref(g_steal_pointer(&hits));

	/* Accents and case do not matter. */
	hits = gowl_emoji_index_search(idx, "PINATA", 3);
	g_assert_cmpstr(gowl_emoji_get_name(g_ptr_array_index(hits, 0)), ==,
	                "pi\303\261ata");
	g_ptr_array_unref(g_steal_pointer(&hits));

	/* The emoji itself, with or without U+FE0F, comes first. */
	hits = gowl_emoji_index_search(idx, SMILE_BARE, 3);
	g_assert_cmpstr(first_text(hits), ==, SMILE_FE0F);
	g_ptr_array_unref(g_steal_pointer(&hits));

	/* Toned forms never show up on their own. */
	hits = gowl_emoji_index_search(idx, "skin tone", 0);
	g_assert_cmpuint(hits->len, ==, 0);
	g_ptr_array_unref(g_steal_pointer(&hits));

	/* Limit holds. */
	hits = gowl_emoji_index_search(idx, "face", 5);
	g_assert_cmpuint(hits->len, ==, 5);
}

/* A skin tone applies to what has one and leaves the rest alone. */
static void
test_tone(Fixture *fx, gconstpointer data)
{
	g_autoptr(GowlEmojiIndex) idx = NULL;
	g_autoptr(GPtrArray) hits = NULL;
	g_autoptr(GowlEmoji) e = NULL;
	g_autofree gchar *t = NULL;
	GowlEmojiTone tone;

	(void)data;
	idx = fixture_index(fx);

	g_assert_true(gowl_emoji_tone_from_string("medium_dark", &tone));
	g_assert_cmpint(tone, ==, GOWL_EMOJI_TONE_MEDIUM_DARK);
	g_assert_true(gowl_emoji_tone_from_string("3", &tone));
	g_assert_cmpint(tone, ==, GOWL_EMOJI_TONE_MEDIUM);
	g_assert_false(gowl_emoji_tone_from_string("purple", &tone));
	g_assert_cmpstr(gowl_emoji_tone_to_string(GOWL_EMOJI_TONE_LIGHT), ==, "light");

	t = gowl_emoji_index_apply_tone(idx, THUMBS, GOWL_EMOJI_TONE_MEDIUM);
	g_assert_cmpstr(t, ==, THUMBS_MED);
	g_free(g_steal_pointer(&t));
	t = gowl_emoji_index_apply_tone(idx, THUMBS_MED, GOWL_EMOJI_TONE_NONE);
	g_assert_cmpstr(t, ==, THUMBS);
	g_free(g_steal_pointer(&t));
	t = gowl_emoji_index_apply_tone(idx, FIRE, GOWL_EMOJI_TONE_DARK);
	g_assert_cmpstr(t, ==, FIRE);
	g_free(g_steal_pointer(&t));
	t = gowl_emoji_index_apply_tone(idx, "plain text", GOWL_EMOJI_TONE_DARK);
	g_assert_cmpstr(t, ==, "plain text");

	gowl_emoji_index_set_tone(idx, GOWL_EMOJI_TONE_DARK);
	hits = gowl_emoji_index_search(idx, "waving hand", 1);
	e = g_object_ref(g_ptr_array_index(hits, 0));
	g_assert_cmpstr(gowl_emoji_get_text(e), ==, WAVE_DARK);
	g_assert_cmpstr(gowl_emoji_get_base_text(e), ==, WAVE);
	g_assert_cmpstr(gowl_emoji_get_name(e), ==, "waving hand");
}

/* Your entries, extra keywords, and a file that does not parse. */
static void
test_custom(Fixture *fx, gconstpointer data)
{
	g_autoptr(GowlEmojiIndex) idx = NULL;
	g_autoptr(GPtrArray) hits = NULL;
	g_autoptr(GError) err = NULL;
	g_autoptr(GowlEmoji) e = NULL;
	g_autofree gchar *problem = NULL;
	g_auto(GStrv) groups = NULL;
	const gchar *yaml;

	(void)data;
	yaml =
		"entries:\n"
		"  - text: '" SHRUG_KAO "'\n"
		"    name: shrug\n"
		"    keywords: [kaomoji, whatever]\n"
		"    group: Kaomoji\n"
		"  - text: \"\\u2192\"\n"
		"    name: arrow\n"
		"  - name: no text here\n"
		"keywords:\n"
		"  \"" FIRE "\": [blazing, zoomies]\n";
	g_assert_true(g_file_set_contents(fx->custom, yaml, -1, NULL));
	idx = fixture_index(fx);

	g_assert_cmpuint(gowl_emoji_index_count_custom(idx), ==, 2);
	problem = gowl_emoji_index_dup_problem(idx);
	g_assert_nonnull(problem);
	g_assert_nonnull(strstr(problem, "entries[2]"));

	/* Your entries are found by name and keyword ... */
	hits = gowl_emoji_index_search(idx, "whatever", 5);
	g_assert_cmpstr(first_text(hits), ==, SHRUG_KAO);
	g_assert_true(gowl_emoji_get_custom(g_ptr_array_index(hits, 0)));
	g_assert_cmpstr(gowl_emoji_get_group(g_ptr_array_index(hits, 0)), ==, "Kaomoji");
	g_ptr_array_unref(g_steal_pointer(&hits));

	/* ... and extra keywords reach a Unicode emoji. */
	hits = gowl_emoji_index_search(idx, "zoomies", 5);
	g_assert_cmpstr(first_text(hits), ==, FIRE);
	g_ptr_array_unref(g_steal_pointer(&hits));

	/* Groups: yours after Unicode's, and listable by slug. */
	groups = gowl_emoji_index_list_groups(idx);
	g_assert_true(g_strv_contains((const gchar * const *)groups, "Kaomoji"));
	g_assert_true(g_strv_contains((const gchar * const *)groups,
	                              GOWL_EMOJI_CUSTOM_GROUP));
	hits = gowl_emoji_index_list_group(idx, "kaomoji");
	g_assert_cmpuint(hits->len, ==, 1);
	g_ptr_array_unref(g_steal_pointer(&hits));

	e = gowl_emoji_index_lookup(idx, "shrug");
	g_assert_nonnull(e);
	g_assert_cmpstr(gowl_emoji_get_text(e), ==, SHRUG_KAO);
	g_clear_object(&e);
	e = gowl_emoji_index_lookup(idx, ":thumbs_up:");
	g_assert_nonnull(e);
	g_assert_cmpstr(gowl_emoji_get_text(e), ==, THUMBS);
	g_clear_object(&e);
	g_assert_null(gowl_emoji_index_lookup(idx, "no such emoji at all"));

	/* A broken file: no entries, a problem, an error -- no crash. */
	g_assert_true(g_file_set_contents(fx->custom, "entries: [\n  - {text: \n",
	                                  -1, NULL));
	g_assert_false(gowl_emoji_index_reload(idx, &err));
	g_assert_nonnull(err);
	g_assert_cmpuint(gowl_emoji_index_count_custom(idx), ==, 0);
	g_free(problem);
	problem = gowl_emoji_index_dup_problem(idx);
	g_assert_nonnull(problem);
}

/* Use counts and favourites: kept under the untoned emoji, saved,
 * and seen by a second index over the same file. */
static void
test_stats(Fixture *fx, gconstpointer data)
{
	g_autoptr(GowlEmojiIndex) a = NULL;
	g_autoptr(GowlEmojiIndex) b = NULL;
	g_autoptr(GPtrArray) hits = NULL;
	g_autofree gchar *text = NULL;
	GowlEmoji *e;

	(void)data;
	a = fixture_index(fx);
	b = fixture_index(fx);

	gowl_emoji_index_note_used(a, FIRE);
	gowl_emoji_index_note_used(a, THUMBS_MED);
	gowl_emoji_index_note_used(a, THUMBS);
	g_assert_true(gowl_emoji_index_set_favorite(a, FIRE, TRUE));
	g_assert_false(gowl_emoji_index_set_favorite(a, "tab\there", TRUE));

	g_assert_true(g_file_get_contents(gowl_emoji_index_get_stats_path(a),
	                                  &text, NULL, NULL));
	/* The toned use counted for the untoned emoji: one line, count 2. */
	g_assert_nonnull(strstr(text, THUMBS "\t2\t"));
	g_assert_null(strstr(text, THUMBS_MED));

	/* The second index re-reads the file: shared recents. */
	g_assert_true(gowl_emoji_index_reload(b, NULL));
	hits = gowl_emoji_index_recent(b, 10);
	g_assert_cmpuint(hits->len, ==, 2);
	g_ptr_array_unref(g_steal_pointer(&hits));

	hits = gowl_emoji_index_favorites(b);
	g_assert_cmpuint(hits->len, ==, 1);
	e = g_ptr_array_index(hits, 0);
	g_assert_cmpstr(gowl_emoji_get_text(e), ==, FIRE);
	g_assert_true(gowl_emoji_get_favorite(e));
	g_assert_cmpuint(gowl_emoji_get_use_count(e), ==, 1);
	g_assert_cmpint(gowl_emoji_get_last_used(e), >, 0);
	g_ptr_array_unref(g_steal_pointer(&hits));

	/* Use lifts an emoji among equals: `thumbs' names both thumbs, and
	 * thumbs down -- later in Unicode's order -- wins once it is used. */
	hits = gowl_emoji_index_search(b, "thumbs", 2);
	g_assert_cmpstr(first_text(hits), ==, THUMBS);
	g_ptr_array_unref(g_steal_pointer(&hits));
	gowl_emoji_index_note_used(b, THUMBS_DOWN);
	gowl_emoji_index_note_used(b, THUMBS_DOWN);
	gowl_emoji_index_note_used(b, THUMBS_DOWN);
	hits = gowl_emoji_index_search(b, "thumbs", 2);
	g_assert_cmpstr(first_text(hits), ==, THUMBS_DOWN);
	g_ptr_array_unref(g_steal_pointer(&hits));

	/* Counts made by b reach a. */
	gowl_emoji_index_note_used(b, WAVE);
	g_assert_true(gowl_emoji_index_reload(a, NULL));
	hits = gowl_emoji_index_recent(a, 1);
	g_assert_cmpstr(first_text(hits), ==, WAVE);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/emoji/table", test_table);
	g_test_add("/emoji/search-ranking", Fixture, NULL,
	           fixture_set_up, test_search_ranking, fixture_tear_down);
	g_test_add("/emoji/tone", Fixture, NULL,
	           fixture_set_up, test_tone, fixture_tear_down);
	g_test_add("/emoji/custom", Fixture, NULL,
	           fixture_set_up, test_custom, fixture_tear_down);
	g_test_add("/emoji/stats", Fixture, NULL,
	           fixture_set_up, test_stats, fixture_tear_down);

	return g_test_run();
}
