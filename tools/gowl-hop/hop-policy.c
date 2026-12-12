/*
 * gowl-hop - live-migrating Wayland proxy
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
 * hop-policy.c - which globals an application gets, and corrections to
 * what the generated table guessed from names.
 *
 * Only globals on the allow list are offered.  The list is the set of
 * protocols gowl-hop can rebuild on another compositor; everything
 * else is left out, and some interfaces are refused outright because
 * an application behind gowl-hop must not be able to use them at all:
 * reading other windows (screencopy, export-dmabuf, image capture),
 * the clipboard of other applications (data-control), synthesizing
 * input (virtual pointer/keyboard, input-method, input-capture),
 * taking the session (session-lock), changing the outputs (gamma,
 * output-management, output-power), seeing other windows
 * (foreign-toplevel, ext-workspace) and placing itself above them
 * (layer-shell).  A refused global is never offered even if someone
 * adds it to the allow list by mistake: hop_policy_offer_version()
 * checks both.
 */

#include "hop.h"

#include <string.h>

/*
 * HopAllowed:
 * @name: the interface
 * @per_conn: one per output: belongs to one compositor, does not move
 */
typedef struct {
	const gchar *name;
	gboolean     per_conn;
} HopAllowed;

static const HopAllowed allowed[] = {
	/* phase 1: the core of a shm client */
	{ "wl_compositor",                       FALSE },
	{ "wl_subcompositor",                    FALSE },
	{ "wl_shm",                              FALSE },
	{ "wl_seat",                             FALSE },
	{ "wl_output",                           TRUE  },
	{ "xdg_wm_base",                         FALSE },
	{ "zxdg_decoration_manager_v1",          FALSE },
	{ "wp_viewporter",                       FALSE },
	{ "wp_fractional_scale_manager_v1",      FALSE },
	{ "wp_single_pixel_buffer_manager_v1",   FALSE },
	{ "wp_presentation",                     FALSE },
	{ "zxdg_output_manager_v1",              FALSE },
	{ "wp_cursor_shape_manager_v1",          FALSE },
	{ "zwp_relative_pointer_manager_v1",     FALSE },
	{ "zwp_pointer_constraints_v1",          FALSE },
	{ "xdg_activation_v1",                   FALSE },
	{ "wp_content_type_manager_v1",          FALSE },
	{ "wp_tearing_control_manager_v1",       FALSE },
	{ "zwp_idle_inhibit_manager_v1",         FALSE },
	/* a program that wants the compositor's keys while it is focused */
	{ "zwp_keyboard_shortcuts_inhibit_manager_v1", FALSE },
	/* phase 3: clipboard, drag and drop, text input */
	{ "wl_data_device_manager",              FALSE },
	{ "zwp_primary_selection_device_manager_v1", FALSE },
	{ "zwp_text_input_manager_v3",           FALSE },
	/* phase 2: GPU buffers (same GPU only: see hop_migrate's check) */
	{ "zwp_linux_dmabuf_v1",                 FALSE },
	{ "wp_linux_drm_syncobj_manager_v1",     FALSE },
	{ NULL,                                  FALSE }
};

static const gchar *const privileged[] = {
	"zwlr_screencopy_manager_v1",
	"zwlr_export_dmabuf_manager_v1",
	"ext_image_copy_capture_manager_v1",
	"ext_output_image_capture_source_manager_v1",
	"ext_foreign_toplevel_image_capture_source_manager_v1",
	"zwlr_data_control_manager_v1",
	"ext_data_control_manager_v1",
	"zwlr_virtual_pointer_manager_v1",
	"zwp_virtual_keyboard_manager_v1",
	"zwp_input_method_manager_v2",
	"zwp_input_method_v1",
	"ext_session_lock_manager_v1",
	"zwlr_gamma_control_manager_v1",
	"zwlr_output_manager_v1",
	"zwlr_output_power_manager_v1",
	"zwlr_foreign_toplevel_manager_v1",
	"ext_foreign_toplevel_list_v1",
	"ext_workspace_manager_v1",
	"zwlr_layer_shell_v1",
	"zgowl_input_capture_manager_v1",
	"wl_drm",
	NULL
};

/*
 * HopOverride:
 * @message: "interface.request"
 * @replay: the policy it really has
 * @same_slot_as: (nullable): share this request's setter slot
 */
typedef struct {
	const gchar *message;
	HopReplay    replay;
	const gchar *same_slot_as;
} HopOverride;

