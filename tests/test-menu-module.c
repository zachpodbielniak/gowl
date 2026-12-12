/*
 * gowl - GObject Wayland Compositor
 * Copyright (C) 2026  Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * The menu module, against the real .so.
 *
 * It runs against a compositor that was never started: no display, no
 * scene, no seat.  That covers everything the module DECIDES -- what each
 * command answers, where the keyboard cursor goes, what typing does to
 * the list, what closes it -- and leaves only the pixels, which are the
 * bar's panel renderer and are covered where that lives.
 *
 * The properties here are the ones a screenshot would not show:
 *
 *   THE SAME KEY CLOSES IT.  A toggle that opens at a route has to close
 *   when asked for the same route and MOVE when asked for another, or
 *   one key per route means every second press is a close.
 *
 *   ESCAPE BACKS OUT ONE LAYER.  Filter first, menu second.  Escape that
 *   closes while a search is half typed loses the search and the menu
 *   for one keystroke.
 *
 *   BACKSPACE ON AN EMPTY FILTER GOES UP, so the key is reversible all
 *   the way back out.
 *
 *   THE CURSOR SKIPS WHAT CANNOT BE CHOSEN.  Landing on a disabled row
 *   means the first Return does nothing, which reads as a broken menu.
 *
 *   IT SWALLOWS EVERYTHING WHILE OPEN.  A key reaching the window
 *   underneath while a modal list is up types into that window.
 */

#include <gmodule.h>
#include <glib/gstdio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "core/gowl-core-private.h"
#include "core/gowl-compositor.h"
#include "core/gowl-monitor.h"
#include "menu/gowl-menu.h"
#include "stickers/gowl-sticker.h"
#include "stickers/gowl-sticker-store.h"
#include "module/gowl-module.h"
#include "module/gowl-module-manager.h"
#include "interfaces/gowl-ipc-handler.h"
#include "interfaces/gowl-keybind-handler.h"
#include "interfaces/gowl-startup-handler.h"

#ifndef GOWL_TEST_MENU_MODULE
#define GOWL_TEST_MENU_MODULE "build/release/modules/menu.so"
#endif

#define NEED_MODULE(f) \
	G_STMT_START { if ((f)->module == NULL) return; } G_STMT_END

typedef struct {
	GowlModule     *module;
	GowlCompositor *comp;
	GowlMonitor    *mon;
} Fixture;

static GType
menu_type(void)
{
	static GType type = 0;
	GModule *module;
	gpointer symbol;
	GType (*register_fn)(void);

	if (type != 0)
		return type;
	module = g_module_open(GOWL_TEST_MENU_MODULE, G_MODULE_BIND_LAZY);
	if (module == NULL)
		return 0;
	g_module_make_resident(module);
	if (!g_module_symbol(module, "gowl_module_register", &symbol))
		return 0;
	register_fn = (GType (*)(void))symbol;
	type = register_fn();
	return type;
}

/* A tree with the specific shapes the module has to get right. */
static const gchar *const TREE =
	"menu:\n"
	"  - id: style\n"
	"    label: Style\n"
	"    items:\n"
	"      - {id: one, label: One, spawn: \"/bin/true\"}\n"
	"      - {id: two, label: Two, spawn: \"/bin/true\"}\n"
	"      - {id: loud, label: Louder, spawn: \"/bin/true\", keep-open: true}\n"
	"  - id: system\n"
	"    label: System\n"
	"    items:\n"
	"      - {id: gone, label: Cannot pick me, spawn: \"/bin/true\",\n"
	"         disabled: {ipc: \"ping\", is: \"pong\"}}\n"
	"      - {id: lock, label: Lock, spawn: \"/bin/true\"}\n";

static void
fixture_setup(Fixture *f, gconstpointer data)
{
	GType type;

	(void)data;
	memset(f, 0, sizeof(*f));
	type = menu_type();
	if (type == 0) {
		g_test_skip("menu.so did not load");
		return;
	}

	f->comp = gowl_compositor_new();
	f->mon = g_object_new(GOWL_TYPE_MONITOR, NULL);
	f->mon->w.width = 1920;
	f->mon->w.height = 1080;
	f->comp->selmon = f->mon;
	f->comp->monitors = g_list_append(NULL, f->mon);

	/* The module takes the SHARED tree, so the fixture loads into that
	 * one rather than handing the module a second copy -- which is
	 * also the arrangement cmacs relies on. */
	g_assert_true(gowl_menu_load_data(gowl_menu_get_default(), TREE,
	                                  FALSE, NULL));

	f->module = (GowlModule *)g_object_new(type, NULL);
	g_assert_true(gowl_module_activate(f->module));
	gowl_startup_handler_on_startup(GOWL_STARTUP_HANDLER(f->module),
	                                f->comp);
}

static void
fixture_teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	if (f->comp == NULL)
		return;
	g_clear_object(&f->module);
	g_clear_pointer(&f->comp->monitors, g_list_free);
	f->comp->selmon = NULL;
	g_object_unref(f->comp);
	g_object_unref(f->mon);
}

static gchar *
run(Fixture *f, const gchar *command, const gchar *args)
{
	return gowl_ipc_handler_handle_command(GOWL_IPC_HANDLER(f->module),
	                                       command, args);
}

static gboolean
key(Fixture *f, guint keysym)
{
	return gowl_keybind_handler_handle_key(GOWL_KEYBIND_HANDLER(f->module),
	                                       0, keysym, TRUE);
}

static gboolean
ctrl_key(Fixture *f, guint keysym)
{
	return gowl_keybind_handler_handle_key(GOWL_KEYBIND_HANDLER(f->module),
	                                       WLR_MODIFIER_CTRL, keysym, TRUE);
}

static gboolean
is_open(Fixture *f)
{
	g_autofree gchar *reply = run(f, "menu", NULL);
	gboolean open = g_strcmp0(reply, "OK open") == 0;

	/* Asking cost a toggle, so put it back. */
	g_free(run(f, open ? "menu-close" : "menu-open", NULL));
	return !open;
}

/* ── Commands ───────────────────────────────────────────────────── */

static void
test_menu_toggles(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	{
		g_autofree gchar *first = run(f, "menu", NULL);

		g_assert_cmpstr(first, ==, "OK open");
	}
	{
		g_autofree gchar *second = run(f, "menu", NULL);

		g_assert_cmpstr(second, ==, "OK closed");
	}
}

static void
test_toggling_to_another_route_moves(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	g_free(run(f, "menu", "style"));
	{
		/* Same route: close.  One key per route, and pressing the
		 * one you are already in is how you leave. */
		g_autofree gchar *same = run(f, "menu", "style");

		g_assert_cmpstr(same, ==, "OK closed");
	}
	g_free(run(f, "menu", "style"));
	{
		/* Different route: move there rather than close, or the
		 * second of two route keys never opens. */
		g_autofree gchar *other = run(f, "menu", "system");

		g_assert_cmpstr(other, ==, "OK open");
	}
	g_free(run(f, "menu-close", NULL));
}

