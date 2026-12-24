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

#include "config/gowl-config.h"
#include "config/gowl-keybind.h"
#include "gowl-enums.h"
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

static void
test_config_new(void)
{
	GowlConfig *config;

	config = gowl_config_new();
	g_assert_nonnull(config);
	g_assert_true(GOWL_IS_CONFIG(config));
	g_object_unref(config);
}

static void
test_config_defaults(void)
{
	GowlConfig *config;

	config = gowl_config_new();

	g_assert_cmpint(gowl_config_get_border_width(config), ==, 2);
	g_assert_cmpfloat_with_epsilon(gowl_config_get_mfact(config), 0.55, 0.001);
	g_assert_cmpint(gowl_config_get_nmaster(config), ==, 1);
	g_assert_cmpint(gowl_config_get_tag_count(config), ==, 9);
	g_assert_cmpint(gowl_config_get_repeat_rate(config), ==, 25);
	g_assert_cmpint(gowl_config_get_repeat_delay(config), ==, 600);
	g_assert_true(gowl_config_get_sloppyfocus(config));
	g_assert_true(gowl_config_get_manage_lid(config));
	g_assert_cmpstr(gowl_config_get_terminal(config), ==, "gst");
	g_assert_cmpstr(gowl_config_get_menu(config), ==, "bemenu-run");

	g_object_unref(config);
}

static void
test_config_manage_lid(void)
{
	GowlConfig *config;
	gboolean    val;
	gchar      *yaml;

	config = gowl_config_new();

	/* Default on, readable via the getter and the property. */
	g_assert_true(gowl_config_get_manage_lid(config));
	g_object_get(G_OBJECT(config), "manage-lid", &val, NULL);
	g_assert_true(val);

	/* Round-trips through the property. */
	g_object_set(G_OBJECT(config), "manage-lid", FALSE, NULL);
	g_assert_false(gowl_config_get_manage_lid(config));
	g_object_set(G_OBJECT(config), "manage-lid", TRUE, NULL);
	g_assert_true(gowl_config_get_manage_lid(config));

	/* Serialized into the generated YAML. */
	yaml = gowl_config_generate_yaml(config);
	g_assert_nonnull(yaml);
	g_assert_true(strstr(yaml, "manage_lid") != NULL);
	g_free(yaml);

	g_object_unref(config);
}

static void
test_config_set_properties(void)
{
	GowlConfig *config;

	config = gowl_config_new();

	g_object_set(G_OBJECT(config),
		"border-width", 5,
		"mfact", 0.65,
		"nmaster", 2,
		"tag-count", 6,
		"terminal", "kitty",
		NULL);

	g_assert_cmpint(gowl_config_get_border_width(config), ==, 5);
	g_assert_cmpfloat_with_epsilon(gowl_config_get_mfact(config), 0.65, 0.001);
	g_assert_cmpint(gowl_config_get_nmaster(config), ==, 2);
	g_assert_cmpint(gowl_config_get_tag_count(config), ==, 6);
	g_assert_cmpstr(gowl_config_get_terminal(config), ==, "kitty");

	g_object_unref(config);
}

static void
test_config_generate_yaml(void)
{
	GowlConfig *config;
	gchar *yaml;

	config = gowl_config_new();
	yaml = gowl_config_generate_yaml(config);

	g_assert_nonnull(yaml);
	/* Check that some expected keys are present */
	g_assert_true(strstr(yaml, "border-width") != NULL);
	g_assert_true(strstr(yaml, "mfact") != NULL);
	g_assert_true(strstr(yaml, "terminal") != NULL);

	g_free(yaml);
	g_object_unref(config);
}

static void
test_config_add_rule(void)
{
	GowlConfig *config;

	config = gowl_config_new();

	gowl_config_add_rule(config, "firefox", NULL, 1 << 1, FALSE, -1);
	gowl_config_add_rule(config, NULL, "*popup*", 0, TRUE, -1);

	/* Rules are stored internally - we just verify no crash */
	g_object_unref(config);
}

static void
test_config_type(void)
{
	GType type;

	type = GOWL_TYPE_CONFIG;
	g_assert_true(type != G_TYPE_INVALID);
	g_assert_true(G_TYPE_IS_OBJECT(type));
}

/* --- monitors: YAML block --- */

/* Load YAML from an inline string by writing it to a temp file
 * and calling gowl_config_load_yaml.  Returns TRUE on success. */
static gboolean
load_yaml_from_string(GowlConfig  *config,
                       const gchar *yaml,
                       GError     **error)
{
	g_autofree gchar *tmpdir = NULL;
	g_autofree gchar *path   = NULL;

	tmpdir = g_dir_make_tmp("gowl-test-XXXXXX", error);
	if (tmpdir == NULL)
		return FALSE;

	path = g_build_filename(tmpdir, "config.yaml", NULL);
	if (!g_file_set_contents(path, yaml, -1, error)) {
		g_unlink(path);
		g_rmdir(tmpdir);
		return FALSE;
	}

	if (!gowl_config_load_yaml(config, path, error)) {
		g_unlink(path);
		g_rmdir(tmpdir);
		return FALSE;
	}

	g_unlink(path);
	g_rmdir(tmpdir);
	return TRUE;
}

static void
test_config_monitors_full(void)
{
	GowlConfig *config;
	const GowlMonitorConfig *mc;
	GError *err = NULL;
	gboolean ok;
	const gchar *yaml =
		"monitors:\n"
		"  eDP-1:\n"
		"    width: 1920\n"
		"    height: 1080\n"
		"    refresh: 60.0\n"
		"    x: 0\n"
		"    y: 0\n"
		"    scale: 1.5\n"
		"    enabled: true\n"
		"    transform: 90\n";

	config = gowl_config_new();
	ok = load_yaml_from_string(config, yaml, &err);
	g_assert_no_error(err);
	g_assert_true(ok);

	mc = gowl_config_get_monitor_config(config, "eDP-1");
	g_assert_nonnull(mc);
	g_assert_cmpint(mc->width, ==, 1920);
	g_assert_cmpint(mc->height, ==, 1080);
	g_assert_cmpfloat_with_epsilon(mc->refresh, 60.0, 0.001);
	g_assert_cmpint(mc->x, ==, 0);
	g_assert_cmpint(mc->y, ==, 0);
	g_assert_cmpfloat_with_epsilon(mc->scale, 1.5, 0.001);
	g_assert_cmpint(mc->enabled, ==, 1);
	g_assert_cmpint(mc->transform, ==, 1);

	g_assert_null(gowl_config_get_monitor_config(config, "HDMI-A-1"));

	g_object_unref(config);
}

static void
test_config_monitors_partial(void)
{
	GowlConfig *config;
	const GowlMonitorConfig *mc;
	GError *err = NULL;
	gboolean ok;
	const gchar *yaml =
		"monitors:\n"
		"  eDP-1:\n"
		"    transform: 90\n";

	config = gowl_config_new();
	ok = load_yaml_from_string(config, yaml, &err);
	g_assert_no_error(err);
	g_assert_true(ok);

	mc = gowl_config_get_monitor_config(config, "eDP-1");
	g_assert_nonnull(mc);
	g_assert_cmpint(mc->transform, ==, 1);

	/* All other fields stay at the "unset" sentinel */
	g_assert_cmpint(mc->width, ==, 0);
	g_assert_cmpint(mc->height, ==, 0);
	g_assert_cmpfloat(mc->refresh, ==, 0.0);
	g_assert_cmpint(mc->x, ==, G_MININT);
	g_assert_cmpint(mc->y, ==, G_MININT);
	g_assert_cmpfloat(mc->scale, ==, 0.0);
	g_assert_cmpint(mc->enabled, ==, -1);

	g_object_unref(config);
}

static void
test_config_monitors_vrr(void)
{
	GowlConfig *config;
	const GowlMonitorConfig *mc;
	GError *err = NULL;
	const gchar *yaml =
		"monitors:\n"
		"  DP-1:\n"
		"    vrr: true\n"
		"  DP-2:\n"
		"    vrr: on-demand\n"
		"  DP-3:\n"
		"    vrr: false\n"
		"  DP-4:\n"
		"    scale: 2.0\n";

	config = gowl_config_new();
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	mc = gowl_config_get_monitor_config(config, "DP-1");
	g_assert_nonnull(mc);
	g_assert_cmpint(mc->vrr, ==, 1);
	mc = gowl_config_get_monitor_config(config, "DP-2");
	g_assert_cmpint(mc->vrr, ==, 2);
	mc = gowl_config_get_monitor_config(config, "DP-3");
	g_assert_cmpint(mc->vrr, ==, 0);
	/* Unset stays unset: the compositor must not touch adaptive sync
	 * on an output the file says nothing about. */
	mc = gowl_config_get_monitor_config(config, "DP-4");
	g_assert_cmpint(mc->vrr, ==, -1);

	g_object_unref(config);
}

static void
test_config_idle_power_tearing_activation(void)
{
	GowlConfig *config;
	GError *err = NULL;
	gchar *yaml_out;
	const gchar *yaml =
		"idle-timeout: 120\n"
		"dpms-timeout: 600\n"
		"allow-tearing: true\n"
		"focus-on-activate: urgent\n";

	config = gowl_config_new();
	/* Defaults: idle after five minutes, never blank, never tear,
	 * the activation behaviour gowl always had. */
	g_assert_cmpint(gowl_config_get_idle_timeout(config), ==, 300);
	g_assert_cmpint(gowl_config_get_dpms_timeout(config), ==, 0);
	g_assert_false(gowl_config_get_allow_tearing(config));
	g_assert_cmpstr(gowl_config_get_focus_on_activate(config), ==, "smart");

	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	g_assert_cmpint(gowl_config_get_idle_timeout(config), ==, 120);
	g_assert_cmpint(gowl_config_get_dpms_timeout(config), ==, 600);
	g_assert_true(gowl_config_get_allow_tearing(config));
	g_assert_cmpstr(gowl_config_get_focus_on_activate(config), ==, "urgent");

	/* Round-trips through the generated YAML. */
	yaml_out = gowl_config_generate_yaml(config);
	g_assert_nonnull(strstr(yaml_out, "idle-timeout: 120"));
	g_assert_nonnull(strstr(yaml_out, "dpms-timeout: 600"));
	g_assert_nonnull(strstr(yaml_out, "allow-tearing: true"));
	g_assert_nonnull(strstr(yaml_out, "focus-on-activate: \"urgent\""));
	g_free(yaml_out);

	/* Reset takes them back. */
	gowl_config_reset_values_to_defaults(config);
	g_assert_cmpint(gowl_config_get_idle_timeout(config), ==, 300);
	g_assert_cmpstr(gowl_config_get_focus_on_activate(config), ==, "smart");

	g_object_unref(config);
}

