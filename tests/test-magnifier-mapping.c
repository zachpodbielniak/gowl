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
 * test-magnifier-mapping.c -- what the magnifier draws under the pointer
 * is what a click there hits.
 *
 * Input is not transformed while zoomed, so the point under the pointer
 * has to show itself.  The view used to be centred on the pointer, which
 * showed something (p - W/2) / zoom away from it.  The mapping is taken
 * from the real magnifier.so.
 */

#include <gmodule.h>
#include <math.h>

typedef void (*TrackFunc)(gdouble width, gdouble height, gdouble zoom,
                          gdouble px, gdouble py, gdouble *cx, gdouble *cy);

static TrackFunc
track_func(void)
{
	g_autofree gchar *exe = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *so = NULL;
	GModule *module;
	gpointer symbol = NULL;

	exe = g_file_read_link("/proc/self/exe", NULL);
	dir = exe != NULL ? g_path_get_dirname(exe) : g_strdup("build/release");
	so = g_build_filename(dir, "modules", "magnifier.so", NULL);
	module = g_module_open(so, G_MODULE_BIND_LAZY);
	if (module == NULL)
		return NULL;
	g_module_make_resident(module);
	/* Loaded but without the mapping is a failure, not a skip. */
	g_assert_true(g_module_symbol(module,
	                              "gowl_module_magnifier_track_point",
	                              &symbol));
	return (TrackFunc)symbol;
}

/* Screen point (sx, sy) shows this output point. */
static void
shown_at(gdouble w, gdouble h, gdouble zoom, gdouble cx, gdouble cy,
         gdouble sx, gdouble sy, gdouble *ox, gdouble *oy)
{
	*ox = cx + (sx - w * 0.5) / zoom;
	*oy = cy + (sy - h * 0.5) / zoom;
}

static void
test_the_pointer_shows_itself(void)
{
	static const gdouble zooms[] = { 1.0, 1.5, 2.0, 4.0, 8.0 };
	static const gdouble points[][2] = {
		{ 1150.0, 300.0 }, { 0.0, 0.0 }, { 1919.0, 1079.0 },
		{ 960.0, 540.0 }, { 17.0, 1000.0 },
	};
	TrackFunc fn = track_func();
	guint z, p;

	if (fn == NULL) {
		g_test_skip("magnifier.so did not load");
		return;
	}
	for (z = 0; z < G_N_ELEMENTS(zooms); z++) {
		for (p = 0; p < G_N_ELEMENTS(points); p++) {
			gdouble cx, cy, ox, oy;

			fn(1920.0, 1080.0, zooms[z], points[p][0], points[p][1],
			   &cx, &cy);
			shown_at(1920.0, 1080.0, zooms[z], cx, cy,
			         points[p][0], points[p][1], &ox, &oy);
			g_assert_cmpfloat(fabs(ox - points[p][0]), <, 1e-6);
			g_assert_cmpfloat(fabs(oy - points[p][1]), <, 1e-6);
			/* And the view stays on the output. */
			g_assert_cmpfloat(cx - 960.0 / zooms[z], >=, -1e-6);
			g_assert_cmpfloat(cx + 960.0 / zooms[z], <=, 1920.0 + 1e-6);
			g_assert_cmpfloat(cy - 540.0 / zooms[z], >=, -1e-6);
			g_assert_cmpfloat(cy + 540.0 / zooms[z], <=, 1080.0 + 1e-6);
		}
	}
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/magnifier/the-pointer-shows-itself",
	                test_the_pointer_shows_itself);
	return g_test_run();
}
