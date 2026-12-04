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
 * gowl-emoji - find emoji, and put one into the focused window.
 *
 * Everything but `insert' and `copy' works on libgowl's emoji index
 * directly (src/emoji), so it needs no compositor: search, list, the
 * recents and favourites shared with the Super+space menu and cmacs.
 * `insert' and `copy' ask gowl over its socket, since only the
 * compositor can reach a window.
 *
 * Output is one emoji per line, tab-separated -- TEXT, NAME, GROUP,
 * KEYWORDS -- so it pipes into fzf or fuzzel and `cut -f1' is the
 * emoji; --json gives the same as JSON.
 */

#include <glib.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <json-glib/json-glib.h>
#include <string.h>

#include "emoji/gowl-emoji.h"

#define PROGRAM "gowl-emoji"

static const gchar *LICENSE_TEXT =
	PROGRAM " - find and insert emoji under gowl\n"
	"Copyright (C) 2026  Zach Podbielniak\n\n"
	"This program is free software: you can redistribute it and/or modify\n"
	"it under the terms of the GNU Affero General Public License as published\n"
	"by the Free Software Foundation, either version 3 of the License, or\n"
	"(at your option) any later version.\n\n"
	"This program is distributed in the hope that it will be useful,\n"
	"but WITHOUT ANY WARRANTY; without even the implied warranty of\n"
	"MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the\n"
	"GNU Affero General Public License for more details.\n\n"
	"You should have received a copy of the GNU Affero General Public License\n"
	"along with this program.  If not, see <https://www.gnu.org/licenses/>.\n"
	"\n"
	"The emoji table is generated from Unicode emoji-test.txt and CLDR\n"
	"annotations, (c) Unicode, Inc., under the Unicode License v3.\n";

static const gchar *USAGE =
	"Usage: " PROGRAM " [--json] [--tone TONE] COMMAND [ARGS...]\n"
	"\n"
	"Every Unicode emoji is built in; your own entries (kaomoji, symbols,\n"
	"extra keywords) come from $XDG_CONFIG_HOME/gowl/emoji.yaml.  Use counts\n"
	"and favourites are in $XDG_STATE_HOME/gowl/emoji-stats.tsv, shared with\n"
	"the Super+space menu and cmacs.\n"
	"\n"
	"Commands:\n"
	"  search WORDS...           best matches first (name, keywords, yours)\n"
	"  list [GROUP]              every emoji, or one group (`smileys', `food',\n"
	"                            `custom', ...); `list --groups' names them\n"
	"  recent [N]                the ones used last (default 20)\n"
	"  favorites                 the ones marked favourite\n"
	"  info TEXT|NAME            everything about one emoji\n"
	"  fav TEXT|NAME on|off      mark or unmark a favourite\n"
	"  used TEXT|NAME            count a use (a script that inserted one itself)\n"
	"  insert TEXT|NAME          into the focused window (needs gowl)\n"
	"  copy TEXT|NAME            onto the clipboard (needs gowl)\n"
	"  doctor                    what is wrong with emoji.yaml, if anything\n"
	"\n"
	"Output is TEXT<tab>NAME<tab>GROUP<tab>KEYWORDS, one per line.\n"
	"\n"
	"Options:\n"
	"  -h, --help       this text\n"
	"  --license        the license (AGPL-3.0-or-later)\n"
	"  --json           machine-readable output\n"
	"  --tone TONE      show toned emoji in this skin tone: none, light,\n"
	"                   medium-light, medium, medium-dark or dark\n"
	"\n"
	"Examples:\n"
	"  " PROGRAM " search fire\n"
	"  " PROGRAM " --tone medium search thumbs up\n"
	"  " PROGRAM " list --groups\n"
	"  " PROGRAM " list food | head\n"
	"  " PROGRAM " insert fire\n"
	"  " PROGRAM " insert \"$(" PROGRAM " list | fzf | cut -f1)\"\n"
	"  " PROGRAM " list | fuzzel --dmenu | cut -f1 | wl-copy\n"
	"  " PROGRAM " fav thumbs_up on\n";