/* The bind for a keysym in a mode (NULL = the default mode). */
static GowlKeybindEntry *
find_bind(GArray *kbs, guint keysym, const gchar *mode)
{
	guint i;

	for (i = 0; i < kbs->len; i++) {
		GowlKeybindEntry *kb = &g_array_index(kbs, GowlKeybindEntry, i);

		if (kb->keysym == keysym && g_strcmp0(kb->mode, mode) == 0)
			return kb;
	}
	return NULL;
}

static void
test_config_modes_and_flags(void)
{
	GowlConfig *config;
	GArray *kbs;
	GowlKeybindEntry *kb;
	GError *err = NULL;
	gchar *out;
	const gchar *yaml =
		"keybinds:\n"
		"  \"XF86AudioMute\": { action: spawn, arg: \"mute\", locked: true, repeat: false }\n"
		"  \"Super+r\": { action: mode, arg: resize }\n"
		"  \"Super+x\": { action: zoom, release: true }\n"
		"modes:\n"
		"  resize:\n"
		"    \"h\": { action: set-mfact, arg: \"-0.05\" }\n"
		"    \"Escape\": { action: mode, arg: default }\n";

	config = gowl_config_new();
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	kbs = gowl_config_get_keybinds(config);
	g_assert_cmpuint(kbs->len, ==, 5);

	kb = find_bind(kbs, XKB_KEY_XF86AudioMute, NULL);
	g_assert_nonnull(kb);
	g_assert_cmpuint(kb->flags, ==,
	                 GOWL_KEYBIND_FLAG_LOCKED | GOWL_KEYBIND_FLAG_NO_REPEAT);
	kb = find_bind(kbs, XKB_KEY_r, NULL);
	g_assert_nonnull(kb);
	g_assert_cmpint(kb->action, ==, GOWL_ACTION_MODE);
	g_assert_cmpstr(kb->arg, ==, "resize");
	kb = find_bind(kbs, XKB_KEY_x, NULL);
	g_assert_nonnull(kb);
	g_assert_cmpuint(kb->flags, ==, GOWL_KEYBIND_FLAG_RELEASE);
	/* The mode's binds carry the mode; h alone is not a default bind. */
	g_assert_null(find_bind(kbs, XKB_KEY_h, NULL));
	kb = find_bind(kbs, XKB_KEY_h, "resize");
	g_assert_nonnull(kb);
	g_assert_cmpint(kb->action, ==, GOWL_ACTION_SET_MFACT);
	kb = find_bind(kbs, XKB_KEY_Escape, "resize");
	g_assert_nonnull(kb);
	g_assert_cmpint(kb->action, ==, GOWL_ACTION_MODE);

	/* "default" is stored as no mode at all. */
	gowl_config_add_keybind_ex(config, 0, XKB_KEY_a, GOWL_ACTION_NONE,
	                           NULL, NULL, "default", 0);
	kb = find_bind(kbs, XKB_KEY_a, NULL);
	g_assert_nonnull(kb);
	g_assert_null(kb->mode);

	out = gowl_config_generate_yaml(config);
	g_assert_nonnull(strstr(out, "locked: true"));
	g_assert_nonnull(strstr(out, "repeat: false"));
	g_assert_nonnull(strstr(out, "release: true"));
	g_assert_nonnull(strstr(out, "mode: \"resize\""));
	g_free(out);
	g_object_unref(config);
}

static void
test_config_mousebinds(void)
{
	GowlConfig *config;
	GArray *mbs;
	GowlMousebindEntry *mb;
	GError *err = NULL;
	gchar *out;
	const gchar *yaml =
		"mousebinds:\n"
		"  \"Super+Button1\": { action: toggle-float }\n"
		"  \"Super+WheelUp\": { action: tag-view, arg: \"1\" }\n";

	config = gowl_config_new();
	/* The two grabs gowl always had are in the array from the start. */
	mbs = gowl_config_get_mousebinds(config);
	g_assert_cmpuint(mbs->len, ==, 2);
	mb = &g_array_index(mbs, GowlMousebindEntry, 0);
	g_assert_cmpint(mb->action, ==, GOWL_ACTION_MOVE_WINDOW);
	g_assert_cmpuint(mb->button, ==, 0x110);
	mb = &g_array_index(mbs, GowlMousebindEntry, 1);
	g_assert_cmpint(mb->action, ==, GOWL_ACTION_RESIZE_WINDOW);

	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	/* Super+Button1 was redefined, not duplicated. */
	g_assert_cmpuint(mbs->len, ==, 3);
	mb = &g_array_index(mbs, GowlMousebindEntry, 0);
	g_assert_cmpint(mb->action, ==, GOWL_ACTION_RESIZE_WINDOW);
	mb = &g_array_index(mbs, GowlMousebindEntry, 1);
	g_assert_cmpint(mb->action, ==, GOWL_ACTION_TOGGLE_FLOAT);
	g_assert_cmpuint(mb->button, ==, 0x110);
	mb = &g_array_index(mbs, GowlMousebindEntry, 2);
	g_assert_cmpuint(mb->button, ==, GOWL_BUTTON_WHEEL_UP);
	g_assert_cmpstr(mb->arg, ==, "1");

	g_assert_cmpuint(gowl_config_remove_mousebind(config, GOWL_KEY_MOD_LOGO,
	                                              GOWL_BUTTON_WHEEL_UP), ==, 1);
	g_assert_cmpuint(mbs->len, ==, 2);

	out = gowl_config_generate_yaml(config);
	g_assert_nonnull(strstr(out, "\"Super+Button1\": { action: toggle-float"));
	g_free(out);

	gowl_config_reset_values_to_defaults(config);
	g_assert_cmpuint(mbs->len, ==, 2);
	mb = &g_array_index(mbs, GowlMousebindEntry, 0);
	g_assert_cmpint(mb->action, ==, GOWL_ACTION_MOVE_WINDOW);
	g_object_unref(config);
}

static void
test_config_gestures(void)
{
	GowlConfig *config;
	GArray *gs;
	GowlGestureEntry *ge;
	GError *err = NULL;
	gchar *out;
	const gchar *yaml =
		"gestures:\n"
		"  \"swipe-left-3\": { action: tag-view, arg: \"2\" }\n"
		"  \"pinch-in-4\": { action: ipc-command, arg: expo }\n"
		"  \"swipe-left-3\": { action: tag-view, arg: \"4\" }\n";

	config = gowl_config_new();
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	gs = gowl_config_get_gestures(config);
	/* The repeated key replaced the first, whichever of the parser and
	 * the config did the replacing: two gestures, the swipe with the
	 * later argument. */
	g_assert_cmpuint(gs->len, ==, 2);
	{
		gboolean saw_pinch = FALSE, saw_swipe = FALSE;
		guint i;

		for (i = 0; i < gs->len; i++) {
			ge = &g_array_index(gs, GowlGestureEntry, i);
			if (ge->kind == GOWL_GESTURE_PINCH) {
				g_assert_cmpint(ge->direction, ==, GOWL_GESTURE_IN);
				g_assert_cmpuint(ge->fingers, ==, 4);
				g_assert_cmpstr(ge->arg, ==, "expo");
				saw_pinch = TRUE;
			} else {
				g_assert_cmpint(ge->direction, ==, GOWL_GESTURE_LEFT);
				g_assert_cmpuint(ge->fingers, ==, 3);
				g_assert_cmpstr(ge->arg, ==, "4");
				saw_swipe = TRUE;
			}
		}
		g_assert_true(saw_pinch && saw_swipe);
	}
	/* Adding the same gesture again replaces rather than duplicates. */
	gowl_config_add_gesture(config, GOWL_GESTURE_PINCH, GOWL_GESTURE_IN, 4,
	                        GOWL_ACTION_ZOOM, NULL, NULL);
	g_assert_cmpuint(gs->len, ==, 2);

	out = gowl_config_generate_yaml(config);
	g_assert_nonnull(strstr(out, "\"pinch-in-4\": { action: zoom"));
	g_free(out);
	g_object_unref(config);
}

static void
test_config_input_settings(void)
{
	GowlConfig *config;
	GError *err = NULL;
	gchar *out;
	const gchar *yaml =
		"input:\n"
		"  \"*\":\n"
		"    accel-profile: adaptive\n"
		"  touchpad:\n"
		"    tap: true\n"
		"    natural-scroll: true\n"
		"    accel-speed: 0.3\n"
		"  \"*TrackPoint*\":\n"
		"    accel-profile: flat\n"
		"    accel-speed: -0.2\n";

	config = gowl_config_new();
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	g_assert_cmpuint(gowl_config_get_input_configs(config)->len, ==, 3);

	/* Later blocks refine earlier ones; the class block applies to
	 * every touchpad; the glob to the one device. */
	g_assert_cmpstr(gowl_config_lookup_input_setting(config,
		"Apple Inc. Magic Trackpad", "touchpad", "tap"), ==, "true");
	g_assert_cmpstr(gowl_config_lookup_input_setting(config,
		"Apple Inc. Magic Trackpad", "touchpad", "accel-profile"), ==, "adaptive");
	g_assert_cmpstr(gowl_config_lookup_input_setting(config,
		"TPPS/2 IBM TrackPoint", "pointer", "accel-profile"), ==, "flat");
	g_assert_cmpstr(gowl_config_lookup_input_setting(config,
		"TPPS/2 IBM TrackPoint", "pointer", "accel-speed"), ==, "-0.2");
	g_assert_null(gowl_config_lookup_input_setting(config,
		"TPPS/2 IBM TrackPoint", "pointer", "tap"));
	g_assert_null(gowl_config_lookup_input_setting(config,
		"Logitech USB Mouse", "pointer", "natural-scroll"));
	/* "mouse" in the file means the pointer class. */
	gowl_config_add_input_setting(config, "mouse", "left-handed", "true");
	g_assert_cmpstr(gowl_config_lookup_input_setting(config,
		"Logitech USB Mouse", "pointer", "left-handed"), ==, "true");

	out = gowl_config_generate_yaml(config);
	g_assert_nonnull(strstr(out, "\"*TrackPoint*\":"));
	g_assert_nonnull(strstr(out, "accel-profile: \"flat\""));
	g_free(out);

	gowl_config_clear_input_settings(config);
	g_assert_cmpuint(gowl_config_get_input_configs(config)->len, ==, 0);
	g_object_unref(config);
}

