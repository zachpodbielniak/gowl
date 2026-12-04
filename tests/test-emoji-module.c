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
 * test-emoji-module.c - The emoji module (modules/emoji) against the
 * real .so: its rules, its settings reaching the shared index, and the
 * IPC surface.  No compositor is started, so an insert says so; the
 * insert path itself runs in test-compositor-teardown's full module
 * set and the headless session.
 *
 * XDG_STATE_HOME and XDG_CONFIG_HOME point into a temporary folder
 * before anything asks GLib for them, so the module's default index
 * never touches the user's files.
 */

#include <gmodule.h>
#include <glib/gstdio.h>
#include <string.h>

#include "gowl.h"
#include "module/gowl-module.h"
#include "interfaces/gowl-ipc-handler.h"

#ifndef GOWL_TEST_EMOJI_MODULE
#define GOWL_TEST_EMOJI_MODULE "build/release/modules/emoji.so"
#endif

#define FIRE       "\360\237\224\245"
#define WAVE       "\360\237\221\213"
#define WAVE_LIGHT "\360\237\221\213\360\237\217\273"

static gchar *tmp_root;

static GowlModule *
load_module(void)
{
	GModule *module;
	gpointer symbol;
	GType (*register_fn)(void);

	module = g_module_open(GOWL_TEST_EMOJI_MODULE, G_MODULE_BIND_LAZY);
	g_assert_nonnull(module);
	g_module_make_resident(module);
	g_assert_true(g_module_symbol(module, "gowl_module_register", &symbol));
	register_fn = (GType (*)(void))symbol;
	return (GowlModule *)g_object_new(register_fn(), NULL);
}

/* Configure from a NULL-terminated list of key, value pairs. */
static void
configure(
	GowlModule  *m,
	const gchar *first,
	...
){
	g_autoptr(GHashTable) settings = NULL;
	va_list ap;
	const gchar *k;

	settings = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	va_start(ap, first);
	for (k = first; k != NULL; k = va_arg(ap, const gchar *))
		g_hash_table_insert(settings, g_strdup(k),
		                    g_strdup(va_arg(ap, const gchar *)));
	va_end(ap);
	GOWL_MODULE_GET_CLASS(m)->configure(m, settings);
}

static gchar *
cmd(
	GowlModule  *m,
	const gchar *command,
	const gchar *args
){
	return gowl_ipc_handler_handle_command(GOWL_IPC_HANDLER(m), command, args);
}

#define ASSERT_PREFIX(expr, prefix) \
	G_STMT_START { \
		g_autofree gchar *r_ = (expr); \
		g_assert_nonnull(r_); \
		if (!g_str_has_prefix(r_, (prefix))) \
			g_error("reply \"%s\" does not start with \"%s\"", r_, (prefix)); \
	} G_STMT_END

/*
 * test_rules:
 *
 * An emoji is text, so terminals insert too (unlike a sticker);
 * copy_only_apps and paste_mode copy.
 */
static void
test_rules(void)
{
	g_autoptr(GowlModule) m = NULL;

	m = load_module();
	GOWL_MODULE_GET_CLASS(m)->activate(m);
	ASSERT_PREFIX(cmd(m, "emoji-rule-test", "kitty"), "OK insert");
	ASSERT_PREFIX(cmd(m, "emoji-rule-test", "gst"), "OK insert");
	ASSERT_PREFIX(cmd(m, "emoji-rule-test", "org.mozilla.firefox"), "OK insert");

	configure(m, "copy-only-apps", "org.libreoffice.*\nsignal", NULL);
	ASSERT_PREFIX(cmd(m, "emoji-rule-test", "org.libreoffice.writer"), "OK copy");
	ASSERT_PREFIX(cmd(m, "emoji-rule-test", "Signal"), "OK copy");
	ASSERT_PREFIX(cmd(m, "emoji-rule-test", "kitty"), "OK insert");

	configure(m, "paste_mode", "copy", NULL);
	ASSERT_PREFIX(cmd(m, "emoji-rule-test", "org.mozilla.firefox"), "OK copy");
	ASSERT_PREFIX(cmd(m, "emoji-rule-test", ""), "ERROR");
}

/*
 * test_ipc:
 *
 * Search, recent, favourite, status and config, over the default
 * index in the temporary state folder.
 */
