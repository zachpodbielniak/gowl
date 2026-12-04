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
 * test-stickers-module.c - The stickers module's paste rules and IPC.
 *
 * The rules decide between pasting and copying, and getting them wrong
 * either types a stray `^V' into a terminal or silently does nothing in
 * a chat window, so every rule is exercised through the module's own
 * `sticker-rule-test' command -- the same path a user debugging their
 * config takes.  The module is loaded from its .so, configured with the
 * string map the compositor hands it, and never started: rule tests
 * need no compositor.
 */

#include <gmodule.h>
#include <glib/gstdio.h>
#include <string.h>

#include "gowl.h"
#include "module/gowl-module.h"
#include "interfaces/gowl-ipc-handler.h"

#ifndef GOWL_TEST_STICKERS_MODULE
#define GOWL_TEST_STICKERS_MODULE "build/release/modules/stickers.so"
#endif

static GowlModule *
load_module(void)
{
	GModule *module;
	gpointer symbol;
	GType (*register_fn)(void);

	module = g_module_open(GOWL_TEST_STICKERS_MODULE, G_MODULE_BIND_LAZY);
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
 * test_terminals_copy:
 *
 * Every built-in terminal is copy-only by default, whatever the case
 * it reports; an ordinary application pastes.
 */
static void
test_terminals_copy(void)
{
	g_autoptr(GowlModule) m = NULL;
	const gchar *terms[] = {
		"gst", "st-256color", "XTerm", "Alacritty", "com.mitchellh.ghostty",
		"org.gnome.Terminal", "gnome-terminal-server", "org.gnome.Ptyxis",
		"kitty", "foot", "org.wezfurlong.wezterm", "konsole", NULL
	};
	guint i;

	m = load_module();
	GOWL_MODULE_GET_CLASS(m)->activate(m);
	for (i = 0; terms[i] != NULL; i++)
		ASSERT_PREFIX(cmd(m, "sticker-rule-test", terms[i]), "OK copy");
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "org.mozilla.firefox"), "OK paste");
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "im.fluffychat.Fluffychat"), "OK paste");
}

/*
 * test_extra_adds:
 *
 * copy_only_apps_extra ADDS to the terminals; copy_only_apps replaces
 * them, and "default" brings them back.
 */
static void
test_extra_adds(void)
{
	g_autoptr(GowlModule) m = NULL;

	m = load_module();
	GOWL_MODULE_GET_CLASS(m)->activate(m);
	configure(m, "copy_only_apps_extra", "org.libreoffice.*\nsignal", NULL);
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "org.libreoffice.writer"), "OK copy");
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "Signal"), "OK copy");
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "kitty"), "OK copy");

	/* The dashed spelling (cmacs's) works the same. */
	configure(m, "copy-only-apps", "firefox", NULL);
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "kitty"), "OK paste");
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "firefox"), "OK copy");

	configure(m, "copy_only_apps", "default", NULL);
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "kitty"), "OK copy");
}

/*
 * test_allow_mode:
 *
 * In allow mode only paste_apps paste; terminals in it still do.
 */
static void
test_allow_mode(void)
{
	g_autoptr(GowlModule) m = NULL;

	m = load_module();
	GOWL_MODULE_GET_CLASS(m)->activate(m);
	configure(m, "paste_mode", "allow",
	          "paste_apps", "im.fluffychat.*, org.mozilla.*", NULL);
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "im.fluffychat.Fluffychat"), "OK paste");
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "org.mozilla.firefox"), "OK paste");
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "org.gnome.Nautilus"), "OK copy");

	configure(m, "paste_mode", "copy", NULL);
	ASSERT_PREFIX(cmd(m, "sticker-rule-test", "org.mozilla.firefox"), "OK copy");
}

/*
 * test_chords:
 *
 * A per-application chord wins over paste_chord.
 */
static void
test_chords(void)
{
	g_autoptr(GowlModule) m = NULL;
	g_autofree gchar *r1 = NULL;
	g_autofree gchar *r2 = NULL;

	m = load_module();
	GOWL_MODULE_GET_CLASS(m)->activate(m);
	configure(m, "paste_chords", "*libreoffice*=ctrl+shift+v", NULL);
	r1 = cmd(m, "sticker-rule-test", "org.libreoffice.calc");
	r2 = cmd(m, "sticker-rule-test", "firefox");
	g_assert_nonnull(strstr(r1, "ctrl+shift+v"));
	g_assert_nonnull(strstr(r2, "ctrl+v"));
}

/*
 * test_search_and_status:
 *
 * The library side of the IPC, over a store in a temporary folder.
 */
static void
test_search_and_status(void)
{
	g_autoptr(GowlModule) m = NULL;
	g_autoptr(GowlStickerStore) store = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *pack = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *search = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *fav = NULL;
	g_autoptr(GBytes) gif = NULL;
	static const guint8 one_frame[] = {
		'G', 'I', 'F', '8', '9', 'a', 0x01, 0x00, 0x01, 0x00, 0x80, 0x00, 0x00,
		0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF,
		0x2C, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
		0x02, 0x02, 0x44, 0x01, 0x00, 0x3B
	};

	root = g_dir_make_tmp("gowl-stickers-mod-XXXXXX", NULL);
	store = gowl_sticker_store_new(root, NULL, NULL);
	pack = gowl_sticker_store_create_pack(store, NULL, "Test", NULL, NULL);
	gif = g_bytes_new_static(one_frame, sizeof(one_frame));
	id = gowl_sticker_store_add_bytes(store, NULL, pack, gif, "Objection",
	                                  NULL, FALSE, NULL);
	g_assert_nonnull(id);

	m = load_module();
	configure(m, "directory", root, NULL);
	GOWL_MODULE_GET_CLASS(m)->activate(m);

	search = cmd(m, "sticker-search", "objec");
	g_assert_true(g_str_has_prefix(search, "OK ["));
	g_assert_nonnull(strstr(search, id));
	g_assert_nonnull(strstr(search, "\"mime\":\"image/gif\""));

	fav = cmd(m, "sticker-favorite", "mine/test/objection.gif on");
	g_assert_cmpstr(fav, ==, "OK mine/test/objection.gif on");

	status = cmd(m, "sticker-status", NULL);
	g_assert_nonnull(strstr(status, "\"stickers\":1"));
	g_assert_nonnull(strstr(status, "\"paste_mode\":\"auto\""));

	/* Nothing to paste into: no compositor, so it says so. */
	ASSERT_PREFIX(cmd(m, "sticker-paste", id), "ERROR");
	ASSERT_PREFIX(cmd(m, "sticker-paste", "nope/nope/nope.png"), "ERROR");
	/* Not ours: NULL, so the next module may claim it. */
	g_assert_null(cmd(m, "gabbrev-status", NULL));
}

int
main(
	int    argc,
	char **argv
){
	g_setenv("GOWL_STICKER_TRASH", "store", TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/stickers-module/terminals-copy", test_terminals_copy);
	g_test_add_func("/stickers-module/extra-adds", test_extra_adds);
	g_test_add_func("/stickers-module/allow-mode", test_allow_mode);
	g_test_add_func("/stickers-module/chords", test_chords);
	g_test_add_func("/stickers-module/search-and-status", test_search_and_status);
	return g_test_run();
}
