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
 * gowl-key-claims.h -- which key releases a modal overlay may swallow.
 *
 * A modal overlay (the menu card, the hints) takes every key PRESS while
 * it is up.  It used to take every RELEASE too, and that is wrong for a
 * key that was already held when the overlay opened: its press went to
 * the focused window, and Wayland clients repeat a held key themselves
 * until they see it released.  Swallowing that release left the window
 * repeating the character forever, behind a card that also swallowed the
 * keys that could have stopped it.
 *
 * So the overlay notes each press it consumes and swallows only those
 * releases; any other release goes on to the window.  A press and its
 * release are matched by the PHYSICAL KEY (the evdev keycode the
 * compositor is deciding, gowl_compositor_get_current_keycode()), not
 * the keysym: let go of Shift first and the release of `!' is the
 * release of `1', and AltGr does the same to every level-3 symbol.
 * Lower-casing the keysym only ever fixed letters.  The keysym is the
 * fallback when no keycode is known (a handler called outside a key's
 * decision, as tests do), compared lower-cased.
 *
 * The record is cleared when the overlay opens and by the first press
 * after it closes, so an entry a release never matched cannot later eat
 * the release of a key typed into a window -- which would be the same
 * stuck repeat the other way round.
 *
 * Header-only: each overlay is its own module.
 */

#ifndef GOWL_KEY_CLAIMS_H
#define GOWL_KEY_CLAIMS_H

#include <glib.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>

#define GOWL_KEY_CLAIMS_MAX (16)

/* GOWL_KEY_CLAIMS_NO_CODE: "no keycode known", for the @keycode
 * arguments below (no evdev keycode is this large). */
#define GOWL_KEY_CLAIMS_NO_CODE (G_MAXUINT)

/**
 * GowlKeyClaims:
 * @codes: evdev keycodes whose press the overlay consumed, or
 *   %GOWL_KEY_CLAIMS_NO_CODE
 * @syms: the same presses' keysyms, lower-cased (the fallback)
 * @n: how many entries are in use
 *
 * Embedded by value in the overlay's instance; zero-initialised is empty.
 */
typedef struct {
	guint codes[GOWL_KEY_CLAIMS_MAX];
	guint syms[GOWL_KEY_CLAIMS_MAX];
	guint n;
} GowlKeyClaims;

/* Forget every claim: the overlay is opening, or a key was pressed
 * while it is closed. */
static G_GNUC_UNUSED void
gowl_key_claims_clear(GowlKeyClaims *claims)
{
	claims->n = 0;
}

/* Does entry @i stand for the key (@keycode, lower-cased @low)?  By
 * keycode when both sides have one, else by keysym. */
static G_GNUC_UNUSED gboolean
gowl_key_claims_entry_is(const GowlKeyClaims *claims, guint i,
                         guint keycode, guint low)
{
	if (claims->codes[i] != GOWL_KEY_CLAIMS_NO_CODE
	    && keycode != GOWL_KEY_CLAIMS_NO_CODE)
		return claims->codes[i] == keycode;
	return claims->syms[i] == low;
}

/* The overlay consumed a press of @keycode (or %GOWL_KEY_CLAIMS_NO_CODE)
 * producing @keysym. */
static G_GNUC_UNUSED void
gowl_key_claims_add(GowlKeyClaims *claims, guint keycode, guint keysym)
{
	guint low;
	guint i;

	low = (guint)xkb_keysym_to_lower((xkb_keysym_t)keysym);
	for (i = 0; i < claims->n; i++) {
		if (gowl_key_claims_entry_is(claims, i, keycode, low))
			return;
	}
	/* Full: sixteen keys held at once is not typing.  Dropping the
	 * oldest only lets one release through to the window. */
	if (claims->n == GOWL_KEY_CLAIMS_MAX) {
		memmove(&claims->codes[0], &claims->codes[1],
		        sizeof(claims->codes[0]) * (GOWL_KEY_CLAIMS_MAX - 1));
		memmove(&claims->syms[0], &claims->syms[1],
		        sizeof(claims->syms[0]) * (GOWL_KEY_CLAIMS_MAX - 1));
		claims->n--;
	}
	claims->codes[claims->n] = keycode;
	claims->syms[claims->n] = low;
	claims->n++;
}

/*
 * gowl_key_claims_take_release:
 * @keycode: the released key's evdev keycode, or
 *   %GOWL_KEY_CLAIMS_NO_CODE
 * @keysym: the keysym the release produced
 *
 * Returns: %TRUE if the release belongs to a press the overlay consumed
 *   (and forgets it), so the overlay swallows it; %FALSE if it must go
 *   on to the window
 */
static G_GNUC_UNUSED gboolean
gowl_key_claims_take_release(GowlKeyClaims *claims, guint keycode,
                             guint keysym)
{
	guint low;
	guint i;

	low = (guint)xkb_keysym_to_lower((xkb_keysym_t)keysym);
	for (i = 0; i < claims->n; i++) {
		if (!gowl_key_claims_entry_is(claims, i, keycode, low))
			continue;
		claims->codes[i] = claims->codes[claims->n - 1];
		claims->syms[i] = claims->syms[claims->n - 1];
		claims->n--;
		return TRUE;
	}
	return FALSE;
}

#endif /* GOWL_KEY_CLAIMS_H */