static void
test_open_never_closes(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	g_free(run(f, "menu-open", "style"));
	{
		g_autofree gchar *again = run(f, "menu-open", "style");

		g_assert_cmpstr(again, ==, "OK open");
	}
	g_free(run(f, "menu-close", NULL));
}

static void
test_list_answers_without_opening(Fixture *f, gconstpointer data)
{
	g_autofree gchar *reply = NULL;

	NEED_MODULE(f);

	reply = run(f, "menu-list", "style");
	g_assert_nonnull(reply);
	g_assert_nonnull(strstr(reply, "style.one\tOne\taction"));
	/* A query must not have opened anything. */
	g_assert_true(is_open(f) == FALSE);
}

static void
test_list_marks_a_submenu(Fixture *f, gconstpointer data)
{
	g_autofree gchar *reply = NULL;

	NEED_MODULE(f);

	reply = run(f, "menu-list", NULL);
	g_assert_nonnull(strstr(reply, "style\tStyle\tmenu"));
}

static void
test_an_unknown_command_is_not_ours(Fixture *f, gconstpointer data)
{
	g_autofree gchar *reply = NULL;

	NEED_MODULE(f);

	/* NULL, not an error: the compositor offers every command to every
	 * module, and a module that answered them all would shadow the
	 * module the command belongs to. */
	reply = run(f, "expo", NULL);
	g_assert_null(reply);
}

/* ── Keyboard ───────────────────────────────────────────────────── */

static void
test_keys_are_ignored_while_closed(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	/* Not open: every key belongs to somebody else. */
	g_assert_false(key(f, XKB_KEY_Escape));
	g_assert_false(key(f, XKB_KEY_a));
}

static void
test_everything_is_swallowed_while_open(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	g_free(run(f, "menu-open", NULL));
	/* Including keys the menu does nothing with: a modal list that
	 * lets F5 through is typing into the window underneath. */
	g_assert_true(key(f, XKB_KEY_F5));
	/* And the release of a key it took. */
	g_assert_true(gowl_keybind_handler_handle_key(
		GOWL_KEYBIND_HANDLER(f->module), 0, XKB_KEY_F5, FALSE));
	/* Not the release of one it never saw pressed: a key held in a
	 * terminal when a chooser card opened.  It was swallowed, and the
	 * terminal, which saw the press, repeated the key forever. */
	g_assert_false(gowl_keybind_handler_handle_key(
		GOWL_KEYBIND_HANDLER(f->module), 0, XKB_KEY_a, FALSE));
	/* Shift let go first: the press was `A', the release reads `a'. */
	g_assert_true(key(f, XKB_KEY_A));
	g_assert_true(gowl_keybind_handler_handle_key(
		GOWL_KEYBIND_HANDLER(f->module), 0, XKB_KEY_a, FALSE));
	g_free(run(f, "menu-close", NULL));
}

/* Open, the card holds the keyboard as a modal: a focused window that
 * inhibits shortcuts (a VM viewer, a page with Keyboard Lock) used to
 * take every key typed at the card.  Closed, it lets go. */
static void
test_open_card_is_keyboard_modal(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	g_assert_false(gowl_compositor_get_keyboard_modal(f->comp));
	g_free(run(f, "menu-open", NULL));
	g_assert_true(is_open(f));
	g_assert_true(gowl_compositor_get_keyboard_modal(f->comp));
	g_free(run(f, "menu-close", NULL));
	g_assert_false(gowl_compositor_get_keyboard_modal(f->comp));
}

static void
test_escape_clears_the_filter_then_closes(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	g_free(run(f, "menu-open", NULL));
	g_assert_true(key(f, XKB_KEY_l));
	/* Still open with a filter typed. */
	g_assert_true(key(f, XKB_KEY_Escape));
	g_assert_true(is_open(f));
	/* Now the filter is gone, so this one closes. */
	g_free(run(f, "menu-open", NULL));
	g_assert_true(key(f, XKB_KEY_Escape));
	g_assert_false(is_open(f));
}

static void
test_backspace_goes_up_on_an_empty_filter(Fixture *f, gconstpointer data)
{
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	NEED_MODULE(f);

	g_free(run(f, "menu-open", "style"));
	/* Opening style then backspacing lands on the root, which is
	 * visible in what the next toggle closes. */
	g_assert_true(key(f, XKB_KEY_BackSpace));
	before = run(f, "menu", "style");
	/* At the root, asking for style MOVES rather than closes. */
	g_assert_cmpstr(before, ==, "OK open");
	g_free(run(f, "menu-close", NULL));

	/*
	 * And at the root, Backspace does NOTHING: the card stays.  It
	 * used to close, so holding Backspace to clear a search ran past
	 * the empty box and shut the menu -- the one motion a search box
	 * invites, ending in the one outcome nobody meant.  The toggle
	 * that follows therefore CLOSES, which is how "still open" reads
	 * through this interface.
	 */
	g_free(run(f, "menu-open", NULL));
	g_assert_true(key(f, XKB_KEY_BackSpace));
	g_assert_true(key(f, XKB_KEY_BackSpace));
	after = run(f, "menu", NULL);
	g_assert_cmpstr(after, ==, "OK closed");
}

/* Type, then hold Backspace past the end of it: the search empties,
 * the root comes back, and the card is still up. */
static void
test_backspacing_through_a_search_stays_open(Fixture *f, gconstpointer data)
{
	g_autofree gchar *reply = NULL;
	gint i;

	NEED_MODULE(f);

	g_free(run(f, "menu-open", NULL));
	g_assert_true(key(f, XKB_KEY_l));
	g_assert_true(key(f, XKB_KEY_o));
	for (i = 0; i < 6; i++)
		g_assert_true(key(f, XKB_KEY_BackSpace));
	g_assert_true(is_open(f));

	/* Escape is the way out, and only from an empty box. */
	g_assert_true(key(f, XKB_KEY_x));
	g_assert_true(key(f, XKB_KEY_Escape));
	g_assert_true(is_open(f));
	g_assert_true(key(f, XKB_KEY_Escape));
	reply = run(f, "menu", NULL);
	g_assert_cmpstr(reply, ==, "OK open");
	g_free(run(f, "menu-close", NULL));
}

/* Alt+N chooses the Nth row without moving the cursor to it first. */
static void
test_alt_number_picks_a_row(Fixture *f, gconstpointer data)
{
	g_autofree gchar *reply = NULL;

	NEED_MODULE(f);

	/* The root: style, system.  Alt+2 enters System. */
	g_free(run(f, "menu-open", NULL));
	g_assert_true(gowl_keybind_handler_handle_key(
		GOWL_KEYBIND_HANDLER(f->module), WLR_MODIFIER_ALT, XKB_KEY_2,
		TRUE));
	reply = run(f, "menu", "system");
	g_assert_cmpstr(reply, ==, "OK closed");
}

