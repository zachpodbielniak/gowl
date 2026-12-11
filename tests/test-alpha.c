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

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "module/gowl-module.h"
#include "interfaces/gowl-startup-handler.h"

#include <gmodule.h>
#include <math.h>

/* ---- Client alpha accessor tests ---- */

static void
test_alpha_client_default(void)
{
	GowlClient *c;

	c = gowl_client_new();
	g_assert_true(fabsf(gowl_client_get_alpha(c) - 1.0f) < 0.001f);
	g_object_unref(c);
}

static void
test_alpha_client_set_get(void)
{
	GowlClient *c;

	c = gowl_client_new();
	gowl_client_set_alpha(c, 0.5f);
	g_assert_true(fabsf(gowl_client_get_alpha(c) - 0.5f) < 0.001f);
	g_object_unref(c);
}

static void
test_alpha_client_clamp_low(void)
{
	GowlClient *c;

	c = gowl_client_new();
	gowl_client_set_alpha(c, -0.5f);
	g_assert_true(fabsf(gowl_client_get_alpha(c) - 0.0f) < 0.001f);
	g_object_unref(c);
}

static void
test_alpha_client_clamp_high(void)
{
	GowlClient *c;

	c = gowl_client_new();
	gowl_client_set_alpha(c, 2.0f);
	g_assert_true(fabsf(gowl_client_get_alpha(c) - 1.0f) < 0.001f);
	g_object_unref(c);
}

static void
test_alpha_client_zero(void)
{
	GowlClient *c;

	c = gowl_client_new();
	gowl_client_set_alpha(c, 0.0f);
	g_assert_true(fabsf(gowl_client_get_alpha(c) - 0.0f) < 0.001f);
	g_object_unref(c);
}

static void
test_alpha_client_one(void)
{
	GowlClient *c;

	c = gowl_client_new();
	gowl_client_set_alpha(c, 0.3f);
	gowl_client_set_alpha(c, 1.0f);
	g_assert_true(fabsf(gowl_client_get_alpha(c) - 1.0f) < 0.001f);
	g_object_unref(c);
}

/* ---- Pinned opacity ---- */

/* A new window is unpinned, so focus dimming governs it. */
static void
test_alpha_pinned_default(void)
{
	GowlClient *c;

	c = gowl_client_new();
	g_assert_true(gowl_client_get_pinned_alpha(c) == 0.0f);
	g_assert_true(fabsf(gowl_client_focus_alpha(c, TRUE, 0.9f, 0.7f)
	                    - 0.9f) < 0.001f);
	g_assert_true(fabsf(gowl_client_focus_alpha(c, FALSE, 0.9f, 0.7f)
	                    - 0.7f) < 0.001f);
	g_object_unref(c);
}

/* Pinning applies at once, and the focus decision then always answers
 * the pin -- focused or not.  This is the flash: the alpha module used
 * to set the focus value here and something else put the pin back. */
static void
test_alpha_pinned_wins_over_focus(void)
{
	GowlClient *c;

	c = gowl_client_new();
	gowl_client_set_alpha(c, 0.9f);
	gowl_client_set_pinned_alpha(c, 1.0f);
	g_assert_true(fabsf(gowl_client_get_alpha(c) - 1.0f) < 0.001f);
	g_assert_true(fabsf(gowl_client_focus_alpha(c, TRUE, 0.9f, 0.7f)
	                    - 1.0f) < 0.001f);
	g_assert_true(fabsf(gowl_client_focus_alpha(c, FALSE, 0.9f, 0.7f)
	                    - 1.0f) < 0.001f);

	/* A partial pin holds too. */
	gowl_client_set_pinned_alpha(c, 0.6f);
	g_assert_true(fabsf(gowl_client_focus_alpha(c, TRUE, 0.9f, 0.7f)
	                    - 0.6f) < 0.001f);
	g_object_unref(c);
}

/* Unpinning keeps the current opacity until the next focus change and
 * hands the decision back to the focus values. */
static void
test_alpha_unpin(void)
{
	GowlClient *c;

	c = gowl_client_new();
	gowl_client_set_pinned_alpha(c, 0.6f);
	gowl_client_set_pinned_alpha(c, 0.0f);
	g_assert_true(gowl_client_get_pinned_alpha(c) == 0.0f);
	g_assert_true(fabsf(gowl_client_get_alpha(c) - 0.6f) < 0.001f);
	g_assert_true(fabsf(gowl_client_focus_alpha(c, FALSE, 0.9f, 0.7f)
	                    - 0.7f) < 0.001f);
	g_object_unref(c);
}

/* Out-of-range pins: above 1 clamps, negative unpins. */
static void
test_alpha_pinned_clamp(void)
{
	GowlClient *c;

	c = gowl_client_new();
	gowl_client_set_pinned_alpha(c, 3.0f);
	g_assert_true(fabsf(gowl_client_get_pinned_alpha(c) - 1.0f) < 0.001f);
	gowl_client_set_pinned_alpha(c, -1.0f);
	g_assert_true(gowl_client_get_pinned_alpha(c) == 0.0f);
	g_object_unref(c);
}

/* A plain set_alpha (what focus dimming itself does) never pins. */
static void
test_alpha_set_does_not_pin(void)
{
	GowlClient *c;

	c = gowl_client_new();
	gowl_client_set_alpha(c, 0.5f);
	g_assert_true(gowl_client_get_pinned_alpha(c) == 0.0f);
	g_object_unref(c);
}