static gboolean opt_json = FALSE;

/* ------------------------------------------------------------------ */
/* Output                                                             */
/* ------------------------------------------------------------------ */

static void
print_json(JsonBuilder *b)
{
	g_autoptr(JsonGenerator) gen = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *text = NULL;

	root = json_builder_get_root(b);
	gen = json_generator_new();
	json_generator_set_pretty(gen, TRUE);
	json_generator_set_root(gen, root);
	text = json_generator_to_data(gen, NULL);
	g_print("%s\n", text);
}

static void
json_emoji(
	JsonBuilder *b,
	GowlEmoji   *e
){
	const gchar * const *kw;
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "text");
	json_builder_add_string_value(b, gowl_emoji_get_text(e));
	json_builder_set_member_name(b, "base");
	json_builder_add_string_value(b, gowl_emoji_get_base_text(e));
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, gowl_emoji_get_name(e));
	json_builder_set_member_name(b, "group");
	json_builder_add_string_value(b, gowl_emoji_get_group(e));
	json_builder_set_member_name(b, "group_slug");
	json_builder_add_string_value(b, gowl_emoji_get_group_slug(e));
	json_builder_set_member_name(b, "subgroup");
	json_builder_add_string_value(b, gowl_emoji_get_subgroup(e));
	json_builder_set_member_name(b, "custom");
	json_builder_add_boolean_value(b, gowl_emoji_get_custom(e));
	json_builder_set_member_name(b, "favorite");
	json_builder_add_boolean_value(b, gowl_emoji_get_favorite(e));
	json_builder_set_member_name(b, "uses");
	json_builder_add_int_value(b, gowl_emoji_get_use_count(e));
	json_builder_set_member_name(b, "last_used");
	json_builder_add_int_value(b, gowl_emoji_get_last_used(e));
	json_builder_set_member_name(b, "keywords");
	json_builder_begin_array(b);
	kw = gowl_emoji_get_keywords(e);
	for (i = 0; kw != NULL && kw[i] != NULL; i++)
		json_builder_add_string_value(b, kw[i]);
	json_builder_end_array(b);
	json_builder_end_object(b);
}

/* One emoji as a TSV line: TEXT NAME GROUP KEYWORDS. */
static void
print_line(GowlEmoji *e)
{
	g_autofree gchar *kw = NULL;

	kw = g_strjoinv(", ", (gchar **)gowl_emoji_get_keywords(e));
	g_print("%s\t%s\t%s\t%s\n", gowl_emoji_get_text(e),
	        gowl_emoji_get_name(e), gowl_emoji_get_group(e), kw);
}

static gint
print_list(GPtrArray *list)
{
	guint i;

	if (opt_json) {
		g_autoptr(JsonBuilder) b = json_builder_new();

		json_builder_begin_array(b);
		for (i = 0; i < list->len; i++)
			json_emoji(b, g_ptr_array_index(list, i));
		json_builder_end_array(b);
		print_json(b);
		return 0;
	}
	for (i = 0; i < list->len; i++)
		print_line(g_ptr_array_index(list, i));
	return 0;
}

static gint
need_args(
	const gchar *verb,
	gint         argc,
	gint         n,
	const gchar *usage
){
	if (argc - 1 < n) {
		g_printerr("usage: %s %s %s\n", PROGRAM, verb, usage);
		return 2;
	}
	return 0;
}

/* The arguments after the verb, joined by spaces: `search thumbs up'. */
static gchar *
join_args(
	gint    argc,
	gchar **argv
){
	return g_strjoinv(" ", argv + 1);
}

/* ------------------------------------------------------------------ */
/* Commands                                                           */
/* ------------------------------------------------------------------ */