/* Ctrl+u clears the search and Ctrl+g closes, as at a prompt. */
static void
test_prompt_keys(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	g_free(run(f, "menu-open", NULL));
	g_assert_true(key(f, XKB_KEY_l));
	g_assert_true(key(f, XKB_KEY_o));
	g_assert_true(ctrl_key(f, XKB_KEY_u));
	/* Cleared: the first Escape now closes, where with text it would
	 * only have emptied the box. */
	g_assert_true(key(f, XKB_KEY_Escape));
	g_assert_false(is_open(f));

	g_free(run(f, "menu-open", NULL));
	g_assert_true(ctrl_key(f, XKB_KEY_g));
	g_assert_false(is_open(f));
}

/* A sum typed into the box is answered by a row of its own. */
static void
test_a_sum_is_answered(Fixture *f, gconstpointer data)
{
	g_autofree gchar *listing = NULL;

	NEED_MODULE(f);

	g_free(run(f, "menu-open", NULL));
	g_assert_true(key(f, XKB_KEY_equal));
	g_assert_true(key(f, XKB_KEY_6));
	g_assert_true(key(f, XKB_KEY_asterisk));
	g_assert_true(key(f, XKB_KEY_7));
	/* Return on the answer copies it and keeps the card up. */
	g_assert_true(key(f, XKB_KEY_Return));
	g_assert_true(is_open(f));
	g_free(run(f, "menu-close", NULL));
}

static void
test_return_on_a_submenu_enters_it(Fixture *f, gconstpointer data)
{
	g_autofree gchar *reply = NULL;

	NEED_MODULE(f);

	g_free(run(f, "menu-open", NULL));
	/* The cursor starts on the first row, which is Style. */
	g_assert_true(key(f, XKB_KEY_Return));
	/* Now inside it: asking to toggle style closes rather than moves. */
	reply = run(f, "menu", "style");
	g_assert_cmpstr(reply, ==, "OK closed");
}

static void
test_return_on_an_action_closes(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	g_free(run(f, "menu-open", "style"));
	g_assert_true(key(f, XKB_KEY_Return));
	g_assert_false(is_open(f));
}

static void
test_keep_open_leaves_it_up(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	g_free(run(f, "menu-open", "style"));
	/* One, Two, Louder: down twice to reach the row marked
	 * keep-open, which must not close the card. */
	g_assert_true(key(f, XKB_KEY_Down));
	g_assert_true(key(f, XKB_KEY_Down));
	g_assert_true(key(f, XKB_KEY_Return));
	g_assert_true(is_open(f));
	g_free(run(f, "menu-close", NULL));
}

static void
test_the_cursor_skips_a_disabled_row(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	/* `Cannot pick me' is first under System and is disabled, so the
	 * cursor has to start on Lock -- and Return then closes, which is
	 * how a run is told from a press that did nothing. */
	g_free(run(f, "menu-open", "system"));
	g_assert_true(key(f, XKB_KEY_Return));
	g_assert_false(is_open(f));
}

static void
test_typing_filters(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	g_free(run(f, "menu-open", NULL));
	/* `lock' finds the row two levels down, and Return runs it --
	 * which is the whole type-and-press-enter motion. */
	g_assert_true(key(f, XKB_KEY_l));
	g_assert_true(key(f, XKB_KEY_o));
	g_assert_true(key(f, XKB_KEY_c));
	g_assert_true(key(f, XKB_KEY_k));
	g_assert_true(key(f, XKB_KEY_Return));
	g_assert_false(is_open(f));
}

static void
test_a_modifier_does_not_type(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	g_free(run(f, "menu-open", NULL));
	/* Ctrl+C is a shortcut somewhere; a search box that ate it would
	 * be eating keys people press on purpose.  Swallowed, not typed:
	 * Escape then closes rather than clearing a filter. */
	g_assert_true(gowl_keybind_handler_handle_key(
		GOWL_KEYBIND_HANDLER(f->module), WLR_MODIFIER_CTRL,
		XKB_KEY_c, TRUE));
	g_assert_true(key(f, XKB_KEY_Escape));
	g_assert_false(is_open(f));
}

/* ── Reload ─────────────────────────────────────────────────────── */

static void
test_refresh_reports_what_it_read(Fixture *f, gconstpointer data)
{
	g_autofree gchar *reply = NULL;

	NEED_MODULE(f);

	reply = run(f, "menu-refresh", NULL);
	g_assert_nonnull(reply);
	/* Either it found a menu.yaml or it says why not; both are one
	 * line, and neither may be silence. */
	g_assert_true(g_str_has_prefix(reply, "OK ")
	              || g_str_has_prefix(reply, "ERROR "));
}

static void
test_an_empty_tree_opens_onto_an_empty_card(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	/*
	 * The failure this exists for: menu.yaml was not where it was
	 * looked for, so the tree is empty -- and the key then does
	 * NOTHING, which is indistinguishable from the key not being
	 * bound.  An empty card at least says the menu is there and has
	 * nothing in it, which is a thing somebody can act on.
	 */
	g_assert_true(gowl_menu_load_data(gowl_menu_get_default(),
	                                  "menu: []\n", FALSE, NULL));

	{
		g_autofree gchar *reply = run(f, "menu", NULL);

		g_assert_cmpstr(reply, ==, "OK open");
	}
	g_assert_true(is_open(f));
	/* And Escape still gets out of it. */
	g_assert_true(key(f, XKB_KEY_Escape));
	g_assert_false(is_open(f));
}

/* ── Ctrl+hjkl ──────────────────────────────────────────────────── */

/*
 * The four that navigate.
 *
 * Plain h/j/k/l cannot be it: every letter goes into the search, which
 * is the whole point of the card.  So these are the modified ones, and
 * left/right move ACROSS LEVELS -- the thing being navigated is a tree,
 * and there is nothing else those two directions could mean here.
 */

static void
test_ctrl_j_and_k_move_the_cursor(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	/*
	 * Under Style: One, Two, Louder.  Only the third leaves the card
	 * up when chosen (`keep-open'), so where the cursor ended up is
	 * read from whether the menu is still there afterwards.
	 *
	 * Each direction gets its own open: is_open() is a toggle, and
	 * asking it mid-sequence reopens the menu at the ROOT, which would
	 * silently move the cursor somewhere else before the next step.
	 */
	g_free(run(f, "menu-open", "style"));
	g_assert_true(ctrl_key(f, XKB_KEY_j));
	g_assert_true(ctrl_key(f, XKB_KEY_j));
	g_assert_true(key(f, XKB_KEY_Return));
	g_assert_true(is_open(f));
	g_free(run(f, "menu-close", NULL));

	/* Down three and back up one is Two, an ordinary row: it closes. */
	g_free(run(f, "menu-open", "style"));
	g_assert_true(ctrl_key(f, XKB_KEY_j));
	g_assert_true(ctrl_key(f, XKB_KEY_j));
	g_assert_true(ctrl_key(f, XKB_KEY_k));
	g_assert_true(key(f, XKB_KEY_Return));
	g_assert_false(is_open(f));
}

