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
 * gowl-sticker.c - Manage the sticker library from a shell.
 *
 * Everything but `paste' and `copy' works on the library folder
 * directly, so it runs with no compositor at all -- on a server, in a
 * script, before the first login.  `paste' and `copy' ask a running
 * gowl over its socket, since only the compositor can reach a window.
 *
 * Output is for people by default and JSON with --json, which is what
 * cmacs reads.  Errors go to stderr with a non-zero exit.
 */

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <stdlib.h>

#include "stickers/gowl-sticker.h"
#include "stickers/gowl-sticker-image.h"
#include "stickers/gowl-sticker-manifest.h"
#include "stickers/gowl-sticker-store.h"
#include "sticker-archive.h"

#define PROGRAM "gowl-sticker"

static const gchar *LICENSE_TEXT =
	PROGRAM " - manage the gowl sticker library\n"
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
	"along with this program.  If not, see <https://www.gnu.org/licenses/>.\n";

static const gchar *USAGE =
	"Usage: " PROGRAM " [--dir DIR] [--json] COMMAND [ARGS...]\n"
	"\n"
	"The library is $GOWL_STICKER_DIR, else $XDG_DATA_HOME/gowl/stickers:\n"
	"COLLECTION/PACK/ folders, each holding a libresticker pack.json.\n"
	"A sticker's ID is COLLECTION/PACK/FILE.\n"
	"\n"
	"Commands:\n"
	"  import [--name NAME] ZIP...      a libresticker zip (pack, app export or\n"
	"                                   *-matrix.zip) becomes a new collection\n"
	"  export --format pack|export|matrix [-o OUT] TARGET...\n"
	"                                   write zips libresticker / Matrix import;\n"
	"                                   TARGET is COLLECTION, COLLECTION/PACK or all\n"
	"  list [TARGET]                    collections, a collection's packs, or a\n"
	"                                   pack's stickers\n"
	"  search [QUERY]                   by name, tag, mood, pack, collection\n"
	"  new-collection NAME [--description TEXT]\n"
	"  new-pack [--collection ID] [--author NAME] NAME\n"
	"  add [--collection ID] --pack ID [--name NAME] [--tags a,b] [--no-scale]\n"
	"      FILE...|--from-clipboard     add images (stills scaled to 512 px)\n"
	"  tag ID [--name NAME] [--tags a,b] [--mood MOOD]\n"
	"  favorite ID on|off\n"
	"  mv ID [--collection ID] [--pack ID] [--position N]\n"
	"  mv-pack COLLECTION/PACK DEST_COLLECTION\n"
	"  rename COLLECTION[/PACK] NAME [--author NAME] [--description TEXT]\n"
	"  rm ID|COLLECTION/PACK|COLLECTION to the trash\n"
	"  thumb ID [--size PX]             print a cached thumbnail's path\n"
	"  doctor                           what the library could not use\n"
	"  paste ID / copy ID               into the focused window (needs gowl)\n"
	"\n"
	"Options:\n"
	"  -h, --help       this text\n"
	"  --license        the license (AGPL-3.0-or-later)\n"
	"  --dir DIR        another library folder\n"
	"  --json           machine-readable output\n"
	"\n"
	"Examples:\n"
	"  " PROGRAM " import ~/Downloads/wonton-lawyer-matrix.zip\n"
	"  " PROGRAM " search objection\n"
	"  " PROGRAM " new-pack --author Zach \"Reaction faces\"\n"
	"  " PROGRAM " add --pack reaction-faces --tags smug,lol ~/Pictures/smug.png\n"
	"  " PROGRAM " add --pack reaction-faces --name Wave --from-clipboard\n"
	"  " PROGRAM " export --format pack -o faces.zip mine/reaction-faces\n"
	"  " PROGRAM " export --format export -o backup.zip all\n"
	"  " PROGRAM " paste wonton-lawyer/wonton-lawyer/objection.png\n";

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
json_sticker(
	JsonBuilder      *b,
	GowlStickerStore *store,
	GowlSticker      *s
){
	const gchar * const *tags;
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "id");
	json_builder_add_string_value(b, gowl_sticker_get_id(s));
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, gowl_sticker_get_name(s));
	json_builder_set_member_name(b, "file");
	json_builder_add_string_value(b, gowl_sticker_get_file(s));
	json_builder_set_member_name(b, "path");
	json_builder_add_string_value(b, gowl_sticker_get_path(s));
	json_builder_set_member_name(b, "collection");
	json_builder_add_string_value(b, gowl_sticker_get_collection_id(s));
	json_builder_set_member_name(b, "pack");
	json_builder_add_string_value(b, gowl_sticker_get_pack_id(s));
	json_builder_set_member_name(b, "pack_name");
	json_builder_add_string_value(b, gowl_sticker_get_pack_name(s));
	json_builder_set_member_name(b, "mime");
	json_builder_add_string_value(b, gowl_sticker_get_mime(s));
	json_builder_set_member_name(b, "width");
	json_builder_add_int_value(b, gowl_sticker_get_width(s));
	json_builder_set_member_name(b, "height");
	json_builder_add_int_value(b, gowl_sticker_get_height(s));
	json_builder_set_member_name(b, "bytes");
	json_builder_add_int_value(b, (gint64)gowl_sticker_get_size(s));
	json_builder_set_member_name(b, "animated");
	json_builder_add_boolean_value(b, gowl_sticker_get_animated(s));
	json_builder_set_member_name(b, "favorite");
	json_builder_add_boolean_value(b, gowl_sticker_get_favorite(s));
	json_builder_set_member_name(b, "mood");
	if (gowl_sticker_get_mood(s) != NULL)
		json_builder_add_string_value(b, gowl_sticker_get_mood(s));
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "uses");
	json_builder_add_int_value(b, gowl_sticker_store_get_use_count(store,
		gowl_sticker_get_id(s)));
	json_builder_set_member_name(b, "tags");
	json_builder_begin_array(b);
	tags = gowl_sticker_get_tags(s);
	for (i = 0; tags != NULL && tags[i] != NULL; i++)
		json_builder_add_string_value(b, tags[i]);
	json_builder_end_array(b);
	json_builder_end_object(b);
}

