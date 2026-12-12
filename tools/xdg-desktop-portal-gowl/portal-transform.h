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

#ifndef PORTAL_TRANSFORM_H
#define PORTAL_TRANSFORM_H

#include <glib.h>

G_BEGIN_DECLS

/**
 * portal_transform_upright_pixel:
 * @t: a wl_output_transform
 * @x: a pixel of the upright picture
 * @y: its row
 * @w: the upright picture's width
 * @h: its height
 * @bx: (out): the same pixel's column in the transformed buffer
 * @by: (out): its row
 *
 * Where a pixel of an upright @w x @h picture is in a buffer that has
 * the wl_output_transform @t applied -- an output's frame on a rotated
 * or flipped monitor.  Pure arithmetic; tests/test-portal-transform.c
 * holds it to wlroots's own answer for all eight transforms.
 */
void portal_transform_upright_pixel (guint32  t,
                                     gint64   x,
                                     gint64   y,
                                     gint64   w,
                                     gint64   h,
                                     gint64  *bx,
                                     gint64  *by);

G_END_DECLS

#endif /* PORTAL_TRANSFORM_H */