static gint
cmd_search(
	GowlEmojiIndex *idx,
	gint            argc,
	gchar         **argv
){
	g_autoptr(GPtrArray) hits = NULL;
	g_autofree gchar *q = NULL;
	gint rc;

	if ((rc = need_args("search", argc, 1, "WORDS...")) != 0)
		return rc;
	q = join_args(argc, argv);
	hits = gowl_emoji_index_search(idx, q, 0);
	if (hits->len == 0) {
		g_printerr("%s: no emoji matches `%s'\n", PROGRAM, q);
		return 1;
	}
	return print_list(hits);
}

static gint
cmd_list(
	GowlEmojiIndex *idx,
	gint            argc,
	gchar         **argv
){
	g_autoptr(GPtrArray) list = NULL;

	if (argc > 1 && g_strcmp0(argv[1], "--groups") == 0) {
		g_auto(GStrv) groups = gowl_emoji_index_list_groups(idx);
		guint i;

		for (i = 0; groups[i] != NULL; i++) {
			g_autofree gchar *slug = gowl_emoji_group_slug(groups[i]);

			g_print("%s\t%s\n", slug, groups[i]);
		}
		return 0;
	}
	list = argc > 1 ? gowl_emoji_index_list_group(idx, argv[1])
	                : gowl_emoji_index_search(idx, NULL, 0);
	if (list->len == 0) {
		g_printerr("%s: no group `%s' (see `%s list --groups')\n", PROGRAM,
		           argv[1], PROGRAM);
		return 1;
	}
	return print_list(list);
}

static gint
cmd_recent(
	GowlEmojiIndex *idx,
	gint            argc,
	gchar         **argv
){
	g_autoptr(GPtrArray) list = NULL;
	guint n;

	n = argc > 1 ? (guint)g_ascii_strtoull(argv[1], NULL, 10) : 20;
	list = gowl_emoji_index_recent(idx, n);
	return print_list(list);
}

static gint
cmd_favorites(
	GowlEmojiIndex *idx,
	gint            argc,
	gchar         **argv
){
	g_autoptr(GPtrArray) list = NULL;

	list = gowl_emoji_index_favorites(idx);
	return print_list(list);
}

/* The emoji @arg names, or a message and NULL. */
static GowlEmoji *
find(
	GowlEmojiIndex *idx,
	const gchar    *verb,
	const gchar    *arg
){
	GowlEmoji *e;

	e = gowl_emoji_index_lookup(idx, arg);
	if (e == NULL)
		g_printerr("%s %s: no emoji `%s' (try `%s search %s')\n", PROGRAM,
		           verb, arg, PROGRAM, arg);
	return e;
}

static gint
cmd_info(
	GowlEmojiIndex *idx,
	gint            argc,
	gchar         **argv
){
	g_autoptr(GowlEmoji) e = NULL;
	g_autofree gchar *arg = NULL;
	g_autofree gchar *kw = NULL;
	gint rc;

	if ((rc = need_args("info", argc, 1, "TEXT|NAME")) != 0)
		return rc;
	arg = join_args(argc, argv);
	if ((e = find(idx, "info", arg)) == NULL)
		return 1;
	if (opt_json) {
		g_autoptr(JsonBuilder) b = json_builder_new();

		json_emoji(b, e);
		print_json(b);
		return 0;
	}
	kw = g_strjoinv(", ", (gchar **)gowl_emoji_get_keywords(e));
	g_print("text:      %s\n", gowl_emoji_get_text(e));
	g_print("name:      %s\n", gowl_emoji_get_name(e));
	g_print("group:     %s (%s)\n", gowl_emoji_get_group(e),
	        gowl_emoji_get_group_slug(e));
	if (*gowl_emoji_get_subgroup(e) != '\0')
		g_print("subgroup:  %s\n", gowl_emoji_get_subgroup(e));
	g_print("keywords:  %s\n", kw);
	g_print("yours:     %s\n", gowl_emoji_get_custom(e) ? "yes" : "no");
	g_print("favourite: %s\n", gowl_emoji_get_favorite(e) ? "yes" : "no");
	g_print("uses:      %u\n", gowl_emoji_get_use_count(e));
	return 0;
}