static void
print_sticker_line(GowlSticker *s)
{
	const gchar * const *tags;
	g_autofree gchar *t = NULL;

	tags = gowl_sticker_get_tags(s);
	t = tags != NULL ? g_strjoinv(", ", (gchar **)tags) : NULL;
	g_print("%s%-44s  %s%s%s%s\n", gowl_sticker_get_favorite(s) ? "* " : "  ",
	        gowl_sticker_get_id(s), gowl_sticker_get_name(s),
	        t != NULL ? "  [" : "", t != NULL ? t : "", t != NULL ? "]" : "");
}

/* ------------------------------------------------------------------ */
/* Argument helpers                                                   */
/* ------------------------------------------------------------------ */

/*
 * parse_verb:
 *
 * A verb's own options, GOptionContext-parsed; @argv is left holding
 * the verb and its positional arguments.
 */
static gboolean
parse_verb(
	const gchar   *verb,
	GOptionEntry  *entries,
	gint          *argc,
	gchar       ***argv
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) err = NULL;
	g_autofree gchar *summary = NULL;

	summary = g_strdup_printf("%s %s", PROGRAM, verb);
	ctx = g_option_context_new(summary);
	g_option_context_set_description(ctx, "See `" PROGRAM " --help' for every command.");
	if (entries != NULL)
		g_option_context_add_main_entries(ctx, entries, NULL);
	if (!g_option_context_parse(ctx, argc, argv, &err)) {
		g_printerr("%s %s: %s\n", PROGRAM, verb, err->message);
		return FALSE;
	}
	return TRUE;
}

