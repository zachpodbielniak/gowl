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
 * test-windowrules-reload.c - windowrules' per-window state across a
 * module reload and a config reload.
 *
 * The state lives on the CLIENT and outlives the module; the title
 * handler is connected against the MODULE and does not.  After a
 * reload the stale handler id kept the new instance from ever
 * connecting, so title rules stopped for every window already open.
 * And the rule that last matched was kept as an INDEX, so a config
 * reload that inserted a rule in front made a rename that kept the
 * same rule look like a change, and re-applied it over the user.
 *
 * The module instances are made directly from the loaded type rather
 * than through the module manager, so the test can drop one and start
 * another the way an unload and a load do.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <gmodule.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_scene.h>

#include "gowl.h"
#include "core/gowl-core-private.h"
#include "config/gowl-config.h"
#include "interfaces/gowl-startup-handler.h"

#ifndef GOWL_TEST_MODULE_DIR
#define GOWL_TEST_MODULE_DIR "build/release/modules"
#endif

typedef GType (*RegisterFunc)(void);

typedef struct {
	gchar          *runtime;
	gchar          *parent;
	GowlConfig     *config;
	GowlCompositor *compositor;
	GType           type;
	GowlClient     *c;
} Rig;

static void
add_rule(GowlConfig *config, const gchar *title, gboolean no_blur,
         gboolean no_shadow)
{
	GowlRuleEntry e;

	gowl_rule_entry_init(&e);
	e.title = (gchar *)title;
	e.no_blur = no_blur;
	e.no_shadow = no_shadow;
	gowl_config_add_rule_entry(config, &e);
}

static gboolean
rig_up(Rig *r)
{
	const gchar *parent;
	GModule     *mod;
	gchar       *path;
	gpointer     sym = NULL;
	GError      *error = NULL;
	static const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
	gint i;

	memset(r, 0, sizeof(*r));
	g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_FATAL_MASK);

	r->parent = g_strdup(g_getenv("XDG_RUNTIME_DIR"));
	parent = r->parent;
	if (parent == NULL || !g_file_test(parent, G_FILE_TEST_IS_DIR))
		parent = g_get_tmp_dir();
	r->runtime = g_build_filename(parent, "gowl-wr-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(r->runtime, 0700));
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);
	g_setenv("XDG_RUNTIME_DIR", r->runtime, TRUE);
	g_setenv("WLR_BACKENDS", "headless", TRUE);
	g_setenv("WLR_HEADLESS_OUTPUTS", "1", TRUE);
	g_setenv("WLR_RENDERER", "pixman", TRUE);

	path = g_build_filename(GOWL_TEST_MODULE_DIR, "windowrules.so", NULL);
	mod = g_module_open(path, G_MODULE_BIND_LAZY);
	g_free(path);
	if (mod == NULL) {
		g_test_skip("windowrules.so is not built");
		return FALSE;
	}
	g_module_make_resident(mod);
	g_assert_true(g_module_symbol(mod, "gowl_module_register", &sym));
	r->type = ((RegisterFunc)sym)();

	r->config = gowl_config_new();
	add_rule(r->config, "match-me", TRUE, FALSE);
	r->compositor = gowl_compositor_new();
	gowl_compositor_set_config(r->compositor, r->config);
	if (!gowl_compositor_start(r->compositor, &error)) {
		g_clear_error(&error);
		g_test_skip("no headless compositor");
		return FALSE;
	}

	/* A window that has already mapped: in the client list, as the
	 * compositor keeps it. */
	r->c = gowl_client_new();
	r->c->compositor = r->compositor;
	r->c->mon = r->compositor->selmon;
	r->c->scene = wlr_scene_tree_create(
		r->compositor->layers[GOWL_SCENE_LAYER_TILE]);
	r->c->scene->node.data = r->c;
	for (i = 0; i < 4; i++)
		r->c->border[i] = wlr_scene_rect_create(r->c->scene, 0, 0, grey);
	r->compositor->clients = g_list_append(r->compositor->clients, r->c);
	return TRUE;
}