static gint
cmd_fav(
	GowlEmojiIndex *idx,
	gint            argc,
	gchar         **argv
){
	g_autoptr(GowlEmoji) e = NULL;
	g_autofree gchar *arg = NULL;
	const gchar *state;
	gint rc;

	if ((rc = need_args("fav", argc, 2, "TEXT|NAME on|off")) != 0)
		return rc;
	state = argv[argc - 1];
	if (g_strcmp0(state, "on") != 0 && g_strcmp0(state, "off") != 0) {
		g_printerr("usage: %s fav TEXT|NAME on|off\n", PROGRAM);
		return 2;
	}
	argv[argc - 1] = NULL;
	arg = join_args(argc - 1, argv);
	if ((e = find(idx, "fav", arg)) == NULL)
		return 1;
	if (!gowl_emoji_index_set_favorite(idx, gowl_emoji_get_text(e),
	                                   g_strcmp0(state, "on") == 0)) {
		g_printerr("%s fav: cannot store `%s'\n", PROGRAM, arg);
		return 1;
	}
	g_print("%s %s\n", gowl_emoji_get_text(e), state);
	return 0;
}

static gint
cmd_used(
	GowlEmojiIndex *idx,
	gint            argc,
	gchar         **argv
){
	g_autoptr(GowlEmoji) e = NULL;
	g_autofree gchar *arg = NULL;
	gint rc;

	if ((rc = need_args("used", argc, 1, "TEXT|NAME")) != 0)
		return rc;
	arg = join_args(argc, argv);
	if ((e = find(idx, "used", arg)) == NULL)
		return 1;
	gowl_emoji_index_note_used(idx, gowl_emoji_get_text(e));
	return 0;
}

static gint
cmd_doctor(
	GowlEmojiIndex *idx,
	gint            argc,
	gchar         **argv
){
	g_autoptr(GError) err = NULL;
	g_autofree gchar *problem = NULL;

	g_print("unicode:  %s\n", gowl_emoji_unicode_version());
	g_print("emoji:    %u (%u of your own)\n", gowl_emoji_index_count(idx),
	        gowl_emoji_index_count_custom(idx));
	g_print("yours:    %s%s\n", gowl_emoji_index_get_custom_file(idx),
	        g_file_test(gowl_emoji_index_get_custom_file(idx),
	                    G_FILE_TEST_EXISTS) ? "" : " (none)");
	g_print("stats:    %s\n", gowl_emoji_index_get_stats_path(idx));
	gowl_emoji_index_reload(idx, &err);
	problem = gowl_emoji_index_dup_problem(idx);
	if (problem != NULL) {
		g_print("problem:  %s\n", problem);
		return 1;
	}
	g_print("problem:  none\n");
	return 0;
}

/*
 * cmd_ipc:
 *
 * `insert' and `copy': resolved here (so a name works and a typo is
 * caught before anything is sent), then `emoji-insert TEXT' over the
 * socket, which the emoji module turns into an insert or a copy.
 */
