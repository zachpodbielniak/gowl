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
 * Pure decision logic for keyboard focus and client close routing.
 * Deliberately free of wlroots / GObject types so it can be
 * unit-tested directly (see tests/test-focus-rules.c).  The wl_listener
 * and seat glue that drives these lives in gowl-compositor.c and
 * gowl-client.c.
 *
 * Both rules exist because their absence produced field crashes:
 *
 *   * gowl_close_route_for() -- the KILL_CLIENT keybind used to send
 *     the XDG close unconditionally, which NULL-derefs inside wlroots
 *     for an X11 client and SIGSEGVs the compositor.
 *
 *   * gowl_focus_decide() -- keyboard-interactive layer surfaces
 *     (wofi, on-screen keyboards) had no grab, so any later focus
 *     change silently stole their keyboard and left them visible but
 *     deaf.
 */

#include "core/gowl-focus-rules.h"

GowlCloseRoute
gowl_close_route_for(gboolean has_xwayland_surface, gboolean has_xdg_toplevel)
{
	/* X11 first: an xwayland surface is authoritative even in the
	 * impossible case where both pointers are set, because the XDG
	 * close would be the crashing path. */
	if (has_xwayland_surface)
		return GOWL_CLOSE_ROUTE_XWAYLAND;

	if (has_xdg_toplevel)
		return GOWL_CLOSE_ROUTE_XDG;

	/* Neither: the client is between map and unmap and has no
	 * shell surface left to close.  Silently do nothing. */
	return GOWL_CLOSE_ROUTE_NONE;
}

gboolean
gowl_layer_takes_keyboard(
	gboolean session_locked,
	gboolean mapped,
	guint32  keyboard_interactive,
	gint     layer
){
	/* The lock surface owns input while locked; nothing else. */
	if (session_locked)
		return FALSE;

	if (!mapped)
		return FALSE;

	/* Only 1 (exclusive) holds the keyboard.  2 (on-demand) means
	 * "focusable when the user picks it": dwl's
	 * `!current.keyboard_interactive' test gave it the same grab, and
	 * a panel or dock that declares on_demand then kept the keyboard
	 * for as long as it was up -- no window could be focused again.
	 * See gowl_layer_focus_on_demand() for what it gets instead. */
	if (keyboard_interactive != 1)
		return FALSE;

	/* Background and bottom layers are wallpapers and docks; they
	 * never take the keyboard from a window. */
	return layer >= GOWL_LAYER_KEYBOARD_MIN;
}

gboolean
gowl_layer_focus_on_demand(
	gboolean session_locked,
	gboolean mapped,
	guint32  keyboard_interactive,
	gint     layer,
	gboolean clicked
){
	if (session_locked || !mapped)
		return FALSE;
	if (keyboard_interactive != 2)
		return FALSE;

	/* A click is the user picking it, on any layer.  Mapping is not,
	 * but a TOP or OVERLAY surface that maps asking for the keyboard
	 * on demand is nearly always a drawer or launcher just opened by
	 * the user, and opening deaf until clicked would be worse (sway
	 * focuses it on map too).  It holds no grab either way: the next
	 * focus change takes the keyboard back. */
	if (clicked)
		return TRUE;
	return layer >= GOWL_LAYER_KEYBOARD_MIN;
}

GowlFocusDecision
gowl_focus_decide(
	gboolean session_locked,
	gboolean target_embedded,
	gboolean target_passive_popup,
	gboolean layer_grab_active,
	gboolean exclusive_client_active,
	gboolean target_is_exclusive_client
){
	/* Escalating authority.  Order matters: the reason reported for
	 * a refusal is the highest-authority guard that fired, which is
	 * what a bug report needs to see first. */
	if (session_locked)
		return GOWL_FOCUS_DENY_LOCKED;

	if (target_embedded)
		return GOWL_FOCUS_DENY_EMBEDDED;

	/*
	 * A menu, a tooltip, a combo dropdown, a drag icon: an X11
	 * override-redirect surface that did not ask for the keyboard.
	 * The pointer entering one (sloppy focus) or a click on one used
	 * to focus it, and focusing it deactivated the window it belongs
	 * to -- which is the signal Qt, CEF and wine read as "clicked
	 * away", so the menu closed the moment the pointer reached it.
	 * dwl never focuses these; neither does gowl now, from any path.
	 */
	if (target_passive_popup)
		return GOWL_FOCUS_DENY_PASSIVE_POPUP;

	/* A launcher holding the keyboard outranks any window, including
	 * a focus clear (target NULL).  Without this a stray refocus --
	 * from an arrange, a pointer enter, or a host embedder syncing
	 * its own idea of focus -- leaves the launcher on screen and
	 * deaf, with no way to type into it or dismiss it. */
	if (layer_grab_active)
		return GOWL_FOCUS_DENY_LAYER_GRAB;

	/* An X11 override-redirect popup keeps its grab until it
	 * unmaps; focusing the popup itself just re-asserts. */
	if (exclusive_client_active && !target_is_exclusive_client)
		return GOWL_FOCUS_DENY_EXCLUSIVE_CLIENT;

	return GOWL_FOCUS_ALLOW;
}

const char *
gowl_focus_decision_to_string(GowlFocusDecision decision)
{
	switch (decision) {
	case GOWL_FOCUS_ALLOW:
		return "allow";
	case GOWL_FOCUS_DENY_LOCKED:
		return "denied: session locked";
	case GOWL_FOCUS_DENY_EMBEDDED:
		return "denied: target is an embedded client";
	case GOWL_FOCUS_DENY_PASSIVE_POPUP:
		return "denied: X11 popup does not take the keyboard";
	case GOWL_FOCUS_DENY_LAYER_GRAB:
		return "denied: layer surface holds the keyboard";
	case GOWL_FOCUS_DENY_EXCLUSIVE_CLIENT:
		return "denied: X11 popup holds an exclusive grab";
	}

	return "denied: unknown";
}

/* Documented in the header: one group cycles within itself. */
gboolean
gowl_focus_stack_accepts(
	guint focused_group,
	guint candidate_group
){
	return focused_group == candidate_group;
}

/*
 * Where a key belongs while a capture may be running.
 *
 * The escape hatch is tested before the diversion and not after,
 * because a capture that diverted Super+Escape too would leave no way
 * back to this keyboard at all.
 */
GowlKeyRoute
gowl_key_route(
	gboolean capture_active,
	gboolean synthetic,
	gboolean pressed,
	gboolean logo,
	gboolean escape
){
	if (!capture_active)
		return GOWL_KEY_ROUTE_LOCAL;

	if (pressed && logo && escape)
		return GOWL_KEY_ROUTE_BREAK_CAPTURE;

	/* An injected key came FROM the sink.  Sending it back is a loop,
	 * so it is handled here like any ordinary key. */
	if (synthetic)
		return GOWL_KEY_ROUTE_LOCAL;

	return GOWL_KEY_ROUTE_CAPTURE;
}