static void
test_ipc(void)
{
	g_autoptr(GowlModule) m = NULL;
	g_autofree gchar *search = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *fav = NULL;
	g_autofree gchar *recent = NULL;

	m = load_module();
	GOWL_MODULE_GET_CLASS(m)->activate(m);

	search = cmd(m, "emoji-search", "fire");
	g_assert_true(g_str_has_prefix(search, "OK ["));
	g_assert_nonnull(strstr(search, "\"text\":\"" FIRE "\""));
	g_assert_nonnull(strstr(search, "\"name\":\"fire\""));

	fav = cmd(m, "emoji-favorite", "fire on");
	g_assert_cmpstr(fav, ==, "OK on " FIRE);
	ASSERT_PREFIX(cmd(m, "emoji-favorite", "fire maybe"), "ERROR");
	ASSERT_PREFIX(cmd(m, "emoji-favorite", "nosuchemojiname on"), "ERROR");

	/* Favourites are written to the shared stats file. */
	recent = cmd(m, "emoji-recent", "5");
	g_assert_true(g_str_has_prefix(recent, "OK ["));

	status = cmd(m, "emoji-status", NULL);
	g_assert_nonnull(strstr(status, "\"unicode\":\"17.0\""));
	g_assert_nonnull(strstr(status, "Smileys & Emotion"));
	g_assert_nonnull(strstr(status, tmp_root));

	config = cmd(m, "emoji-config", NULL);
	g_assert_nonnull(strstr(config, "\"skin_tone\":\"none\""));
	g_assert_nonnull(strstr(config, "\"paste_mode\":\"auto\""));

	/* Nothing to insert into: no compositor, so it says so. */
	ASSERT_PREFIX(cmd(m, "emoji-insert", "fire"), "ERROR");
	ASSERT_PREFIX(cmd(m, "emoji-copy", ""), "ERROR");
	ASSERT_PREFIX(cmd(m, "emoji-bogus", ""), "ERROR unknown command");
	/* Not ours: NULL, so the next module may claim it. */
	g_assert_null(cmd(m, "sticker-status", NULL));
}

/*
 * test_settings_reach_index:
 *
 * skin_tone and custom_file go to the shared index, so the menu and
 * cmacs show what the module would insert.
 */
static void
test_settings_reach_index(void)
{
	g_autoptr(GowlModule) m = NULL;
	g_autoptr(GowlEmoji) e = NULL;
	g_autofree gchar *custom = NULL;
	g_autofree gchar *search = NULL;
	g_autofree gchar *reload = NULL;

	custom = g_build_filename(tmp_root, "mine.yaml", NULL);
	g_assert_true(g_file_set_contents(custom,
		"entries:\n  - {text: 'tableflip (\342\225\257\302\260\342\226\241\302\260)\342\225\257', name: tableflip}\n",
		-1, NULL));

	m = load_module();
	configure(m, "skin_tone", "light", "custom_file", custom, NULL);
	GOWL_MODULE_GET_CLASS(m)->activate(m);

	e = gowl_emoji_index_lookup(gowl_emoji_index_get_default(), WAVE);
	g_assert_cmpstr(gowl_emoji_get_text(e), ==, WAVE_LIGHT);

	search = cmd(m, "emoji-search", "tableflip");
	g_assert_nonnull(strstr(search, "\"custom\":true"));
	reload = cmd(m, "emoji-reload", NULL);
	g_assert_nonnull(strstr(reload, "1 of your own"));

	configure(m, "skin_tone", "none", NULL);
	g_clear_object(&e);
	e = gowl_emoji_index_lookup(gowl_emoji_index_get_default(), WAVE);
	g_assert_cmpstr(gowl_emoji_get_text(e), ==, WAVE);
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

int
main(
	int    argc,
	char **argv
){
	g_autofree gchar *state = NULL;
	g_autofree gchar *config = NULL;
	int rc;

	tmp_root = g_dir_make_tmp("gowl-emoji-mod-XXXXXX", NULL);
	state = g_build_filename(tmp_root, "state", NULL);
	config = g_build_filename(tmp_root, "config", NULL);
	g_setenv("XDG_STATE_HOME", state, TRUE);
	g_setenv("XDG_CONFIG_HOME", config, TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/emoji-module/rules", test_rules);
	g_test_add_func("/emoji-module/ipc", test_ipc);
	g_test_add_func("/emoji-module/settings-reach-index", test_settings_reach_index);
	rc = g_test_run();
	rm_rf(tmp_root);
	g_free(tmp_root);
	return rc;
}