/* ---- The module itself, against a compositor that never started ---- */

/*
 * The real alpha.so, found beside this test binary (`make test' builds
 * the modules first), so the test needs no path from the Makefile.
 */
static GType
alpha_module_type(void)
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
	so = g_build_filename(dir, "modules", "alpha.so", NULL);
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
	GowlCompositor *comp;
	GowlModule     *module;
} AlphaRig;

/* The module started on a bare compositor, focused windows opaque and
 * unfocused ones at half, so a dimming is easy to see. */
static gboolean
alpha_rig_up(AlphaRig *r)
{
	GHashTable *settings;
	GType type;

	type = alpha_module_type();
	if (type == 0) {
		g_test_skip("alpha.so did not load");
		return FALSE;
	}
	r->comp = gowl_compositor_new();
	r->module = (GowlModule *)g_object_new(type, NULL);
	settings = g_hash_table_new(g_str_hash, g_str_equal);
	g_hash_table_insert(settings, (gpointer)"focused-alpha", (gpointer)"1.0");
	g_hash_table_insert(settings, (gpointer)"unfocused-alpha",
	                    (gpointer)"0.5");
	gowl_module_configure(r->module, settings);
	g_hash_table_unref(settings);
	g_assert_true(gowl_module_activate(r->module));
	gowl_startup_handler_on_startup(GOWL_STARTUP_HANDLER(r->module),
	                                r->comp);
	return TRUE;
}

static void
alpha_rig_down(AlphaRig *r)
{
	g_clear_object(&r->module);
	g_clear_object(&r->comp);
}

/*
 * A window that unmaps while focus changes are refused (a lock screen, a
 * launcher's keyboard grab) never hears a focus change away from it.
 * The module must not dim it on the NEXT one: it is gone from the screen,
 * and the module used to keep it as a raw pointer and dim it anyway --
 * freed memory, once the window was also destroyed.
 */
static void
test_alpha_module_unmapped_prev(void)
{
	AlphaRig r = { NULL, NULL };
	GowlClient *a, *b;

	if (!alpha_rig_up(&r))
		return;
	a = gowl_client_new();
	b = gowl_client_new();
	g_signal_emit_by_name(r.comp, "focus-changed", a);
	g_assert_true(fabsf(gowl_client_get_alpha(a) - 1.0f) < 0.001f);

	/* Unmapped with no focus change: the lock was up. */
	g_signal_emit_by_name(r.comp, "client-removed", a);
	g_signal_emit_by_name(r.comp, "focus-changed", b);
	g_assert_true(fabsf(gowl_client_get_alpha(a) - 1.0f) < 0.001f);
	g_assert_true(fabsf(gowl_client_get_alpha(b) - 1.0f) < 0.001f);

	alpha_rig_down(&r);
	g_object_unref(a);
	g_object_unref(b);
}

/* The same, with the window freed outright: the next focus change must
 * not reach it (under valgrind or ASan the old code read freed memory
 * here), and a window focused after it is dimmed as usual. */
static void
test_alpha_module_freed_prev(void)
{
	AlphaRig r = { NULL, NULL };
	GowlClient *a, *b, *c;

	if (!alpha_rig_up(&r))
		return;
	a = gowl_client_new();
	b = gowl_client_new();
	c = gowl_client_new();
	g_signal_emit_by_name(r.comp, "focus-changed", a);
	g_object_unref(a);
	g_signal_emit_by_name(r.comp, "focus-changed", b);
	g_assert_true(fabsf(gowl_client_get_alpha(b) - 1.0f) < 0.001f);
	g_signal_emit_by_name(r.comp, "focus-changed", c);
	g_assert_true(fabsf(gowl_client_get_alpha(b) - 0.5f) < 0.001f);
	g_assert_true(fabsf(gowl_client_get_alpha(c) - 1.0f) < 0.001f);

	/* Switched off while a window it remembers is alive: that window
	 * must not keep a weak pointer into the freed module. */
	alpha_rig_down(&r);
	g_object_unref(b);
	g_object_unref(c);
}

/* ---- Main ---- */

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	/* Client alpha accessors */
	g_test_add_func("/alpha/client/default", test_alpha_client_default);
	g_test_add_func("/alpha/client/set-get", test_alpha_client_set_get);
	g_test_add_func("/alpha/client/clamp-low", test_alpha_client_clamp_low);
	g_test_add_func("/alpha/client/clamp-high", test_alpha_client_clamp_high);
	g_test_add_func("/alpha/client/zero", test_alpha_client_zero);
	g_test_add_func("/alpha/client/one", test_alpha_client_one);

	/* Pinned opacity */
	g_test_add_func("/alpha/pinned/default", test_alpha_pinned_default);
	g_test_add_func("/alpha/pinned/wins-over-focus",
	                test_alpha_pinned_wins_over_focus);
	g_test_add_func("/alpha/pinned/unpin", test_alpha_unpin);
	g_test_add_func("/alpha/pinned/clamp", test_alpha_pinned_clamp);
	g_test_add_func("/alpha/pinned/set-does-not-pin",
	                test_alpha_set_does_not_pin);

	/* The module */
	g_test_add_func("/alpha/module/unmapped-window-not-dimmed",
	                test_alpha_module_unmapped_prev);
	g_test_add_func("/alpha/module/freed-window-forgotten",
	                test_alpha_module_freed_prev);

	return g_test_run();
}
