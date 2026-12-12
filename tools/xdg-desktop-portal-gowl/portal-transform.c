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
 * portal-transform.c - undoing an output transform, pixel by pixel.
 *
 * The compositor places a logical box in an output's buffer with
 * wlr_box_transform(box, invert(t), w, h).  This is that call for a
 * one-pixel box, written out: the portal is a Wayland client and links
 * no wlroots.  tests/test-portal-transform.c compares it with
 * wlr_box_transform() itself, so the two cannot drift apart.
 */

#include "portal-transform.h"

void
portal_transform_upright_pixel(
	guint32  t,
	gint64   x,
	gint64   y,
	gint64   w,
	gint64   h,
	gint64  *bx,
	gint64  *by
){
	/* invert(): a quarter turn goes the other way; every flip (with or
	 * without a turn) is its own inverse. */
	if ((t & 1u) != 0 && (t & 4u) == 0)
		t ^= 2u;
	switch (t & 7u) {
	default:
	case 0: *bx = x;         *by = y;         break;
	case 1: *bx = h - y - 1; *by = x;         break;
	case 2: *bx = w - x - 1; *by = h - y - 1; break;
	case 3: *bx = y;         *by = w - x - 1; break;
	case 4: *bx = w - x - 1; *by = y;         break;
	case 5: *bx = y;         *by = x;         break;
	case 6: *bx = x;         *by = h - y - 1; break;
	case 7: *bx = h - y - 1; *by = w - x - 1; break;
	}
}