static void
test_ctrl_l_goes_into_a_submenu(Fixture *f, gconstpointer data)
{
	g_autofree gchar *reply = NULL;

	NEED_MODULE(f);

	g_free(run(f, "menu-open", NULL));
	/* The cursor starts on Style, which is a submenu. */
	g_assert_true(ctrl_key(f, XKB_KEY_l));
	/* Inside it now: toggling to style closes rather than moves. */
	reply = run(f, "menu", "style");
	g_assert_cmpstr(reply, ==, "OK closed");
}

static void
test_ctrl_h_comes_back_out(Fixture *f, gconstpointer data)
{
	g_autofree gchar *reply = NULL;

	NEED_MODULE(f);

	g_free(run(f, "menu-open", "style"));
	g_assert_true(ctrl_key(f, XKB_KEY_h));
	/* At the root now, so asking for style MOVES rather than closes. */
	reply = run(f, "menu", "style");
	g_assert_cmpstr(reply, ==, "OK open");
	g_free(run(f, "menu-close", NULL));
}

static void
test_ctrl_h_clears_the_search_first(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	/*
	 * The same layering Escape uses.  Going up a level while a search
	 * is half typed would lose both the search and the place, for one
	 * keystroke.
	 */
	g_free(run(f, "menu-open", "style"));
	g_assert_true(key(f, XKB_KEY_o));      /* filters */
	g_assert_true(ctrl_key(f, XKB_KEY_h)); /* clears the filter */
	{
		/* Still inside style: toggling to it closes. */
		g_autofree gchar *reply = run(f, "menu", "style");

		g_assert_cmpstr(reply, ==, "OK closed");
	}
}

static void
test_other_control_keys_are_still_swallowed(Fixture *f, gconstpointer data)
{
	g_autofree gchar *where = NULL;

	NEED_MODULE(f);

	/*
	 * Ctrl+c is a shortcut somewhere and must not reach the window
	 * underneath -- but it must also not DO anything here.  Asserting
	 * only that it was swallowed cannot tell the two apart: a Ctrl+c
	 * that navigated would also be swallowed, and would also leave the
	 * card closable.  So the check is where the menu still is.
	 */
	g_free(run(f, "menu-open", NULL));
	g_assert_true(ctrl_key(f, XKB_KEY_c));
	g_assert_true(ctrl_key(f, XKB_KEY_x));

	/* Still at the root: asking for style MOVES rather than closes. */
	where = run(f, "menu", "style");
	g_assert_cmpstr(where, ==, "OK open");
	g_free(run(f, "menu-close", NULL));
}

static void
test_super_hjkl_is_not_ours(Fixture *f, gconstpointer data)
{
	NEED_MODULE(f);

	/*
	 * Only Ctrl.  Super+j is the session's own focus bind and reaches
	 * this module only because nothing above it claimed the key;
	 * answering it here would mean the card quietly does something
	 * else with a key that means "focus the next window" everywhere.
	 *
	 * Read the same way as the Ctrl test: under Style only the third
	 * row leaves the card up, so two ignored moves means Return lands
	 * on the first row and closes.
	 */
	g_free(run(f, "menu-open", "style"));
	g_assert_true(gowl_keybind_handler_handle_key(
		GOWL_KEYBIND_HANDLER(f->module), WLR_MODIFIER_LOGO,
		XKB_KEY_j, TRUE));
	g_assert_true(gowl_keybind_handler_handle_key(
		GOWL_KEYBIND_HANDLER(f->module), WLR_MODIFIER_LOGO,
		XKB_KEY_j, TRUE));
	g_assert_true(key(f, XKB_KEY_Return));
	g_assert_false(is_open(f));
}

/* ── menu-path: the same menu, with every program on $PATH ─────── */

/*
 * The whole loop, through a real module manager so the tree's `ipc'
 * guard can reach the module: the Programs row exists only while the
 * card was opened by menu-path, lists what is on $PATH, and goes when
 * the card closes.  The plain menu never shows it.
 */