static gint
cmd_ipc(
	GowlEmojiIndex *idx,
	const gchar    *verb,
	gint            argc,
	gchar         **argv
){
	g_autoptr(GSocketClient) client = NULL;
	g_autoptr(GSocketConnection) conn = NULL;
	g_autoptr(GSocketAddress) addr = NULL;
	g_autoptr(GDataInputStream) in = NULL;
	g_autoptr(GError) err = NULL;
	g_autoptr(GowlEmoji) e = NULL;
	g_autofree gchar *arg = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *reply = NULL;
	const gchar *text;
	const gchar *env;
	gint rc;

	if ((rc = need_args(verb, argc, 1, "TEXT|NAME")) != 0)
		return rc;
	arg = join_args(argc, argv);
	e = gowl_emoji_index_lookup(idx, arg);
	text = e != NULL ? gowl_emoji_get_text(e) : arg;
	if (strpbrk(text, "\n\r") != NULL) {
		g_printerr("%s %s: an emoji is one line\n", PROGRAM, verb);
		return 2;
	}
	env = g_getenv("GOWL_SOCKET");
	path = env != NULL && *env != '\0' ? g_strdup(env)
		: g_build_filename(g_get_user_runtime_dir(), "gowl.sock", NULL);
	addr = g_unix_socket_address_new(path);
	client = g_socket_client_new();
	conn = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr), NULL, &err);
	if (conn == NULL) {
		g_printerr("%s %s: no gowl at %s: %s\n", PROGRAM, verb, path,
		           err->message);
		return 1;
	}
	line = g_strdup_printf("emoji-%s %s\n", verb, text);
	if (!g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(conn)),
	                               line, strlen(line), NULL, NULL, &err)) {
		g_printerr("%s %s: %s\n", PROGRAM, verb, err->message);
		return 1;
	}
	in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(conn)));
	reply = g_data_input_stream_read_line_utf8(in, NULL, NULL, &err);
	if (reply == NULL) {
		g_printerr("%s %s: %s\n", PROGRAM, verb,
		           err != NULL ? err->message : "no reply");
		return 1;
	}
	if (g_str_has_prefix(reply, "OK")) {
		g_print("%s\n", reply + (reply[2] == ' ' ? 3 : 2));
		return 0;
	}
	g_printerr("%s %s: %s\n", PROGRAM, verb, reply);
	return 1;
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

typedef gint (*VerbFunc)(GowlEmojiIndex *idx, gint argc, gchar **argv);

typedef struct {
	const gchar *name;
	VerbFunc     func;
} Verb;

static const Verb verbs[] = {
	{ "search", cmd_search },
	{ "list", cmd_list },
	{ "ls", cmd_list },
	{ "recent", cmd_recent },
	{ "favorites", cmd_favorites },
	{ "favourites", cmd_favorites },
	{ "info", cmd_info },
	{ "fav", cmd_fav },
	{ "favorite", cmd_fav },
	{ "used", cmd_used },
	{ "doctor", cmd_doctor },
	{ NULL, NULL }
};

int
main(
	int    argc,
	char **argv
){
	g_autoptr(GowlEmojiIndex) idx = NULL;
	GowlEmojiTone tone;
	gint i;
	gint first;
	guint v;

	/* Global options come before the verb, read by hand: a verb's
	 * arguments are free text (`search thumbs up', a kaomoji). */
	tone = GOWL_EMOJI_TONE_NONE;
	for (i = 1; i < argc; i++) {
		if (g_strcmp0(argv[i], "-h") == 0 || g_strcmp0(argv[i], "--help") == 0) {
			g_print("%s", USAGE);
			return 0;
		}
		if (g_strcmp0(argv[i], "--license") == 0) {
			g_print("%s", LICENSE_TEXT);
			return 0;
		}
		if (g_strcmp0(argv[i], "--json") == 0) {
			opt_json = TRUE;
			continue;
		}
		if (g_strcmp0(argv[i], "--tone") == 0 && i + 1 < argc) {
			if (!gowl_emoji_tone_from_string(argv[++i], &tone)) {
				g_printerr("%s: --tone %s is not none, light, medium-light, "
				           "medium, medium-dark or dark\n", PROGRAM, argv[i]);
				return 2;
			}
			continue;
		}
		break;
	}
	first = i;
	if (first >= argc) {
		g_printerr("%s", USAGE);
		return 2;
	}

	idx = gowl_emoji_index_new(NULL, NULL);
	gowl_emoji_index_set_tone(idx, tone);

	if (g_strcmp0(argv[first], "insert") == 0 || g_strcmp0(argv[first], "copy") == 0)
		return cmd_ipc(idx, argv[first], argc - first, argv + first);

	for (v = 0; verbs[v].name != NULL; v++)
		if (g_strcmp0(argv[first], verbs[v].name) == 0)
			return verbs[v].func(idx, argc - first, argv + first);

	g_printerr("%s: unknown command `%s'\n\n%s", PROGRAM, argv[first], USAGE);
	return 2;
}