static void
test_config_xkb(void)
{
	GowlConfig *config;
	GError *err = NULL;
	gchar *out;
	const gchar *yaml =
		"xkb-layout: \"us,de\"\n"
		"xkb-variant: \",nodeadkeys\"\n"
		"xkb-options: \"grp:alt_shift_toggle,caps:escape\"\n";

	config = gowl_config_new();
	/* Unset means "the environment / the default", not "". */
	g_assert_null(gowl_config_get_xkb_layout(config));
	g_assert_null(gowl_config_get_xkb_options(config));

	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	g_assert_cmpstr(gowl_config_get_xkb_layout(config), ==, "us,de");
	g_assert_cmpstr(gowl_config_get_xkb_variant(config), ==, ",nodeadkeys");
	g_assert_cmpstr(gowl_config_get_xkb_options(config), ==,
	                "grp:alt_shift_toggle,caps:escape");
	g_assert_null(gowl_config_get_xkb_model(config));

	out = gowl_config_generate_yaml(config);
	g_assert_nonnull(strstr(out, "xkb-layout: \"us,de\""));
	g_assert_null(strstr(out, "xkb-model:"));
	g_free(out);

	gowl_config_reset_values_to_defaults(config);
	g_assert_null(gowl_config_get_xkb_layout(config));
	g_object_unref(config);
}

static void expect_warning(const char *substring);
static const char *expected_warning;

static void
test_config_animation_curve_close(void)
{
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;

	g_assert_cmpstr(gowl_config_get_animation_curve_close(config), ==,
	                "almost-linear");
	g_assert_true(load_yaml_from_string(config,
		"animation-curve-close: \"ease-out-expo\"\n", &err));
	g_assert_no_error(err);
	g_assert_cmpstr(gowl_config_get_animation_curve_close(config), ==,
	                "ease-out-expo");
	g_assert_cmpuint(gowl_config_get_problem_count(config), ==, 0);
	g_object_unref(config);
}

static void
test_config_rule_vocabulary(void)
{
	GowlConfig *config;
	GowlRuleEntry *r;
	GError *err = NULL;
	gchar *out;
	const gchar *yaml =
		"rules:\n"
		"  - app-id: \"mpv\"\n"
		"    initial-title: \"*.mkv*\"\n"
		"    xwayland: false\n"
		"    pid: 4242\n"
		"    no-focus: true\n"
		"    fullscreen: true\n"
		"    opacity: 0.85\n"
		"    no-blur: true\n"
		"    no-shadow: true\n"
		"    no-anim: true\n"
		"    idle-inhibit: true\n"
		"    sticky: true\n"
		"    is-floating: true\n"
		"    is-fullscreen: false\n"
		"    on-tag: 3\n"
		"    focus: true\n"
		"    width-pct: \"60%\"\n"
		"    height-pct: 0.5\n"
		"  - app-id: \"steam\"\n"
		"    opacity: 7\n";

	config = gowl_config_new();
	/* The second rule's opacity is out of range and warns. */
	expect_warning("gowl_config: rule opacity");
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	expected_warning = NULL;
	g_assert_cmpuint(gowl_config_get_rules(config)->len, ==, 2);

	r = g_ptr_array_index(gowl_config_get_rules(config), 0);
	g_assert_cmpstr(r->initial_title, ==, "*.mkv*");
	g_assert_cmpint(r->xwayland, ==, 0);
	g_assert_cmpint(r->pid, ==, 4242);
	g_assert_true(r->no_focus);
	g_assert_true(r->fullscreen);
	g_assert_cmpfloat_with_epsilon(r->opacity, 0.85, 0.001);
	g_assert_true(r->no_blur && r->no_shadow && r->no_anim
	              && r->idle_inhibit && r->sticky);
	/* State matchers are tri-state, so "false" is a real value and
	 * not the same as absent. */
	g_assert_cmpint(r->match_floating, ==, 1);
	g_assert_cmpint(r->match_fullscreen, ==, 0);
	g_assert_cmpint(r->on_tag, ==, 3);
	g_assert_true(r->focus);
	/* A percentage and a fraction are the same number. */
	g_assert_cmpfloat_with_epsilon(r->width_pct, 0.6, 0.001);
	g_assert_cmpfloat_with_epsilon(r->height_pct, 0.5, 0.001);

	/* Unset matchers stay "any"; an opacity out of range is a
	 * problem, reported and ignored. */
	r = g_ptr_array_index(gowl_config_get_rules(config), 1);
	g_assert_cmpint(r->xwayland, ==, -1);
	g_assert_cmpint(r->pid, ==, 0);
	g_assert_cmpfloat(r->opacity, ==, 0.0);
	g_assert_cmpint(r->match_floating, ==, -1);
	g_assert_cmpint(r->match_fullscreen, ==, -1);
	g_assert_cmpint(r->on_tag, ==, 0);
	g_assert_cmpfloat(r->width_pct, ==, 0.0);
	g_assert_cmpuint(gowl_config_get_problem_count(config), ==, 1);

	out = gowl_config_generate_yaml(config);
	g_assert_nonnull(strstr(out, "initial-title: \"*.mkv*\""));
	g_assert_nonnull(strstr(out, "xwayland: false"));
	g_assert_nonnull(strstr(out, "opacity: 0.85"));
	g_assert_nonnull(strstr(out, "idle-inhibit: true"));
	g_assert_nonnull(strstr(out, "is-floating: true"));
	g_assert_nonnull(strstr(out, "is-fullscreen: false"));
	g_assert_nonnull(strstr(out, "on-tag: 3"));
	g_assert_nonnull(strstr(out, "focus: true"));
	g_assert_nonnull(strstr(out, "width-pct: 0.600"));
	g_free(out);
	g_object_unref(config);
}

static void
test_config_unknown_keys_are_counted(void)
{
	GowlConfig *config;
	GError *err = NULL;
	const gchar *yaml =
		"boarder-width: 3\n"          /* top level, near a known key */
		"sloppyfocus: true\n"
		"keybinds:\n"
		"  \"Super+x\": { action: zoom, dsec: \"typo\" }\n"
		"monitors:\n"
		"  DP-1:\n"
		"    scael: 2.0\n"
		"input:\n"
		"  touchpad:\n"
		"    natural-scrolling: true\n"
		"rules:\n"
		"  - app-id: x\n"
		"    sticky: true\n"
		"    flaoting: true\n";

	config = gowl_config_new();
	g_assert_cmpuint(gowl_config_get_problem_count(config), ==, 0);
	/* Every unknown key warns; swallow them all for this load. */
	expect_warning("unknown key");
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	expected_warning = NULL;
	/* One per section: config, keybinds, monitors, input, rules.  The
	 * known keys around them did not count. */
	g_assert_cmpuint(gowl_config_get_problem_count(config), ==, 5);
	g_assert_true(gowl_config_get_sloppyfocus(config));

	/* A clean load resets the count. */
	g_assert_true(load_yaml_from_string(config, "sloppyfocus: false\n", &err));
	g_assert_cmpuint(gowl_config_get_problem_count(config), ==, 0);
	g_object_unref(config);
}

/*
 * The mistakes --check-config and a reload's reply used to miss: each
 * only warned (or, for an out-of-range number, logged a GLib CRITICAL
 * from g_object_set), so a config holding all of these said "config
 * ok".  Every one is now a counted problem, and none takes effect.  An
 * unknown action in `keybinds:' was also bound as `none', which the
 * dispatcher treats as handled: the chord reached no application.
 */
static void
test_config_mistakes_are_counted(void)
{
	GowlConfig *config;
	GError *err = NULL;
	const GowlMonitorConfig *mc;
	GArray *binds;
	guint i;
	const gchar *yaml =
		"tag-count: 99\n"                     /* 1: out of range */
		"mfact: 2.0\n"                        /* 2: out of range */
		"window-backdrop: frosted\n"          /* 3: unknown style */
		"magnifier-step: nan\n"               /* 4: not finite */
		"scroll-column-width: inf\n"          /* 5: not finite */
		"keybinds:\n"
		"  \"Super+Retrun\": { action: zoom }\n"       /* 6 */
		"  \"Ctrl+c\": { action: kill_clinet }\n"      /* 7 */
		"  \"Super+y\": { arg: \"x\" }\n"              /* 8 */
		"mousebinds:\n"
		"  \"Super+Buton1\": { action: zoom }\n"       /* 9 */
		"gestures:\n"
		"  \"swipe-sideways-3\": { action: zoom }\n"   /* 10 */
		"monitors:\n"
		"  DP-1:\n"
		"    transform: sideways\n"                /* 11 */
		"    x: 2147480000\n"                      /* 12 */
		"    scale: 0.001\n"                       /* 13 */
		"    refresh: nan\n";                      /* 14: read as 0 */

	GLogLevelFlags fatal;

	config = gowl_config_new();
	/* Every one of them warns, some from the key parsers themselves
	 * ("gowl_mousebind_parse: ..."): let the warnings through, as
	 * test_tag_wallpapers_bad_keys does.  A CRITICAL stays fatal --
	 * the old g_object_set() of an out-of-range number was one. */
	fatal = g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL);
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	g_log_set_always_fatal(fatal);

	g_assert_cmpuint(gowl_config_get_problem_count(config), ==, 14);

	/* Refused values left the defaults alone. */
	g_assert_cmpint(gowl_config_get_tag_count(config), ==, 9);
	g_assert_cmpfloat(gowl_config_get_mfact(config), <=, 0.95);
	g_assert_true(isfinite(gowl_config_get_magnifier_step(config)));
	g_assert_true(isfinite(gowl_config_get_scroll_column_width(config)));

	/* Text that is no number, and YAML's own spelling of NaN, count too;
	 * a zero, however it is written, does not. */
	fatal = g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL);
	{
		g_autoptr(GowlConfig) numbers = gowl_config_new();

		g_assert_true(load_yaml_from_string(numbers,
			"magnifier-step: fast\n"
			"scroll-column-width: .nan\n", &err));
		g_assert_cmpuint(gowl_config_get_problem_count(numbers), ==, 2);
		g_assert_true(load_yaml_from_string(numbers,
			"magnifier-step: 0\n"
			"shadow-opacity: 0.0\n"
			"scroll-column-width: 0e0\n", &err));
		g_assert_cmpuint(gowl_config_get_problem_count(numbers), ==, 0);
	}
	g_log_set_always_fatal(fatal);

	/* The unknown action is not bound at all. */
	binds = gowl_config_get_keybinds(config);
	for (i = 0; binds != NULL && i < binds->len; i++) {
		GowlKeybindEntry *kb = &g_array_index(binds, GowlKeybindEntry, i);

		g_assert_false(kb->keysym == XKB_KEY_c
		               && kb->modifiers == GOWL_KEY_MOD_CTRL);
	}

	mc = gowl_config_get_monitor_config(config, "DP-1");
	g_assert_nonnull(mc);
	g_assert_cmpint(mc->transform, ==, -1);
	g_assert_cmpint(mc->x, ==, G_MININT);
	g_assert_cmpfloat(mc->scale, ==, 0.0);
	g_assert_true(isfinite(mc->refresh));
	g_object_unref(config);
}