static const HopOverride overrides[] = {
	/* named like setters, but they are actions */
	{ "xdg_toplevel.set_minimized",            HOP_REPLAY_NONE, NULL },
	{ "wl_pointer.set_cursor",                 HOP_REPLAY_NONE, NULL },
	{ "wl_data_device.set_selection",          HOP_REPLAY_NONE, NULL },
	{ "zwp_primary_selection_device_v1.set_selection", HOP_REPLAY_NONE, NULL },
	{ "wp_cursor_shape_device_v1.set_shape",   HOP_REPLAY_NONE, NULL },
	{ "xdg_activation_token_v1.set_serial",    HOP_REPLAY_NONE, NULL },
	{ "zwp_text_input_v3.set_surrounding_text", HOP_REPLAY_NONE, NULL },
	{ "zwp_text_input_v3.set_text_change_cause", HOP_REPLAY_NONE, NULL },
	{ "zwp_text_input_v3.set_content_type",    HOP_REPLAY_NONE, NULL },
	{ "zwp_text_input_v3.set_cursor_rectangle", HOP_REPLAY_NONE, NULL },
	/* per-commit points: the rebuild sets them itself, with the buffer */
	{ "wp_linux_drm_syncobj_surface_v1.set_acquire_point", HOP_REPLAY_NONE, NULL },
	{ "wp_linux_drm_syncobj_surface_v1.set_release_point", HOP_REPLAY_NONE, NULL },
	/* accumulating */
	{ "wl_region.add",                         HOP_REPLAY_ALL,  NULL },
	{ "wl_region.subtract",                    HOP_REPLAY_ALL,  NULL },
	{ "zwp_linux_buffer_params_v1.add",        HOP_REPLAY_ALL,  NULL },
	{ "wl_data_source.offer",                  HOP_REPLAY_ALL,  NULL },
	{ "zwp_primary_selection_source_v1.offer", HOP_REPLAY_ALL,  NULL },
	/* state that is not named set_ */
	{ "wl_shm_pool.resize",                    HOP_REPLAY_LAST, NULL },
	{ "wl_data_source.set_actions",            HOP_REPLAY_LAST, NULL },
	/* one bit, two requests */
	{ "wl_subsurface.set_desync",              HOP_REPLAY_LAST, "set_sync" },
	/* a delta, not a value: replaying it would move the surface again */
	{ "wl_surface.offset",                     HOP_REPLAY_NONE, NULL },
	{ NULL,                                    HOP_REPLAY_NONE, NULL }
};

/*
 * apply_override:
 * @o: one correction
 */
static void
apply_override(
	const HopOverride *o
){
	g_auto(GStrv) parts = NULL;
	HopIface *info;
	guint i;

	parts = g_strsplit(o->message, ".", 2);
	if (parts[0] == NULL || parts[1] == NULL)
		return;
	info = hop_iface_by_name(parts[0]);
	if (info == NULL)
		return;
	for (i = 0; i < info->n_requests; i++) {
		HopMsgInfo *mi;
		guint j;

		mi = &info->requests[i];
		if (strcmp(mi->name, parts[1]) != 0)
			continue;
		mi->replay = o->replay;
		if (o->replay != HOP_REPLAY_LAST) {
			mi->slot = -1;
		} else if (o->same_slot_as != NULL) {
			for (j = 0; j < info->n_requests; j++) {
				if (strcmp(info->requests[j].name, o->same_slot_as) == 0)
					mi->slot = info->requests[j].slot;
			}
		} else if (mi->slot < 0) {
			mi->slot = info->n_slots++;
		}
	}
}

/**
 * hop_policy_init:
 *
 * Applies the corrections to the generated table.  Idempotent.
 */
void
hop_policy_init(void)
{
	static gboolean done = FALSE;
	guint i;

	if (done)
		return;
	done = TRUE;
	for (i = 0; overrides[i].message != NULL; i++)
		apply_override(&overrides[i]);
}

/**
 * hop_policy_is_privileged:
 * @name: an interface name
 *
 * Returns: TRUE for an interface no application behind gowl-hop gets.
 */
gboolean
hop_policy_is_privileged(
	const gchar *name
){
	guint i;

	for (i = 0; privileged[i] != NULL; i++) {
		if (strcmp(privileged[i], name) == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * find_allowed:
 * @name: an interface name
 *
 * Returns: (transfer none) (nullable): its allow-list entry.
 */
static const HopAllowed *
find_allowed(
	const gchar *name
){
	guint i;

	for (i = 0; allowed[i].name != NULL; i++) {
		if (strcmp(allowed[i].name, name) == 0)
			return &allowed[i];
	}
	return NULL;
}

/**
 * hop_policy_offer_version:
 * @info: an interface
 * @up_version: the upstream's version of it
 *
 * Returns: the version to advertise: the lower of the upstream's and
 *   the one gowl-hop was built with; 0 when it is not offered.
 */
guint32
hop_policy_offer_version(
	HopIface *info,
	guint32   up_version
){
	if (hop_policy_is_privileged(info->name) || find_allowed(info->name) == NULL)
		return 0;
	return MIN(up_version, (guint32)info->version);
}

/**
 * hop_policy_per_conn:
 * @info: an interface
 *
 * Returns: TRUE for a global that belongs to one compositor (an output).
 */
gboolean
hop_policy_per_conn(
	HopIface *info
){
	const HopAllowed *a;

	a = find_allowed(info->name);
	return a != NULL && a->per_conn;
}
