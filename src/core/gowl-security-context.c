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
 * gowl-security-context.c -- what a sandboxed client may bind
 *
 * Every Wayland client used to see every global gowl serves.  Most of
 * them are harmless, but some hand a client the rest of the desktop:
 * gowl's own input-capture protocol (create_inject types and clicks
 * anywhere, create_capture is a keylogger), virtual keyboards and
 * pointers, the clipboard of every other application (data-control),
 * the pixels of every output and window (screencopy, image-copy-capture,
 * export-dmabuf), the outputs themselves, the gamma ramps, the session
 * lock, the input method, and the window lists with their activate and
 * close requests.  A Flatpak application could bind any of them.
 *
 * wp_security_context_v1 is how a sandbox says which clients are its:
 * Flatpak (and anything else that speaks it) creates a listening socket
 * through the protocol, and every client that connects to that socket
 * carries the sandbox's security context.  gowl serves the protocol
 * (wlroots implements it) and installs a global filter: a client WITH a
 * security context does not see the privileged globals at all -- they
 * are never advertised, and binding one by name fails -- and a client
 * without one sees everything, as before.  So nothing changes for the
 * desktop's own programs (the bar, gowl-lock, the portals, a password
 * manager started from the menu), only for programs a sandbox started.
 *
 * The privileged set is by interface NAME, not by global pointer, so a
 * global created anywhere -- a module, a later wlroots, a protocol the
 * compositor gains -- is covered the moment its name is on the list,
 * and docs/architecture.org can list them as names.  Layer-shell is on
 * it: a layer surface reads nothing by itself, but a keyboard-interactive
 * TOP or OVERLAY one takes the keyboard from every window (the focus
 * gate refuses every other focus change while it is mapped), so a
 * sandboxed one is a keylogger and can draw a fake lock screen.  A
 * sandboxed panel that needs it gets it back by app_id through
 * `security-context: allow:'.
 *
 * One global is filtered for everyone: xwayland_shell_v1, which wlroots
 * creates for the Xwayland server alone and kills any other client that
 * binds it.  It is shown only to that server's client.
 */

#include "gowl-core-private.h"

#include <wlr/types/wlr_security_context_v1.h>
#ifdef GOWL_HAVE_XWAYLAND
#include <wlr/xwayland/xwayland.h>
#include <wlr/xwayland/server.h>
#include <wlr/xwayland/shell.h>
#endif

/*
 * The globals a client inside a sandbox never sees.  Keep in step with
 * the table under "Sandboxed clients" in docs/architecture.org.  Names
 * of globals gowl does not create today are listed too, so gaining one
 * later is not a hole.
 */
static const gchar *const privileged_interfaces[] = {
	/* Input that is not the client's own: gowl's KVM protocol, synthetic
	 * keyboards and pointers, the input method. */
	"zgowl_input_capture_manager_v1",
	"zwp_virtual_keyboard_manager_v1",
	"zwlr_virtual_pointer_manager_v1",
	"zwp_input_method_manager_v2",
	"zwlr_input_inhibit_manager_v1",
	"ext_transient_seat_manager_v1",
	/* Every other application's clipboard. */
	"zwlr_data_control_manager_v1",
	"ext_data_control_manager_v1",
	/* Every output's and every window's pixels. */
	"zwlr_screencopy_manager_v1",
	"zwlr_export_dmabuf_manager_v1",
	"ext_image_copy_capture_manager_v1",
	"ext_output_image_capture_source_manager_v1",
	"ext_foreign_toplevel_image_capture_source_manager_v1",
	/* The displays: layout, modes, power, colour ramps, leasing. */
	"zwlr_output_manager_v1",
	"zwlr_output_power_manager_v1",
	"zwlr_gamma_control_manager_v1",
	"wp_drm_lease_device_v1",
	/* The session: locking it, sitting above every window and taking
	 * the keyboard from all of them (a keyboard-interactive overlay is
	 * a keylogger and a fake lock screen), and listing, activating and
	 * closing every window and workspace on it. */
	"ext_session_lock_manager_v1",
	"zwlr_layer_shell_v1",
	"zwlr_foreign_toplevel_manager_v1",
	"ext_foreign_toplevel_list_v1",
	"ext_workspace_manager_v1",
	/* And making nested contexts of its own. */
	"wp_security_context_manager_v1",
	NULL
};

/**
 * gowl_security_context_interface_is_privileged:
 * @interface_name: a Wayland interface name, e.g. "zwlr_screencopy_manager_v1"
 *
 * Whether a client inside a sandbox is kept from binding a global of
 * this interface.
 *
 * Returns: %TRUE when it is on the privileged list
 */
gboolean
gowl_security_context_interface_is_privileged(const gchar *interface_name)
{
	guint i;

	if (interface_name == NULL)
		return FALSE;
	for (i = 0; privileged_interfaces[i] != NULL; i++)
		if (g_strcmp0(privileged_interfaces[i], interface_name) == 0)
			return TRUE;
	return FALSE;
}

/**
 * gowl_security_context_client_is_sandboxed:
 * @self: the compositor
 * @client: a Wayland client
 *
 * Whether @client connected through a sandbox's security-context
 * socket.
 *
 * Returns: %TRUE when it carries a security context
 */
gboolean
gowl_security_context_client_is_sandboxed(
	GowlCompositor          *self,
	const struct wl_client  *client
){
	if (self == NULL || self->security_context_mgr == NULL
	    || client == NULL)
		return FALSE;
	return wlr_security_context_manager_v1_lookup_client(
		self->security_context_mgr, client) != NULL;
}

/*
 * client_is_allowed:
 * @self: the compositor
 * @client: a sandboxed client
 * @interface_name: a privileged global's interface
 *
 * Whether the config hands this privileged global back to @client's
 * sandboxed application (`security-context: allow:', by the app_id its
 * sandbox set on the context).  Keeping every Flatpak from every
 * privileged global took the input method from Flatpak Fcitx 5, the
 * clipboard from a Flatpak clipboard manager and screencopy from
 * Flatpak OBS; this is the way to give one of them its one protocol
 * back, by name, without opening the rest.  Read from the config at
 * each bind, so a reload takes effect for the next client.
 */