/* force-seat-keyboard: off unless asked for, a known key, and settable
 * from YAML and from code (the compositor's side of it is
 * test-seat-keyboard.c). */
static void
test_config_force_seat_keyboard(void)
{
	GowlConfig *config;
	GError *err = NULL;

	config = gowl_config_new();
	g_assert_false(gowl_config_get_force_seat_keyboard(config));

	g_assert_true(load_yaml_from_string(config,
		"force-seat-keyboard: true\n", &err));
	g_assert_no_error(err);
	/* a known key: nothing to report */
	g_assert_cmpuint(gowl_config_get_problem_count(config), ==, 0);
	g_assert_true(gowl_config_get_force_seat_keyboard(config));

	g_assert_true(load_yaml_from_string(config,
		"force-seat-keyboard: false\n", &err));
	g_assert_no_error(err);
	g_assert_false(gowl_config_get_force_seat_keyboard(config));

	gowl_config_set_force_seat_keyboard(config, TRUE);
	g_assert_true(gowl_config_get_force_seat_keyboard(config));
	g_object_unref(config);
}

static void
test_config_monitors_transform_string(void)
{
	GowlConfig *config;
	const GowlMonitorConfig *mc;
	GError *err = NULL;
	gboolean ok;
	const gchar *yaml =
		"monitors:\n"
		"  eDP-1:\n"
		"    transform: flipped-180\n"
		"  HDMI-A-1:\n"
		"    transform: normal\n"
		"  DP-2:\n"
		"    transform: 270\n";

	config = gowl_config_new();
	ok = load_yaml_from_string(config, yaml, &err);
	g_assert_no_error(err);
	g_assert_true(ok);

	mc = gowl_config_get_monitor_config(config, "eDP-1");
	g_assert_nonnull(mc);
	g_assert_cmpint(mc->transform, ==, 6);

	mc = gowl_config_get_monitor_config(config, "HDMI-A-1");
	g_assert_nonnull(mc);
	g_assert_cmpint(mc->transform, ==, 0);

	/* "270" is the canonical *name* for transform 3, not the
	 * angle.  Our parser tries int first, so this string-parses
	 * as 270 (out of range) and falls back to the name table. */
	mc = gowl_config_get_monitor_config(config, "DP-2");
	g_assert_nonnull(mc);
	g_assert_cmpint(mc->transform, ==, 3);

	g_object_unref(config);
}

/* Custom writer that drops the parser's expected warning to the
 * floor.  With G_LOG_USE_STRUCTURED set (gowl's default), the test
 * framework's expect_message/fatal-handler hooks are bypassed --
 * structured logs route through the writer instead.  Returning
 * G_LOG_WRITER_HANDLED prevents both the default print and the
 * implicit abort that GTest installs on G_LOG_LEVEL_WARNING. */
/*
 * The build defines G_LOG_USE_STRUCTURED, so warnings go through the
 * writer rather than the legacy handler -- which means
 * g_test_expect_message() never sees them, and GTest's default abort on
 * G_LOG_LEVEL_WARNING fires instead.  Swallowing the one warning a test
 * expects is the only interception point.
 */
static const char *expected_warning = NULL;
static gboolean saw_expected_warning = FALSE;

static GLogWriterOutput expect_warning_writer(GLogLevelFlags, const GLogField *,
                                               gsize, gpointer);

/*
 * g_log_set_writer_func() may be called only ONCE per process, so the
 * writer is installed on first use and left in place.  It is
 * transparent while expected_warning is NULL, falling through to the
 * default, so a test that wants no interception simply clears it.
 */
static void
expect_warning(const char *substring)
{
	static gboolean installed = FALSE;

	if (!installed) {
		g_log_set_writer_func(expect_warning_writer, NULL, NULL);
		installed = TRUE;
	}
	expected_warning = substring;
	saw_expected_warning = FALSE;
}

static GLogWriterOutput
expect_warning_writer(GLogLevelFlags    log_level,
                       const GLogField  *fields,
                       gsize             n_fields,
                       gpointer          user_data)
{
	gsize i;
	(void)user_data;

	if (log_level & G_LOG_LEVEL_WARNING) {
		for (i = 0; i < n_fields; i++) {
			if (g_strcmp0(fields[i].key, "MESSAGE") == 0
			    && fields[i].value != NULL
			    && expected_warning != NULL
			    && strstr((const char *)fields[i].value,
			              expected_warning) != NULL) {
				saw_expected_warning = TRUE;
				return G_LOG_WRITER_HANDLED;
			}
		}
	}
	return g_log_writer_default(log_level, fields, n_fields, NULL);
}

static void
test_config_monitors_transform_invalid(void)
{
	GowlConfig *config;
	const GowlMonitorConfig *mc;
	GError *err = NULL;
	gboolean ok;
	const gchar *yaml =
		"monitors:\n"
		"  eDP-1:\n"
		"    transform: ninety\n";

	config = gowl_config_new();

	/* Install a structured-log writer that swallows the expected
	 * "invalid transform" warning, then restore the default after.
	 * g_log_set_writer_func can be called multiple times in tests
	 * by passing NULL to revert. */
	expect_warning("invalid transform");

	ok = load_yaml_from_string(config, yaml, &err);
	g_assert_no_error(err);
	g_assert_true(ok);

	mc = gowl_config_get_monitor_config(config, "eDP-1");
	g_assert_nonnull(mc);
	g_assert_cmpint(mc->transform, ==, -1);

	g_object_unref(config);
}

/* --- Keybind descriptions and YAML round-trip --- */

/* Finds a keybind by its 1-based position, or NULL. */
static GowlKeybindEntry *
nth_keybind(GowlConfig *config, guint n)
{
	GArray *binds = gowl_config_get_keybinds(config);

	if (binds == NULL || binds->len <= n)
		return NULL;
	return &g_array_index(binds, GowlKeybindEntry, n);
}

/* A "desc" on a keybind is parsed and stored; its absence is NULL
 * rather than an empty string, so a caller can tell "no description"
 * from "described as nothing". */
static void
test_config_keybind_desc_from_yaml(void)
{
	GowlConfig *config;
	GowlKeybindEntry *kb;
	GError *err = NULL;
	const gchar *yaml =
		"keybinds:\n"
		"  \"Super+Return\":"
		" { action: spawn, arg: \"gst\", desc: \"Terminal\" }\n"
		"  \"Super+Shift+q\": { action: quit }\n";

	config = gowl_config_new();
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	g_assert_cmpuint(gowl_config_get_keybinds(config)->len, ==, 2);

	kb = nth_keybind(config, 0);
	g_assert_nonnull(kb);
	g_assert_cmpstr(kb->arg, ==, "gst");
	g_assert_cmpstr(kb->desc, ==, "Terminal");

	kb = nth_keybind(config, 1);
	g_assert_nonnull(kb);
	g_assert_null(kb->desc);

	g_object_unref(config);
}

/* The XF86 media keysyms resolve and bind with no modifier.  This is
 * what makes the shipped media-key binds work: dispatch compares a
 * cleaned modifier mask, and 0 == 0 matches like any other combo. */
static void
test_config_keybind_media_keys(void)
{
	GowlConfig *config;
	GowlKeybindEntry *kb;
	GError *err = NULL;
	const gchar *yaml =
		"keybinds:\n"
		"  \"XF86AudioRaiseVolume\":"
		" { action: spawn, arg: \"vol up\", desc: \"Volume up\" }\n";

	config = gowl_config_new();
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	kb = nth_keybind(config, 0);
	g_assert_nonnull(kb);
	g_assert_cmpuint(kb->modifiers, ==, 0);
	g_assert_cmpuint(kb->keysym, !=, 0);
	g_assert_cmpstr(kb->desc, ==, "Volume up");

	g_object_unref(config);
}

/* Generated YAML must be loadable again.  The generator used to emit a
 * sequence of "- bind:" items while the parser asked for a mapping, so
 * every keybind vanished on reload -- silently, because a missing
 * mapping member is not an error. */
static void
test_config_keybind_yaml_round_trip(void)
{
	GowlConfig *config;
	GowlConfig *reloaded;
	GowlKeybindEntry *kb;
	GError *err = NULL;
	g_autofree gchar *yaml = NULL;

	config = gowl_config_new();
	gowl_config_add_keybind_full(config, GOWL_KEY_MOD_LOGO,
	                              XKB_KEY_Return, GOWL_ACTION_SPAWN,
	                              "gst", "Terminal");
	gowl_config_add_keybind(config, GOWL_KEY_MOD_LOGO,
	                         XKB_KEY_q, GOWL_ACTION_QUIT, NULL);

	yaml = gowl_config_generate_yaml(config);
	g_assert_nonnull(yaml);

	reloaded = gowl_config_new();
	g_assert_true(load_yaml_from_string(reloaded, yaml, &err));
	g_assert_no_error(err);

	g_assert_cmpuint(gowl_config_get_keybinds(reloaded)->len, ==, 2);

	kb = nth_keybind(reloaded, 0);
	g_assert_nonnull(kb);
	g_assert_cmpint(kb->action, ==, GOWL_ACTION_SPAWN);
	g_assert_cmpstr(kb->arg, ==, "gst");
	g_assert_cmpstr(kb->desc, ==, "Terminal");

	kb = nth_keybind(reloaded, 1);
	g_assert_nonnull(kb);
	g_assert_cmpint(kb->action, ==, GOWL_ACTION_QUIT);
	g_assert_null(kb->desc);

	g_object_unref(reloaded);
	g_object_unref(config);
}

/* A quote or backslash in an arg has to survive the emitted
 * double-quoted scalar.  Unescaped, the closing quote lands early and
 * the document either fails to parse or parses into the wrong values. */
static void
test_config_keybind_yaml_escapes(void)
{
	GowlConfig *config;
	GowlConfig *reloaded;
	GowlKeybindEntry *kb;
	GError *err = NULL;
	g_autofree gchar *yaml = NULL;
	const gchar *tricky = "sh -c \"echo a\\b\"";

	config = gowl_config_new();
	gowl_config_add_keybind_full(config, GOWL_KEY_MOD_LOGO,
	                              XKB_KEY_x, GOWL_ACTION_SPAWN,
	                              tricky, "Quote \"test\"");

	yaml = gowl_config_generate_yaml(config);
	reloaded = gowl_config_new();
	g_assert_true(load_yaml_from_string(reloaded, yaml, &err));
	g_assert_no_error(err);

	kb = nth_keybind(reloaded, 0);
	g_assert_nonnull(kb);
	g_assert_cmpstr(kb->arg, ==, tricky);
	g_assert_cmpstr(kb->desc, ==, "Quote \"test\"");

	g_object_unref(reloaded);
	g_object_unref(config);
}