static void
test_menu_path_adds_programs(void)
{
	g_autofree gchar *bin = NULL;
	g_autofree gchar *tool = NULL;
	g_autofree gchar *old_path = g_strdup(g_getenv("PATH"));
	g_autoptr(GError) error = NULL;
	GowlCompositor *comp;
	GowlMonitor *mon;
	GowlModuleManager *mgr;
	GowlModule *module;
	GowlIpcHandler *ipc;
	GType type;
	gchar *r;

	type = menu_type();
	if (type == 0) {
		g_test_skip("menu.so did not load");
		return;
	}
	bin = g_dir_make_tmp("gowl-menu-path-XXXXXX", NULL);
	tool = g_build_filename(bin, "zz-menu-path-tool", NULL);
	g_assert_true(g_file_set_contents(tool, "#!/bin/sh\n", -1, NULL));
	g_chmod(tool, 0755);
	g_setenv("PATH", bin, TRUE);

	g_assert_true(gowl_menu_load_data(gowl_menu_get_default(),
		"menu:\n"
		"  - {id: apps, label: Apps, spawn: \"/bin/true\"}\n"
		"  - {id: programs, label: Programs on $PATH, provider: path,\n"
		"     when: {ipc: \"menu-with-path\"}}\n",
		FALSE, NULL));

	comp = gowl_compositor_new();
	mon = g_object_new(GOWL_TYPE_MONITOR, NULL);
	mon->w.width = 1920;
	mon->w.height = 1080;
	comp->selmon = mon;
	comp->monitors = g_list_append(NULL, mon);
	mgr = gowl_module_manager_new();
	comp->module_mgr = mgr;
	g_assert_true(gowl_module_manager_register(mgr, type, &error));
	g_assert_no_error(error);
	gowl_module_manager_activate_all(mgr);
	module = gowl_module_manager_find_module(mgr, "menu");
	g_assert_nonnull(module);
	gowl_startup_handler_on_startup(GOWL_STARTUP_HANDLER(module), comp);
	ipc = GOWL_IPC_HANDLER(module);

	/* closed, and the plain menu: no Programs */
	r = gowl_ipc_handler_handle_command(ipc, "menu-with-path", NULL);
	g_assert_cmpstr(r, ==, "OK no");
	g_free(r);
	r = gowl_ipc_handler_handle_command(ipc, "menu", NULL);
	g_assert_cmpstr(r, ==, "OK open");
	g_free(r);
	r = gowl_ipc_handler_handle_command(ipc, "menu-list", NULL);
	g_assert_null(strstr(r, "Programs on $PATH"));
	g_free(r);

	/* menu-path over the open plain menu switches it to include $PATH */
	r = gowl_ipc_handler_handle_command(ipc, "menu-path", NULL);
	g_assert_cmpstr(r, ==, "OK open");
	g_free(r);
	r = gowl_ipc_handler_handle_command(ipc, "menu-with-path", NULL);
	g_assert_cmpstr(r, ==, "OK yes");
	g_free(r);
	r = gowl_ipc_handler_handle_command(ipc, "menu-list", NULL);
	g_assert_nonnull(strstr(r, "programs\tPrograms on $PATH\tmenu"));
	g_free(r);
	r = gowl_ipc_handler_handle_command(ipc, "menu-list", "programs");
	g_assert_nonnull(strstr(r, "zz-menu-path-tool"));
	g_free(r);

	/* pressed again it closes, and the mode goes with it */
	r = gowl_ipc_handler_handle_command(ipc, "menu-path", NULL);
	g_assert_cmpstr(r, ==, "OK closed");
	g_free(r);
	r = gowl_ipc_handler_handle_command(ipc, "menu-with-path", NULL);
	g_assert_cmpstr(r, ==, "OK no");
	g_free(r);

	/* opened by menu-path from closed; the plain key then closes it,
	   and the next plain opening has no $PATH */
	r = gowl_ipc_handler_handle_command(ipc, "menu-path", NULL);
	g_assert_cmpstr(r, ==, "OK open");
	g_free(r);
	r = gowl_ipc_handler_handle_command(ipc, "menu", NULL);
	g_assert_cmpstr(r, ==, "OK closed");
	g_free(r);
	r = gowl_ipc_handler_handle_command(ipc, "menu", NULL);
	g_assert_cmpstr(r, ==, "OK open");
	g_free(r);
	r = gowl_ipc_handler_handle_command(ipc, "menu-with-path", NULL);
	g_assert_cmpstr(r, ==, "OK no");
	g_free(r);
	g_free(gowl_ipc_handler_handle_command(ipc, "menu-close", NULL));

	g_setenv("PATH", old_path, TRUE);
	comp->module_mgr = NULL;
	g_object_unref(mgr);
	g_clear_pointer(&comp->monitors, g_list_free);
	comp->selmon = NULL;
	g_object_unref(comp);
	g_object_unref(mon);
	g_unlink(tool);
	g_rmdir(bin);
}

/* ── Choose mode ────────────────────────────────────────────────── */

/* The token out of an `OK TOKEN' reply. */
static gchar *
choose(Fixture *f, const gchar *args)
{
	g_autofree gchar *reply = run(f, "menu-choose", args);

	g_assert_nonnull(reply);
	g_assert_true(g_str_has_prefix(reply, "OK "));
	return g_strdup(reply + 3);
}

static void
test_choose_answers_the_original_index(Fixture *f, gconstpointer data)
{
	g_autofree gchar *token = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *want = NULL;

	(void)data;
	NEED_MODULE(f);
	token = choose(f, "Share:\tScreen: HEADLESS-1\tWindow: foot\tWindow: mpv");
	reply = run(f, "menu-choice", token);
	want = g_strdup_printf("OK %s pending", token);
	g_assert_cmpstr(reply, ==, want);

	/* Typing narrows the rows; the answer is still the index in the
	 * asker's list, not the row's place on the filtered card. */
	key(f, XKB_KEY_m);
	key(f, XKB_KEY_p);
	key(f, XKB_KEY_v);
	key(f, XKB_KEY_Return);
	g_free(reply);
	reply = run(f, "menu-choice", token);
	g_free(want);
	want = g_strdup_printf("OK %s chosen 2", token);
	g_assert_cmpstr(reply, ==, want);
	/* Choosing closes the card. */
	g_assert_false(key(f, XKB_KEY_a));
}

static void
test_choose_escape_cancels(Fixture *f, gconstpointer data)
{
	g_autofree gchar *token = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *want = NULL;

	(void)data;
	NEED_MODULE(f);
	token = choose(f, "Pick\tone\ttwo");
	/* The first Escape clears a filter, the second dismisses. */
	key(f, XKB_KEY_o);
	key(f, XKB_KEY_Escape);
	reply = run(f, "menu-choice", token);
	want = g_strdup_printf("OK %s pending", token);
	g_assert_cmpstr(reply, ==, want);
	key(f, XKB_KEY_Escape);
	g_free(reply);
	g_free(want);
	reply = run(f, "menu-choice", token);
	want = g_strdup_printf("OK %s cancelled", token);
	g_assert_cmpstr(reply, ==, want);
}

static void
test_choose_replaced_is_cancelled(Fixture *f, gconstpointer data)
{
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *want = NULL;

	(void)data;
	NEED_MODULE(f);
	first = choose(f, "Pick\ta\tb");
	second = choose(f, "Pick\tc\td");
	g_assert_cmpstr(first, !=, second);
	reply = run(f, "menu-choice", first);
	want = g_strdup_printf("OK %s cancelled", first);
	g_assert_cmpstr(reply, ==, want);

	/* Opening the ordinary menu over a choice cancels it too, and the
	 * tree's rows are back. */
	g_free(run(f, "menu-open", NULL));
	g_free(reply);
	g_free(want);
	reply = run(f, "menu-choice", second);
	want = g_strdup_printf("OK %s cancelled", second);
	g_assert_cmpstr(reply, ==, want);
	g_free(reply);
	reply = run(f, "menu-pick", "1");
	g_assert_cmpstr(reply, ==, "OK");
	/* Row 1 of the tree is the Style submenu: picking it enters it
	 * and the card stays open, as Return would. */
	g_assert_true(is_open(f));
}

static void
test_choose_pick_by_number(Fixture *f, gconstpointer data)
{
	g_autofree gchar *token = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *want = NULL;

	(void)data;
	NEED_MODULE(f);
	token = choose(f, "Pick\tzero\tone\ttwo");
	reply = run(f, "menu-pick", "9");
	g_assert_cmpstr(reply, ==, "ERROR no such row");
	g_free(reply);
	reply = run(f, "menu-pick", "2");
	g_assert_cmpstr(reply, ==, "OK");
	g_free(reply);
	reply = run(f, "menu-choice", NULL);
	want = g_strdup_printf("OK %s chosen 1", token);
	g_assert_cmpstr(reply, ==, want);
	g_free(reply);
	reply = run(f, "menu-pick", "1");
	g_assert_cmpstr(reply, ==, "ERROR the menu is not open");
}