static void
rig_down(Rig *r)
{
	if (r->c != NULL) {
		r->compositor->clients = g_list_remove(r->compositor->clients,
		                                       r->c);
		wlr_scene_node_destroy(&r->c->scene->node);
		g_object_unref(r->c);
	}
	g_clear_object(&r->compositor);
	g_clear_object(&r->config);
	if (r->parent != NULL)
		g_setenv("XDG_RUNTIME_DIR", r->parent, TRUE);
	else
		g_unsetenv("XDG_RUNTIME_DIR");
	g_rmdir(r->runtime);
	g_free(r->runtime);
	g_free(r->parent);
}

static GObject *
start_instance(Rig *r)
{
	GObject *m = g_object_new(r->type, NULL);

	gowl_module_activate(GOWL_MODULE(m));
	gowl_startup_handler_on_startup(GOWL_STARTUP_HANDLER(m), r->compositor);
	return m;
}

static gboolean
has_flag(GowlClient *c, guint flag)
{
	return (gowl_client_get_rule_flags(c) & flag) != 0;
}

/* A title rule still follows renames of a window that was open before
 * the module was reloaded. */
static void
test_title_rules_survive_a_module_reload(void)
{
	Rig      r;
	GObject *first, *second;

	if (!rig_up(&r))
		return;

	first = start_instance(&r);
	g_signal_emit_by_name(r.compositor, "client-pre-map", r.c);
	gowl_client_set_title(r.c, "match-me");
	g_assert_true(has_flag(r.c, GOWL_CLIENT_RULE_NO_BLUR));
	gowl_client_set_title(r.c, "something else");
	g_assert_false(has_flag(r.c, GOWL_CLIENT_RULE_NO_BLUR));

	/* Unload, load: the window does not map again. */
	gowl_module_deactivate(GOWL_MODULE(first));
	g_object_unref(first);
	second = start_instance(&r);

	gowl_client_set_title(r.c, "match-me");
	g_assert_true(has_flag(r.c, GOWL_CLIENT_RULE_NO_BLUR));
	gowl_client_set_title(r.c, "something else");
	g_assert_false(has_flag(r.c, GOWL_CLIENT_RULE_NO_BLUR));

	gowl_module_deactivate(GOWL_MODULE(second));
	g_object_unref(second);
	rig_down(&r);
}

/* A config reload that puts another rule in front is not a change of
 * rule: a rename that keeps the same rule matching does not re-apply
 * it over what the user did since. */
static void
test_a_reordered_config_is_not_a_new_match(void)
{
	Rig         r;
	GObject    *m;
	GowlConfig *reloaded;

	if (!rig_up(&r))
		return;

	m = start_instance(&r);
	g_signal_emit_by_name(r.compositor, "client-pre-map", r.c);
	gowl_client_set_title(r.c, "match-me");
	g_assert_true(has_flag(r.c, GOWL_CLIENT_RULE_NO_BLUR));

	/* The user takes the effect off by hand. */
	gowl_client_set_rule_flags(r.c, gowl_client_get_rule_flags(r.c)
	                                & ~(guint)GOWL_CLIENT_RULE_NO_BLUR);

	/* The same rule, now second. */
	reloaded = gowl_config_new();
	add_rule(reloaded, "never-this", FALSE, TRUE);
	add_rule(reloaded, "match-me", TRUE, FALSE);
	gowl_compositor_set_config(r.compositor, reloaded);

	gowl_client_set_title(r.c, "match-me");
	g_assert_false(has_flag(r.c, GOWL_CLIENT_RULE_NO_BLUR));
	g_assert_false(has_flag(r.c, GOWL_CLIENT_RULE_NO_SHADOW));

	gowl_module_deactivate(GOWL_MODULE(m));
	g_object_unref(m);
	gowl_compositor_set_config(r.compositor, r.config);
	g_object_unref(reloaded);
	rig_down(&r);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/windowrules/title-rules-survive-a-module-reload",
	                test_title_rules_survive_a_module_reload);
	g_test_add_func("/windowrules/reordered-config-is-not-a-new-match",
	                test_a_reordered_config_is_not_a_new_match);
	return g_test_run();
}