static gchar **
split_tags(const gchar *s)
{
	g_auto(GStrv) parts = NULL;
	GPtrArray *out;
	guint i;

	if (s == NULL)
		return NULL;
	parts = g_strsplit(s, ",", -1);
	out = g_ptr_array_new();
	for (i = 0; parts[i] != NULL; i++) {
		g_strstrip(parts[i]);
		if (parts[i][0] != '\0')
			g_ptr_array_add(out, g_strdup(parts[i]));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

static gint
fail(
	const gchar *verb,
	GError      *err
){
	g_printerr("%s %s: %s\n", PROGRAM, verb, err != NULL ? err->message : "failed");
	return 1;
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

/* ------------------------------------------------------------------ */
/* Commands                                                           */
/* ------------------------------------------------------------------ */

static gint
cmd_import(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	gchar *name = NULL;
	GOptionEntry entries[] = {
		{ "name", 'n', 0, G_OPTION_ARG_STRING, &name,
		  "The new collection's name (default: from the zip's)", "NAME" },
		{ NULL }
	};
	g_autoptr(JsonBuilder) b = NULL;
	gint i;
	gint rc;

	if (!parse_verb("import [--name NAME] ZIP...", entries, &argc, &argv))
		return 2;
	if ((rc = need_args("import", argc, 1, "[--name NAME] ZIP...")) != 0)
		return rc;

	b = json_builder_new();
	json_builder_begin_array(b);
	rc = 0;
	for (i = 1; i < argc; i++) {
		g_autoptr(GError) err = NULL;
		g_autoptr(StickerImportResult) r = NULL;
		guint k;

		r = sticker_archive_import(store, argv[i], name, &err);
		if (r == NULL) {
			g_printerr("%s import: %s: %s\n", PROGRAM, argv[i], err->message);
			rc = 1;
			continue;
		}
		if (opt_json) {
			json_builder_begin_object(b);
			json_builder_set_member_name(b, "file");
			json_builder_add_string_value(b, argv[i]);
			json_builder_set_member_name(b, "collection");
			json_builder_add_string_value(b, r->collection_id);
			json_builder_set_member_name(b, "kind");
			json_builder_add_string_value(b, r->kind);
			json_builder_set_member_name(b, "packs");
			json_builder_add_int_value(b, r->packs);
			json_builder_set_member_name(b, "stickers");
			json_builder_add_int_value(b, r->stickers);
			json_builder_set_member_name(b, "duplicates");
			json_builder_add_int_value(b, r->duplicates);
			json_builder_end_object(b);
		} else {
			g_print("%s: %u sticker(s) in %u pack(s) -> collection `%s' (%s)\n",
			        argv[i], r->stickers, r->packs, r->collection_id, r->kind);
			if (r->duplicates > 0)
				g_print("  %u duplicate image(s) left out\n", r->duplicates);
			for (k = 0; k < r->notes->len; k++)
				g_print("  %s\n", (const gchar *)g_ptr_array_index(r->notes, k));
		}
	}
	json_builder_end_array(b);
	if (opt_json)
		print_json(b);
	g_free(name);
	return rc;
}

/*
 * resolve_packs:
 *
 * TARGET... as packs: `all', a collection's every pack, or one pack.
 */
static GPtrArray *
resolve_packs(
	GowlStickerStore  *store,
	gint               argc,
	gchar            **argv,
	GError           **error
){
	GPtrArray *out;
	gint i;

	out = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 1; i < argc; i++) {
		const gchar *t;
		const gchar *slash;

		t = argv[i];
		slash = strchr(t, '/');
		if (g_strcmp0(t, "all") == 0) {
			g_autoptr(GPtrArray) cols = NULL;
			guint c;
			guint p;

			cols = gowl_sticker_store_list_collections(store);
			for (c = 0; c < cols->len; c++) {
				GPtrArray *packs;

				packs = gowl_sticker_collection_get_packs(g_ptr_array_index(cols, c));
				for (p = 0; p < packs->len; p++)
					if (gowl_sticker_pack_get_stickers(g_ptr_array_index(packs, p))->len > 0)
						g_ptr_array_add(out, g_object_ref(g_ptr_array_index(packs, p)));
			}
		} else if (slash == NULL) {
			g_autoptr(GowlStickerCollection) c = NULL;
			GPtrArray *packs;
			guint p;

			c = gowl_sticker_store_lookup_collection(store, t);
			if (c == NULL) {
				g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
				            "no collection `%s'", t);
				g_ptr_array_unref(out);
				return NULL;
			}
			packs = gowl_sticker_collection_get_packs(c);
			for (p = 0; p < packs->len; p++)
				g_ptr_array_add(out, g_object_ref(g_ptr_array_index(packs, p)));
		} else {
			g_autofree gchar *col = NULL;
			GowlStickerPack *pk;

			col = g_strndup(t, (gsize)(slash - t));
			pk = gowl_sticker_store_lookup_pack(store, col, slash + 1);
			if (pk == NULL) {
				g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
				            "no pack `%s'", t);
				g_ptr_array_unref(out);
				return NULL;
			}
			g_ptr_array_add(out, pk);
		}
	}
	return out;
}

static gint
cmd_export(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	gchar *format = NULL;
	gchar *output = NULL;
	GOptionEntry entries[] = {
		{ "format", 'f', 0, G_OPTION_ARG_STRING, &format,
		  "pack (one pack.json pack), export (libresticker's backup, many "
		  "packs) or matrix (an MSC2545 image pack)", "FORMAT" },
		{ "output", 'o', 0, G_OPTION_ARG_FILENAME, &output,
		  "The zip to write (default: named after the target)", "OUT" },
		{ NULL }
	};
	g_autoptr(GError) err = NULL;
	g_autoptr(GPtrArray) packs = NULL;
	g_autofree gchar *out = NULL;
	StickerExportFormat fmt;
	gint rc;

	if (!parse_verb("export --format FORMAT [-o OUT] TARGET...", entries, &argc, &argv))
		return 2;
	if ((rc = need_args("export", argc, 1, "--format pack|export|matrix [-o OUT] TARGET...")) != 0)
		return rc;
	if (format == NULL || g_strcmp0(format, "pack") == 0)
		fmt = STICKER_EXPORT_PACK;
	else if (g_strcmp0(format, "export") == 0 || g_strcmp0(format, "app") == 0)
		fmt = STICKER_EXPORT_APP;
	else if (g_strcmp0(format, "matrix") == 0)
		fmt = STICKER_EXPORT_MATRIX;
	else {
		g_printerr("%s export: --format is pack, export or matrix\n", PROGRAM);
		return 2;
	}

	packs = resolve_packs(store, argc, argv, &err);
	if (packs == NULL)
		return fail("export", err);
	if (output != NULL) {
		out = g_strdup(output);
	} else if (fmt == STICKER_EXPORT_APP) {
		g_autoptr(GDateTime) now = g_date_time_new_now_local();
		g_autofree gchar *day = g_date_time_format(now, "%Y-%m-%d");

		out = g_strdup_printf("libresticker-%s.zip", day);
	} else if (packs->len == 1) {
		out = g_strdup_printf("%s%s.zip",
			gowl_sticker_pack_get_id(g_ptr_array_index(packs, 0)),
			fmt == STICKER_EXPORT_MATRIX ? "-matrix" : "");
	} else {
		g_printerr("%s export: %u packs: name one, or use --format export\n",
		           PROGRAM, packs->len);
		return 2;
	}
	if (!sticker_archive_export(store, fmt, packs, out, &err))
		return fail("export", err);
	if (opt_json) {
		g_autoptr(JsonBuilder) b = json_builder_new();

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "file");
		json_builder_add_string_value(b, out);
		json_builder_set_member_name(b, "packs");
		json_builder_add_int_value(b, packs->len);
		json_builder_end_object(b);
		print_json(b);
	} else {
		g_print("%s: %u pack(s)\n", out, packs->len);
	}
	g_free(format);
	g_free(output);
	return 0;
}