static gboolean
client_is_allowed(
	GowlCompositor         *self,
	const struct wl_client *client,
	const gchar            *interface_name
){
	const struct wlr_security_context_v1_state *state;
	const gchar * const *allowed;

	if (self->config == NULL || self->security_context_mgr == NULL)
		return FALSE;
	state = wlr_security_context_manager_v1_lookup_client(
		self->security_context_mgr, client);
	if (state == NULL || state->app_id == NULL)
		return FALSE;
	allowed = gowl_config_get_security_context_allow(self->config,
	                                                 state->app_id);
	return allowed != NULL && g_strv_contains(allowed, interface_name);
}

/*
 * The global filter: libwayland asks it before advertising a global to
 * a client and before letting the client bind one.
 */
static bool
global_filter(
	const struct wl_client *client,
	const struct wl_global *global,
	void                   *data
){
	GowlCompositor *self = data;
	const gchar    *name;

#ifdef GOWL_HAVE_XWAYLAND
	/* Only the Xwayland server may bind xwayland_shell_v1; wlroots
	 * kills any other client that tries, which a client that binds
	 * every global it is shown (wayland-info, a toolkit probing for
	 * features) would. */
	if (self->xwayland != NULL && self->xwayland->shell_v1 != NULL
	    && global == self->xwayland->shell_v1->global)
		return self->xwayland->server != NULL
		       && client == self->xwayland->server->client;
#endif

	if (!gowl_security_context_client_is_sandboxed(self, client))
		return true;
	name = wl_global_get_interface(global)->name;
	if (!gowl_security_context_interface_is_privileged(name))
		return true;
	return client_is_allowed(self, client, name);
}

/**
 * gowl_security_context_init:
 * @self: the compositor, with its display created
 *
 * Serves wp_security_context_v1 and installs the global filter.
 * Without the manager (wlroots could not create it) the filter still
 * runs and simply finds no client sandboxed: nobody can say otherwise.
 */
void
gowl_security_context_init(GowlCompositor *self)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(self->wl_display != NULL);

	self->security_context_mgr =
		wlr_security_context_manager_v1_create(self->wl_display);
	if (self->security_context_mgr == NULL)
		g_warning("gowl: wp_security_context_v1 unavailable; "
		          "sandboxed clients cannot be told apart");
	wl_display_set_global_filter(self->wl_display, global_filter, self);
}
