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
 * test-key-claims.c -- the overlay key-claims record (gowl-key-claims.h).
 *
 * A release is matched to the press the overlay swallowed by physical
 * key.  By keysym, Shift let go before `!' made the release a `1' that
 * matched nothing: it went to a window that never saw the press, and
 * the stale `exclam' claim later ate a real `!' release.
 */

#include <glib.h>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "util/gowl-key-claims.h"

/* Shift+1 pressed with the card up, Shift let go first: the release
 * says `1', the press said `!'.  Same key, so it is ours. */
static void
test_shifted_symbol_release_matches(void)
{
	GowlKeyClaims claims = { { 0 }, { 0 }, 0 };

	gowl_key_claims_add(&claims, KEY_1, XKB_KEY_exclam);
	g_assert_true(gowl_key_claims_take_release(&claims, KEY_1,
	                                           XKB_KEY_1));
	g_assert_cmpuint(claims.n, ==, 0);
}

/* AltGr does the same to a level-3 symbol. */
static void
test_level3_release_matches(void)
{
	GowlKeyClaims claims = { { 0 }, { 0 }, 0 };

	gowl_key_claims_add(&claims, KEY_E, XKB_KEY_EuroSign);
	g_assert_true(gowl_key_claims_take_release(&claims, KEY_E,
	                                           XKB_KEY_e));
	g_assert_cmpuint(claims.n, ==, 0);
}

/* A release of a key the overlay never took goes on, even when its
 * keysym is one a claimed press produced on another key. */
static void
test_other_key_same_symbol_passes(void)
{
	GowlKeyClaims claims = { { 0 }, { 0 }, 0 };

	gowl_key_claims_add(&claims, KEY_1, XKB_KEY_exclam);
	g_assert_false(gowl_key_claims_take_release(&claims, KEY_KP1,
	                                            XKB_KEY_exclam));
	g_assert_cmpuint(claims.n, ==, 1);
}

/* With no keycode known (a handler called outside a key's decision)
 * the lower-cased keysym still decides, as before. */
static void
test_keysym_fallback(void)
{
	GowlKeyClaims claims = { { 0 }, { 0 }, 0 };

	gowl_key_claims_add(&claims, GOWL_KEY_CLAIMS_NO_CODE, XKB_KEY_A);
	g_assert_true(gowl_key_claims_take_release(&claims,
		GOWL_KEY_CLAIMS_NO_CODE, XKB_KEY_a));
	g_assert_false(gowl_key_claims_take_release(&claims,
		GOWL_KEY_CLAIMS_NO_CODE, XKB_KEY_a));
}

/* Full: the oldest claim goes, keycode and keysym together. */
static void
test_full_drops_oldest(void)
{
	GowlKeyClaims claims = { { 0 }, { 0 }, 0 };
	guint i;

	for (i = 0; i < GOWL_KEY_CLAIMS_MAX + 1; i++)
		gowl_key_claims_add(&claims, KEY_A + i, XKB_KEY_a + i);
	g_assert_cmpuint(claims.n, ==, GOWL_KEY_CLAIMS_MAX);
	g_assert_false(gowl_key_claims_take_release(&claims, KEY_A,
	                                            XKB_KEY_a));
	g_assert_true(gowl_key_claims_take_release(&claims, KEY_A + 1,
	                                           XKB_KEY_b));
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/key-claims/shifted-symbol-release-matches",
	                test_shifted_symbol_release_matches);
	g_test_add_func("/key-claims/level3-release-matches",
	                test_level3_release_matches);
	g_test_add_func("/key-claims/other-key-same-symbol-passes",
	                test_other_key_same_symbol_passes);
	g_test_add_func("/key-claims/keysym-fallback",
	                test_keysym_fallback);
	g_test_add_func("/key-claims/full-drops-oldest",
	                test_full_drops_oldest);

	return g_test_run();
}