static gint
cmd_list(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	g_autoptr(GPtrArray) cols = NULL;
	g_autoptr(JsonBuilder) b = NULL;
	const gchar *target;
	guint c;
	guint p;
	guint s;

	if (!parse_verb("list [TARGET]", NULL, &argc, &argv))
		return 2;
	target = argc > 1 ? argv[1] : NULL;
	cols = gowl_sticker_store_list_collections(store);
	b = json_builder_new();
	json_builder_begin_array(b);

	for (c = 0; c < cols->len; c++) {
		GowlStickerCollection *col;
		GPtrArray *packs;

		col = g_ptr_array_index(cols, c);
		if (target != NULL && !g_str_has_prefix(target,
		        gowl_sticker_collection_get_id(col)))
			continue;
		packs = gowl_sticker_collection_get_packs(col);

		if (target == NULL) {
			/* The collections. */
			if (opt_json) {
				json_builder_begin_object(b);
				json_builder_set_member_name(b, "id");
				json_builder_add_string_value(b, gowl_sticker_collection_get_id(col));
				json_builder_set_member_name(b, "name");
				json_builder_add_string_value(b, gowl_sticker_collection_get_name(col));
				json_builder_set_member_name(b, "source");
				json_builder_add_string_value(b, gowl_sticker_collection_get_source_kind(col));
				json_builder_set_member_name(b, "packs");
				json_builder_begin_array(b);
				for (p = 0; p < packs->len; p++) {
					GowlStickerPack *pk = g_ptr_array_index(packs, p);
					GowlSticker *cover = gowl_sticker_pack_get_cover(pk);

					json_builder_begin_object(b);
					json_builder_set_member_name(b, "id");
					json_builder_add_string_value(b, gowl_sticker_pack_get_id(pk));
					json_builder_set_member_name(b, "name");
					json_builder_add_string_value(b, gowl_sticker_pack_get_name(pk));
					json_builder_set_member_name(b, "author");
					if (gowl_sticker_pack_get_author(pk) != NULL)
						json_builder_add_string_value(b, gowl_sticker_pack_get_author(pk));
					else
						json_builder_add_null_value(b);
					json_builder_set_member_name(b, "stickers");
					json_builder_add_int_value(b, gowl_sticker_pack_get_stickers(pk)->len);
					json_builder_set_member_name(b, "cover");
					if (cover != NULL)
						json_builder_add_string_value(b, gowl_sticker_get_path(cover));
					else
						json_builder_add_null_value(b);
					json_builder_end_object(b);
				}
				json_builder_end_array(b);
				json_builder_end_object(b);
			} else {
				g_print("%-28s %-28s %3u pack(s) %5u sticker(s)  %s\n",
				        gowl_sticker_collection_get_id(col),
				        gowl_sticker_collection_get_name(col), packs->len,
				        gowl_sticker_collection_count_stickers(col),
				        gowl_sticker_collection_get_source_kind(col));
			}
			continue;
		}

		for (p = 0; p < packs->len; p++) {
			GowlStickerPack *pk;
			g_autofree gchar *full = NULL;
			GPtrArray *st;

			pk = g_ptr_array_index(packs, p);
			full = g_strdup_printf("%s/%s", gowl_sticker_collection_get_id(col),
			                       gowl_sticker_pack_get_id(pk));
			st = gowl_sticker_pack_get_stickers(pk);
			if (g_strcmp0(target, gowl_sticker_collection_get_id(col)) == 0) {
				if (opt_json) {
					json_builder_begin_object(b);
					json_builder_set_member_name(b, "id");
					json_builder_add_string_value(b, full);
					json_builder_set_member_name(b, "name");
					json_builder_add_string_value(b, gowl_sticker_pack_get_name(pk));
					json_builder_set_member_name(b, "stickers");
					json_builder_add_int_value(b, st->len);
					json_builder_end_object(b);
				} else {
					g_print("%-40s %-30s %4u sticker(s)\n", full,
					        gowl_sticker_pack_get_name(pk), st->len);
				}
			} else if (g_strcmp0(target, full) == 0) {
				for (s = 0; s < st->len; s++) {
					if (opt_json)
						json_sticker(b, store, g_ptr_array_index(st, s));
					else
						print_sticker_line(g_ptr_array_index(st, s));
				}
			}
		}
	}
	json_builder_end_array(b);
	if (opt_json)
		print_json(b);
	return 0;
}

