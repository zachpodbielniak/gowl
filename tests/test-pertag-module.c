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
 * The pertag module, against the real .so and a compositor that never
 * started.  The module works from GowlCompositor::pre-arrange, which an
 * unstarted compositor never emits by itself (its arrange returns early
 * without an output), so the tests emit it the way every arrange does:
 * change the monitor's view, then pre-arrange.
 */

#include <gmodule.h>
#include <string.h>

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "module/gowl-module.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-tag-manager.h"

static GType
pertag_type(void)
{
	static GType type = 0;
	g_autofree gchar *exe = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *so = NULL;
	GModule *module;
	gpointer symbol;

	if (type != 0)
		return type;
	exe = g_file_read_link("/proc/self/exe", NULL);
	dir = exe != NULL ? g_path_get_dirname(exe) : g_strdup("build/release");
	so = g_build_filename(dir, "modules", "pertag.so", NULL);
	module = g_module_open(so, G_MODULE_BIND_LAZY);
	if (module == NULL)
		return 0;
	g_module_make_resident(module);
	if (!g_module_symbol(module, "gowl_module_register", &symbol))
		return 0;
	type = ((GType (*)(void))symbol)();
	return type;
}

typedef struct {
	GowlModule     *module;
	GowlCompositor *comp;
	GowlMonitor    *mon;
	GowlConfig     *config;
} Fixture;

static void
fixture_setup(Fixture *f, gconstpointer data)
{
	GType type;

	(void)data;
	memset(f, 0, sizeof(*f));
	type = pertag_type();
	if (type == 0) {
		g_test_skip("pertag.so did not load");
		return;
	}
	f->comp = gowl_compositor_new();
	/* Borrowed by the compositor, as gowl's main() lends it. */
	f->config = gowl_config_new();
	f->comp->config = f->config;
	f->mon = g_object_new(GOWL_TYPE_MONITOR, NULL);
	f->mon->tagset[f->mon->seltags] = 1;
	f->mon->mfact = 0.55;
	f->mon->nmaster = 1;
	f->comp->selmon = f->mon;
	f->comp->monitors = g_list_append(NULL, f->mon);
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
	f->comp->config = NULL;
	g_object_unref(f->comp);
	g_object_unref(f->config);
	g_object_unref(f->mon);
}

/* What view() does: show @mask, then arrange (which emits pre-arrange). */
static void
view(Fixture *f, guint32 mask)
{
	f->mon->seltags ^= 1;
	f->mon->tagset[f->mon->seltags] = mask;
	g_signal_emit_by_name(f->comp, "pre-arrange", f->mon);
}

/* What setmfact/incnmaster do: change the value, then arrange. */
static void
set_master(Fixture *f, gdouble mfact, gint nmaster)
{
	f->mon->mfact = mfact;
	f->mon->nmaster = nmaster;
	g_signal_emit_by_name(f->comp, "pre-arrange", f->mon);
}

/* Each view keeps its own master settings; coming back restores them.
 * Before, the module stored per-tag values and applied none: the
 * monitor's single mfact followed you from tag to tag. */
static void
test_views_keep_their_masters(Fixture *f, gconstpointer data)
{
	(void)data;
	if (f->module == NULL)
		return;
	g_signal_emit_by_name(f->comp, "pre-arrange", f->mon);
	set_master(f, 0.70, 2);

	/* Tag 2, never seen: the configured defaults, not tag 1's. */
	view(f, 1u << 1);
	g_assert_cmpfloat_with_epsilon(f->mon->mfact,
	                               gowl_config_get_mfact(f->config), 1e-9);
	g_assert_cmpint(f->mon->nmaster, ==, gowl_config_get_nmaster(f->config));
	g_assert_cmpfloat(f->mon->mfact, !=, 0.70);
	set_master(f, 0.30, 3);

	view(f, 1u << 0);
	g_assert_cmpfloat_with_epsilon(f->mon->mfact, 0.70, 1e-9);
	g_assert_cmpint(f->mon->nmaster, ==, 2);

	view(f, 1u << 1);
	g_assert_cmpfloat_with_epsilon(f->mon->mfact, 0.30, 1e-9);
	g_assert_cmpint(f->mon->nmaster, ==, 3);

	/* Two tags shown together are a view of their own. */
	view(f, (1u << 0) | (1u << 1));
	set_master(f, 0.45, 1);
	view(f, 1u << 0);
	g_assert_cmpfloat_with_epsilon(f->mon->mfact, 0.70, 1e-9);
	view(f, (1u << 0) | (1u << 1));
	g_assert_cmpfloat_with_epsilon(f->mon->mfact, 0.45, 1e-9);
}

/* Switched off, it does nothing more and leaves the values alone. */
static void
test_switched_off(Fixture *f, gconstpointer data)
{
	(void)data;
	if (f->module == NULL)
		return;
	g_signal_emit_by_name(f->comp, "pre-arrange", f->mon);
	set_master(f, 0.70, 2);
	gowl_module_deactivate(f->module);
	view(f, 1u << 1);
	g_assert_cmpfloat_with_epsilon(f->mon->mfact, 0.70, 1e-9);
	g_assert_cmpint(f->mon->nmaster, ==, 2);
	g_assert_null(g_object_get_data(G_OBJECT(f->mon), "gowl-pertag-views"));
}

/* Tag names past the ninth are numbers too. */
static void
test_tag_names(Fixture *f, gconstpointer data)
{
	g_autofree gchar *first = NULL;
	g_autofree gchar *tenth = NULL;
	g_autofree gchar *bad = NULL;

	(void)data;
	if (f->module == NULL)
		return;
	first = gowl_tag_manager_get_tag_name(GOWL_TAG_MANAGER(f->module), 0);
	tenth = gowl_tag_manager_get_tag_name(GOWL_TAG_MANAGER(f->module), 9);
	bad = gowl_tag_manager_get_tag_name(GOWL_TAG_MANAGER(f->module), -1);
	g_assert_cmpstr(first, ==, "1");
	g_assert_cmpstr(tenth, ==, "10");
	g_assert_cmpstr(bad, ==, "?");
}

#define ADD(path, fn) \
	g_test_add("/pertag-module/" path, Fixture, NULL, \
	           fixture_setup, fn, fixture_teardown)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	ADD("views-keep-their-masters", test_views_keep_their_masters);
	ADD("switched-off", test_switched_off);
	ADD("tag-names", test_tag_names);

	return g_test_run();
}
