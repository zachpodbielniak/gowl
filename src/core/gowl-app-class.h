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
 * gowl-app-class.h - Kinds of application, by app_id.
 *
 * Several features need to know "is this window a terminal?": a
 * terminal pastes with Ctrl+Shift+V, cannot take an image, and treats
 * Ctrl+V as a literal key.  gabbrev asks to pick its paste chord; the
 * stickers module asks to copy rather than paste.  One table here, so
 * the two never disagree about which programs are terminals.
 *
 * The matcher is shared too: case-insensitive globs (`*', `?') against
 * a window's Wayland app_id, then its X11 class, then its instance.
 */

#ifndef GOWL_APP_CLASS_H
#define GOWL_APP_CLASS_H

#include <glib.h>

G_BEGIN_DECLS

const gchar * const *
gowl_app_class_default_terminals(void);

gboolean
gowl_app_class_glob_match(
	const gchar *pattern,
	const gchar *value
);

gboolean
gowl_app_class_match_any(
	const gchar * const  *globs,
	const gchar          *app_id,
	const gchar          *wm_class,
	const gchar          *instance,
	const gchar         **matched
);

gboolean
gowl_app_class_is_terminal(
	const gchar *app_id
);

G_END_DECLS

#endif /* GOWL_APP_CLASS_H */
