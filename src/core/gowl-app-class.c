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
 * gowl-app-class.c - The shared terminal table and app_id globs.
 */

#include "gowl-app-class.h"

#include <string.h>

/*
 * The terminals gowl knows, by Wayland app_id or X11 class.  Matching
 * is case-insensitive, so `Alacritty' and `alacritty' are one entry
 * each only where a program has used both spellings over its life.
 * A trailing `*' covers a family (gnome-terminal-server, ...).
 */
static const gchar * const default_terminals[] = {
	"gst", "st", "st-256color",
	"xterm", "uxterm", "urxvt", "rxvt", "rxvt-unicode",
	"alacritty",
	"com.mitchellh.ghostty", "ghostty",
	"org.gnome.Terminal", "gnome-terminal*",
	"org.gnome.Ptyxis", "ptyxis",
	"org.gnome.Console", "kgx",
	"kitty",
	"foot", "footclient",
	"wezterm", "org.wezfurlong.wezterm",
	"konsole", "org.kde.konsole",
	"xfce4-terminal",
	"tilix", "com.gexperts.Tilix",
	"terminator",
	"qterminal",
	"lxterminal",
	"mate-terminal",
	"sakura",
	"terminology",
	"contour",
	"rio",
	"blackbox", "com.raggesilver.BlackBox",
	"tabby",
	"hyper",
	"cool-retro-term",
	"io.elementary.terminal",
	NULL
};

/**
 * gowl_app_class_default_terminals:
 *
 * The built-in terminal list, as globs.
 *
 * Returns: (transfer none) (array zero-terminated=1): the list
 */
const gchar * const *
gowl_app_class_default_terminals(void)
{
	return default_terminals;
}

/**
 * gowl_app_class_glob_match:
 * @pattern: a glob: `*' any run, `?' any one character
 * @value: (nullable): an app_id or class
 *
 * Case-insensitive glob match.  A pattern with no wildcard is a plain
 * case-insensitive comparison.
 *
 * Returns: %TRUE when @value matches
 */
gboolean
gowl_app_class_glob_match(
	const gchar *pattern,
	const gchar *value
){
	g_autofree gchar *p = NULL;
	g_autofree gchar *v = NULL;

	if (pattern == NULL || value == NULL || pattern[0] == '\0')
		return FALSE;
	if (strpbrk(pattern, "*?") == NULL)
		return g_ascii_strcasecmp(pattern, value) == 0;

	p = g_utf8_casefold(pattern, -1);
	v = g_utf8_casefold(value, -1);
	return g_pattern_match_simple(p, v);
}

/**
 * gowl_app_class_match_any:
 * @globs: (nullable) (array zero-terminated=1): patterns
 * @app_id: (nullable): the window's Wayland app_id
 * @wm_class: (nullable): its X11 class
 * @instance: (nullable): its X11 instance
 * @matched: (out) (optional) (transfer none): the pattern that matched
 *
 * Whether any pattern matches the app_id, else the class, else the
 * instance.  An XWayland window has no app_id of its own, so its class
 * stands in.
 *
 * Returns: %TRUE on a match
 */
gboolean
gowl_app_class_match_any(
	const gchar * const  *globs,
	const gchar          *app_id,
	const gchar          *wm_class,
	const gchar          *instance,
	const gchar         **matched
){
	const gchar *values[3];
	guint i;
	guint v;

	if (matched != NULL)
		*matched = NULL;
	if (globs == NULL)
		return FALSE;
	values[0] = app_id;
	values[1] = wm_class;
	values[2] = instance;
	for (v = 0; v < 3; v++) {
		if (values[v] == NULL || values[v][0] == '\0')
			continue;
		for (i = 0; globs[i] != NULL; i++) {
			if (gowl_app_class_glob_match(globs[i], values[v])) {
				if (matched != NULL)
					*matched = globs[i];
				return TRUE;
			}
		}
	}
	return FALSE;
}

/**
 * gowl_app_class_is_terminal:
 * @app_id: (nullable): an app_id or X11 class
 *
 * Returns: %TRUE when @app_id is in the built-in terminal list
 */
gboolean
gowl_app_class_is_terminal(const gchar *app_id)
{
	return gowl_app_class_match_any(default_terminals, app_id, NULL, NULL, NULL);
}