static gint
cmd_search(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	g_autoptr(GPtrArray) hits = NULL;
	g_autoptr(JsonBuilder) b = NULL;
	g_autofree gchar *query = NULL;
	guint i;

	if (!parse_verb("search [QUERY]", NULL, &argc, &argv))
		return 2;
	query = argc > 1 ? g_strjoinv(" ", argv + 1) : g_strdup("");
	hits = gowl_sticker_store_search(store, query, 0);
	b = json_builder_new();
	json_builder_begin_array(b);
	for (i = 0; i < hits->len; i++) {
		if (opt_json)
			json_sticker(b, store, g_ptr_array_index(hits, i));
		else
			print_sticker_line(g_ptr_array_index(hits, i));
	}
	json_builder_end_array(b);
	if (opt_json)
		print_json(b);
	return 0;
}

static gint
print_id(
	const gchar *what,
	const gchar *id
){
	if (opt_json) {
		g_autoptr(JsonBuilder) b = json_builder_new();

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "id");
		json_builder_add_string_value(b, id);
		json_builder_end_object(b);
		print_json(b);
	} else {
		g_print("%s %s\n", what, id);
	}
	return 0;
}

static gint
cmd_new_collection(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	gchar *desc = NULL;
	GOptionEntry entries[] = {
		{ "description", 'd', 0, G_OPTION_ARG_STRING, &desc, "A description", "TEXT" },
		{ NULL }
	};
	g_autoptr(GError) err = NULL;
	g_autofree gchar *id = NULL;
	gint rc;

	if (!parse_verb("new-collection NAME", entries, &argc, &argv))
		return 2;
	if ((rc = need_args("new-collection", argc, 1, "NAME [--description TEXT]")) != 0)
		return rc;
	id = gowl_sticker_store_create_collection(store, argv[1], desc, "local", NULL, &err);
	g_free(desc);
	if (id == NULL)
		return fail("new-collection", err);
	return print_id("collection", id);
}

static gint
cmd_new_pack(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	gchar *col = NULL;
	gchar *author = NULL;
	GOptionEntry entries[] = {
		{ "collection", 'c', 0, G_OPTION_ARG_STRING, &col,
		  "The collection (default: mine)", "ID" },
		{ "author", 'a', 0, G_OPTION_ARG_STRING, &author, "Who made it", "NAME" },
		{ NULL }
	};
	g_autoptr(GError) err = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *full = NULL;
	gint rc;

	if (!parse_verb("new-pack NAME", entries, &argc, &argv))
		return 2;
	if ((rc = need_args("new-pack", argc, 1, "[--collection ID] [--author NAME] NAME")) != 0)
		return rc;
	id = gowl_sticker_store_create_pack(store, col, argv[1], author, &err);
	full = g_strdup_printf("%s/%s", col ? col : GOWL_STICKER_LOCAL_COLLECTION,
	                       id ? id : "");
	g_free(col);
	g_free(author);
	if (id == NULL)
		return fail("new-pack", err);
	return print_id("pack", full);
}

/*
 * clipboard_image:
 *
 * The clipboard's image, read with wl-paste (wl-clipboard): the first
 * image/ type it offers.
 */
static GBytes *
clipboard_image(GError **error)
{
	g_autofree gchar *types = NULL;
	g_autofree gchar *err_out = NULL;
	g_auto(GStrv) lines = NULL;
	gchar *argv[5];
	gint status;
	guint i;

	argv[0] = "wl-paste";
	argv[1] = "--list-types";
	argv[2] = NULL;
	if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
	                  &types, &err_out, &status, error))
		return NULL;
	lines = g_strsplit(types ? types : "", "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		gchar *data;
		gsize len;

		if (!g_str_has_prefix(lines[i], "image/"))
			continue;
		argv[0] = "wl-paste";
		argv[1] = "--no-newline";
		argv[2] = "--type";
		argv[3] = lines[i];
		argv[4] = NULL;
		{
			g_autoptr(GSubprocess) sp = NULL;
			g_autoptr(GBytes) out = NULL;

			sp = g_subprocess_newv((const gchar * const *)argv,
			                       G_SUBPROCESS_FLAGS_STDOUT_PIPE |
			                       G_SUBPROCESS_FLAGS_STDERR_SILENCE, error);
			if (sp == NULL ||
			    !g_subprocess_communicate(sp, NULL, NULL, &out, NULL, error))
				return NULL;
			data = g_bytes_unref_to_data(g_steal_pointer(&out), &len);
			return g_bytes_new_take(data, len);
		}
	}
	g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
	            "the clipboard holds no image");
	return NULL;
}