static void
test_choose_needs_lines_and_an_unlocked_session(Fixture *f, gconstpointer data)
{
	g_autofree gchar *reply = NULL;

	(void)data;
	NEED_MODULE(f);
	reply = run(f, "menu-choose", "Prompt only");
	g_assert_true(g_str_has_prefix(reply, "ERROR usage"));
	g_free(reply);
	reply = run(f, "menu-choice", NULL);
	g_assert_cmpstr(reply, ==, "OK none");
	g_free(reply);

	/* Set directly: the setter drives a scene this compositor lacks. */
	f->comp->locked = TRUE;
	reply = run(f, "menu-choose", "Pick\ta");
	g_assert_cmpstr(reply, ==, "ERROR the session is locked");
	f->comp->locked = FALSE;
}

/* ── The sticker grid ────────────────────────────────────────────── */

/*
 * When every row is a sticker the card is a grid of thumbnails, and the
 * cursor moves in two dimensions.  What is tested is what a screenshot
 * cannot show: which cell each key lands on.  The column count depends
 * on the card's width and the theme, so it is READ from `menu-state'
 * and every expectation is worked out from it, never assumed.
 *
 * The library is built in a scratch directory before the default store
 * is first asked for (main() points $GOWL_STICKER_DIR at it): five cats,
 * so a grid of two or more columns has a short last line.
 */

static gchar *sticker_library = NULL;

#define N_STICKERS (5)

/* Removes the scratch directory this test made, and everything in it. */
static void
rm_scratch(const gchar *path)
{
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *e;

	if (dir != NULL) {
		while ((e = g_dir_read_name(dir)) != NULL) {
			g_autofree gchar *p = g_build_filename(path, e, NULL);

			if (g_file_test(p, G_FILE_TEST_IS_DIR)
			    && !g_file_test(p, G_FILE_TEST_IS_SYMLINK))
				rm_scratch(p);
			else
				g_unlink(p);
		}
	}
	g_rmdir(path);
}

static void
build_sticker_library(void)
{
	static const gchar *const names[N_STICKERS] = {
		"Happy", "Grumpy", "Sleepy", "Hungry", "Wave"
	};
	static const gchar *const tags[] = { "cat", NULL };
	g_autoptr(GowlStickerStore) store = NULL;
	g_autofree gchar *pack = NULL;
	guint i;

	store = gowl_sticker_store_new(sticker_library, NULL, NULL);
	pack = gowl_sticker_store_create_pack(store, NULL, "Cats", NULL, NULL);
	g_assert_nonnull(pack);
	for (i = 0; i < N_STICKERS; i++) {
		g_autoptr(GdkPixbuf) pix = NULL;
		g_autoptr(GBytes) png = NULL;
		gchar *buf = NULL;
		gsize len = 0;

		pix = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 16, 16);
		gdk_pixbuf_fill(pix, ((0x30u + i * 0x20u) << 24) | 0xFFu);
		g_assert_true(gdk_pixbuf_save_to_buffer(pix, &buf, &len, "png",
		                                        NULL, NULL));
		png = g_bytes_new_take(buf, len);
		g_free(gowl_sticker_store_add_bytes(store, NULL, pack, png,
		                                    names[i], tags, FALSE, NULL));
	}
}

/* `menu-state', split: grid or not, columns, cursor, and what the
 * cursor is on. */
typedef struct {
	gboolean grid;
	gint     cols;
	gint     cursor;
	gchar   *what;
} MenuState;

static void
menu_state_clear(MenuState *st)
{
	g_clear_pointer(&st->what, g_free);
}

static void
read_state(Fixture *f, MenuState *st)
{
	g_autofree gchar *reply = run(f, "menu-state", NULL);
	g_auto(GStrv) parts = NULL;

	g_assert_nonnull(reply);
	parts = g_strsplit(reply, " ", 6);
	g_assert_cmpuint(g_strv_length(parts), ==, 6);
	g_assert_cmpstr(parts[0], ==, "OK");
	g_assert_cmpstr(parts[1], ==, "open");
	menu_state_clear(st);
	st->grid = g_strcmp0(parts[2], "grid") == 0;
	st->cols = (gint)g_ascii_strtoll(parts[3], NULL, 10);
	st->cursor = (gint)g_ascii_strtoll(parts[4], NULL, 10);
	st->what = g_strdup(parts[5]);
}

static gint
cursor_of(Fixture *f)
{
	MenuState st = { 0 };
	gint at;

	read_state(f, &st);
	at = st.cursor;
	menu_state_clear(&st);
	return at;
}

/* The name of the sticker under the cursor, through the store. */
static gchar *
cursor_sticker_name(Fixture *f)
{
	MenuState st = { 0 };
	g_autoptr(GowlSticker) sticker = NULL;

	read_state(f, &st);
	g_assert_true(st.grid);
	sticker = gowl_sticker_store_lookup(gowl_sticker_store_get_default(),
	                                    st.what);
	menu_state_clear(&st);
	g_assert_nonnull(sticker);
	return g_strdup(gowl_sticker_get_name(sticker));
}

/* Opens the `;' search on the whole library and returns its columns. */
static gint
open_sticker_grid(Fixture *f)
{
	MenuState st = { 0 };
	gint cols;

	g_free(run(f, "menu-filter", ";"));
	read_state(f, &st);
	g_assert_true(st.grid);
	g_assert_cmpint(st.cursor, ==, 0);
	cols = st.cols;
	menu_state_clear(&st);
	/* A grid of one column would leave half of every test vacuous. */
	g_assert_cmpint(cols, >=, 2);
	g_assert_cmpint(cols, <, N_STICKERS);
	return cols;
}

static void
test_sticker_search_is_a_grid(Fixture *f, gconstpointer data)
{
	MenuState st = { 0 };

	NEED_MODULE(f);
	(void)data;

	open_sticker_grid(f);

	/* An ordinary list is still a list, one column across. */
	g_free(run(f, "menu-open", "style"));
	read_state(f, &st);
	g_assert_false(st.grid);
	g_assert_cmpint(st.cols, ==, 1);
	g_assert_cmpstr(st.what, ==, "style.one");
	menu_state_clear(&st);
}