/* The "custom" action parses from YAML like any other nick.  Standalone
 * gowl has no handler for it, but the config must still carry it so an
 * embedder can act on the bind. */
static void
test_config_keybind_custom_action(void)
{
	GowlConfig *config;
	GowlKeybindEntry *kb;
	GError *err = NULL;
	const gchar *yaml =
		"keybinds:\n"
		"  \"XF86AudioMute\":"
		" { action: custom, arg: \"(cmacs-volume-mute)\" }\n";

	config = gowl_config_new();
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	kb = nth_keybind(config, 0);
	g_assert_nonnull(kb);
	g_assert_cmpint(kb->action, ==, GOWL_ACTION_CUSTOM);
	g_assert_cmpstr(kb->arg, ==, "(cmacs-volume-mute)");

	g_object_unref(config);
}

/* --- rules.d --- */

/* Write FILES (name, content pairs) into a fresh temp dir and return it. */
static gchar *
make_rules_tree(const gchar *main_yaml, const gchar **files)
{
	gchar *dir = g_dir_make_tmp("gowl-rulesd-XXXXXX", NULL);
	g_autofree gchar *rd = g_build_filename(dir, "rules.d", NULL);
	g_autofree gchar *main_path = g_build_filename(dir, "config.yaml", NULL);
	gint i;

	g_mkdir_with_parents(rd, 0700);
	g_file_set_contents(main_path, main_yaml, -1, NULL);

	for (i = 0; files != NULL && files[i] != NULL; i += 2) {
		g_autofree gchar *p = g_build_filename(rd, files[i], NULL);

		g_file_set_contents(p, files[i + 1], -1, NULL);
	}
	return dir;
}

static void
remove_rules_tree(gchar *dir)
{
	g_autofree gchar *rd = g_build_filename(dir, "rules.d", NULL);
	g_autoptr(GDir) d = g_dir_open(rd, 0, NULL);
	const gchar *name;

	if (d != NULL) {
		while ((name = g_dir_read_name(d)) != NULL) {
			g_autofree gchar *p = g_build_filename(rd, name, NULL);
			g_unlink(p);
		}
	}
	{
		g_autofree gchar *m = g_build_filename(dir, "config.yaml", NULL);
		g_unlink(m);
	}
	g_rmdir(rd);
	g_rmdir(dir);
	g_free(dir);
}

/* Fragments add to the main config's rules rather than replacing them. */
static void
test_config_rules_d_merges(void)
{
	const gchar *files[] = {
		"10-steam.yaml", "rules:\n  - app-id: \"steam\"\n    floating: true\n",
		"20-pip.yaml",   "rules:\n  - title: \"Picture-in-Picture\"\n    floating: true\n",
		NULL
	};
	gchar *dir = make_rules_tree(
		"border-width: 3\nrules:\n  - app-id: \"firefox\"\n    tags: 2\n",
		files);
	g_autofree gchar *main_path = g_build_filename(dir, "config.yaml", NULL);
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;

	g_assert_true(gowl_config_load_yaml(config, main_path, &err));
	g_assert_no_error(err);
	g_assert_cmpuint(gowl_config_get_rules(config)->len, ==, 1);

	g_assert_cmpuint(gowl_config_load_rules_d(config, main_path), ==, 2);
	g_assert_cmpuint(gowl_config_get_rules(config)->len, ==, 3);

	/* A fragment carries only rules; it must not reset anything else
	 * back to a default just by being a valid config file. */
	g_assert_cmpint(gowl_config_get_border_width(config), ==, 3);

	g_object_unref(config);
	remove_rules_tree(dir);
}

/*
 * A fragment that does not parse costs itself and nothing else.  These
 * are per-application files a user edits by hand; one typo must not
 * take out the rules that were fine, nor stop the compositor starting.
 */
static void
test_config_rules_d_survives_a_bad_file(void)
{
	const gchar *files[] = {
		"10-good.yaml",   "rules:\n  - app-id: \"steam\"\n    floating: true\n",
		"99-broken.yaml", "rules: [[[ not valid\n",
		NULL
	};
	gchar *dir = make_rules_tree("rules: []\n", files);
	g_autofree gchar *main_path = g_build_filename(dir, "config.yaml", NULL);
	GowlConfig *config = gowl_config_new();

	g_assert_true(gowl_config_load_yaml(config, main_path, NULL));

	/* Only the good one counts, and it did load.  The warning is
	 * swallowed by a writer rather than g_test_expect_message: this
	 * build logs structurally, which that never sees. */
	expect_warning("99-broken");

	g_assert_cmpuint(gowl_config_load_rules_d(config, main_path), ==, 1);

	g_assert_true(saw_expected_warning);
	expected_warning = NULL;
	g_assert_cmpuint(gowl_config_get_rules(config)->len, ==, 1);

	g_object_unref(config);
	remove_rules_tree(dir);
}

/* No rules.d is the normal case and is not an error. */
static void
test_config_rules_d_absent(void)
{
	gchar *dir = make_rules_tree("rules: []\n", NULL);
	g_autofree gchar *main_path = g_build_filename(dir, "config.yaml", NULL);
	GowlConfig *config = gowl_config_new();

	g_assert_true(gowl_config_load_yaml(config, main_path, NULL));
	g_assert_cmpuint(gowl_config_load_rules_d(config, main_path), ==, 0);

	g_object_unref(config);
	remove_rules_tree(dir);
}

static void
test_config_monitors_names_iter(void)
{
	GowlConfig *config;
	GList *names;
	GError *err = NULL;
	const gchar *yaml =
		"monitors:\n"
		"  eDP-1:\n"
		"    transform: 1\n"
		"  HDMI-A-1:\n"
		"    scale: 1.5\n";

	config = gowl_config_new();
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	names = gowl_config_get_monitor_names(config);
	g_assert_cmpuint(g_list_length(names), ==, 2);
	g_list_free(names);

	g_object_unref(config);
}

/*
 * Output profiles.  A profile is a named set of outputs -- connector
 * names or "Make Model [Serial]" descriptions -- and what each gets
 * while all of them are connected.  The parser keeps file order (the
 * first match wins at runtime), a bare output name means "must be
 * present", and the lookup prefers the active profile's entry over
 * the plain monitors: one, with a connector or full description
 * beating "Make Model" beating "*".
 */
static void
test_config_output_profiles(void)
{
	GowlConfig *config;
	GError *err = NULL;
	GList *profiles;
	const GowlOutputProfile *docked;
	const GowlOutputProfile *mobile;
	const GowlMonitorConfig *mc;
	const gchar *yaml =
		"monitors:\n"
		"  eDP-1:\n"
		"    scale: 2.0\n"
		"  '*':\n"
		"    scale: 1.0\n"
		"  Dell Inc. U2720Q:\n"
		"    scale: 1.25\n"
		"profiles:\n"
		"  docked:\n"
		"    eDP-1:\n"
		"      enabled: false\n"
		"    Dell Inc. U2720Q ABC123:\n"
		"      x: 0\n"
		"      y: 0\n"
		"      scale: 1.5\n"
		"  mobile:\n"
		"    eDP-1:\n";

	config = gowl_config_new();
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	g_assert_cmpuint(gowl_config_get_problem_count(config), ==, 0);

	profiles = gowl_config_get_output_profiles(config);
	g_assert_cmpuint(g_list_length(profiles), ==, 2);
	docked = (const GowlOutputProfile *)profiles->data;
	mobile = (const GowlOutputProfile *)profiles->next->data;
	g_assert_cmpstr(docked->name, ==, "docked");
	g_assert_cmpstr(mobile->name, ==, "mobile");
	g_assert_cmpuint(g_hash_table_size(docked->outputs), ==, 2);
	g_assert_cmpuint(g_hash_table_size(mobile->outputs), ==, 1);

	/* Matching: connector, full description, make+model, wildcard;
	 * case does not matter. */
	g_assert_true(gowl_config_output_key_matches("eDP-1", "eDP-1",
	                                             NULL, NULL, NULL));
	g_assert_true(gowl_config_output_key_matches("edp-1", "eDP-1",
	                                             NULL, NULL, NULL));
	g_assert_true(gowl_config_output_key_matches("Dell Inc. U2720Q ABC123",
	                                             "DP-3", "Dell Inc.",
	                                             "U2720Q", "ABC123"));
	g_assert_true(gowl_config_output_key_matches("Dell Inc. U2720Q",
	                                             "DP-3", "Dell Inc.",
	                                             "U2720Q", "ABC123"));
	g_assert_false(gowl_config_output_key_matches("Dell Inc. U2720Q XYZ",
	                                              "DP-3", "Dell Inc.",
	                                              "U2720Q", "ABC123"));
	g_assert_true(gowl_config_output_key_matches("*", "DP-3",
	                                             NULL, NULL, NULL));

	/* Lookup: the active profile's entry first, then monitors:. */
	mc = gowl_config_lookup_monitor_config(config, docked, "eDP-1",
	                                       NULL, NULL, NULL);
	g_assert_nonnull(mc);
	g_assert_cmpint(mc->enabled, ==, 0);
	mc = gowl_config_lookup_monitor_config(config, docked, "DP-3",
	                                       "Dell Inc.", "U2720Q", "ABC123");
	g_assert_nonnull(mc);
	g_assert_cmpfloat(mc->scale, ==, 1.5);
	g_assert_cmpint(mc->x, ==, 0);
	/* Not in the mobile profile: falls back to monitors:, where the
	 * make+model key beats the wildcard. */
	mc = gowl_config_lookup_monitor_config(config, mobile, "DP-3",
	                                       "Dell Inc.", "U2720Q", "ABC123");
	g_assert_nonnull(mc);
	g_assert_cmpfloat(mc->scale, ==, 1.25);
	/* A bare `eDP-1:` in the mobile profile sets nothing, so the
	 * monitors: entry applies through it. */
	mc = gowl_config_lookup_monitor_config(config, mobile, "eDP-1",
	                                       NULL, NULL, NULL);
	g_assert_nonnull(mc);
	g_assert_cmpfloat(mc->scale, ==, 0.0);
	/* No profile: connector wins, then the wildcard. */
	mc = gowl_config_lookup_monitor_config(config, NULL, "eDP-1",
	                                       NULL, NULL, NULL);
	g_assert_cmpfloat(mc->scale, ==, 2.0);
	mc = gowl_config_lookup_monitor_config(config, NULL, "HDMI-A-1",
	                                       "Acme", "X1", NULL);
	g_assert_cmpfloat(mc->scale, ==, 1.0);

	g_object_unref(config);
}