static gint
cmd_add(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	gchar *col = NULL;
	gchar *pack = NULL;
	gchar *name = NULL;
	gchar *tags = NULL;
	gboolean no_scale = FALSE;
	gboolean from_clip = FALSE;
	GOptionEntry entries[] = {
		{ "collection", 'c', 0, G_OPTION_ARG_STRING, &col,
		  "The collection (default: mine)", "ID" },
		{ "pack", 'p', 0, G_OPTION_ARG_STRING, &pack, "The pack (required)", "ID" },
		{ "name", 'n', 0, G_OPTION_ARG_STRING, &name,
		  "The sticker's name (default: the file's)", "NAME" },
		{ "tags", 't', 0, G_OPTION_ARG_STRING, &tags, "Search words, comma-separated", "A,B" },
		{ "no-scale", 0, 0, G_OPTION_ARG_NONE, &no_scale,
		  "Keep stills larger than 512 px as they are", NULL },
		{ "from-clipboard", 0, 0, G_OPTION_ARG_NONE, &from_clip,
		  "Add the image on the clipboard", NULL },
		{ NULL }
	};
	g_auto(GStrv) tagv = NULL;
	gint i;
	gint rc;

	if (!parse_verb("add --pack ID FILE...", entries, &argc, &argv))
		return 2;
	if (pack == NULL || (argc < 2 && !from_clip)) {
		g_printerr("usage: %s add [--collection ID] --pack ID [--name NAME] "
		           "[--tags a,b] [--no-scale] FILE...|--from-clipboard\n", PROGRAM);
		return 2;
	}
	tagv = split_tags(tags);
	rc = 0;
	if (from_clip) {
		g_autoptr(GError) err = NULL;
		g_autoptr(GBytes) img = NULL;
		g_autofree gchar *id = NULL;

		img = clipboard_image(&err);
		if (img != NULL)
			id = gowl_sticker_store_add_bytes(store, col, pack, img,
			                                  name ? name : "clipboard",
			                                  (const gchar * const *)tagv,
			                                  !no_scale, &err);
		if (id == NULL)
			rc = fail("add", err);
		else
			print_id("added", id);
	}
	for (i = 1; i < argc; i++) {
		g_autoptr(GError) err = NULL;
		g_autofree gchar *id = NULL;

		id = gowl_sticker_store_add_file(store, col, pack, argv[i],
		                                 argc == 2 ? name : NULL,
		                                 (const gchar * const *)tagv,
		                                 !no_scale, &err);
		if (id == NULL) {
			g_printerr("%s add: %s: %s\n", PROGRAM, argv[i], err->message);
			rc = 1;
		} else {
			print_id("added", id);
		}
	}
	g_free(col);
	g_free(pack);
	g_free(name);
	g_free(tags);
	return rc;
}

static gint
cmd_tag(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	gchar *name = NULL;
	gchar *tags = NULL;
	gchar *mood = NULL;
	GOptionEntry entries[] = {
		{ "name", 'n', 0, G_OPTION_ARG_STRING, &name, "A new name (\"\" clears)", "NAME" },
		{ "tags", 't', 0, G_OPTION_ARG_STRING, &tags,
		  "New tags, comma-separated (\"\" clears)", "A,B" },
		{ "mood", 'm', 0, G_OPTION_ARG_STRING, &mood,
		  "happy, laughing, smug, angry, sad, surprised, love, tired, "
		  "confused, cool or calm (\"\" clears)", "MOOD" },
		{ NULL }
	};
	g_autoptr(GError) err = NULL;
	g_auto(GStrv) tagv = NULL;
	gint rc;

	if (!parse_verb("tag ID", entries, &argc, &argv))
		return 2;
	if ((rc = need_args("tag", argc, 1, "ID [--name NAME] [--tags a,b] [--mood MOOD]")) != 0)
		return rc;
	tagv = split_tags(tags);
	if (!gowl_sticker_store_update_sticker(store, argv[1], name,
	                                       (const gchar * const *)tagv, mood, &err))
		rc = fail("tag", err);
	g_free(name);
	g_free(tags);
	g_free(mood);
	return rc;
}

static gint
cmd_favorite(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	g_autoptr(GError) err = NULL;
	gint rc;

	if (!parse_verb("favorite ID on|off", NULL, &argc, &argv))
		return 2;
	if ((rc = need_args("favorite", argc, 2, "ID on|off")) != 0)
		return rc;
	if (!gowl_sticker_store_set_favorite(store, argv[1],
	                                     g_strcmp0(argv[2], "on") == 0, &err))
		return fail("favorite", err);
	return 0;
}