static void
test_sticker_arrows_move_in_two_dimensions(Fixture *f, gconstpointer data)
{
	gint cols;

	NEED_MODULE(f);
	(void)data;
	cols = open_sticker_grid(f);

	/* Right walks the first line. */
	g_assert_true(key(f, XKB_KEY_Right));
	g_assert_cmpint(cursor_of(f), ==, 1);
	/* Down keeps the column. */
	g_assert_true(key(f, XKB_KEY_Down));
	g_assert_cmpint(cursor_of(f), ==, 1 + cols);
	/* Up comes back to it, and at the top stays put. */
	g_assert_true(key(f, XKB_KEY_Up));
	g_assert_cmpint(cursor_of(f), ==, 1);
	g_assert_true(key(f, XKB_KEY_Up));
	g_assert_cmpint(cursor_of(f), ==, 1);
	/* Left back to the first, and no further. */
	g_assert_true(key(f, XKB_KEY_Left));
	g_assert_cmpint(cursor_of(f), ==, 0);
	g_assert_true(key(f, XKB_KEY_Left));
	g_assert_cmpint(cursor_of(f), ==, 0);
	/* Left does not leave the grid for the level above, which is what
	 * it means on a list: the card is still open, still a grid. */
	g_assert_true(is_open(f));
}

static void
test_sticker_right_wraps_into_the_next_line(Fixture *f, gconstpointer data)
{
	gint cols;
	gint i;

	NEED_MODULE(f);
	(void)data;
	cols = open_sticker_grid(f);

	/* Reading order: Right off the end of a line is the next line's
	 * first cell, and the last cell is as far as it goes. */
	for (i = 0; i < cols; i++)
		g_assert_true(key(f, XKB_KEY_Right));
	g_assert_cmpint(cursor_of(f), ==, cols);
	for (i = 0; i < N_STICKERS * 2; i++)
		g_assert_true(key(f, XKB_KEY_Right));
	g_assert_cmpint(cursor_of(f), ==, N_STICKERS - 1);
	/* Tab and Shift+Tab are the same walk. */
	g_assert_true(key(f, XKB_KEY_ISO_Left_Tab));
	g_assert_cmpint(cursor_of(f), ==, N_STICKERS - 2);
	g_assert_true(key(f, XKB_KEY_Tab));
	g_assert_cmpint(cursor_of(f), ==, N_STICKERS - 1);
}

static void
test_sticker_down_into_a_short_line(Fixture *f, gconstpointer data)
{
	gint cols, at, last_line, i;

	NEED_MODULE(f);
	(void)data;
	cols = open_sticker_grid(f);

	/* The last column of the first line.  Walking Down from it ends
	 * on the last sticker when the last line is too short to have that
	 * column -- the line is there, and a key that did nothing would
	 * read as the end of the list. */
	for (i = 0; i < cols - 1; i++)
		g_assert_true(key(f, XKB_KEY_Right));
	at = cols - 1;
	g_assert_cmpint(cursor_of(f), ==, at);
	last_line = (N_STICKERS - 1) / cols;
	for (i = 0; i < last_line; i++) {
		g_assert_true(key(f, XKB_KEY_Down));
		at = MIN(at + cols, N_STICKERS - 1);
		g_assert_cmpint(cursor_of(f), ==, at);
	}
	/* Past the last line it stays. */
	g_assert_true(key(f, XKB_KEY_Down));
	g_assert_cmpint(cursor_of(f), ==, at);
	/*
	 * Page Up and Down move a card's height of lines (one here: a card
	 * that was never drawn has no height) and keep the column; enough
	 * of them reach the first line and stop there.
	 */
	for (i = 0; i < last_line + 2; i++)
		g_assert_true(key(f, XKB_KEY_Page_Up));
	g_assert_cmpint(cursor_of(f), ==, at % cols);
	for (i = 0; i < last_line + 2; i++)
		g_assert_true(key(f, XKB_KEY_Page_Down));
	g_assert_cmpint(cursor_of(f) / cols, ==, last_line);
}

static void
test_sticker_ctrl_hjkl_move_in_the_grid(Fixture *f, gconstpointer data)
{
	gint cols;

	NEED_MODULE(f);
	(void)data;
	cols = open_sticker_grid(f);

	g_assert_true(ctrl_key(f, XKB_KEY_l));
	g_assert_cmpint(cursor_of(f), ==, 1);
	g_assert_true(ctrl_key(f, XKB_KEY_j));
	g_assert_cmpint(cursor_of(f), ==, 1 + cols);
	g_assert_true(ctrl_key(f, XKB_KEY_k));
	g_assert_cmpint(cursor_of(f), ==, 1);
	g_assert_true(ctrl_key(f, XKB_KEY_h));
	g_assert_cmpint(cursor_of(f), ==, 0);
	/* Ctrl+l is a move here, not a choice: still open. */
	g_assert_true(is_open(f));
}

static void
test_sticker_typing_still_filters(Fixture *f, gconstpointer data)
{
	g_autofree gchar *name = NULL;
	MenuState st = { 0 };

	NEED_MODULE(f);
	(void)data;
	open_sticker_grid(f);

	/* Move off the first cell, then type: the narrower grid starts on
	 * its first sticker, which is the one that matched. */
	g_assert_true(key(f, XKB_KEY_Right));
	g_assert_true(key(f, XKB_KEY_g));
	g_assert_true(key(f, XKB_KEY_r));
	g_assert_true(key(f, XKB_KEY_u));
	name = cursor_sticker_name(f);
	g_assert_cmpstr(name, ==, "Grumpy");

	/* Nothing matching is a sentence, not an empty grid. */
	g_free(run(f, "menu-filter", ";zzzzqq"));
	read_state(f, &st);
	g_assert_false(st.grid);
	menu_state_clear(&st);
}

/* `:' is the emoji search: a grid of glyphs, smaller cells than a
 * sticker grid so more fit across, and the cursor's emoji in
 * menu-state.  A miss is a sentence, not a grid. */
static void
test_emoji_search_is_a_grid(Fixture *f, gconstpointer data)
{
	MenuState st = { 0 };
	gint emoji_cols;

	(void)data;
	if (f->comp == NULL)
		return;
	g_free(run(f, "menu-filter", ":fire"));
	read_state(f, &st);
	g_assert_true(st.grid);
	g_assert_cmpstr(st.what, ==, "\360\237\224\245");
	emoji_cols = st.cols;
	menu_state_clear(&st);

	g_free(run(f, "menu-filter", ";"));
	read_state(f, &st);
	g_assert_true(st.grid);
	g_assert_cmpint(emoji_cols, >, st.cols);
	menu_state_clear(&st);

	g_free(run(f, "menu-filter", ":qqqzzzxxx"));
	read_state(f, &st);
	g_assert_false(st.grid);
	menu_state_clear(&st);
}

/* A `stickers' provider row pastes through `sticker-paste ID', and a
 * submenu of nothing else is a grid too. */
static const gchar *const STICKER_TREE =
	"menu:\n"
	"  - id: stickers\n"
	"    label: Stickers\n"
	"    items:\n"
	"      - {id: all, label: All, provider: stickers}\n"
	"      - {id: other, label: Other, spawn: \"/bin/true\"}\n";