/*
 * A rule built in code, the way an embedder builds one.  Two fields of
 * GowlRuleEntry do not mean "unset" when zero: monitor 0 is a real
 * output and xwayland 0 is a real value meaning "native Wayland only".
 * A caller that only memsets therefore gets a rule pinned to the first
 * output that silently refuses to match X11 windows, which is what
 * cmacs's `gowl-add-rule-entry' did.  gowl_rule_entry_init is the
 * prepared starting point.
 */
static void
test_config_rule_entry_init(void)
{
	GowlConfig *config = gowl_config_new();
	GowlRuleEntry entry;
	GPtrArray *rules;
	const GowlRuleEntry *stored;

	gowl_rule_entry_init(&entry);
	g_assert_cmpint(entry.monitor, ==, -1);
	g_assert_cmpint(entry.xwayland, ==, -1);
	g_assert_true(entry.center);
	g_assert_cmpint(entry.pid, ==, 0);

	/* The defaults survive into the stored rule. */
	entry.app_id = (gchar *)"foot";
	gowl_config_add_rule_entry(config, &entry);
	rules = gowl_config_get_rules(config);
	g_assert_cmpuint(rules->len, ==, 1);
	stored = (const GowlRuleEntry *)g_ptr_array_index(rules, 0);
	g_assert_cmpstr(stored->app_id, ==, "foot");
	g_assert_cmpint(stored->monitor, ==, -1);
	g_assert_cmpint(stored->xwayland, ==, -1);
	g_object_unref(config);
}

/*
 * Profiles and monitor entries built from code rather than from YAML.
 * This is the path `cmacs --gowl' takes: it loads no config file, so
 * without these setters an embedded session could not use profiles at
 * all.  Adding a profile twice refines it rather than duplicating it,
 * and order is the order they were added, since first match wins.
 */
static void
test_config_output_profiles_from_code(void)
{
	GowlConfig *config = gowl_config_new();
	GowlOutputProfile *docked;
	GowlOutputProfile *mobile;
	GowlMonitorConfig mc;
	const GowlMonitorConfig *got;
	GList *profiles;

	/* A monitors: entry, as YAML would have made. */
	gowl_monitor_config_init(&mc);
	mc.scale = 2.0;
	gowl_config_set_monitor_config(config, "eDP-1", &mc);
	got = gowl_config_lookup_monitor_config(config, NULL, "eDP-1",
	                                        NULL, NULL, NULL);
	g_assert_nonnull(got);
	g_assert_cmpfloat(got->scale, ==, 2.0);
	/* The sentinels survived the copy: nothing else was "set". */
	g_assert_cmpint(got->x, ==, G_MININT);
	g_assert_cmpint(got->enabled, ==, -1);
	g_assert_cmpint(got->transform, ==, -1);

	docked = gowl_config_add_output_profile(config, "docked");
	gowl_output_profile_set_output(docked, "eDP-1", NULL);
	gowl_monitor_config_init(&mc);
	mc.x = 0;
	mc.y = 0;
	mc.scale = 1.5;
	gowl_output_profile_set_output(docked, "Dell Inc. U2720Q", &mc);
	mobile = gowl_config_add_output_profile(config, "mobile");
	gowl_output_profile_set_output(mobile, "eDP-1", NULL);

	/* Same name again: the same profile, refined. */
	g_assert_true(gowl_config_add_output_profile(config, "docked") == docked);
	profiles = gowl_config_get_output_profiles(config);
	g_assert_cmpuint(g_list_length(profiles), ==, 2);
	g_assert_cmpstr(((GowlOutputProfile *)profiles->data)->name, ==, "docked");
	g_assert_cmpuint(g_hash_table_size(docked->outputs), ==, 2);

	/* The profile's entry wins; an output it names without settings
	 * falls back to monitors:. */
	got = gowl_config_lookup_monitor_config(config, docked, "DP-3",
	                                        "Dell Inc.", "U2720Q", "X1");
	g_assert_nonnull(got);
	g_assert_cmpfloat(got->scale, ==, 1.5);
	got = gowl_config_lookup_monitor_config(config, docked, "eDP-1",
	                                        NULL, NULL, NULL);
	g_assert_nonnull(got);
	g_assert_cmpfloat(got->scale, ==, 0.0);

	g_assert_true(gowl_config_remove_output_profile(config, "docked"));
	g_assert_false(gowl_config_remove_output_profile(config, "docked"));
	g_assert_cmpuint(g_list_length(gowl_config_get_output_profiles(config)),
	                 ==, 1);

	/* Removing the monitors: entry leaves the lookup with nothing. */
	gowl_config_set_monitor_config(config, "eDP-1", NULL);
	g_assert_null(gowl_config_lookup_monitor_config(config, NULL, "eDP-1",
	                                                NULL, NULL, NULL));

	g_object_unref(config);
}

/*
 * The cube's settings, which live in GowlConfig alongside the animation
 * keys because a gowl module has no config schema of its own.
 *
 * Two things are worth a test here rather than trust.  The defaults are
 * a contract with the documentation and with cmacs, which ships no cube
 * configuration at all and so gets exactly these.  And the clamping is
 * what stands between a fat-fingered YAML file and a compositor drawing
 * a two-sided solid or turning the camera inside out --- these are hand-
 * edited files, and a value out of range must bend rather than break.
 */
static void
test_config_cube_defaults(void)
{
	GowlConfig *config = gowl_config_new();

	g_assert_true(gowl_config_get_cube(config));
	g_assert_cmpint(gowl_config_get_cube_duration(config), ==, 520);
	g_assert_cmpint(gowl_config_get_cube_step_duration(config), ==, 150);
	g_assert_cmpstr(gowl_config_get_cube_curve(config), ==,
	                "ease-in-out-cubic");
	g_assert_cmpint(gowl_config_get_cube_faces(config), ==, 4);
	g_assert_cmpfloat(gowl_config_get_cube_zoom(config), ==, 1.45);
	g_assert_cmpfloat(gowl_config_get_cube_pitch(config), ==, 14.0);
	g_assert_cmpfloat(gowl_config_get_cube_shading(config), ==, 0.78);
	g_assert_cmpfloat(gowl_config_get_cube_reflection(config), ==, 0.32);
	g_assert_cmpfloat(gowl_config_get_cube_motion_blur(config), ==, 0.35);
	g_assert_true(gowl_config_get_cube_caps(config));
	g_assert_false(gowl_config_get_cube_all_monitors(config));
	g_assert_cmpstr(gowl_config_get_cube_backdrop_color(config), ==,
	                "#12141f");

	/* The tag transition: the cube unless told otherwise. */
	g_assert_cmpstr(gowl_config_get_tag_transition(config), ==, "cube");
	g_assert_cmpint(gowl_config_get_tag_transition_duration(config), ==, 460);
	g_assert_cmpstr(gowl_config_get_tag_transition_curve(config), ==,
	                "ease-in-out-cubic");
	g_assert_false(gowl_config_get_tag_transition_all_monitors(config));

	g_object_unref(config);
}

static void
test_config_tag_transition_yaml(void)
{
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;
	const gchar *yaml =
		"tag-transition: PageCurl\n"
		"tag-transition-duration: 700\n"
		"tag-transition-curve: \"ease-out-expo\"\n"
		"tag-transition-all-monitors: true\n";

	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	/* Names are kept lower case: "random", "none", a module's. */
	g_assert_cmpstr(gowl_config_get_tag_transition(config), ==, "pagecurl");
	g_assert_cmpint(gowl_config_get_tag_transition_duration(config), ==, 700);
	g_assert_cmpstr(gowl_config_get_tag_transition_curve(config), ==,
	                "ease-out-expo");
	g_assert_true(gowl_config_get_tag_transition_all_monitors(config));

	/* A negative duration is refused, not run backwards in time. */
	g_assert_true(load_yaml_from_string(config,
		"tag-transition-duration: -5\n", &err));
	g_assert_cmpint(gowl_config_get_tag_transition_duration(config), ==, 700);
	g_object_unref(config);
}

static void
test_config_cube_yaml(void)
{
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;
	const gchar *yaml =
		"cube: false\n"
		"cube-duration: 300\n"
		"cube-step-duration: 90\n"
		"cube-curve: \"ease-out-quint\"\n"
		"cube-faces: 6\n"
		"cube-zoom: 2.0\n"
		"cube-pitch: -5\n"
		"cube-shading: 0.5\n"
		"cube-reflection: 0.0\n"
		"cube-motion-blur: 1.0\n"
		"cube-caps: false\n"
		"cube-all-monitors: true\n"
		"cube-backdrop-color: \"#101020\"\n";

	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	g_assert_false(gowl_config_get_cube(config));
	g_assert_cmpint(gowl_config_get_cube_duration(config), ==, 300);
	g_assert_cmpint(gowl_config_get_cube_step_duration(config), ==, 90);
	g_assert_cmpstr(gowl_config_get_cube_curve(config), ==, "ease-out-quint");
	g_assert_cmpint(gowl_config_get_cube_faces(config), ==, 6);
	g_assert_cmpfloat(gowl_config_get_cube_zoom(config), ==, 2.0);
	g_assert_cmpfloat(gowl_config_get_cube_pitch(config), ==, -5.0);
	g_assert_cmpfloat(gowl_config_get_cube_shading(config), ==, 0.5);
	g_assert_cmpfloat(gowl_config_get_cube_reflection(config), ==, 0.0);
	g_assert_cmpfloat(gowl_config_get_cube_motion_blur(config), ==, 1.0);
	g_assert_false(gowl_config_get_cube_caps(config));
	g_assert_true(gowl_config_get_cube_all_monitors(config));
	g_assert_cmpstr(gowl_config_get_cube_backdrop_color(config), ==,
	                "#101020");

	g_object_unref(config);
}

static void
test_config_cube_clamps_nonsense(void)
{
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;
	const gchar *yaml =
		"cube-faces: 1\n"
		"cube-zoom: 99\n"
		"cube-pitch: 400\n"
		"cube-shading: 5\n"
		"cube-reflection: -3\n"
		"cube-motion-blur: 12\n";

	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	/* Fewer than three sides is not a solid; more than a dozen and the
	 * sides are too narrow to read on the way past. */
	g_assert_cmpint(gowl_config_get_cube_faces(config), ==, 3);
	g_assert_cmpfloat(gowl_config_get_cube_zoom(config), ==, 3.0);
	g_assert_cmpfloat(gowl_config_get_cube_pitch(config), ==, 30.0);
	g_assert_cmpfloat(gowl_config_get_cube_shading(config), ==, 1.0);
	g_assert_cmpfloat(gowl_config_get_cube_reflection(config), ==, 0.0);
	g_assert_cmpfloat(gowl_config_get_cube_motion_blur(config), ==, 1.0);

	g_object_unref(config);
}