static gint
cmd_mv(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	gchar *col = NULL;
	gchar *pack = NULL;
	gint position = -1;
	GOptionEntry entries[] = {
		{ "collection", 'c', 0, G_OPTION_ARG_STRING, &col, "Destination collection", "ID" },
		{ "pack", 'p', 0, G_OPTION_ARG_STRING, &pack, "Destination pack", "ID" },
		{ "position", 'i', 0, G_OPTION_ARG_INT, &position,
		  "Index in the pack (0 is the cover; default: last)", "N" },
		{ NULL }
	};
	g_autoptr(GError) err = NULL;
	gint rc;

	if (!parse_verb("mv ID", entries, &argc, &argv))
		return 2;
	if ((rc = need_args("mv", argc, 1, "ID [--collection ID] [--pack ID] [--position N]")) != 0)
		return rc;
	if (!gowl_sticker_store_move_sticker(store, argv[1], col, pack, position, &err))
		rc = fail("mv", err);
	g_free(col);
	g_free(pack);
	return rc;
}

static gint
cmd_mv_pack(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	g_autoptr(GError) err = NULL;
	g_autofree gchar *col = NULL;
	const gchar *slash;
	gint rc;

	if (!parse_verb("mv-pack COLLECTION/PACK DEST", NULL, &argc, &argv))
		return 2;
	if ((rc = need_args("mv-pack", argc, 2, "COLLECTION/PACK DEST_COLLECTION")) != 0)
		return rc;
	slash = strchr(argv[1], '/');
	if (slash == NULL) {
		g_printerr("%s mv-pack: name the pack as COLLECTION/PACK\n", PROGRAM);
		return 2;
	}
	col = g_strndup(argv[1], (gsize)(slash - argv[1]));
	if (!gowl_sticker_store_move_pack(store, col, slash + 1, argv[2], &err))
		return fail("mv-pack", err);
	return 0;
}

static gint
cmd_rename(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	gchar *author = NULL;
	gchar *desc = NULL;
	GOptionEntry entries[] = {
		{ "author", 'a', 0, G_OPTION_ARG_STRING, &author, "A pack's author", "NAME" },
		{ "description", 'd', 0, G_OPTION_ARG_STRING, &desc,
		  "A collection's description", "TEXT" },
		{ NULL }
	};
	g_autoptr(GError) err = NULL;
	const gchar *slash;
	gboolean ok;
	gint rc;

	if (!parse_verb("rename COLLECTION[/PACK] NAME", entries, &argc, &argv))
		return 2;
	if ((rc = need_args("rename", argc, 2, "COLLECTION[/PACK] NAME")) != 0)
		return rc;
	slash = strchr(argv[1], '/');
	if (slash == NULL) {
		ok = gowl_sticker_store_rename_collection(store, argv[1], argv[2], desc, &err);
	} else {
		g_autofree gchar *col = g_strndup(argv[1], (gsize)(slash - argv[1]));

		ok = gowl_sticker_store_rename_pack(store, col, slash + 1, argv[2], author, &err);
	}
	g_free(author);
	g_free(desc);
	return ok ? 0 : fail("rename", err);
}

static gint
cmd_rm(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	g_autoptr(GError) err = NULL;
	g_auto(GStrv) parts = NULL;
	gboolean ok;
	gint rc;

	if (!parse_verb("rm TARGET", NULL, &argc, &argv))
		return 2;
	if ((rc = need_args("rm", argc, 1, "ID|COLLECTION/PACK|COLLECTION")) != 0)
		return rc;
	/* Slashes say what it is: none a collection, one a pack, more a
	 * sticker.  Everything goes to the trash. */
	parts = g_strsplit(argv[1], "/", 3);
	switch (g_strv_length(parts)) {
	case 1:
		ok = gowl_sticker_store_remove_collection(store, parts[0], &err);
		break;
	case 2:
		ok = gowl_sticker_store_remove_pack(store, parts[0], parts[1], &err);
		break;
	default:
		ok = gowl_sticker_store_remove_sticker(store, argv[1], &err);
		break;
	}
	if (!ok)
		return fail("rm", err);
	if (!opt_json)
		g_print("moved %s to the trash\n", argv[1]);
	return 0;
}

static gint
cmd_thumb(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	gint size = 128;
	GOptionEntry entries[] = {
		{ "size", 's', 0, G_OPTION_ARG_INT, &size, "Long side in pixels (default 128)", "PX" },
		{ NULL }
	};
	g_autoptr(GError) err = NULL;
	g_autoptr(GowlSticker) s = NULL;
	g_autofree gchar *path = NULL;
	gint rc;

	if (!parse_verb("thumb ID", entries, &argc, &argv))
		return 2;
	if ((rc = need_args("thumb", argc, 1, "ID [--size PX]")) != 0)
		return rc;
	s = gowl_sticker_store_lookup(store, argv[1]);
	if (s == NULL) {
		g_printerr("%s thumb: no sticker `%s'\n", PROGRAM, argv[1]);
		return 1;
	}
	path = gowl_sticker_store_thumbnail(store, s, (guint)CLAMP(size, 8, 2048), &err);
	if (path == NULL)
		return fail("thumb", err);
	g_print("%s\n", path);
	return 0;
}