static void
test_sticker_provider_rows_are_a_grid(Fixture *f, gconstpointer data)
{
	MenuState st = { 0 };
	g_autofree gchar *name = NULL;

	NEED_MODULE(f);
	(void)data;
	g_assert_true(gowl_menu_load_data(gowl_menu_get_default(),
	                                  STICKER_TREE, FALSE, NULL));

	g_free(run(f, "menu-open", "stickers.all"));
	read_state(f, &st);
	g_assert_true(st.grid);
	g_assert_cmpint(st.cursor, ==, 0);
	menu_state_clear(&st);
	g_assert_true(key(f, XKB_KEY_Right));
	name = cursor_sticker_name(f);
	g_assert_nonnull(name);

	/* The level above mixes a submenu with an action: a list. */
	g_assert_true(key(f, XKB_KEY_BackSpace));
	read_state(f, &st);
	g_assert_false(st.grid);
	g_assert_cmpstr(st.what, ==, "stickers.all");
	menu_state_clear(&st);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	g_setenv("GOWL_MENU_NO_HISTORY", "1", TRUE);

	/* The sticker library, before anything opens the default store;
	 * the thumbnail cache goes beside it, never into the real one. */
	sticker_library = g_dir_make_tmp("gowl-menu-stickers-XXXXXX", NULL);
	g_assert_nonnull(sticker_library);
	g_setenv("GOWL_STICKER_DIR", sticker_library, TRUE);
	{
		g_autofree gchar *cache = g_build_filename(sticker_library,
		                                           ".cache", NULL);

		g_autofree gchar *state = g_build_filename(sticker_library,
		                                           ".state", NULL);

		g_setenv("XDG_CACHE_HOME", cache, TRUE);
		g_setenv("XDG_STATE_HOME", state, TRUE);
	}
	build_sticker_library();

#define ADD(path, fn) \
	g_test_add(path, Fixture, NULL, fixture_setup, fn, fixture_teardown)

	ADD("/menu-module/toggles", test_menu_toggles);
	ADD("/menu-module/open-card-is-keyboard-modal",
	    test_open_card_is_keyboard_modal);
	g_test_add_func("/menu-module/menu-path-adds-programs",
	                test_menu_path_adds_programs);
	ADD("/menu-module/toggling-to-another-route-moves",
	    test_toggling_to_another_route_moves);
	ADD("/menu-module/open-never-closes", test_open_never_closes);
	ADD("/menu-module/list-answers-without-opening",
	    test_list_answers_without_opening);
	ADD("/menu-module/list-marks-a-submenu", test_list_marks_a_submenu);
	ADD("/menu-module/an-unknown-command-is-not-ours",
	    test_an_unknown_command_is_not_ours);

	ADD("/menu-module/keys-are-ignored-while-closed",
	    test_keys_are_ignored_while_closed);
	ADD("/menu-module/everything-is-swallowed-while-open",
	    test_everything_is_swallowed_while_open);
	ADD("/menu-module/escape-clears-the-filter-then-closes",
	    test_escape_clears_the_filter_then_closes);
	ADD("/menu-module/backspace-goes-up-on-an-empty-filter",
	    test_backspace_goes_up_on_an_empty_filter);
	ADD("/menu-module/return-on-a-submenu-enters-it",
	    test_return_on_a_submenu_enters_it);
	ADD("/menu-module/return-on-an-action-closes",
	    test_return_on_an_action_closes);
	ADD("/menu-module/keep-open-leaves-it-up", test_keep_open_leaves_it_up);
	ADD("/menu-module/the-cursor-skips-a-disabled-row",
	    test_the_cursor_skips_a_disabled_row);
	ADD("/menu-module/typing-filters", test_typing_filters);
	ADD("/menu-module/backspacing-through-a-search-stays-open",
	    test_backspacing_through_a_search_stays_open);
	ADD("/menu-module/alt-number-picks-a-row", test_alt_number_picks_a_row);
	ADD("/menu-module/prompt-keys", test_prompt_keys);
	ADD("/menu-module/a-sum-is-answered", test_a_sum_is_answered);
	ADD("/menu-module/a-modifier-does-not-type", test_a_modifier_does_not_type);

	ADD("/menu-module/ctrl-j-and-k-move-the-cursor",
	    test_ctrl_j_and_k_move_the_cursor);
	ADD("/menu-module/ctrl-l-goes-into-a-submenu",
	    test_ctrl_l_goes_into_a_submenu);
	ADD("/menu-module/ctrl-h-comes-back-out", test_ctrl_h_comes_back_out);
	ADD("/menu-module/ctrl-h-clears-the-search-first",
	    test_ctrl_h_clears_the_search_first);
	ADD("/menu-module/other-control-keys-are-still-swallowed",
	    test_other_control_keys_are_still_swallowed);
	ADD("/menu-module/super-hjkl-is-not-ours", test_super_hjkl_is_not_ours);
	ADD("/menu-module/an-empty-tree-opens-onto-an-empty-card",
	    test_an_empty_tree_opens_onto_an_empty_card);
	ADD("/menu-module/refresh-reports-what-it-read",
	    test_refresh_reports_what_it_read);

	ADD("/menu-module/choose-answers-the-original-index",
	    test_choose_answers_the_original_index);
	ADD("/menu-module/choose-escape-cancels", test_choose_escape_cancels);
	ADD("/menu-module/choose-replaced-is-cancelled",
	    test_choose_replaced_is_cancelled);
	ADD("/menu-module/choose-pick-by-number", test_choose_pick_by_number);
	ADD("/menu-module/choose-needs-lines-and-an-unlocked-session",
	    test_choose_needs_lines_and_an_unlocked_session);

	ADD("/menu-module/sticker-grid/search-is-a-grid",
	    test_sticker_search_is_a_grid);
	ADD("/menu-module/sticker-grid/arrows-move-in-two-dimensions",
	    test_sticker_arrows_move_in_two_dimensions);
	ADD("/menu-module/sticker-grid/right-wraps-into-the-next-line",
	    test_sticker_right_wraps_into_the_next_line);
	ADD("/menu-module/sticker-grid/down-into-a-short-line",
	    test_sticker_down_into_a_short_line);
	ADD("/menu-module/sticker-grid/ctrl-hjkl-move-in-the-grid",
	    test_sticker_ctrl_hjkl_move_in_the_grid);
	ADD("/menu-module/sticker-grid/typing-still-filters",
	    test_sticker_typing_still_filters);
	ADD("/menu-module/sticker-grid/provider-rows-are-a-grid",
	    test_sticker_provider_rows_are_a_grid);
	ADD("/menu-module/emoji-grid/search-is-a-grid",
	    test_emoji_search_is_a_grid);

#undef ADD

	{
		gint rc = g_test_run();

		/* The scratch library is this test's own mkdtemp directory. */
		rm_scratch(sticker_library);
		g_free(sticker_library);
		return rc;
	}
}