/*
 * A negative duration would run the rotation backwards through time, and
 * unlike the ratios above there is no sensible nearest value to bend it
 * to --- so those two keys reject instead of clamping, leaving whatever
 * was configured before.
 */
static void
test_config_cube_rejects_negative_durations(void)
{
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;
	const gchar *yaml =
		"cube-duration: -100\n"
		"cube-step-duration: -1\n";

	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	g_assert_cmpint(gowl_config_get_cube_duration(config), ==, 520);
	g_assert_cmpint(gowl_config_get_cube_step_duration(config), ==, 150);

	g_object_unref(config);
}

/* An unknown curve name is a typo, and easing falls back rather than
 * refusing --- but the config must keep the string, so `gowl --debug'
 * shows what was actually asked for. */
static void
test_config_cube_keeps_an_unknown_curve(void)
{
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;

	g_assert_true(load_yaml_from_string(config, "cube-curve: \"wobble\"\n",
	                                    &err));
	g_assert_no_error(err);
	g_assert_cmpstr(gowl_config_get_cube_curve(config), ==, "wobble");

	g_object_unref(config);
}

/*
 * The new effect modules' settings.
 *
 * Defaults are a contract with the documentation and with cmacs, which
 * ships none of these and therefore gets exactly what is here.  The
 * clamps are what stands between a hand-edited YAML file and a
 * compositor that magnifies four hundred times or blurs with zero
 * passes.
 */
static void
test_config_effect_defaults(void)
{
	GowlConfig *config = gowl_config_new();

	g_assert_true(gowl_config_get_cube_gesture(config));

	g_assert_true(gowl_config_get_magnifier(config));
	g_assert_cmpfloat(gowl_config_get_magnifier_max(config), ==, 8.0);
	g_assert_cmpfloat(gowl_config_get_magnifier_step(config), ==, 1.25);
	g_assert_cmpint(gowl_config_get_magnifier_smoothing(config), ==, 120);
	g_assert_true(gowl_config_get_magnifier_follow_cursor(config));
	g_assert_true(gowl_config_get_magnifier_smooth(config));
	g_assert_cmpstr(gowl_config_get_magnifier_modifier(config), ==, "Super");

	g_assert_true(gowl_config_get_expo(config));
	g_assert_cmpint(gowl_config_get_expo_duration(config), ==, 340);
	g_assert_cmpstr(gowl_config_get_expo_curve(config), ==, "ease-out-expo");
	g_assert_cmpint(gowl_config_get_expo_tags(config), ==, 9);
	g_assert_cmpint(gowl_config_get_expo_columns(config), ==, 0);
	g_assert_false(gowl_config_get_expo_hide_empty(config));

	g_assert_true(gowl_config_get_switcher(config));
	g_assert_cmpint(gowl_config_get_switcher_duration(config), ==, 220);
	g_assert_cmpfloat(gowl_config_get_switcher_scale(config), ==, 0.52);
	g_assert_cmpfloat(gowl_config_get_switcher_angle(config), ==, 52.0);
	g_assert_false(gowl_config_get_switcher_all_tags(config));

	g_assert_true(gowl_config_get_blur(config));
	g_assert_cmpint(gowl_config_get_blur_downscale(config), ==, 4);
	g_assert_cmpint(gowl_config_get_blur_passes(config), ==, 3);
	g_assert_true(gowl_config_get_shadow(config));
	g_assert_cmpint(gowl_config_get_shadow_radius(config), ==, 28);
	g_assert_cmpfloat(gowl_config_get_shadow_opacity(config), ==, 0.42);
	g_assert_cmpstr(gowl_config_get_shadow_color(config), ==, "#000000");

	g_assert_cmpint(gowl_config_get_wallpaper_fade(config), ==, 320);
	g_assert_false(gowl_config_has_tag_wallpapers(config));

	g_object_unref(config);
}

static void
test_config_effect_clamps(void)
{
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;
	const gchar *yaml =
		"magnifier-max: 500\n"
		"magnifier-step: 100\n"
		"expo-tags: 99\n"
		"expo-gap: 9\n"
		"expo-dim: -1\n"
		"switcher-scale: 0.01\n"
		"switcher-angle: 999\n"
		"blur-downscale: 99\n"
		"blur-passes: 0\n"
		"shadow-radius: 9999\n"
		"shadow-opacity: 4\n";

	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	g_assert_cmpfloat(gowl_config_get_magnifier_max(config), ==, 32.0);
	g_assert_cmpfloat(gowl_config_get_magnifier_step(config), ==, 4.0);
	g_assert_cmpint(gowl_config_get_expo_tags(config), ==, 9);
	g_assert_cmpfloat(gowl_config_get_expo_gap(config), ==, 0.4);
	g_assert_cmpfloat(gowl_config_get_expo_dim(config), ==, 0.0);
	g_assert_cmpfloat(gowl_config_get_switcher_scale(config), ==, 0.2);
	g_assert_cmpfloat(gowl_config_get_switcher_angle(config), ==, 80.0);
	g_assert_cmpint(gowl_config_get_blur_downscale(config), ==, 8);
	g_assert_cmpint(gowl_config_get_blur_passes(config), ==, 1);
	g_assert_cmpint(gowl_config_get_shadow_radius(config), ==, 128);
	g_assert_cmpfloat(gowl_config_get_shadow_opacity(config), ==, 1.0);

	g_object_unref(config);
}

/*
 * Per-tag wallpapers are ADDITIVE.  `wallpaper' keeps meaning "the one
 * every tag uses", a tag with an entry overrides it, and a tag without
 * one is left alone -- so an existing config gains nothing it did not
 * ask for.
 */
static void
test_config_wallpaper_tags(void)
{
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;
	const gchar *yaml =
		"wallpaper-fade: 500\n"
		"wallpaper-tags:\n"
		"  1: \"/tmp/one.png\"\n"
		"  4: \"/tmp/four.png\"\n";

	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	g_assert_true(gowl_config_has_tag_wallpapers(config));
	g_assert_cmpint(gowl_config_get_wallpaper_fade(config), ==, 500);
	g_assert_cmpstr(gowl_config_get_wallpaper_for_tag(config, 1), ==,
	                "/tmp/one.png");
	g_assert_cmpstr(gowl_config_get_wallpaper_for_tag(config, 4), ==,
	                "/tmp/four.png");
	/* Untouched tags say nothing, which the module reads as "use the
	 * default wallpaper" rather than as "show no wallpaper". */
	g_assert_null(gowl_config_get_wallpaper_for_tag(config, 2));
	g_assert_null(gowl_config_get_wallpaper_for_tag(config, 9));

	/* Out of range in either direction is refused rather than wrapped. */
	g_assert_null(gowl_config_get_wallpaper_for_tag(config, 0));
	g_assert_null(gowl_config_get_wallpaper_for_tag(config, 10));

	g_object_unref(config);
}

/*
 * Per-output wallpapers.  Keyed like `monitors:` -- connector name,
 * "Make Model", "Make Model Serial", "*" -- with the same precedence, so
 * the ultrawide on the desk can name itself and everything else falls
 * through to the wildcard.  The value is a path, or a mapping that also
 * carries a scaling mode for that screen alone: `fill' on an ultrawide
 * and `fit' on a laptop lid is exactly the pair that has no single
 * right answer.
 */
static void
test_config_wallpaper_outputs(void)
{
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;
	const GowlWallpaperOutput *wo;
	const gchar *yaml =
		"wallpaper-outputs:\n"
		"  \"DP-1\": \"/tmp/wide.png\"\n"
		"  \"eDP-1\": { path: \"/tmp/lid.png\", mode: fit }\n"
		"  \"Dell U2724D\": \"/tmp/dell.png\"\n"
		"  \"*\": \"/tmp/any.png\"\n";

	g_assert_false(gowl_config_has_output_wallpapers(config));
	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);
	g_assert_true(gowl_config_has_output_wallpapers(config));

	/* A bare path leaves the mode to the module. */
	wo = gowl_config_lookup_wallpaper_output(config, "DP-1", NULL, NULL,
	                                         NULL);
	g_assert_nonnull(wo);
	g_assert_cmpstr(wo->path, ==, "/tmp/wide.png");
	g_assert_null(wo->mode);

	/* A mapping may name one. */
	wo = gowl_config_lookup_wallpaper_output(config, "eDP-1", NULL, NULL,
	                                         NULL);
	g_assert_nonnull(wo);
	g_assert_cmpstr(wo->path, ==, "/tmp/lid.png");
	g_assert_cmpstr(wo->mode, ==, "fit");

	/* Make and model name an output that may come back on a different
	 * connector -- which is the whole reason a desk monitor is worth
	 * naming that way. */
	wo = gowl_config_lookup_wallpaper_output(config, "DP-7", "Dell",
	                                         "U2724D", "ABC123");
	g_assert_nonnull(wo);
	g_assert_cmpstr(wo->path, ==, "/tmp/dell.png");

	/* Anything unnamed lands on the wildcard, and never on one of the
	 * specific entries. */
	wo = gowl_config_lookup_wallpaper_output(config, "HDMI-A-2", NULL,
	                                         NULL, NULL);
	g_assert_nonnull(wo);
	g_assert_cmpstr(wo->path, ==, "/tmp/any.png");

	/* Setting a path to nothing drops the entry rather than blanking
	 * the screen. */
	gowl_config_set_wallpaper_output(config, "DP-1", NULL, NULL);
	wo = gowl_config_lookup_wallpaper_output(config, "DP-1", NULL, NULL,
	                                         NULL);
	g_assert_nonnull(wo);
	g_assert_cmpstr(wo->path, ==, "/tmp/any.png");

	g_object_unref(config);
}

/* A tag number outside 1..9 is a typo; it must not silently land on
 * tag 1. */
static void
test_config_wallpaper_tags_rejects_bad_keys(void)
{
	GowlConfig *config = gowl_config_new();
	GError *err = NULL;
	GLogLevelFlags fatal;
	const gchar *yaml =
		"wallpaper-tags:\n"
		"  0: \"/tmp/zero.png\"\n"
		"  12: \"/tmp/twelve.png\"\n"
		"  banana: \"/tmp/fruit.png\"\n";

	/*
	 * Each bad key warns, which is the point -- a typo should be
	 * reported rather than silently dropped.  gowl logs through
	 * G_LOG_USE_STRUCTURED, which neither g_test_expect_message() nor
	 * the test framework's fatal handler intercepts, so the warnings
	 * are allowed through rather than asserted on, and what IS asserted
	 * is the behaviour: nothing was registered.
	 */
	fatal = g_log_set_always_fatal(0);

	g_assert_true(load_yaml_from_string(config, yaml, &err));
	g_assert_no_error(err);

	g_log_set_always_fatal(fatal);

	g_assert_false(gowl_config_has_tag_wallpapers(config));
	g_object_unref(config);
}

