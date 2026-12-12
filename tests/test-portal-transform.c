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
 * test-portal-transform.c - the portal's un-rotation against wlroots.
 *
 * A screenshot or cast of a rotated or flipped output arrives in the
 * output's native orientation, and the portal (a Wayland client that
 * links no wlroots) undoes the transform with its own arithmetic.  The
 * compositor placed every pixel with wlr_box_transform(box,
 * invert(transform), ...); this holds the portal's answer to that call
 * for all eight transforms, on a picture whose sides differ (a square
 * would hide a swapped width and height).
 *
 * portal-transform.c is included rather than linked: the portal is a
 * standalone binary with no library.
 */

#include <wlr/util/box.h>
#include <wlr/util/transform.h>

#include "../tools/xdg-desktop-portal-gowl/portal-transform.c"

static void
test_matches_wlroots(void)
{
	guint32 t;

	for (t = 0; t < 8; t++) {
		enum wl_output_transform inv;
		gint lw, lh, x, y;

		/* The upright picture: a 7x3 landscape. */
		lw = 7;
		lh = 3;
		inv = wlr_output_transform_invert((enum wl_output_transform)t);
		for (y = 0; y < lh; y++)
			for (x = 0; x < lw; x++) {
				struct wlr_box in = { x, y, 1, 1 };
				struct wlr_box want;
				gint64 bx, by;

				wlr_box_transform(&want, &in, inv, lw, lh);
				portal_transform_upright_pixel(t, x, y, lw, lh,
				                               &bx, &by);
				g_assert_cmpint(bx, ==, want.x);
				g_assert_cmpint(by, ==, want.y);
				/* And inside the buffer, whose sides a quarter
				 * turn swaps. */
				g_assert_cmpint(bx, >=, 0);
				g_assert_cmpint(by, >=, 0);
				g_assert_cmpint(bx, <, (t & 1u) ? lh : lw);
				g_assert_cmpint(by, <, (t & 1u) ? lw : lh);
			}
	}
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/portal-transform/matches-wlroots",
	                test_matches_wlroots);
	return g_test_run();
}