static gint
cmd_doctor(
	GowlStickerStore *store,
	gint              argc,
	gchar           **argv
){
	g_autoptr(GPtrArray) problems = NULL;
	guint i;

	problems = gowl_sticker_store_get_problems(store);
	g_print("library: %s\n%u sticker(s)\n", gowl_sticker_store_get_root(store),
	        gowl_sticker_store_count(store));
	for (i = 0; i < problems->len; i++)
		g_print("problem: %s\n", (const gchar *)g_ptr_array_index(problems, i));
	return problems->len == 0 ? 0 : 1;
}

/*
 * cmd_ipc:
 *
 * `paste' and `copy': one line to the running gowl, one line back.
 */
static gint
cmd_ipc(
	const gchar  *verb,
	gint          argc,
	gchar       **argv
){
	g_autoptr(GSocketClient) client = NULL;
	g_autoptr(GSocketConnection) conn = NULL;
	g_autoptr(GSocketAddress) addr = NULL;
	g_autoptr(GDataInputStream) in = NULL;
	g_autoptr(GError) err = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *reply = NULL;
	const gchar *env;
	gint rc;

	if ((rc = need_args(verb, argc, 1, "ID")) != 0)
		return rc;
	env = g_getenv("GOWL_SOCKET");
	path = env != NULL && *env != '\0' ? g_strdup(env)
		: g_build_filename(g_get_user_runtime_dir(), "gowl.sock", NULL);
	addr = g_unix_socket_address_new(path);
	client = g_socket_client_new();
	conn = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr), NULL, &err);
	if (conn == NULL) {
		g_printerr("%s %s: no gowl at %s: %s\n", PROGRAM, verb, path, err->message);
		return 1;
	}
	line = g_strdup_printf("sticker-%s %s\n", verb, argv[1]);
	if (!g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(conn)),
	                               line, strlen(line), NULL, NULL, &err))
		return fail(verb, err);
	in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(conn)));
	reply = g_data_input_stream_read_line_utf8(in, NULL, NULL, &err);
	if (reply == NULL)
		return fail(verb, err);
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

typedef gint (*VerbFunc)(GowlStickerStore *store, gint argc, gchar **argv);

typedef struct {
	const gchar *name;
	VerbFunc     func;
} Verb;

static const Verb verbs[] = {
	{ "import", cmd_import },
	{ "export", cmd_export },
	{ "list", cmd_list },
	{ "ls", cmd_list },
	{ "search", cmd_search },
	{ "new-collection", cmd_new_collection },
	{ "new-pack", cmd_new_pack },
	{ "add", cmd_add },
	{ "tag", cmd_tag },
	{ "favorite", cmd_favorite },
	{ "favourite", cmd_favorite },
	{ "mv", cmd_mv },
	{ "mv-pack", cmd_mv_pack },
	{ "rename", cmd_rename },
	{ "rm", cmd_rm },
	{ "thumb", cmd_thumb },
	{ "doctor", cmd_doctor },
	{ NULL, NULL }
};

int
main(
	int    argc,
	char **argv
){
	g_autoptr(GowlStickerStore) store = NULL;
	const gchar *dir;
	gint i;
	gint first;
	guint v;

	/* Global options come before the verb; they are read by hand so
	 * that each verb's own GOptionContext sees only its own. */
	dir = NULL;
	first = 1;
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
		if (g_strcmp0(argv[i], "--dir") == 0 && i + 1 < argc) {
			dir = argv[++i];
			continue;
		}
		break;
	}
	first = i;
	if (first >= argc) {
		g_printerr("%s", USAGE);
		return 2;
	}

	if (g_strcmp0(argv[first], "paste") == 0 || g_strcmp0(argv[first], "copy") == 0)
		return cmd_ipc(argv[first], argc - first, argv + first);

	store = gowl_sticker_store_new(dir, NULL, NULL);
	/* An explicit --dir still keeps usage counts with the user's
	 * other state, not beside the library. */
	if (dir != NULL) {
		g_clear_object(&store);
		{
			g_autofree gchar *state = g_build_filename(g_get_user_state_dir(), "gowl", NULL);
			g_autofree gchar *cache = g_build_filename(g_get_user_cache_dir(), "gowl", "stickers", NULL);

			store = gowl_sticker_store_new(dir, state, cache);
		}
	}

	for (v = 0; verbs[v].name != NULL; v++)
		if (g_strcmp0(argv[first], verbs[v].name) == 0)
			return verbs[v].func(store, argc - first, argv + first);

	g_printerr("%s: unknown command `%s'\n\n%s", PROGRAM, argv[first], USAGE);
	return 2;
}