/*
 * `no-fx-apps' takes a string or a list, and is a property either way.
 *
 * Both YAML shapes, because both are what a config file actually
 * contains -- one name reads as a string, three read as a list -- and a
 * parser that only understood one of them would silently ignore the
 * other: no error, no effects change, nothing to look at.
 *
 * And through g_object_set(), because cmacs never opens the YAML at
 * all.  A key that lives only in the parser exists for standalone gowl
 * and for nobody else, which is the mistake five HDR settings made
 * before this (see below).
 */
/* security-context: allow: -- per application, by app_id; empty by
 * default; an unknown key under the section is reported. */
static void
test_security_context_allow(void)
{
	GowlConfig *config = gowl_config_new();
	GError     *err = NULL;
	const gchar * const *got;

	g_assert_null(gowl_config_get_security_context_allow(config,
		"com.obsproject.Studio"));
	g_assert_true(load_yaml_from_string(config,
		"security-context:\n"
		"  allow:\n"
		"    com.obsproject.Studio: [zwlr_screencopy_manager_v1]\n"
		"    org.fcitx.Fcitx5:\n"
		"      - zwp_input_method_manager_v2\n"
		"      - zwp_virtual_keyboard_manager_v1\n", &err));
	g_assert_no_error(err);
	got = gowl_config_get_security_context_allow(config,
		"com.obsproject.Studio");
	g_assert_nonnull(got);
	g_assert_true(g_strv_contains(got, "zwlr_screencopy_manager_v1"));
	g_assert_cmpuint(g_strv_length((gchar **)got), ==, 1);
	got = gowl_config_get_security_context_allow(config, "org.fcitx.Fcitx5");
	g_assert_cmpuint(g_strv_length((gchar **)got), ==, 2);
	g_assert_null(gowl_config_get_security_context_allow(config,
		"org.example.Other"));
	g_assert_cmpuint(gowl_config_get_problem_count(config), ==, 0);
	g_object_unref(config);

	/* A typo warns (structured logging: allowed through, as in
	 * test_tag_wallpapers_bad_keys) and is counted. */
	config = gowl_config_new();
	expect_warning("unknown key 'alow'");
	g_assert_true(load_yaml_from_string(config,
		"security-context:\n  alow: {}\n", &err));
	g_assert_true(saw_expected_warning);
	expected_warning = NULL;
	g_assert_cmpuint(gowl_config_get_problem_count(config), ==, 1);
	g_object_unref(config);
}

static void
test_no_fx_apps_takes_a_string_or_a_list(void)
{
	GowlConfig *config = gowl_config_new();
	GError     *err = NULL;
	g_autofree gchar *got = NULL;

	/* Nothing by default: the names that matter are built into the
	 * matcher, not defaulted into the config. */
	g_assert_cmpstr(gowl_config_get_no_fx_apps(config), ==, "");

	g_assert_true(load_yaml_from_string(config, "no-fx-apps: \"obs, vlc\"\n",
	                                    &err));
	g_assert_no_error(err);
	g_assert_cmpstr(gowl_config_get_no_fx_apps(config), ==, "obs, vlc");
	g_object_unref(config);

	config = gowl_config_new();
	g_assert_true(load_yaml_from_string(config,
		"no-fx-apps:\n  - obs\n  - vlc\n  - mpv\n", &err));
	g_assert_no_error(err);
	g_assert_cmpstr(gowl_config_get_no_fx_apps(config), ==, "obs,vlc,mpv");

	/* The property, which is cmacs's only way in. */
	g_object_get(config, "no-fx-apps", &got, NULL);
	g_assert_cmpstr(got, ==, "obs,vlc,mpv");
	g_object_set(config, "no-fx-apps", "gimp", NULL);
	g_assert_cmpstr(gowl_config_get_no_fx_apps(config), ==, "gimp");

	/* And unsetting it is not a crash and not a NULL. */
	gowl_config_set_no_fx_apps(config, NULL);
	g_assert_cmpstr(gowl_config_get_no_fx_apps(config), ==, "");

	g_object_unref(config);
}

/*
 * Every HDR setting is reachable through the PROPERTY system.
 *
 * Not a style point.  An embedder that owns its own configuration can
 * only reach a setting that way -- cmacs deliberately never reads
 * ~/.config/gowl/config.yaml -- so a key that lives only in the YAML
 * parser exists for standalone gowl and for nobody else.  All five of
 * these were exactly that, and the way it came to light was somebody
 * being told to set one in a file that is never opened.
 */
static void
test_the_hdr_settings_are_properties(void)
{
	static const gchar *const bools[] = {
		"hdr-encode", "hdr-unmanaged", "hdr-advertise-pq"
	};
	GowlConfig *config = gowl_config_new();
	gsize   i;
	gint    bpc;
	gdouble white;

	for (i = 0; i < G_N_ELEMENTS(bools); i++) {
		gboolean v = TRUE;

		g_assert_nonnull(g_object_class_find_property(
			G_OBJECT_GET_CLASS(config), bools[i]));
		g_object_set(config, bools[i], FALSE, NULL);
		g_object_get(config, bools[i], &v, NULL);
		g_assert_false(v);
		g_object_set(config, bools[i], TRUE, NULL);
		g_object_get(config, bools[i], &v, NULL);
		g_assert_true(v);
	}

	/* And the getters the compositor actually calls agree with what the
	 * property system just wrote: two doors onto one field are only
	 * useful if they open on the same room. */
	g_object_set(config, "hdr-encode", FALSE, NULL);
	g_assert_false(gowl_config_get_hdr_encode(config));

	g_object_set(config, "hdr-bpc", 8, NULL);
	g_object_get(config, "hdr-bpc", &bpc, NULL);
	g_assert_cmpint(bpc, ==, 8);
	g_assert_cmpint(gowl_config_get_hdr_bpc(config), ==, 8);
	/* Anything that is not a depth means "ask for ten, settle for
	 * eight", which is what 0 says. */
	g_object_set(config, "hdr-bpc", 9, NULL);
	g_assert_cmpint(gowl_config_get_hdr_bpc(config), ==, 0);

	g_object_set(config, "hdr-sdr-white", 120.0, NULL);
	g_object_get(config, "hdr-sdr-white", &white, NULL);
	g_assert_cmpfloat(white, >, 119.9);
	g_assert_cmpfloat(white, <, 120.1);
	g_assert_cmpfloat(gowl_config_get_hdr_sdr_white(config), >, 119.9);

	g_object_unref(config);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/config/new", test_config_new);
	g_test_add_func("/config/cube-defaults", test_config_cube_defaults);
	g_test_add_func("/config/cube-yaml", test_config_cube_yaml);
	g_test_add_func("/config/tag-transition-yaml",
	                test_config_tag_transition_yaml);
	g_test_add_func("/config/cube-clamps", test_config_cube_clamps_nonsense);
	g_test_add_func("/config/cube-negative-durations",
	                test_config_cube_rejects_negative_durations);
	g_test_add_func("/config/cube-unknown-curve",
	                test_config_cube_keeps_an_unknown_curve);
	g_test_add_func("/config/effect-defaults", test_config_effect_defaults);
	g_test_add_func("/config/effect-clamps", test_config_effect_clamps);
	g_test_add_func("/config/wallpaper-tags", test_config_wallpaper_tags);
	g_test_add_func("/config/wallpaper-outputs",
	                test_config_wallpaper_outputs);
	g_test_add_func("/config/wallpaper-tags-bad-keys",
	                test_config_wallpaper_tags_rejects_bad_keys);
	g_test_add_func("/config/defaults", test_config_defaults);
	g_test_add_func("/config/manage-lid", test_config_manage_lid);
	g_test_add_func("/config/idle-power-tearing-activation",
	                test_config_idle_power_tearing_activation);
	g_test_add_func("/config/monitors/vrr", test_config_monitors_vrr);
	g_test_add_func("/config/keybinds/modes-and-flags", test_config_modes_and_flags);
	g_test_add_func("/config/mousebinds", test_config_mousebinds);
	g_test_add_func("/config/gestures", test_config_gestures);
	g_test_add_func("/config/input", test_config_input_settings);
	g_test_add_func("/config/xkb", test_config_xkb);
	g_test_add_func("/config/animation-curve-close",
	                test_config_animation_curve_close);
	g_test_add_func("/config/rules/vocabulary", test_config_rule_vocabulary);
	g_test_add_func("/config/unknown-keys-counted",
	                test_config_unknown_keys_are_counted);
	g_test_add_func("/config/mistakes-are-counted",
	                test_config_mistakes_are_counted);
	g_test_add_func("/config/set-properties", test_config_set_properties);
	g_test_add_func("/config/generate-yaml", test_config_generate_yaml);
	g_test_add_func("/config/add-rule", test_config_add_rule);
	g_test_add_func("/config/type", test_config_type);
	g_test_add_func("/config/monitors-full",
	                test_config_monitors_full);
	g_test_add_func("/config/monitors-partial",
	                test_config_monitors_partial);
	g_test_add_func("/config/monitors-transform-string",
	                test_config_monitors_transform_string);
	g_test_add_func("/config/monitors-transform-invalid",
	                test_config_monitors_transform_invalid);
	g_test_add_func("/config/keybind-desc-from-yaml",
	                test_config_keybind_desc_from_yaml);
	g_test_add_func("/config/keybind-media-keys",
	                test_config_keybind_media_keys);
	g_test_add_func("/config/keybind-yaml-round-trip",
	                test_config_keybind_yaml_round_trip);
	g_test_add_func("/config/keybind-yaml-escapes",
	                test_config_keybind_yaml_escapes);
	g_test_add_func("/config/keybind-custom-action",
	                test_config_keybind_custom_action);
	g_test_add_func("/config/rules-d-merges", test_config_rules_d_merges);
	g_test_add_func("/config/rules-d-bad-file",
	                test_config_rules_d_survives_a_bad_file);
	g_test_add_func("/config/rules-d-absent", test_config_rules_d_absent);
	g_test_add_func("/config/monitors-names-iter",
	                test_config_monitors_names_iter);
	g_test_add_func("/config/output-profiles",
	                test_config_output_profiles);
	g_test_add_func("/config/output-profiles-from-code",
	                test_config_output_profiles_from_code);
	g_test_add_func("/config/rule-entry-init", test_config_rule_entry_init);
	g_test_add_func("/config/force-seat-keyboard",
	                test_config_force_seat_keyboard);
	g_test_add_func("/config/security-context-allow",
	                test_security_context_allow);
	g_test_add_func("/config/no-fx-apps",
	                test_no_fx_apps_takes_a_string_or_a_list);
	g_test_add_func("/config/hdr-properties",
	                test_the_hdr_settings_are_properties);

	return g_test_run();
}
