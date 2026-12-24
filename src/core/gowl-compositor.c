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

#include "gowl-core-private.h"
#include "config/gowl-keybind.h"
#include "module/gowl-module-manager.h"
#include "interfaces/gowl-client-decorator.h"
#include "interfaces/gowl-capture-provider.h"
#include "interfaces/gowl-swallow-handler.h"
#include "core/gowl-lid-policy.h"
#include "core/gowl-capture-wlroots.h"
#include "core/gowl-frame-sink.h"
#include "util/gowl-systemd.h"
#include "util/gowl-fx-optout.h"
#include "tray/gowl-tray.h"
#include "util/gowl-wayland-socket.h"
#include "util/gowl-capture-scale.h"

#ifdef GOWL_HAVE_LIBDECOR
#include "gowl-decor.h"
#endif

#include <gio/gio.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <cairo.h>
#include <drm_fourcc.h>
#include <linux/input-event-codes.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_gestures_v1.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include "gowl-tablet.h"
#include "gowl-pointer-confine.h"
#include "gowl-xwayland-sync.h"
#include "gowl-layout-registry.h"
#include "../interfaces/gowl-layout-provider.h"
#include "../interfaces/gowl-input-observer.h"
#include "gowl-effects.h"
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/backend/libinput.h>
#include <wlr/util/transform.h>
#include <libinput.h>

/**
 * GowlCompositor:
 *
 * The main compositor singleton.  Owns the Wayland display, wlroots
 * backend, renderer, allocator, scene graph, and all protocol globals.
 * Ported from dwl's setup()/run()/cleanup() architecture.
 */

G_DEFINE_FINAL_TYPE(GowlCompositor, gowl_compositor, G_TYPE_OBJECT)

/* Signal identifiers */
enum {
	SIGNAL_STARTUP,
	SIGNAL_SHUTDOWN,
	SIGNAL_CLIENT_PRE_MAP,
	SIGNAL_CLIENT_ADDED,
	SIGNAL_CLIENT_REMOVED,
	SIGNAL_FOCUS_CHANGED,
	SIGNAL_FRAME_RENDERED,
	SIGNAL_WORKSPACE_CREATED,
	SIGNAL_WORKSPACE_SWITCHED,
	SIGNAL_WORKSPACE_DESTROYED,
	SIGNAL_RENDERER_REPLACED,
	SIGNAL_POINTER_CONFINE_CHANGED,
	SIGNAL_MODULE_EVENT,
	SIGNAL_IPC_CHANGED,
	SIGNAL_STAGE_CHANGED,
	N_SIGNALS
};

static guint compositor_signals[N_SIGNALS] = { 0, };

/**
 * GowlPrefloatHintEntry:
 *
 * Per-entry storage for prefloat_hints.  Each record captures
 * the pid to watch, the explicit geometry to place the client
 * at, the scene layer to reparent into, and an optional
 * on_mapped callback that fires once the match completes.
 * Consumed on first match.
 */
typedef struct {
	pid_t                  pid;
	struct wlr_box         geom;
	gint                   layer;
	GowlPrefloatMappedFunc on_mapped;
	gpointer               user_data;
} GowlPrefloatHintEntry;

/**
 * GowlPretagEntry:
 *
 * Per-entry storage for pretag_pids.  Captures the pid to watch, the
 * tag bitmask its client should adopt when it maps, and an optional
 * target monitor index (-1 = leave on the focused monitor).  Consumed
 * on first match.  Powers "launch application into tag N (on the
 * monitor showing it)" so the client never flashes on the
 * currently-viewed tag/monitor.
 */
typedef struct {
	pid_t   pid;
	guint32 tags;
	gint    monitor;
} GowlPretagEntry;

/* -----------------------------------------------------------
 * Colour parsing helper
 * ----------------------------------------------------------- */

/**
 * gowl_color_parse_to_floats:
 * @hex: hex colour string "#rrggbb" or "#rrggbbaa"
 * @out: (out): 4-element float array (RGBA, 0.0-1.0)
 *
 * Parses a hex colour string into an RGBA float array suitable
 * for wlroots scene rect colours.
 */
void
gowl_color_parse_to_floats(
	const gchar *hex,
	float        out[4]
){
	guint32 val;
	guint r, g, b, a;

	if (hex == NULL || hex[0] != '#') {
		out[0] = out[1] = out[2] = 0.5f;
		out[3] = 1.0f;
		return;
	}

	val = (guint32)strtoul(hex + 1, NULL, 16);

	if (strlen(hex + 1) == 8) {
		/* #rrggbbaa */
		r = (val >> 24) & 0xFF;
		g = (val >> 16) & 0xFF;
		b = (val >> 8)  & 0xFF;
		a = val & 0xFF;
	} else {
		/* #rrggbb */
		r = (val >> 16) & 0xFF;
		g = (val >> 8)  & 0xFF;
		b = val & 0xFF;
		a = 255;
	}

	out[0] = (float)r / 255.0f;
	out[1] = (float)g / 255.0f;
	out[2] = (float)b / 255.0f;
	out[3] = (float)a / 255.0f;
}

/* -----------------------------------------------------------
 * Forward declarations for wl_listener callbacks
 * ----------------------------------------------------------- */

static void on_new_output         (struct wl_listener *listener, void *data);
static void on_new_input          (struct wl_listener *listener, void *data);
static void on_new_xdg_toplevel   (struct wl_listener *listener, void *data);
static void on_new_xdg_popup      (struct wl_listener *listener, void *data);
static void on_new_layer_surface   (struct wl_listener *listener, void *data);
static void on_new_xdg_decoration (struct wl_listener *listener, void *data);
static void on_layout_change      (struct wl_listener *listener, void *data);
static void on_output_mgr_apply   (struct wl_listener *listener, void *data);
static void on_output_mgr_test    (struct wl_listener *listener, void *data);
static void on_xdg_activation_request(struct wl_listener *listener, void *data);
static void activate_client_as(GowlCompositor *self, GowlClient *c,
                               gboolean may_focus);
static void gowl_compositor_publish_output_config(GowlCompositor *self);
static void on_gpu_reset          (struct wl_listener *listener, void *data);
static void on_request_cursor     (struct wl_listener *listener, void *data);
static void on_request_set_sel    (struct wl_listener *listener, void *data);
static void on_request_set_psel   (struct wl_listener *listener, void *data);
static void on_seat_set_sel       (struct wl_listener *listener, void *data);
static void on_seat_set_psel      (struct wl_listener *listener, void *data);
static void on_request_start_drag (struct wl_listener *listener, void *data);
static void on_start_drag         (struct wl_listener *listener, void *data);
static void end_interactive       (GowlCompositor *self, guint32 time_msec);
static void on_cursor_motion      (struct wl_listener *listener, void *data);
static void on_cursor_motion_abs  (struct wl_listener *listener, void *data);
static void on_cursor_button      (struct wl_listener *listener, void *data);
static void on_cursor_axis        (struct wl_listener *listener, void *data);
static void on_cursor_frame       (struct wl_listener *listener, void *data);
static void on_request_set_shape  (struct wl_listener *listener, void *data);
static void on_cursor_swipe_begin (struct wl_listener *listener, void *data);
static void on_cursor_swipe_update(struct wl_listener *listener, void *data);
static void on_cursor_swipe_end   (struct wl_listener *listener, void *data);
static void on_cursor_pinch_begin (struct wl_listener *listener, void *data);
static void on_cursor_pinch_update(struct wl_listener *listener, void *data);
static void on_cursor_pinch_end   (struct wl_listener *listener, void *data);
static void on_cursor_hold_begin  (struct wl_listener *listener, void *data);
static void on_cursor_hold_end    (struct wl_listener *listener, void *data);
static void on_kb_key             (struct wl_listener *listener, void *data);
static void on_kb_modifiers       (struct wl_listener *listener, void *data);
static void on_monitor_frame      (struct wl_listener *listener, void *data);
static void on_monitor_destroy    (struct wl_listener *listener, void *data);
static void on_monitor_request_state(struct wl_listener *listener, void *data);

/* key repeat timer callback */
static int  on_key_repeat         (void *data);
static gchar *ipc_command_handler (GowlIpc *ipc, const gchar *line, gpointer data);
static struct xkb_keymap *build_keymap (GowlCompositor *self);
static void announce_keyboard_layout (GowlCompositor *self, gboolean force);
static gboolean run_keybind_entry (GowlCompositor *self, const GowlKeybindEntry *kb);
static gboolean dispatch_mousebind (GowlCompositor *self, guint mods, guint button);
static gboolean dispatch_gesture (GowlCompositor *self, GowlGestureKind kind,
                                  GowlGestureDirection direction, guint fingers);
static gboolean gesture_bound_for (GowlCompositor *self, GowlGestureKind kind,
                                   guint fingers);
static guint32  resize_edges_at_cursor (GowlCompositor *self, GowlClient *c);

/* input recording */
static void on_recording_changed  (GowlInputRecorder *recorder,
                                   gboolean           active,
                                   const gchar       *token,
                                   gpointer           user_data);
static void recording_indicator_sync(GowlCompositor *self);
static void recording_note        (GowlCompositor          *self,
                                   const GowlRecordedEvent *event);
static void recording_note_motion (GowlCompositor *self,
                                   gdouble         dx,
                                   gdouble         dy);
static void on_recording_config_notify(GObject    *config,
                                       GParamSpec *pspec,
                                       gpointer    user_data);

/* layer surface lifecycle callbacks */
static void on_layer_commit       (struct wl_listener *listener, void *data);
static void on_layer_unmap        (struct wl_listener *listener, void *data);
static void on_layer_destroy      (struct wl_listener *listener, void *data);

/* session lock callbacks */
static void on_new_session_lock   (struct wl_listener *listener, void *data);
static void on_session_lock_destroy(struct wl_listener *listener, void *data);
static void gowl_compositor_arrange_lock_surfaces(GowlCompositor *self);
static void on_session_unlock     (struct wl_listener *listener, void *data);
static void on_lock_surface_create(struct wl_listener *listener, void *data);

/* client lifecycle callbacks */
static void on_client_commit      (struct wl_listener *listener, void *data);
static void on_client_map         (struct wl_listener *listener, void *data);
static void on_client_unmap       (struct wl_listener *listener, void *data);
static void on_client_destroy     (struct wl_listener *listener, void *data);
static void on_client_fullscreen  (struct wl_listener *listener, void *data);
static void on_client_maximize    (struct wl_listener *listener, void *data);
static void on_client_request_move  (struct wl_listener *listener, void *data);
static void on_client_request_resize(struct wl_listener *listener, void *data);
static void on_client_set_title   (struct wl_listener *listener, void *data);
static void resize_flush(GowlCompositor *self, gboolean force);
static void end_interactive(GowlCompositor *self, guint32 time_msec);
static void seat_release_all_held_buttons(GowlCompositor *self,
                                          guint32 time_msec);
static void begin_interactive(GowlCompositor *self, GowlClient *c,
                              gint mode, guint32 edges);

#ifdef GOWL_HAVE_XWAYLAND
/* XWayland callbacks */
static void on_new_xwayland_surface       (struct wl_listener *listener, void *data);
static void on_xwayland_ready             (struct wl_listener *listener, void *data);
static void on_xwayland_associate         (struct wl_listener *listener, void *data);
static void on_xwayland_dissociate        (struct wl_listener *listener, void *data);
static void on_xwayland_request_configure (struct wl_listener *listener, void *data);
static void on_xwayland_request_activate  (struct wl_listener *listener, void *data);
static void on_xwayland_set_geometry      (struct wl_listener *listener, void *data);
static void on_xwayland_set_hints         (struct wl_listener *listener, void *data);
static void on_xwayland_request_move      (struct wl_listener *listener, void *data);
static void on_xwayland_request_resize    (struct wl_listener *listener, void *data);
#endif

/* client surface-type helpers (X11 vs XDG) */
static gboolean            client_is_x11   (GowlClient *c);
static gboolean            client_is_unmanaged(GowlClient *c);
static gboolean            client_wants_focus (GowlClient *c);
static gboolean            layer_grab_active  (GowlCompositor *self);
static void layer_grant_keyboard(GowlCompositor *self, GowlLayerSurface *ls,
                                 gboolean exclusive);
static void layer_focus_on_click(GowlCompositor *self,
                                 struct wlr_surface *surface);
static struct wlr_surface *client_surface  (GowlClient *c);

/* decoration callbacks */
static void on_request_decoration_mode(struct wl_listener *listener, void *data);
static void on_destroy_decoration     (struct wl_listener *listener, void *data);

/* popup callbacks */
static void on_popup_commit           (struct wl_listener *listener, void *data);

/* laptop-lid output management */
static gboolean read_initial_lid_closed(void);
static gboolean output_mgr_config_ok(GowlCompositor *self,
                                     struct wlr_output_configuration_v1 *config);

/* One per switch device: see on_lid_toggle(). */
typedef struct {
	GowlCompositor     *compositor;
	struct wl_listener  toggle;
	struct wl_listener  destroy;
} GowlSwitchDevice;

static void on_lid_toggle             (struct wl_listener *listener, void *data);
static void on_lid_switch_destroy     (struct wl_listener *listener, void *data);
static void gowl_compositor_update_lid_outputs(GowlCompositor *self);

/* internal helpers */
static void create_keyboard       (GowlCompositor *self,
                                   struct wlr_keyboard *keyboard);
static void create_pointer        (GowlCompositor *self,
                                   struct wlr_pointer *pointer);
/* motionnotify is now non-static: gowl_compositor_motionnotify() */

/* gamma control (definition lives beside the frame commit) */
static void on_gamma_control_set_gamma (struct wl_listener *listener,
                                        void *data);

/* pointer constraints (definitions live beside the motion handlers) */
static void on_new_pointer_constraint (struct wl_listener *listener,
                                       void *data);
static gboolean constraint_check_surface (GowlCompositor *self,
                                          struct wlr_surface *surface);
struct wlr_pointer_constraint_v1;
static gboolean constraint_apply_cursor_hint (GowlCompositor *self,
                                              struct wlr_pointer_constraint_v1 *c);
/*
 * Needed up here by the injection entry points, which sit with the rest
 * of the inject API rather than with the motion handlers.  Injected
 * motion is motion: it has to respect a lock and feed the relative
 * stream exactly as a device's does, or a client that locked the
 * pointer watches the cursor walk out from under it.
 */
static gboolean constraint_locks_cursor    (GowlCompositor *self);
static gboolean constraint_allows_position (GowlCompositor *self,
                                            gdouble x, gdouble y);
static void     relative_pointer_send      (GowlCompositor *self,
                                            guint32 time_msec,
                                            gdouble dx, gdouble dy,
                                            gdouble dx_unaccel,
                                            gdouble dy_unaccel);
static gboolean constraint_resolve_target  (GowlCompositor *self,
                                            gdouble        *x,
                                            gdouble        *y);
static void     capture_focus_forget       (GowlCompositor *self);
static void     capture_focus_restore      (GowlCompositor *self);
static GowlClient *keyboard_focused_client (GowlCompositor *self);
static GowlClient *client_for_surface      (GowlCompositor *self,
                                            struct wlr_surface *surface);
static void     absolute_motion_note       (GowlCompositor *self,
                                            gdouble         tx,
                                            gdouble         ty);
static void     compositor_handle_motion_absolute (GowlCompositor *self,
                                                   struct wlr_input_device *device,
                                                   gdouble         tx,
                                                   gdouble         ty,
                                                   guint32         time_msec,
                                                   gdouble        *dx_out,
                                                   gdouble        *dy_out);

/* compositor pointer confinement (definitions follow the pointer
 * constraints, beside the motion handlers); the focus, arrange, map,
 * unmap, key and action paths above them all call in. */
static void     pointer_confine_resolve        (GowlCompositor *self,
                                                gdouble        *x,
                                                gdouble        *y);
static void     pointer_confine_enforce        (GowlCompositor *self);
static void     pointer_confine_focus_changed  (GowlCompositor *self,
                                                GowlClient     *c);
static gboolean pointer_confine_pin_blocks_client (GowlCompositor *self,
                                                   GowlClient     *c);
static void     pointer_confine_check_view     (GowlCompositor *self);
static void     pointer_confine_release_by_user (GowlCompositor *self,
                                                 const gchar    *reason);
static gboolean pointer_confine_escape_pressed (GowlCompositor      *self,
                                                guint32              mods,
                                                const xkb_keysym_t  *syms,
                                                gint                 nsyms,
                                                struct wlr_keyboard *kb,
                                                xkb_keycode_t        keycode);


/* layout helpers */
static void resize_client         (GowlCompositor *self, GowlClient *c,
                                   struct wlr_box geo, gboolean interact);
static void applybounds           (GowlClient *c, struct wlr_box *bbox);
static void setfloating           (GowlCompositor *self, GowlClient *c,
                                   gboolean floating);
static void setfullscreen         (GowlCompositor *self, GowlClient *c,
                                   gboolean fullscreen);
static void setmon                (GowlCompositor *self, GowlClient *c,
                                   GowlMonitor *m, guint32 newtags);

/* client query helpers */
static GowlClient *focustop       (GowlCompositor *self, GowlMonitor *m);
static void xytonode              (GowlCompositor *self, gdouble x, gdouble y,
                                   struct wlr_surface **psurface,
                                   GowlClient **pc, gdouble *nx, gdouble *ny);
static void pointerfocus          (GowlCompositor *self, GowlClient *c,
                                   struct wlr_surface *surface,
                                   gdouble sx, gdouble sy, guint32 time_msec);
static GowlMonitor *xytomon       (GowlCompositor *self,
                                   gdouble x, gdouble y);

/* Macros ported from dwl */
/* Least travel, in layout pixels, for a configured swipe to count. */
#define GOWL_GESTURE_SWIPE_THRESHOLD (60.0)

/* The data of every xdg-activation token gowl mints for its own
 * launches (gowl_compositor_launch_environ()): the address of this
 * byte, which no client-made token (data NULL) can carry. */
static gchar gowl_activation_token_mark;
#define GOWL_ACTIVATION_TOKEN_OURS ((void *)&gowl_activation_token_mark)

#define VISIBLEON(C, M)  ((M) && (C)->mon == (M) && \
	((C)->isoverlay ? (C)->overlay_visible : \
	 (GOWL_CLIENT_PINNED(C) \
	  || ((C)->tags & (M)->tagset[(M)->seltags]) != 0)))
/* There is no fixed TAGMASK: the tags that exist follow the configured
 * tag-count (gowl_compositor_get_tag_mask()).  A fixed nine-bit mask
 * made the keybinds for tags 10 and up mask to nothing. */

/* -----------------------------------------------------------
 * GObject lifecycle
 * ----------------------------------------------------------- */

/*
 * listener_remove:
 * @listener: a listener that may or may not be on a signal
 *
 * Takes @listener off whatever signal it is on.  Safe on one that was
 * never added -- GObject zeroes the instance, so its link is NULL -- and
 * on one already removed, so teardown need not know which of the
 * optional managers gowl_compositor_start() managed to create.
 */
static void
listener_remove(struct wl_listener *listener)
{
	if (listener->link.next == NULL)
		return;
	wl_list_remove(&listener->link);
	wl_list_init(&listener->link);
}

/*
 * remove_compositor_listeners:
 * @self: the compositor being finalized
 *
 * Takes every listener gowl_compositor_start() put on a wlroots object
 * back off it, before anything is destroyed: the list dwl keeps in
 * cleanuplisteners().  wlroots asserts that a signal has no listeners
 * left when its object goes -- XWayland, the keyboard group, the backend,
 * and every global wl_display_destroy() takes with it -- and an assert is
 * an abort.  Nobody noticed because standalone gowl and cmacs --gowl exit
 * with the compositor alive; the tests, cmacs's `gowl-stop' and a start
 * that fails half way are what finalize one.
 *
 * A listener added in gowl_compositor_start() belongs here too;
 * tests/test-teardown-guard.sh checks that it is.  Per-object listeners
 * (clients, outputs, layer surfaces, locks, the lid switch) are not in
 * this list: their own destroy handlers remove them as teardown destroys
 * the objects.
 */
static void
remove_compositor_listeners(GowlCompositor *self)
{
	/* A pending cursor-hint resync would run after everything it
	 * touches is gone.  Not a listener, but it has the same lifetime
	 * problem and this is where that is dealt with. */
	if (self->constraint_resync_idle != NULL) {
		wl_event_source_remove(self->constraint_resync_idle);
		self->constraint_resync_idle = NULL;
	}

	/* The renderer, the output layout and the backend. */
	listener_remove(&self->gpu_reset);
	listener_remove(&self->layout_change);
	listener_remove(&self->new_output);
	listener_remove(&self->new_input);

	/* Shells and protocol managers -- all globals, destroyed with the
	 * display. */
	listener_remove(&self->new_xdg_toplevel);
	listener_remove(&self->new_xdg_popup);
	listener_remove(&self->new_layer_surface);
	listener_remove(&self->new_session_lock);
	listener_remove(&self->new_xdg_decoration);
	listener_remove(&self->request_set_shape);
	listener_remove(&self->gamma_set);
	listener_remove(&self->new_pointer_constraint);
	listener_remove(&self->output_mgr_apply);
	listener_remove(&self->output_mgr_test);
	listener_remove(&self->xdg_activation_request);
	gowl_output_power_finish(self);
	gowl_shortcuts_inhibit_finish(self);
	gowl_text_input_finish(self);
	gowl_input_config_finish(self);
	gowl_input_remap_core_finish(self);

	/* The cursor. */
	listener_remove(&self->cursor_motion);
	listener_remove(&self->cursor_motion_absolute);
	listener_remove(&self->cursor_button);
	listener_remove(&self->cursor_axis);
	listener_remove(&self->cursor_frame);
	listener_remove(&self->cursor_swipe_begin);
	listener_remove(&self->cursor_swipe_update);
	listener_remove(&self->cursor_swipe_end);
	listener_remove(&self->cursor_pinch_begin);
	listener_remove(&self->cursor_pinch_update);
	listener_remove(&self->cursor_pinch_end);
	listener_remove(&self->cursor_hold_begin);
	listener_remove(&self->cursor_hold_end);

	/* The seat, and the keyboard group every keyboard joins. */
	listener_remove(&self->request_cursor);
	listener_remove(&self->request_set_sel);
	listener_remove(&self->request_set_psel);
	listener_remove(&self->seat_set_sel);
	listener_remove(&self->seat_set_psel);
	listener_remove(&self->request_start_drag);
	listener_remove(&self->start_drag);
	listener_remove(&self->drag_destroy);
	listener_remove(&self->kb_key);
	listener_remove(&self->kb_modifiers);

#ifdef GOWL_HAVE_XWAYLAND
	/* The pair wlr_xwayland_destroy() caught first. */
	listener_remove(&self->xwayland_ready);
	listener_remove(&self->new_xwayland_surface);
#endif
}

static void
gowl_compositor_dispose(GObject *object)
{
	GowlCompositor *self;

	self = GOWL_COMPOSITOR(object);
	self->running = FALSE;

	/* The confinement points at a client the teardown below frees.
	 * Dropped silently: there is nobody left to announce it to. */
	self->confine_client = NULL;
	self->confine_suppressed_id = 0;

	/* Release every closing window's held buffer while the renderer
	 * that owns it is still alive. */
	gowl_effects_finish(self);

	if (self->config != NULL)
		g_signal_handlers_disconnect_by_func(
			self->config,
			(gpointer)on_recording_config_notify, self);

	/* Stop any running recording before the indicator's scene nodes go
	 * with the scene: a recording that outlives its indicator is the
	 * one state this feature must never reach. */
	if (self->input_recorder != NULL) {
		gowl_input_recorder_force_stop(self->input_recorder,
		                               "the compositor is shutting down");
		if (self->rec_changed_id != 0) {
			g_signal_handler_disconnect(self->input_recorder,
			                            self->rec_changed_id);
			self->rec_changed_id = 0;
		}
	}
	if (self->rec_stop_source != NULL) {
		wl_event_source_remove(self->rec_stop_source);
		self->rec_stop_source = NULL;
	}
	g_clear_object(&self->input_recorder);
	/* Its bus thread writes an eventfd on the loop that is about to go;
	 * stopping it here joins that thread first. */
	if (self->logind != NULL) {
		gowl_logind_stop(self->logind);
		g_clear_object(&self->logind);
	}
	g_clear_pointer(&self->key_mode, g_free);
	g_clear_pointer(&self->active_profile_name, g_free);

	/* Release GObject sub-object wrappers */
	g_clear_object(&self->seat);
	/* A GowlCursor can outlive us: (gowl-cursor) in cmacs, or a module,
	 * holds a reference.  Its mode getter and setter read through
	 * these, so they go before the compositor does; with them NULL the
	 * getter answers from the object's own field and the setter is a
	 * no-op. */
	if (self->cursor_obj != NULL) {
		self->cursor_obj->compositor      = NULL;
		self->cursor_obj->wlr_cursor      = NULL;
		self->cursor_obj->xcursor_manager = NULL;
	}
	g_clear_object(&self->cursor_obj);
	g_clear_object(&self->kb_group_obj);
	/* The tray's bus thread holds a source on the event loop that is
	 * about to go; stop it before the loop does. */
	gowl_tray_stop(gowl_tray_get_default());
	g_clear_object(&self->idle_mgr);
	g_clear_object(&self->bar);
	g_clear_object(&self->prefix_key_policy);
	g_clear_object(&self->workspace_provider);
	if (self->capture_provider != NULL) {
		g_object_unref(self->capture_provider);
		self->capture_provider = NULL;
	}

	if (self->ext_workspace_manager != NULL) {
		gowl_ext_workspace_manager_unregister(
			self->ext_workspace_manager);
		self->ext_workspace_manager = NULL;
	}

	/* Before the protocol goes: its sessions detach through
	 * gowl_compositor_set_input_capture(NULL), which wants the handler
	 * and the remembered surface in a known state. */
	capture_focus_forget(self);
	if (self->input_capture != NULL
	    && self->input_capture_active_handler != 0) {
		g_signal_handler_disconnect(self->input_capture,
			self->input_capture_active_handler);
		self->input_capture_active_handler = 0;
	}

	if (self->input_capture_protocol != NULL) {
		gowl_input_capture_protocol_unregister(
			self->input_capture_protocol);
		self->input_capture_protocol = NULL;
	}

	G_OBJECT_CLASS(gowl_compositor_parent_class)->dispose(object);
}

static void
gowl_compositor_finalize(GObject *object)
{
	GowlCompositor *self;

	self = GOWL_COMPOSITOR(object);

	/* Tablets and layouts hold no scene resources, so they can go
	 * first and cannot be affected by the teardown below. */
	gowl_tablet_finish(self);
	gowl_layout_registry_finish(self);

	/* Drop external raw-frame sinks while their scene nodes are still valid
	 * (before the scene/display teardown below). */
	g_clear_pointer(&self->wallpaper_sink, gowl_frame_sink_free);
	g_clear_pointer(&self->lock_sink, gowl_frame_sink_free);

	/* Teardown in reverse order of setup, following dwl's cleanup():
	 * our own listeners come off first, as in dwl's cleanuplisteners(),
	 * because wlroots aborts if one is still on a signal when its object
	 * is destroyed. */
	if (self->wl_display != NULL) {
		remove_compositor_listeners(self);
		/* A renderer swap still waiting for the loop never runs. */
		if (self->gpu_reset_idle != NULL) {
			wl_event_source_remove(self->gpu_reset_idle);
			self->gpu_reset_idle = NULL;
		}
		/* Nor does a re-place for a wallpaper that changed. */
		if (self->backdrop_idle != NULL) {
			wl_event_source_remove(self->backdrop_idle);
			self->backdrop_idle = NULL;
		}
		/* Taking the clients down takes a lock client down with them,
		 * and its ::destroy reads "the lock program died, start it
		 * again" -- so stopping a locked compositor launched a fresh
		 * lock program into a session that was ending.  This is the
		 * one exit that is on purpose, like an administrative unlock;
		 * the flag says so, and nothing clears it again. */
		self->lock_override = TRUE;
		wl_display_destroy_clients(self->wl_display);

#ifdef GOWL_HAVE_XWAYLAND
		/* Our own X connection first: it is a client of the server
		 * being destroyed next. */
		if (self->xsync_source != NULL) {
			wl_event_source_remove(self->xsync_source);
			self->xsync_source = NULL;
		}
		g_clear_pointer(&self->xsync, gowl_xwayland_sync_free);
		g_clear_pointer(&self->batch_x_keys, g_array_unref);
		/* Destroy XWayland before the backend/display so it can tear
		 * down its X11 clients cleanly. */
		g_clear_pointer(&self->xwayland, wlr_xwayland_destroy);
#endif

#ifdef GOWL_HAVE_LIBDECOR
		gowl_decor_destroy(self->decor);
		self->decor = NULL;
		g_free(self->parent_wl_display);
		self->parent_wl_display = NULL;
#endif

		if (self->xcursor_mgr != NULL)
			wlr_xcursor_manager_destroy(self->xcursor_mgr);

		if (self->wlr_kb_group != NULL) {
			wlr_keyboard_group_destroy(self->wlr_kb_group);
			self->wlr_kb_group = NULL;
		}

		/* Stage outputs before the backend that owns them. */
		gowl_stage_fini(self);

		if (self->backend != NULL)
			wlr_backend_destroy(self->backend);

		wl_display_destroy(self->wl_display);

		/* Destroy scene after display (monitors already gone) */
		if (self->scene != NULL)
			wlr_scene_node_destroy(&self->scene->tree.node);
	}

	g_list_free(self->monitors);
	g_list_free(self->clients);
	g_list_free(self->fstack);

	if (self->prefloat_pids != NULL)
		g_array_unref(self->prefloat_pids);
	if (self->prefloat_hints != NULL)
		g_array_unref(self->prefloat_hints);
	if (self->pretag_pids != NULL)
		g_array_unref(self->pretag_pids);

	/* The last config a reload made, which the teardown above could
	 * still read.  A config the compositor was given is its owner's to
	 * release, after this. */
	g_clear_object(&self->owned_config);
	g_clear_pointer(&self->declared_modes, g_hash_table_unref);

	G_OBJECT_CLASS(gowl_compositor_parent_class)->finalize(object);
}

/* -----------------------------------------------------------
 * properties
 * ----------------------------------------------------------- */

enum {
	COMPOSITOR_PROP_0 = 0,
	COMPOSITOR_PROP_PREFIX_KEY_POLICY,
	COMPOSITOR_PROP_WORKSPACE_PROVIDER,
	COMPOSITOR_N_PROPS
};

static GParamSpec *compositor_props[COMPOSITOR_N_PROPS] = { NULL };

static void
gowl_compositor_set_property(GObject      *object,
                              guint         prop_id,
                              const GValue *value,
                              GParamSpec   *pspec)
{
	GowlCompositor *self = GOWL_COMPOSITOR(object);

	switch (prop_id) {
	case COMPOSITOR_PROP_PREFIX_KEY_POLICY:
		gowl_compositor_set_prefix_key_policy(
			self,
			(GowlPrefixKeyPolicy *)g_value_get_object(value));
		break;
	case COMPOSITOR_PROP_WORKSPACE_PROVIDER:
		gowl_compositor_set_workspace_provider(
			self,
			(GowlWorkspaceProvider *)g_value_get_object(value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
gowl_compositor_get_property(GObject    *object,
                              guint       prop_id,
                              GValue     *value,
                              GParamSpec *pspec)
{
	GowlCompositor *self = GOWL_COMPOSITOR(object);

	switch (prop_id) {
	case COMPOSITOR_PROP_PREFIX_KEY_POLICY:
		g_value_set_object(value, self->prefix_key_policy);
		break;
	case COMPOSITOR_PROP_WORKSPACE_PROVIDER:
		g_value_set_object(value, self->workspace_provider);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

/* -----------------------------------------------------------
 * class / instance init
 * ----------------------------------------------------------- */

static void
gowl_compositor_class_init(GowlCompositorClass *klass)
{
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);

	object_class->dispose      = gowl_compositor_dispose;
	object_class->finalize     = gowl_compositor_finalize;
	object_class->set_property = gowl_compositor_set_property;
	object_class->get_property = gowl_compositor_get_property;

	/* Hosts may veto compositor-initiated closes of session-owned windows.
	 * TRUE stops emission and suppresses the protocol close request. */
	g_signal_new("client-close-request", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, g_signal_accumulator_true_handled, NULL, NULL,
	             G_TYPE_BOOLEAN, 1, GOWL_TYPE_CLIENT);
	/* Presentation stays in the optional indicator plugin. */
	g_signal_new("toast-requested", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 2, GOWL_TYPE_MONITOR, G_TYPE_STRING);

	/* Emitted after a monitor's effective layout changes, including tag views. */
	g_signal_new("layout-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 2, GOWL_TYPE_MONITOR, G_TYPE_STRING);

	/**
	 * GowlCompositor::pre-arrange:
	 * @compositor: the compositor
	 * @monitor: the output about to be arranged
	 *
	 * Emitted at the start of every arrange of @monitor, before tag
	 * visibility is applied and before its layout runs.  The one place
	 * a module can change which windows float -- and so which ones the
	 * layout tiles -- for the arrange that is happening, rather than
	 * scheduling another.  A handler must not arrange (that recurses):
	 * use gowl_compositor_float_in_place() and
	 * gowl_compositor_place_client(), which do not.
	 */
	g_signal_new("pre-arrange", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 1, GOWL_TYPE_MONITOR);

	/**
	 * GowlCompositor::arranged:
	 * @compositor: the compositor
	 * @monitor: the output just arranged
	 *
	 * Emitted at the end of every arrange of @monitor: visibility,
	 * stacking and the layout have all settled.  For a surface that
	 * depends on what the output shows -- a dock hidden under a
	 * fullscreen window, say.
	 */
	g_signal_new("arranged", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 1, GOWL_TYPE_MONITOR);

	/**
	 * GowlCompositor::interactive-ended:
	 * @compositor: the compositor
	 * @client: (nullable): the window that was moved or resized
	 * @mode: the #GowlCursorMode the grab was, %GOWL_CURSOR_MODE_MOVE
	 *   or %GOWL_CURSOR_MODE_RESIZE
	 * @x: the cursor's layout x where the grab ended
	 * @y: the cursor's layout y where the grab ended
	 * @cancelled: %TRUE when the grab was abandoned rather than let
	 *   go of -- the window unmapped, was minimized, staged or adopted
	 *   as an overlay -- so it was NOT placed where the cursor is
	 *
	 * A move or resize grab ended.  Emitted once per grab, by every
	 * path that ends one: the last button coming up, the lock coming
	 * up, and an abandon.  On the release and the lock the window has
	 * already been put on the monitor under the cursor.  What a drop
	 * means -- an edge snap, a corner maximize -- is decided here, not
	 * from the button: the release that ends the grab is the
	 * compositor's, and it ends the grab before a module is offered it.
	 */
	g_signal_new("interactive-ended", G_TYPE_FROM_CLASS(klass),
	             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 5,
	             GOWL_TYPE_CLIENT, G_TYPE_INT, G_TYPE_DOUBLE, G_TYPE_DOUBLE,
	             G_TYPE_BOOLEAN);

	/**
	 * GowlCompositor::client-minimized:
	 * @compositor: the compositor
	 * @client: the window
	 * @minimized: %TRUE when it was just minimized, %FALSE restored
	 *
	 * See gowl_compositor_minimize_client().
	 */
	g_signal_new("client-minimized", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 2, GOWL_TYPE_CLIENT,
	             G_TYPE_BOOLEAN);

	/**
	 * GowlCompositor::output-power-changed:
	 * @compositor: the compositor
	 * @monitor: the output
	 * @on: %TRUE if it was just powered on, %FALSE if off
	 *
	 * An output was powered off or on -- by the `output-power'
	 * action, a wlr-output-power-management client, the dpms timeout
	 * or the input that ended it.  Not emitted for the lid policy,
	 * which disables rather than powers off.
	 */
	g_signal_new("output-power-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 2, GOWL_TYPE_MONITOR, G_TYPE_BOOLEAN);

	/**
	 * GowlCompositor::client-title-changed:
	 * @compositor: the compositor
	 * @client: the window
	 *
	 * A window's title or app id changed.  Anything that draws titles
	 * -- the tabbed layout's strip, a bar -- redraws from here rather
	 * than polling.
	 */
	g_signal_new("client-title-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 1, GOWL_TYPE_CLIENT);

	/**
	 * GowlCompositor::monitor-hdr-changed:
	 * @compositor: the compositor
	 * @monitor: the output
	 * @on: %TRUE if it is now in HDR
	 *
	 * An output was switched between HDR and SDR.  The bar's display
	 * panel and anything else showing the state follows this rather
	 * than polling, since the switch can come from a keybind, the
	 * socket, Lisp or a config reload.
	 */
	g_signal_new("monitor-hdr-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 2, GOWL_TYPE_MONITOR,
	             G_TYPE_BOOLEAN);

	/**
	 * GowlCompositor::lock-changed:
	 * @compositor: the compositor
	 * @locked: %TRUE if the session is now locked
	 *
	 * The session was locked or unlocked, by any route: a keybind, the
	 * idle timer, `loginctl lock-session', a suspend, a lock client
	 * starting or finishing.  One signal for every route, because the
	 * things that care -- logind's locked hint, the bar, Emacs putting
	 * its secrets away -- care about the state and not about who asked
	 * for it.
	 */
	g_signal_new("lock-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_BOOLEAN);

	/**
	 * GowlCompositor::monitor-added:
	 * @compositor: the compositor
	 * @monitor: the output that appeared
	 *
	 * An output was plugged in (or found at startup) and is configured
	 * and in the layout.  Anything that watches a monitor's own signals
	 * connects here as well, since a monitor that appears later has
	 * none of the handlers the ones present at startup were given.
	 */
	g_signal_new("monitor-added", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 1, GOWL_TYPE_MONITOR);

	/**
	 * GowlCompositor::monitor-removed:
	 * @compositor: the compositor
	 * @monitor: the output that went
	 *
	 * An output was unplugged.  Emitted while the monitor is still
	 * alive but already out of the compositor's list, so a handler may
	 * read its name and drop what it keyed on it; the compositor drops
	 * its reference as soon as the emission returns.  A handler that
	 * keeps a reference (or runs later, as every cmacs Lisp handler
	 * does) holds a GONE monitor: its wlr_output is NULL, every
	 * gowl_monitor_*() accessor answers "nothing", and
	 * gowl_monitor_get_name() still gives the name it had.
	 */
	g_signal_new("monitor-removed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 1, GOWL_TYPE_MONITOR);

	/**
	 * GowlCompositor::output-profile-changed:
	 * @compositor: the compositor
	 * @name: the profile now in force, or "" for none
	 *
	 * An output came or went (or the config was reloaded) and a
	 * different `profiles:` entry now matches the connected outputs.
	 * Emitted after the profile's settings were applied.
	 */
	g_signal_new("output-profile-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * GowlCompositor::mode-changed:
	 * @compositor: the compositor
	 * @mode: the key mode now in force; "default" for none
	 *
	 * The `mode' action entered or left a key mode.  A bar shows it,
	 * an embedder can mirror it.
	 */
	g_signal_new("mode-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * GowlCompositor::keyboard-layout-changed:
	 * @compositor: the compositor
	 * @name: the layout's name as the keymap gives it
	 * @index: its index in the configured list
	 *
	 * The active XKB layout changed -- by the `switch-layout' action,
	 * an xkb option such as grp:alt_shift_toggle, or a reload that
	 * installed a new keymap.
	 */
	g_signal_new("keyboard-layout-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	             0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_UINT);

	/**
	 * GowlCompositor:prefix-key-policy:
	 *
	 * A pluggable #GowlPrefixKeyPolicy that the compositor queries on
	 * every key press.  When set and the policy returns %TRUE for a
	 * press, the focus-redirect path kicks in and the key is routed
	 * to the Emacs client (used by cmacs `--gowl`).  %NULL by default
	 * for standalone/nested gowl — no redirect happens then.
	 */
	compositor_props[COMPOSITOR_PROP_PREFIX_KEY_POLICY] =
		g_param_spec_object("prefix-key-policy",
		                     "Prefix Key Policy",
		                     "Policy that decides when key presses "
		                     "redirect focus to Emacs",
		                     GOWL_TYPE_PREFIX_KEY_POLICY,
		                     G_PARAM_READWRITE
		                     | G_PARAM_EXPLICIT_NOTIFY
		                     | G_PARAM_STATIC_STRINGS);

	compositor_props[COMPOSITOR_PROP_WORKSPACE_PROVIDER] =
		g_param_spec_object("workspace-provider",
		                     "Workspace Provider",
		                     "Pluggable workspace manager.  When "
		                     "non-NULL the compositor emits the "
		                     "workspace-* signals on behalf of the "
		                     "provider.  Default (NULL) disables "
		                     "workspaces entirely (standalone behaviour).",
		                     GOWL_TYPE_WORKSPACE_PROVIDER,
		                     G_PARAM_READWRITE
		                     | G_PARAM_EXPLICIT_NOTIFY
		                     | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class,
	                                   COMPOSITOR_N_PROPS,
	                                   compositor_props);

	/**
	 * GowlCompositor::startup:
	 * @compositor: the #GowlCompositor that emitted the signal
	 *
	 * Emitted after the compositor has been successfully started.
	 */
	compositor_signals[SIGNAL_STARTUP] =
		g_signal_new("startup",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlCompositor::shutdown:
	 * @compositor: the #GowlCompositor that emitted the signal
	 *
	 * Emitted when the compositor is about to shut down.
	 */
	compositor_signals[SIGNAL_SHUTDOWN] =
		g_signal_new("shutdown",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlCompositor::renderer-replaced:
	 * @compositor: the #GowlCompositor that emitted the signal
	 *
	 * Emitted after a GPU reset, once a new renderer has taken over from
	 * the one wlroots reported lost.  Every texture made with the old
	 * renderer is gone by then, and for a scene buffer whose wlr_buffer
	 * was released once uploaded -- anything drawn once and handed to
	 * the scene, a wallpaper or a bar -- that texture was the only copy
	 * of its pixels.  A module that draws into scene buffers of its own
	 * redraws them here; until it does they show nothing.  Client
	 * windows come back by themselves, on their next commit.
	 */
	compositor_signals[SIGNAL_RENDERER_REPLACED] =
		g_signal_new("renderer-replaced",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             0);

	/**
	 * GowlCompositor::pointer-confine-changed:
	 * @compositor: the #GowlCompositor that emitted the signal
	 * @active: %TRUE when a compositor confinement began (or moved to
	 *   another window), %FALSE when it ended
	 * @client: (nullable): the #GowlClient now confined to, or %NULL
	 *   when @active is %FALSE
	 * @reason: why: "manual", "rule", "escape", "focus", "unmap",
	 *   "destroy", "lock", "workspace", "menu"
	 *
	 * The compositor started or stopped holding the pointer inside a
	 * window on the user's behalf (see gowl_compositor_confine_pointer()).
	 * A client's own pointer-constraints-v1 lock or confinement does not
	 * emit this.  cmacs draws its mode-line indicator from it; the IPC
	 * stream carries the same news as `EVENT pointer-confine'.
	 */
	compositor_signals[SIGNAL_POINTER_CONFINE_CHANGED] =
		g_signal_new("pointer-confine-changed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             3,
		             G_TYPE_BOOLEAN,
		             GOWL_TYPE_CLIENT,
		             G_TYPE_STRING);

	/**
	 * GowlCompositor::module-event:
	 * @compositor: the #GowlCompositor that emitted the signal
	 * @module: the module's name, e.g. "broadcast"
	 * @text: what happened, the same text as the IPC event line
	 *
	 * A module announced a change of state, through
	 * gowl_compositor_emit_module_event().  The IPC stream carries the
	 * same news as `EVENT MODULE TEXT'; this is the in-process form, for
	 * an embedder that has no IPC socket (cmacs relays it to the Lisp
	 * hook `cmacs-gowl-module-event-functions').
	 */
	compositor_signals[SIGNAL_MODULE_EVENT] =
		g_signal_new("module-event",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             2,
		             G_TYPE_STRING,
		             G_TYPE_STRING);

	/**
	 * GowlCompositor::ipc-changed:
	 * @compositor: the #GowlCompositor that emitted the signal
	 * @ipc: (nullable): the IPC server now in use, or %NULL for none
	 *
	 * gowl_compositor_set_ipc() gave the compositor another server.  A
	 * module that adds JSON-RPC methods registers them on the new one
	 * here: under cmacs the server is started from Lisp, after the
	 * modules have started (the hotkey module does this).
	 */
	compositor_signals[SIGNAL_IPC_CHANGED] =
		g_signal_new("ipc-changed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             GOWL_TYPE_IPC);

	/**
	 * GowlCompositor::client-pre-map:
	 * @compositor: the #GowlCompositor that emitted the signal
	 * @client: the #GowlClient that is about to be placed
	 *
	 * Emitted during on_client_map() *before* the client is
	 * assigned to a monitor or placed by the layout engine.  At
	 * this point the client's @app_id, @title, and initial @geom
	 * are readable but @mon and @tags are still zero.
	 *
	 * Handlers can mutate @client to influence initial placement:
	 * set @c->isfloating to force a floating spawn; set @c->geom
	 * to pin a geometry; read @c->app_id and @c->title to drive
	 * rule matching.  A handler that wants to override the target
	 * monitor or tag mask should stash its choice in the client's
	 * transient rule-override fields via gowl_client_set_rule_
	 * override() — the compositor consumes those after the signal
	 * returns.
	 *
	 * This is the extension point used by the windowrules module
	 * to apply float/tag/monitor rules without causing a visible
	 * tile→float flicker.
	 */
	compositor_signals[SIGNAL_CLIENT_PRE_MAP] =
		g_signal_new("client-pre-map",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             G_TYPE_OBJECT);

	/**
	 * GowlCompositor::client-added:
	 * @compositor: the #GowlCompositor that emitted the signal
	 * @client: the #GowlClient that was mapped
	 *
	 * Emitted when a new client surface has been mapped and is
	 * ready for display.  The client has already been inserted
	 * into the compositor's client list and assigned a monitor.
	 */
	/**
	 * GowlCompositor::stage-changed:
	 * @compositor: the compositor
	 * @client: the window
	 * @what: "staged", "presented", "ready", "closed" or "refused"
	 * @note: (nullable): the ready note, for "ready"; why, for
	 *   "refused"
	 *
	 * A window went onto a stage, off it, was marked ready by the
	 * program driving it, or closed while staged (gowl-stage.c).
	 * "refused": it was to map staged and no stage could be had, so
	 * it mapped minimized -- never on screen, never focused.
	 */
	compositor_signals[SIGNAL_STAGE_CHANGED] =
		g_signal_new("stage-changed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             3,
		             G_TYPE_OBJECT,
		             G_TYPE_STRING,
		             G_TYPE_STRING);

	compositor_signals[SIGNAL_CLIENT_ADDED] =
		g_signal_new("client-added",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             G_TYPE_OBJECT);

	/**
	 * GowlCompositor::client-removed:
	 * @compositor: the #GowlCompositor that emitted the signal
	 * @client: the #GowlClient that is being unmapped
	 *
	 * Emitted when a client surface is about to be unmapped.
	 * The client is still in the compositor's client list when
	 * this signal fires; it is removed immediately after.
	 */
	compositor_signals[SIGNAL_CLIENT_REMOVED] =
		g_signal_new("client-removed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             G_TYPE_OBJECT);

	/**
	 * GowlCompositor::focus-changed:
	 * @compositor: the #GowlCompositor that emitted the signal
	 * @client: (nullable): the #GowlClient that gained focus,
	 *   or %NULL if focus was cleared
	 *
	 * Emitted when the focused client changes.  This is a
	 * compositor-level mirror of GowlSeat::focus-changed.
	 */
	compositor_signals[SIGNAL_FOCUS_CHANGED] =
		g_signal_new("focus-changed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             G_TYPE_OBJECT);

	/**
	 * GowlCompositor::frame-rendered:
	 * @self: the compositor
	 * @monitor: the #GowlMonitor that just rendered a frame
	 *
	 * Emitted on the compositor dispatch thread after a monitor
	 * completes its frame render.  Signal handlers run on the
	 * same thread that owns the wlroots renderer and EGL context,
	 * so they can safely call screenshot APIs.
	 *
	 * Only for frames that are drawn: an output is drawn when something
	 * on it changed, so an unchanging screen emits nothing.  A handler
	 * that needs a steady stream asks for each next frame with
	 * wlr_output_schedule_frame() on the monitor's output.
	 *
	 * Used by the recording module to capture frames.
	 */
	compositor_signals[SIGNAL_FRAME_RENDERED] =
		g_signal_new("frame-rendered",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             G_TYPE_OBJECT);

	/**
	 * GowlCompositor::workspace-created:
	 * @self: the compositor
	 * @workspace: the new #GowlWorkspace
	 *
	 * Emitted after a workspace is allocated by the installed
	 * #GowlWorkspaceProvider.  Consumers use this to mirror the
	 * workspace set into their own data structures (Elisp
	 * frame↔workspace table, external bar protocol, etc.).
	 */
	compositor_signals[SIGNAL_WORKSPACE_CREATED] =
		g_signal_new("workspace-created",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             GOWL_TYPE_WORKSPACE);

	/**
	 * GowlCompositor::workspace-switched:
	 * @self: the compositor
	 * @from: (nullable): the previously-active workspace
	 * @to: (nullable): the newly-active workspace
	 *
	 * Emitted whenever the active workspace changes.  Either side
	 * may be %NULL (initial activation, final destruction).
	 */
	compositor_signals[SIGNAL_WORKSPACE_SWITCHED] =
		g_signal_new("workspace-switched",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             2,
		             GOWL_TYPE_WORKSPACE,
		             GOWL_TYPE_WORKSPACE);

	/**
	 * GowlCompositor::workspace-destroyed:
	 * @self: the compositor
	 * @workspace: the removed #GowlWorkspace
	 *
	 * Emitted just before the workspace's reference is dropped by
	 * the provider.  Listeners that track workspace state by id
	 * must update their indexes here.
	 */
	compositor_signals[SIGNAL_WORKSPACE_DESTROYED] =
		g_signal_new("workspace-destroyed",
		             G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST,
		             0,
		             NULL, NULL,
		             NULL,
		             G_TYPE_NONE,
		             1,
		             GOWL_TYPE_WORKSPACE);
}

static void
gowl_compositor_init(GowlCompositor *self)
{
	/* GObject already zeroes the allocation; just set non-zero defaults */

	/* How long a targeted delivery waits for Xwayland per step
	 * (gowl-client-input.c).  Generous: a wine client takes focus
	 * itself through WM_TAKE_FOCUS and answers on its own schedule. */
	self->delivery_timeout_ms = 80;

	/* default colours (grey background, white focus border) */
	self->root_color[0] = 0.3f;
	self->root_color[1] = 0.3f;
	self->root_color[2] = 0.3f;
	self->root_color[3] = 1.0f;
	self->fullscreen_bg_color[0] = 0.1f;
	self->fullscreen_bg_color[1] = 0.1f;
	self->fullscreen_bg_color[2] = 0.1f;
	self->fullscreen_bg_color[3] = 1.0f;

	/* The recorder exists from construction so every entry point can
	 * ask it questions without a NULL check that would answer
	 * "not recording" for the wrong reason.  It refuses to start
	 * until consent arrives from the config. */
	self->input_recorder = gowl_input_recorder_new();
	self->rec_changed_id = g_signal_connect(
		self->input_recorder, "changed",
		G_CALLBACK(on_recording_changed), self);

	wl_list_init(&self->lock_surfaces);

	self->prefloat_pids = g_array_new(FALSE, FALSE, sizeof(pid_t));
	self->prefloat_hints = g_array_new(FALSE, FALSE,
	                                    sizeof(GowlPrefloatHintEntry));
	self->pretag_pids = g_array_new(FALSE, FALSE,
	                                 sizeof(GowlPretagEntry));
}

/* -----------------------------------------------------------
 * Public API
 * ----------------------------------------------------------- */

/**
 * gowl_compositor_new:
 *
 * Creates a new #GowlCompositor.
 *
 * Returns: (transfer full): a newly allocated #GowlCompositor
 */
GowlCompositor *
gowl_compositor_new(void)
{
	return (GowlCompositor *)g_object_new(GOWL_TYPE_COMPOSITOR, NULL);
}

/**
 * gowl_compositor_set_config:
 * @self: a #GowlCompositor
 * @config: (transfer none): the #GowlConfig to use
 *
 * Stores a borrowed reference to the config object.
 */
void
gowl_compositor_set_config(
	GowlCompositor *self,
	GowlConfig     *config
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->config != NULL && self->config != config)
		g_signal_handlers_disconnect_by_func(
			self->config,
			(gpointer)on_recording_config_notify, self);

	self->config = config;

	/* Follow the two recording keys rather than reading them once.
	 * Every reload path -- the MCP tool, the cmacs DEFUN, a C config --
	 * goes through g_object_set on the config, and a consent flag that
	 * only took effect at startup would be a switch nobody could turn
	 * back off without restarting their desktop. */
	if (config != NULL) {
		g_signal_connect(config, "notify::input-recording",
		                 G_CALLBACK(on_recording_config_notify), self);
		g_signal_connect(config, "notify::input-recording-deny-apps",
		                 G_CALLBACK(on_recording_config_notify), self);
		gowl_compositor_apply_input_recording_config(self);
	}

	/* A replaced config may say something else about
	 * `force-seat-keyboard'.  A no-op before the seat exists; start()
	 * announces it then. */
	gowl_compositor_update_seat_capabilities(self);

	/* The key mode in force came from the old config's binds.  A new
	 * one that dropped or renamed it left the compositor in a mode no
	 * bind declares -- every key went to applications, none got back
	 * out -- so a reload (any path: the keybind, the socket, cmacs)
	 * falls back to the default mode instead. */
	if (self->key_mode != NULL
	    && !gowl_compositor_key_mode_is_declared(self, self->key_mode)) {
		g_message("key mode '%s' is not in the new config; back to "
		          "the default mode", self->key_mode);
		gowl_compositor_set_key_mode(self, NULL);
	}
}

/**
 * gowl_compositor_get_config:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the current #GowlConfig
 */
GowlConfig *
gowl_compositor_get_config(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->config;
}

/* Forward declaration -- the per-monitor helper lives near the
 * other output-callback code further down. */
static void
apply_monitor_yaml_config(GowlCompositor *self, GowlMonitor *m);
static gboolean
monitor_lid_holds_off(GowlCompositor *self, GowlMonitor *m);

/**
 * gowl_compositor_apply_monitor_configs:
 * @self: a #GowlCompositor
 *
 * Public wrapper that iterates currently-attached monitors and
 * applies the YAML `monitors:` overrides to each.  See header
 * for full semantics.
 */
void
gowl_compositor_apply_monitor_configs(GowlCompositor *self)
{
	GList *ml;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	/* A reload may have rewritten the profiles; the pointer we hold
	 * belongs to the old config either way.  The name survives, so
	 * the same profile re-read is not a change. */
	self->active_profile = NULL;
	if (!gowl_compositor_select_output_profile(self)) {
		for (ml = self->monitors; ml != NULL; ml = ml->next) {
			GowlMonitor *m = (GowlMonitor *)ml->data;
			apply_monitor_yaml_config(self, m);
		}
	}
	/* The config may have switched an output on or off: the lid's
	 * rule (internal panel off while shut, with something else lit)
	 * is decided again over the result. */
	gowl_compositor_update_lid_outputs(self);
}

/**
 * profile_matches_outputs:
 *
 * Every output the profile names is connected.
 */
static gboolean
profile_matches_outputs(GowlCompositor *self, const GowlOutputProfile *p)
{
	GHashTableIter iter;
	gpointer k;

	g_hash_table_iter_init(&iter, p->outputs);
	while (g_hash_table_iter_next(&iter, &k, NULL)) {
		GList *ml;
		gboolean found = FALSE;

		for (ml = self->monitors; ml != NULL && !found; ml = ml->next) {
			GowlMonitor *m = (GowlMonitor *)ml->data;

			if (m->wlr_output == NULL)
				continue;
			found = gowl_config_output_key_matches((const gchar *)k,
				m->wlr_output->name, m->wlr_output->make,
				m->wlr_output->model, m->wlr_output->serial);
		}
		if (!found)
			return FALSE;
	}
	return TRUE;
}

/**
 * gowl_compositor_get_output_profile:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the name of the profile in force
 */
const gchar *
gowl_compositor_get_output_profile(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	return self->active_profile_name;
}

/**
 * gowl_compositor_select_output_profile:
 * @self: a #GowlCompositor
 *
 * The first profile all of whose outputs are connected wins, kanshi
 * style, so a "docked" profile listed before "mobile" takes over the
 * moment the desk monitor is plugged in and "mobile" comes back when
 * it is pulled.  A change re-applies every monitor's configuration,
 * since the outputs the profile does not mention fall back to
 * `monitors:` and may need their old settings again.
 *
 * Returns: %TRUE if the profile in force changed
 */
gboolean
gowl_compositor_select_output_profile(GowlCompositor *self)
{
	const GowlOutputProfile *chosen = NULL;
	GList *l;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	if (self->config == NULL)
		return FALSE;

	for (l = gowl_config_get_output_profiles(self->config); l != NULL;
	     l = l->next) {
		const GowlOutputProfile *p = (const GowlOutputProfile *)l->data;

		if (profile_matches_outputs(self, p)) {
			chosen = p;
			break;
		}
	}
	self->active_profile = chosen;
	if (g_strcmp0(chosen != NULL ? chosen->name : NULL,
	              self->active_profile_name) == 0)
		return FALSE;
	g_free(self->active_profile_name);
	self->active_profile_name = chosen != NULL ? g_strdup(chosen->name) : NULL;
	g_debug("output profile: %s", chosen != NULL ? chosen->name : "(none)");
	for (l = self->monitors; l != NULL; l = l->next)
		apply_monitor_yaml_config(self, (GowlMonitor *)l->data);
	g_signal_emit_by_name(self, "output-profile-changed",
	                      chosen != NULL ? chosen->name : "");
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT profile %s",
		                    chosen != NULL ? chosen->name : "");
	return TRUE;
}

/**
 * gowl_compositor_set_module_manager:
 * @self: a #GowlCompositor
 * @mgr: (transfer none): the #GowlModuleManager to use
 *
 * Stores a borrowed reference to the module manager.
 */
void
gowl_compositor_set_module_manager(
	GowlCompositor  *self,
	GowlModuleManager *mgr
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	self->module_mgr = mgr;
}

/**
 * gowl_compositor_set_ipc:
 * @self: a #GowlCompositor
 * @ipc: (transfer none) (nullable): the #GowlIpc server to use
 *
 * Stores a borrowed reference to the IPC server.  The compositor
 * will push state events to subscribed clients when state changes.
 */
void
gowl_compositor_set_ipc(
	GowlCompositor *self,
	GowlIpc        *ipc
){
	gboolean changed;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	/* A server being replaced stops hearing about this compositor. */
	changed = self->ipc != ipc;
	if (self->ipc != NULL && self->ipc != ipc)
		gowl_compositor_ipc_uninstall_methods(self, self->ipc);
	self->ipc = ipc;
	/* The socket answers with the compositor's commands from here on:
	 * core queries and actions, then every module command -- and in
	 * the JSON-RPC dialect, the wire protocol's methods.  Both launch
	 * paths (gowl's main() and cmacs's `gowl-start-ipc') come through
	 * here, so both speak the same protocol. */
	if (ipc != NULL) {
		gowl_ipc_set_command_handler(ipc, ipc_command_handler, self);
		gowl_compositor_ipc_install_methods(self, ipc);
	}
	if (changed)
		g_signal_emit(self, compositor_signals[SIGNAL_IPC_CHANGED], 0, ipc);
}

static gchar *
ipc_command_handler(GowlIpc *ipc, const gchar *line, gpointer data)
{
	(void)ipc;
	return gowl_compositor_ipc_command_external((GowlCompositor *)data,
	                                            line);
}

void
gowl_compositor_set_key_intercept(
	GowlCompositor      *self,
	GowlKeyInterceptFunc func,
	gpointer              user_data
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	self->key_intercept_func = func;
	self->key_intercept_data = user_data;
}

void
gowl_compositor_set_custom_action_handler(
	GowlCompositor      *self,
	GowlCustomActionFunc func,
	gpointer             user_data
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	self->custom_action_func = func;
	self->custom_action_data = user_data;
}

/* Forget the surface remembered at activation, without touching it. */
static void
capture_focus_forget(GowlCompositor *self)
{
	if (self->capture_kb_focus == NULL)
		return;
	wl_list_remove(&self->capture_kb_focus_destroy.link);
	self->capture_kb_focus = NULL;
}

static void
on_capture_kb_focus_destroy(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;

	(void)data;
	self = wl_container_of(listener, self, capture_kb_focus_destroy);
	capture_focus_forget(self);
}

/*
 * Capture activated: take the keyboard away from the local client.
 *
 * A key pressed before the crossing was delivered locally; its release
 * arrives after it and is diverted to the other machine, so the local
 * client never hears it.  Held Shift stays held, and an ordinary key
 * auto-repeats in the window under the frozen cursor for as long as
 * the pointer is away.  wl_keyboard.leave is the protocol's answer: a
 * client that receives it treats every key as released.  The surface
 * is remembered so the same one gets the keyboard back.
 */
static void
capture_focus_drop(GowlCompositor *self)
{
	struct wlr_surface *focused;

	if (self->wlr_seat == NULL)
		return;
	capture_focus_forget(self);

	/*
	 * The pointer leaves this machine with whatever it was holding
	 * here let go of.  A barrier crossed mid-drag used to leave the
	 * implicit grab up (PRESSED, the pointer pinned to the window the
	 * press went to) or a move still following the pointer, and the
	 * release went to the other machine -- so on the way back the
	 * pointer was stuck to a window nobody was pressing.  A move or a
	 * resize ends where it is (end_interactive(), which also releases
	 * every button the seat holds); a plain press is released to the
	 * window that had it.  The compositor's own list is emptied too:
	 * the releases of these buttons will be the other machine's.
	 */
	if (self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	    || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE)
		end_interactive(self, 0);
	else
		seat_release_all_held_buttons(self, 0);
	if (self->cursor_mode == GOWL_CURSOR_MODE_PRESSED)
		self->cursor_mode = GOWL_CURSOR_MODE_NORMAL;
	self->held_count = 0;

	/* A grabbed keyboard -- a launcher's, an X11 popup's, the lock
	 * screen's -- is not a client's to lose.  The focus gate would
	 * refuse to hand it back, so it is not taken.  Every key is
	 * diverted regardless; only the leave is withheld. */
	if (self->locked || gowl_compositor_keyboard_is_grabbed(self))
		return;
	focused = self->wlr_seat->keyboard_state.focused_surface;
	if (focused == NULL)
		return;
	self->capture_kb_focus = focused;
	self->capture_kb_focus_destroy.notify = on_capture_kb_focus_destroy;
	wl_signal_add(&focused->events.destroy, &self->capture_kb_focus_destroy);
	wlr_seat_keyboard_notify_clear_focus(self->wlr_seat);
}

/*
 * Capture released: give the keyboard back, with the truth.
 *
 * Through gowl_compositor_focus_client(), the gated path, and not a
 * seat enter of our own: tests/test-close-guard.sh allows the seat's
 * keyboard focus to move from four vetted places only, because a fifth
 * that skipped the focus gate is how a launcher ends up visible but
 * deaf.  Its enter carries the keys the keyboard currently has down
 * and the current modifiers, so a key still physically held is pressed
 * again for the client and a modifier or lock toggled while the
 * pointer was away is corrected -- the local seat heard none of those
 * changes, because on_kb_modifiers diverts them too.  Nothing is done
 * if something else focused a surface in the meantime; that decision
 * was made deliberately and later.
 */
static void
capture_focus_restore(GowlCompositor *self)
{
	struct wlr_surface *surface = self->capture_kb_focus;
	GowlClient         *c;

	capture_focus_forget(self);
	if (surface == NULL || self->wlr_seat == NULL
	    || self->wlr_seat->keyboard_state.focused_surface != NULL)
		return;

	c = client_for_surface(self, surface);
	if (c != NULL)
		gowl_compositor_focus_client(self, c, FALSE);
}

static void
on_input_capture_active_changed(GowlInputCapture *capture,
                                gboolean          active,
                                gpointer          user_data)
{
	GowlCompositor *self = (GowlCompositor *)user_data;

	(void)capture;
	if (active)
		capture_focus_drop(self);
	else
		capture_focus_restore(self);
}

void
gowl_compositor_set_input_capture(
	GowlCompositor   *self,
	GowlInputCapture *capture
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->input_capture == capture)
		return;

	if (self->input_capture != NULL) {
		if (self->input_capture_active_handler != 0)
			g_signal_handler_disconnect(self->input_capture,
				self->input_capture_active_handler);
		self->input_capture_active_handler = 0;
		/* A session torn down mid-capture never deactivates; the
		 * keyboard still has to come back. */
		capture_focus_restore(self);
	}

	self->input_capture = capture;

	if (capture != NULL)
		self->input_capture_active_handler = g_signal_connect(capture,
			"active-changed",
			G_CALLBACK(on_input_capture_active_changed), self);
}

GowlInputCapture *
gowl_compositor_get_input_capture(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->input_capture;
}


/* ---------------------------------------------------------------
 * Input recording (teach-a-task).
 *
 * A passive observer of *real* input.  The taps live in the
 * wlr_cursor and keyboard listeners, which the injection helpers
 * below deliberately bypass -- they drive wlr_seat_*_notify_*
 * directly -- so gowl's own synthetic input is never recorded and no
 * captured value can come back round as a synthetic timestamp.
 *
 * (gowl advertises wlr_virtual_pointer_v1 and wlr_virtual_keyboard_v1
 * but listens to neither manager's new_virtual_* signal, so a client
 * binding either global reaches nothing at all today -- not clients,
 * not these listeners, not the recorder.  If a listener is ever added,
 * as dwl has one, those devices land in the same keyboard group and
 * wlr_cursor the taps sit on and become indistinguishable from
 * hardware here.  Re-read this comment then; do not assume it still
 * holds.  Recorded in docs/input-recording.org.)
 * --------------------------------------------------------------- */

/* Thickness of the on-screen recording frame, in layout pixels. */
#define GOWL_REC_INDICATOR_THICKNESS (6)

/* Deliberately saturated: the indicator's whole job is to be
 * impossible to mistake for a window border. */
static const float rec_indicator_color[4] = { 0.95f, 0.09f, 0.13f, 0.9f };

/**
 * recording_indicator_sync:
 *
 * Raises or lowers the frame that says a recording is running.  Four
 * thin rects around the output layout's extents, parented directly
 * under the scene root -- xytonode only searches self->layers[], so
 * they can never take a click.
 *
 * Called from the recorder's "changed" signal and from every place the
 * output layout is resized, so the frame follows a monitor being
 * plugged in mid-recording.
 */
static void
recording_indicator_sync(GowlCompositor *self)
{
	struct wlr_box full;
	gboolean       active;
	gint           i;
	gint           t;
	gint           side_h;

	if (self->scene == NULL || self->output_layout == NULL)
		return;

	active = self->input_recorder != NULL
	         && gowl_input_recorder_is_active(self->input_recorder);

	if (!active) {
		for (i = 0; i < 4; i++) {
			if (self->rec_indicator[i] == NULL)
				continue;
			wlr_scene_node_destroy(&self->rec_indicator[i]->node);
			self->rec_indicator[i] = NULL;
		}
		return;
	}

	wlr_output_layout_get_box(self->output_layout, NULL, &full);
	if (wlr_box_empty(&full))
		return;

	t = GOWL_REC_INDICATOR_THICKNESS;
	if (full.height < 2 * t || full.width < 2 * t)
		t = 1;
	side_h = full.height - 2 * t;
	if (side_h < 1)
		side_h = 1;

	for (i = 0; i < 4; i++) {
		if (self->rec_indicator[i] == NULL)
			self->rec_indicator[i] = wlr_scene_rect_create(
				&self->scene->tree, 1, 1,
				rec_indicator_color);
		if (self->rec_indicator[i] == NULL)
			return;
	}

	wlr_scene_rect_set_size(self->rec_indicator[0], full.width, t);
	wlr_scene_node_set_position(&self->rec_indicator[0]->node,
	                            full.x, full.y);

	wlr_scene_rect_set_size(self->rec_indicator[1], full.width, t);
	wlr_scene_node_set_position(&self->rec_indicator[1]->node,
	                            full.x, full.y + full.height - t);

	wlr_scene_rect_set_size(self->rec_indicator[2], t, side_h);
	wlr_scene_node_set_position(&self->rec_indicator[2]->node,
	                            full.x, full.y + t);

	wlr_scene_rect_set_size(self->rec_indicator[3], t, side_h);
	wlr_scene_node_set_position(&self->rec_indicator[3]->node,
	                            full.x + full.width - t, full.y + t);

	/* Above everything, including the session-lock block layer: an
	 * indicator a fullscreen window can cover is not an indicator. */
	for (i = 0; i < 4; i++) {
		wlr_scene_node_set_enabled(&self->rec_indicator[i]->node, TRUE);
		wlr_scene_node_raise_to_top(&self->rec_indicator[i]->node);
	}
}

/**
 * backdrops_sync:
 *
 * Stretch the two full-screen rectangles over the whole output layout:
 * the desktop background, and the opaque sheet the session lock hides
 * behind.
 *
 * The lock backdrop is the one that matters.  It is created 0x0 and was
 * never resized, so it covered nothing at all -- and it is what stands
 * between a viewer and the desktop in the two cases the lock protocol
 * exists for: the gap before a lock client has drawn its first frame,
 * and a lock client that DIES without unlocking, where the session is
 * supposed to stay sealed with no surface left to seal it.  Both showed
 * the desktop instead.
 *
 * Positioned as well as sized: a layout whose leftmost output sits at a
 * negative x (a monitor placed to the left of the primary) starts before
 * the origin, and a rectangle anchored at 0,0 would leave that screen
 * uncovered.
 *
 * Called wherever the layout changes, alongside the recording frame.
 */
/*
 * lock_cover_sync:
 * @self: the compositor
 *
 * Decides whether the solid lock backdrop is shown, from the animated
 * lock frames (the screensaver's lock background, gowl-frame-sink.c).
 * There is one backdrop for the whole layout and it sits above the
 * frames, so it can only go once EVERY output in the layout has a
 * frame showing: it used to go as soon as any one did, and the lock
 * client draws transparently over the animation by design -- so an
 * output plugged in mid-lock, one whose frame was cleared for a mode
 * change, or the second monitor in the gap before its first frame
 * showed the desktop through the lock screen.
 *
 * Only acts while locked; unlocking hides the backdrop by itself.
 */
static void
lock_cover_sync(GowlCompositor *self)
{
	gboolean covered;
	GList *l;

	if (self == NULL || !self->locked || self->locked_bg == NULL)
		return;

	covered = self->lock_sink != NULL
	          && !gowl_frame_sink_is_empty(self->lock_sink)
	          && !gowl_frame_sink_has_blank(self->lock_sink);
	for (l = self->monitors; l != NULL && covered; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;

		if (m->wlr_output == NULL || self->output_layout == NULL
		    || wlr_output_layout_get(self->output_layout,
		                             m->wlr_output) == NULL)
			continue;
		/* A DPMS-off output stays in the layout (powered_off) but
		 * shows nothing, and the screensaver renders no lock frame
		 * for a disabled output -- counting it would keep the
		 * backdrop over every screen for the whole lock. */
		if (!m->wlr_output->enabled)
			continue;
		/* Where the frame IS, not only that there is one: it keeps
		 * the box of its last push, so after a mode, scale,
		 * transform or position change made while locked the newly
		 * exposed part of the output showed the desktop until the
		 * producer -- a timer on Emacs's main thread, which may be
		 * busy or hung -- pushed a frame of the new size.  The
		 * backdrop now comes back here, in the compositor, on the
		 * resize itself (backdrops_sync() runs after m->m changed). */
		if (!gowl_frame_sink_covers(self->lock_sink,
		                            m->wlr_output->name,
		                            m->m.x, m->m.y,
		                            m->m.width, m->m.height))
			covered = FALSE;
	}
	wlr_scene_node_set_enabled(&self->locked_bg->node, !covered);
}

static void
backdrops_sync(GowlCompositor *self)
{
	struct wlr_box full;

	if (self == NULL || self->output_layout == NULL)
		return;

	wlr_output_layout_get_box(self->output_layout, NULL, &full);
	if (wlr_box_empty(&full))
		return;

	if (self->root_bg != NULL) {
		wlr_scene_rect_set_size(self->root_bg, full.width, full.height);
		wlr_scene_node_set_position(&self->root_bg->node,
		                            full.x, full.y);
	}
	if (self->locked_bg != NULL) {
		wlr_scene_rect_set_size(self->locked_bg, full.width,
		                        full.height);
		wlr_scene_node_set_position(&self->locked_bg->node,
		                            full.x, full.y);
	}
	/* An output that came or went while locked changes whether the
	 * animated lock frames cover everything. */
	lock_cover_sync(self);
}

/**
 * on_recording_deadline:
 *
 * wl_event_loop timer callback for the recorder's self-stop deadline.
 */
static int
on_recording_deadline(void *data)
{
	GowlCompositor *self;

	self = (GowlCompositor *)data;
	if (self->input_recorder != NULL)
		gowl_input_recorder_check_expiry(self->input_recorder);

	return 0;
}

/**
 * on_recording_changed:
 *
 * The recorder started or stopped.  Syncs the indicator and arms (or
 * disarms) the deadline timer.
 *
 * The timer is what makes "it stops itself" true: checking the
 * deadline only when the next event arrives leaves a forgotten
 * recording nominally running, indicator and all, on an idle machine
 * -- and then capturing again the moment somebody comes back.
 */
static void
on_recording_changed(GowlInputRecorder *recorder,
                     gboolean           active,
                     const gchar       *token,
                     gpointer           user_data)
{
	GowlCompositor *self;

	self = (GowlCompositor *)user_data;

	recording_indicator_sync(self);

	if (self->rec_stop_source != NULL) {
		wl_event_source_remove(self->rec_stop_source);
		self->rec_stop_source = NULL;
	}

	if (active && self->event_loop != NULL) {
		gint64 remain_us;

		remain_us = gowl_input_recorder_get_deadline_us(recorder)
		            - g_get_monotonic_time();
		if (remain_us < 0)
			remain_us = 0;

		self->rec_stop_source = wl_event_loop_add_timer(
			self->event_loop, on_recording_deadline, self);
		if (self->rec_stop_source != NULL)
			wl_event_source_timer_update(
				self->rec_stop_source,
				(int)(remain_us / 1000) + 1);
	}

	/* At g_message level on purpose: a keylogger starting belongs in
	 * the session log at the same volume as anything else the user
	 * would want to find afterwards. */
	g_message("gowl: input recording %s (token %s)",
	          active ? "started" : "stopped",
	          token != NULL ? token : "none");
}

/**
 * recording_note:
 *
 * Hands one observed event to the recorder, with the three facts the
 * suppression policy needs.
 *
 * The facts are gathered per event rather than cached on focus
 * changes: a title changes under a window that already has focus --
 * a browser navigating to a sign-in page is exactly the case that
 * matters -- and a cache updated only on focus would miss it.
 */
static void
recording_note(GowlCompositor *self, const GowlRecordedEvent *event)
{
	GowlClient         *focused;
	struct wlr_surface *surface;
	const gchar        *app_id = NULL;
	const gchar        *title = NULL;
	const gchar        *reason;

	if (self->input_recorder == NULL
	    || !gowl_input_recorder_is_active(self->input_recorder))
		return;

	/*
	 * Judged by where the keyboard really goes -- the seat's focused
	 * surface -- and not by the top window of the selected monitor.
	 * Those differ exactly when it matters: a keyboard-interactive
	 * layer surface (a prompt, a launcher), an X11 popup holding a
	 * grab.  The deny list was matched against the unrelated window
	 * underneath, which passed.  A layer surface is judged by its
	 * namespace; a bar panel's own text field holds the recorder
	 * private itself (gowl_input_recorder_hold_private()).
	 */
	surface = self->wlr_seat != NULL
	          ? self->wlr_seat->keyboard_state.focused_surface : NULL;
	focused = surface != NULL ? keyboard_focused_client(self) : NULL;
	/* A subsurface or an xdg popup belongs to the window it hangs
	 * off: walk up to it (bounded; popups nest a few levels). */
	if (focused == NULL && surface != NULL) {
		gint depth;

		for (depth = 0; depth < 16; depth++) {
			struct wlr_xdg_popup *popup;

			surface = wlr_surface_get_root_surface(surface);
			focused = client_for_surface(self, surface);
			if (focused != NULL)
				break;
			popup = wlr_xdg_popup_try_from_wlr_surface(surface);
			if (popup == NULL || popup->parent == NULL)
				break;
			surface = popup->parent;
		}
	}
	if (focused != NULL) {
		app_id = gowl_client_get_app_id(focused);
		title  = gowl_client_get_title(focused);
	} else if (surface != NULL) {
		struct wlr_layer_surface_v1 *ls;

		ls = wlr_layer_surface_v1_try_from_wlr_surface(surface);
		if (ls != NULL)
			app_id = ls->namespace;
	}

	reason = gowl_input_recorder_suppress_reason(
		self->input_recorder, self->locked, app_id, title);

	gowl_input_recorder_note(self->input_recorder, event, reason);
}

/**
 * recording_note_motion:
 *
 * Records a pointer motion, taking the absolute position from the
 * cursor after it has been moved.
 */
static void
recording_note_motion(GowlCompositor *self, gdouble dx, gdouble dy)
{
	GowlRecordedEvent rec;

	if (self->input_recorder == NULL || self->wlr_cursor == NULL)
		return;

	memset(&rec, 0, sizeof rec);
	rec.type = GOWL_RECORDED_EVENT_POINTER_MOTION;
	rec.dx   = dx;
	rec.dy   = dy;
	rec.x    = self->wlr_cursor->x;
	rec.y    = self->wlr_cursor->y;
	recording_note(self, &rec);
}

/**
 * gowl_compositor_note_input_activity:
 * @self: a #GowlCompositor
 *
 * One funnel for "the user did something".  It used to be called from
 * the key, button and wheel paths only, so a mouse move did not wake
 * outputs dpms had switched off, ext-idle-notify clients saw a seat in
 * use with only the mouse or a pen as idle, and the screenlock module's
 * auto-lock (reset from the key path alone) locked the session in the
 * face of someone reading and scrolling.  Motion, gestures and tablet
 * tools call it too now.
 *
 * Cheap enough for every motion event: a couple of timer updates and a
 * walk of the (usually one) lock handlers.  The lock handlers are told
 * only while unlocked -- activity on the lock screen must not re-arm an
 * auto-lock that has already fired.
 *
 * Input a program injected (gowl_compositor_inject_*(): an agent's
 * desktop tools, broadcast, macros, a hotkey's Send) is NOT presence
 * and is ignored here: an agent working the desktop, or a stuck
 * injector, must not keep an unattended session from auto-locking, nor
 * wake outputs dpms has turned off.  The RemoteDesktop/KVM ingress is a
 * person at another keyboard and notes itself through
 * gowl_compositor_note_remote_presence().
 */
void
gowl_compositor_note_input_activity(GowlCompositor *self)
{
	if (self->inject_depth > 0)
		return;
	gowl_compositor_note_remote_presence(self);
}

void
gowl_compositor_note_remote_presence(GowlCompositor *self)
{
	if (self->idle_mgr != NULL)
		gowl_idle_manager_note_activity(self->idle_mgr);
	if (!self->locked && self->module_mgr != NULL)
		gowl_module_manager_notify_lock_activity(self->module_mgr);
}

/**
 * gowl_compositor_get_input_recorder:
 * @self: a #GowlCompositor
 *
 * Returns the compositor's input recorder.  Always present, but it
 * refuses to start until the `input-recording` config key has
 * consented.
 *
 * Returns: (transfer none) (nullable): the #GowlInputRecorder
 */
GowlInputRecorder *
gowl_compositor_get_input_recorder(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->input_recorder;
}

/**
 * gowl_compositor_apply_input_recording_config:
 * @self: a #GowlCompositor
 *
 * Pushes the two `input-recording*` config values into the recorder.
 * Called on every change to either key, so turning consent off in the
 * config and reloading stops a running recording rather than only
 * affecting the next one.
 */
void
gowl_compositor_apply_input_recording_config(GowlCompositor *self)
{
	const gchar *deny;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->input_recorder == NULL || self->config == NULL)
		return;

	/* Reset to the built-in list first: without it a reload that
	 * removed a pattern would keep it, and two reloads would
	 * accumulate duplicates. */
	gowl_input_recorder_set_deny_patterns(self->input_recorder, NULL);

	deny = gowl_config_get_input_recording_deny_apps(self->config);
	if (deny != NULL && *deny != '\0') {
		g_auto(GStrv) parts = NULL;
		gsize i;

		parts = g_strsplit(deny, ",", -1);
		for (i = 0; parts[i] != NULL; i++)
			g_strstrip(parts[i]);
		gowl_input_recorder_add_deny_patterns(
			self->input_recorder,
			(const gchar *const *)parts);
	}

	/* Consent last, so withdrawing it stops a running recording with
	 * the final deny list already in place. */
	gowl_input_recorder_set_consent(
		self->input_recorder,
		gowl_config_get_input_recording(self->config));
}

static void
on_recording_config_notify(GObject    *config,
                           GParamSpec *pspec,
                           gpointer    user_data)
{
	(void)config;
	(void)pspec;

	gowl_compositor_apply_input_recording_config(
		(GowlCompositor *)user_data);
}

/* ---------------------------------------------------------------
 * Input injection (RemoteDesktop portal backend).  These synthesize
 * input as if from a real device, driving the cursor + seat directly.
 * Used by the gowl-input-capture protocol's inject object (which also
 * notes presence) and by embedders (cmacs's agent tools, broadcast,
 * macros), whose input does not count as presence: inject_depth.
 * --------------------------------------------------------------- */

/*
 * Every caller of compositor_handle_key() records the physical key it
 * is deciding for the length of the call, so a module key handler --
 * told only the keysym -- can ask (gowl_compositor_get_current_keycode()):
 * an overlay matches a release to the press it swallowed by key, since
 * Shift or AltGr let go first changes the release's keysym
 * (gowl-key-claims.h).  Returns the previous value for the caller to
 * put back: a bind run inside the decision can inject a key of its own.
 */
static guint32
current_keycode_enter(GowlCompositor *self, guint32 keycode)
{
	guint32 prev;

	prev = self->current_keycode;
	self->current_keycode = keycode + 1;
	return prev;
}

/* Monotonic milliseconds for synthesized input event timestamps. */
static guint32
inject_now_msec(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (guint32)(now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

static void compositor_handle_button (GowlCompositor *self,
                                      guint32 button,
                                      guint32 state,
                                      guint32 time_msec,
                                      gboolean synthetic);
static void compositor_handle_key (GowlCompositor *self,
                                   struct wlr_keyboard *kb,
                                   guint32 raw_keycode,
                                   guint32 state,
                                   guint32 time_msec,
                                   gboolean synthetic);
static struct wlr_keyboard *group_keyboard (GowlCompositor *self);

void
gowl_compositor_inject_pointer_motion(
	GowlCompositor *self,
	gdouble         dx,
	gdouble         dy
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_cursor == NULL)
		return;

	/*
	 * The relative stream first and unconditionally: a client that has
	 * locked the pointer reads THIS and nothing else, so an injected
	 * motion that skipped it left a locked client with no input at all.
	 */
	self->inject_depth++;
	relative_pointer_send(self, inject_now_msec(), dx, dy, dx, dy);

	/* And the cursor only where it is allowed to go.  Injected motion is
	 * motion: a lock that the device path honours and this one does not
	 * is a cursor that walks out of a window whenever the input happens
	 * to arrive over a protocol instead of from a mouse. */
	{
		gdouble tx = self->wlr_cursor->x + dx;
		gdouble ty = self->wlr_cursor->y + dy;

		if (constraint_resolve_target(self, &tx, &ty))
			wlr_cursor_move(self->wlr_cursor, NULL,
			                tx - self->wlr_cursor->x,
			                ty - self->wlr_cursor->y);
	}

	gowl_compositor_motionnotify(self, inject_now_msec());
	self->inject_depth--;
	gowl_compositor_inject_frame(self);
}

void
gowl_compositor_inject_pointer_motion_absolute(
	GowlCompositor *self,
	gdouble         nx,
	gdouble         ny
){
	struct wlr_box extents;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_cursor == NULL || self->output_layout == NULL)
		return;

	/* Map the normalized [0,1] coordinates onto the layout extents. */
	wlr_output_layout_get_box(self->output_layout, NULL, &extents);
	if (extents.width <= 0 || extents.height <= 0)
		return;

	{
		gdouble tx = extents.x + nx * extents.width;
		gdouble ty = extents.y + ny * extents.height;

		self->inject_depth++;
		compositor_handle_motion_absolute(self, NULL, tx, ty,
		                                  inject_now_msec(), NULL, NULL);
		gowl_compositor_motionnotify(self, inject_now_msec());
		absolute_motion_note(self, tx, ty);
		self->inject_depth--;
	}
	gowl_compositor_inject_frame(self);
}

void
gowl_compositor_warp_cursor(
	GowlCompositor *self,
	gdouble         x,
	gdouble         y
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_cursor == NULL)
		return;

	wlr_cursor_warp_closest(self->wlr_cursor, NULL, x, y);
	self->prev_cursor_x = self->wlr_cursor->x;
	self->prev_cursor_y = self->wlr_cursor->y;

	/*
	 * A warp is not motion.  The raw delta of the last event is still
	 * in cap_motion_dx/dy -- motionnotify returns before consuming it
	 * while capture is active, and the release that brings the pointer
	 * back is exactly what follows an active capture -- so a stale
	 * delta pointing off the screen would re-cross the barrier from
	 * the release point and send the pointer straight back.
	 *
	 * Then resolve what is under the cursor NOW, rather than leaving
	 * the previous window with pointer focus until the hand moves: the
	 * release point is wherever the remote left off, on any output.
	 */
	self->cap_motion_dx = 0.0;
	self->cap_motion_dy = 0.0;
	gowl_compositor_motionnotify(self, inject_now_msec());
}

/*
 * Close the pointer event group.
 *
 * wl_pointer has required this since version 5: motion, button and axis
 * are a BATCH, and a client is entitled to buffer every one of them
 * until the frame arrives.  Firefox does exactly that; Chromium and GTK
 * process eagerly, which is the whole reason an unframed injected click
 * looked like one broken application.
 *
 * Real input gets its frame from wlr_cursor's own frame signal.
 * Injected input never touches wlr_cursor's event path, so nothing was
 * closing the group: an injected click sat in the client unprocessed
 * until some later event happened to flush it -- which is what "I have
 * to click two or three times" and "it half clicks" actually were.
 */
void
gowl_compositor_inject_frame(GowlCompositor *self)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_seat == NULL)
		return;

	wlr_seat_pointer_notify_frame(self->wlr_seat);
}

void
gowl_compositor_inject_pointer_warp(
	GowlCompositor *self,
	gdouble         x,
	gdouble         y
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_cursor == NULL)
		return;

	/*
	 * This is the request a software KVM actually sends for every
	 * pointer move once it knows the compositor speaks version 2, and
	 * it is MOTION, not a warp: it has to honour a pointer lock and
	 * feed the relative stream exactly as the relative request does.
	 *
	 * It did neither.  The lock fix landed in the relative injector and
	 * in the deprecated normalised one, and this route -- the one the
	 * portal prefers -- kept warping the cursor unconditionally and
	 * saying nothing on the relative stream.  So a game's mouselook
	 * driven from a deskflow client had the cursor dragged out of the
	 * window and received no motion at all, and the result read as a
	 * pointer that "spazzes out", from the networked mouse only.
	 *
	 * warp_closest inside the handler, not warp: a KVM client derives
	 * the screen edge from zone geometry it was told about earlier, and
	 * a point a fraction outside the layout should put the cursor at
	 * the edge rather than be dropped.  Losing a pointer to a rounding
	 * disagreement is a much worse failure than a pixel of clamping.
	 */
	self->inject_depth++;
	compositor_handle_motion_absolute(self, NULL, x, y, inject_now_msec(),
	                                  NULL, NULL);
	gowl_compositor_motionnotify(self, inject_now_msec());
	absolute_motion_note(self, x, y);
	self->inject_depth--;
	gowl_compositor_inject_frame(self);
}

void
gowl_compositor_inject_button(
	GowlCompositor *self,
	guint32         button,
	gboolean        pressed
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_seat == NULL)
		return;

	/*
	 * Through the compositor's own decision, NOT straight to the seat.
	 *
	 * Sending it to the seat delivers the click to whatever surface is
	 * under the cursor and nothing else -- so a bar, which draws scene
	 * buffers the compositor hit-tests itself, was simply not clickable
	 * from a software KVM.  Tag boxes, widgets and dropdowns all live
	 * behind that hit test, as does focus-follows-click.
	 *
	 * compositor_handle_button() forwards to the seat itself when
	 * nothing claims the click, so the pass-through case is unchanged.
	 */
	self->inject_depth++;
	compositor_handle_button(self, button,
		pressed ? WL_POINTER_BUTTON_STATE_PRESSED
		        : WL_POINTER_BUTTON_STATE_RELEASED,
		inject_now_msec(), TRUE);
	self->inject_depth--;
	/* Self-framing: a sender that never emits a frame of its own still
	   produces clicks the client can act on. */
	gowl_compositor_inject_frame(self);
}

void
gowl_compositor_inject_axis(
	GowlCompositor *self,
	gboolean        horizontal,
	gdouble         value,
	gint            discrete
){
	enum wl_pointer_axis_source source;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_seat == NULL)
		return;

	/*
	 * Say WHEEL only when there is a wheel amount to back it up.
	 *
	 * This used to send WHEEL unconditionally with a discrete value of
	 * zero, which is a contradiction: axis_source WHEEL tells the
	 * client the device has notches and that axis_value120 is the
	 * authoritative amount -- and then hands it nothing.  A client that
	 * believes the source scrolls by exactly zero.  A client that falls
	 * back to the continuous value scrolls fine, which is why injected
	 * scroll worked in Chromium and GTK and did nothing whatsoever in
	 * Firefox, on the same machine, from the same KVM.
	 *
	 * CONTINUOUS is the honest description of a delta with no notches:
	 * no discrete amount is promised and none is expected.
	 */
	source = (discrete != 0) ? WL_POINTER_AXIS_SOURCE_WHEEL
	                         : WL_POINTER_AXIS_SOURCE_CONTINUOUS;

	wlr_seat_pointer_notify_axis(self->wlr_seat, inject_now_msec(),
		horizontal ? WL_POINTER_AXIS_HORIZONTAL_SCROLL
		           : WL_POINTER_AXIS_VERTICAL_SCROLL,
		value, discrete, source,
		WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
	wlr_seat_pointer_notify_frame(self->wlr_seat);
}

void
gowl_compositor_inject_key(
	GowlCompositor *self,
	guint32         keycode,
	gboolean        pressed
){
	struct wlr_keyboard *kb;
	guint32 prev_code;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_seat == NULL || self->wlr_kb_group == NULL)
		return;

	kb = &self->wlr_kb_group->keyboard;

	/*
	 * INJECTED MODIFIERS HAVE TO ACTUALLY MODIFY.
	 *
	 * A key sent straight to the seat reaches the focused client, but a
	 * client's idea of which modifiers are held comes from a SEPARATE
	 * message that only the physical keyboard path ever sent.  Without
	 * the update below an injected Shift arrives as a keystroke nobody
	 * acts on: a software KVM types lower case for ever, and Ctrl-C does
	 * nothing.
	 *
	 * xkb_state_update_key, because a keycode is what an injected event
	 * carries -- libei reports keys, not masks -- and because it is what
	 * the physical path (wlr_keyboard_notify_key) already applies to this
	 * same state.  One mechanism on one state is what keeps a modifier
	 * held by two keys, or by one local and one remote key, correct when
	 * either is released.
	 *
	 * Sharing the group's state rather than keeping a private one is
	 * deliberate: a modifier held on the local keyboard should apply to
	 * a click arriving from the remote, and the reverse.  It also keeps
	 * the capture path's view of kb->modifiers true, since that reads
	 * the same struct.
	 */
	if (kb->xkb_state != NULL) {
		xkb_state_update_key(kb->xkb_state, keycode + 8,
			pressed ? XKB_KEY_DOWN : XKB_KEY_UP);

		kb->modifiers.depressed = xkb_state_serialize_mods(kb->xkb_state,
			XKB_STATE_MODS_DEPRESSED);
		kb->modifiers.latched = xkb_state_serialize_mods(kb->xkb_state,
			XKB_STATE_MODS_LATCHED);
		kb->modifiers.locked = xkb_state_serialize_mods(kb->xkb_state,
			XKB_STATE_MODS_LOCKED);
		kb->modifiers.group = xkb_state_serialize_layout(kb->xkb_state,
			XKB_STATE_LAYOUT_EFFECTIVE);
	}

	wlr_seat_set_keyboard(self->wlr_seat, kb);
	/* Modifiers first, so a shifted letter is already shifted when it
	 * lands rather than a frame later. */
	wlr_seat_keyboard_notify_modifiers(self->wlr_seat, &kb->modifiers);

	/*
	 * Through the compositor's own decision, NOT straight to the seat.
	 *
	 * Sending it to the seat forwards it to the focused client and
	 * nothing else: no configured keybind, no module keybind, no
	 * embedder intercept.  A software KVM driving this machine could
	 * therefore type into applications but could not use a single
	 * compositor binding -- Super+Return, the tag keys, the switcher --
	 * because they were never consulted.  The keys were not lost, they
	 * went to the app.
	 *
	 * compositor_handle_key() forwards to the client itself when
	 * nothing claims the key, so the pass-through case is unchanged.
	 */
	self->inject_depth++;
	prev_code = current_keycode_enter(self, keycode);
	compositor_handle_key(self, kb, keycode,
		pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
		        : WL_KEYBOARD_KEY_STATE_RELEASED,
		inject_now_msec(), TRUE);
	self->current_keycode = prev_code;
	self->inject_depth--;
}

void
gowl_compositor_set_client_map_callback(
	GowlCompositor   *self,
	GowlClientMapFunc func,
	gpointer           user_data
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	self->client_map_func = func;
	self->client_map_data = user_data;
}

/**
 * gowl_compositor_get_ipc:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the current #GowlIpc
 */
GowlIpc *
gowl_compositor_get_ipc(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->ipc;
}

/**
 * gowl_compositor_get_event_loop:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the Wayland event loop
 */
struct wl_event_loop *
gowl_compositor_get_event_loop(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->event_loop;
}

/**
 * gowl_compositor_get_wl_display:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the wl_display
 */
struct wl_display *
gowl_compositor_get_wl_display(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->wl_display;
}

/**
 * gowl_compositor_get_wlr_backend:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the wlr_backend
 */
struct wlr_backend *
gowl_compositor_get_wlr_backend(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->backend;
}

/**
 * gowl_compositor_get_socket_name:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the Wayland socket name
 */
const gchar *
gowl_compositor_get_socket_name(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->socket_name;
}

/**
 * gowl_compositor_get_xwayland_display:
 * @self: a #GowlCompositor
 *
 * Returns the X11 DISPLAY name (e.g. ":1") served by gowl's own
 * XWayland, which X11 children launched into the session should use.
 *
 * Returns: (transfer none) (nullable): the DISPLAY name, or %NULL when
 *   gowl was built or started without XWayland.
 */
const gchar *
gowl_compositor_get_xwayland_display(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

#ifdef GOWL_HAVE_XWAYLAND
	if (self->xwayland != NULL)
		return self->xwayland->display_name;
#endif
	return NULL;
}

/**
 * gowl_compositor_get_wlr_seat:
 * @self: a #GowlCompositor
 *
 * Returns the wlr_seat used by the compositor for input handling.
 * Only valid after gowl_compositor_start() has been called successfully.
 *
 * Returns: (transfer none) (nullable): the struct wlr_seat, or %NULL
 */
struct wlr_seat *
gowl_compositor_get_wlr_seat(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->wlr_seat;
}

/**
 * gowl_compositor_get_wlr_renderer:
 * @self: a #GowlCompositor
 *
 * Returns the wlr_renderer used by the compositor.
 *
 * Returns: (transfer none) (nullable): the struct wlr_renderer, or %NULL
 */
struct wlr_renderer *
gowl_compositor_get_wlr_renderer(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->renderer;
}

/**
 * gowl_compositor_get_scene_layer:
 * @self: a #GowlCompositor
 * @layer: the #GowlSceneLayer index
 *
 * Returns the scene tree for the given layer.
 *
 * Returns: (transfer none) (nullable): the wlr_scene_tree, or %NULL
 */
struct wlr_scene_tree *
gowl_compositor_get_scene_layer(
	GowlCompositor *self,
	gint            layer
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(layer >= 0 && layer < GOWL_SCENE_LAYER_COUNT, NULL);

	return self->layers[layer];
}

/* ---------------------------------------------------------------------------
 * External raw-frame sinks (animated wallpaper / lock background).
 *
 * gowl renders none of this: an outside producer (cmacs, rendering libregnum
 * screensavers) pushes finished ARGB8888 pixels and gowl just wraps them in a
 * per-monitor scene buffer.  See gowl-frame-sink.h.
 * ------------------------------------------------------------------------- */

static GowlMonitor *
compositor_monitor_by_name(GowlCompositor *self, const char *name)
{
	GList *l;

	if (name == NULL)
		return NULL;
	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;
		if (g_strcmp0(gowl_monitor_get_name(m), name) == 0)
			return m;
	}
	return NULL;
}

void
gowl_compositor_push_wallpaper_frame(
	GowlCompositor *self,
	const char     *monitor,
	const guint8   *pixels,
	gint            width,
	gint            height,
	gint            stride
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wallpaper_sink == NULL)
		self->wallpaper_sink = gowl_frame_sink_new(
			self->layers[GOWL_SCENE_LAYER_BG], FALSE);

	if (monitor != NULL) {
		GowlMonitor *m = compositor_monitor_by_name(self, monitor);
		gint x, y, mw, mh;
		if (m == NULL)
			return;
		gowl_monitor_get_geometry(m, &x, &y, &mw, &mh);
		(void)mw; (void)mh;
		gowl_frame_sink_push(self->wallpaper_sink, monitor,
		                     x, y, pixels, width, height, stride);
	} else {
		GList *l;
		for (l = self->monitors; l != NULL; l = l->next) {
			GowlMonitor *m = (GowlMonitor *)l->data;
			gint x, y, mw, mh;
			if (!gowl_monitor_get_enabled(m))
				continue;
			gowl_monitor_get_geometry(m, &x, &y, &mw, &mh);
			(void)mw; (void)mh;
			gowl_frame_sink_push(self->wallpaper_sink,
			                     gowl_monitor_get_name(m),
			                     x, y, pixels, width, height, stride);
		}
	}
}

void
gowl_compositor_clear_wallpaper_frame(GowlCompositor *self, const char *monitor)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wallpaper_sink == NULL)
		return;
	if (monitor != NULL)
		gowl_frame_sink_clear(self->wallpaper_sink, monitor);
	else
		gowl_frame_sink_clear_all(self->wallpaper_sink);
	if (gowl_frame_sink_is_empty(self->wallpaper_sink))
		g_clear_pointer(&self->wallpaper_sink, gowl_frame_sink_free);
}

void
gowl_compositor_push_lock_frame(
	GowlCompositor *self,
	const char     *monitor,
	const guint8   *pixels,
	gint            width,
	gint            height,
	gint            stride
){
	GowlMonitor *m;
	gint x, y, mw, mh;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	/* These sit above every window: a frame that arrives after the unlock
	 * would cover the desktop until somebody cleared it. */
	if (!self->locked)
		return;
	if (monitor == NULL)
		return;
	m = compositor_monitor_by_name(self, monitor);
	if (m == NULL)
		return;

	if (self->lock_sink == NULL)
		self->lock_sink = gowl_frame_sink_new(
			self->layers[GOWL_SCENE_LAYER_BLOCK], TRUE);

	gowl_monitor_get_geometry(m, &x, &y, &mw, &mh);
	(void)mw; (void)mh;
	if (!gowl_frame_sink_push(self->lock_sink, monitor,
	                          x, y, pixels, width, height, stride))
		return;

	/* The animated frames provide the lock backdrop once they cover
	 * every output, so the solid lock rect (which sits above them and
	 * would occlude them) goes then -- and not before: see
	 * lock_cover_sync(). */
	lock_cover_sync(self);
}

void
gowl_compositor_clear_lock_frame(GowlCompositor *self, const char *monitor)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->lock_sink == NULL)
		return;
	if (monitor != NULL)
		gowl_frame_sink_clear(self->lock_sink, monitor);
	else
		gowl_frame_sink_clear_all(self->lock_sink);
	if (gowl_frame_sink_is_empty(self->lock_sink))
		g_clear_pointer(&self->lock_sink, gowl_frame_sink_free);
	/* Restore the solid lock backdrop while still locked, for the last
	 * frame gone and for one output's (a mode change clears it). */
	lock_cover_sync(self);
}

gboolean
gowl_compositor_has_lock_frame(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	return self->lock_sink != NULL
	       && !gowl_frame_sink_is_empty(self->lock_sink);
}

gboolean
gowl_compositor_monitor_bg_covered(GowlCompositor *self, const char *monitor)
{
	GowlMonitor *m;
	GList *l;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	m = compositor_monitor_by_name(self, monitor);
	if (m == NULL)
		return FALSE;
	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;
		if (c->mon == m && c->isfullscreen && VISIBLEON(c, m))
			return TRUE;
	}
	return FALSE;
}

/**
 * gowl_compositor_get_clients:
 * @self: a #GowlCompositor
 *
 * Returns the list of managed client windows.  The list and its
 * elements are owned by the compositor; the caller must not free
 * or modify the list.
 *
 * Returns: (transfer none) (element-type GowlClient) (nullable):
 *   the client list, or %NULL
 */
GList *
gowl_compositor_get_clients(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->clients;
}

/**
 * gowl_compositor_get_monitors:
 * @self: a #GowlCompositor
 *
 * Returns the list of active monitors.  The list and its elements
 * are owned by the compositor; the caller must not free or modify
 * the list.
 *
 * Returns: (transfer none) (element-type GowlMonitor) (nullable):
 *   the monitor list, or %NULL
 */
GList *
gowl_compositor_get_monitors(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->monitors;
}

/**
 * gowl_compositor_get_focused_client:
 * @self: a #GowlCompositor
 *
 * Returns the client that currently has keyboard focus.  This is
 * the first client in the focus stack.
 *
 * Returns: (transfer none) (nullable): the focused #GowlClient, or %NULL
 */
GowlClient *
gowl_compositor_get_focused_client(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	{
		GList *link;
		for (link = self->fstack; link != NULL; link = link->next) {
			GowlClient *client = link->data;
			/* A staged window is never the focused one: it
			 * gets keys only for the length of a delivery. */
			if (client->isstaged)
				continue;
			if (!client->isoverlay || client->overlay_visible)
				return client;
		}
		return NULL;
	}
}

/**
 * gowl_compositor_get_client_count:
 * @self: a #GowlCompositor
 *
 * Returns the number of managed clients.
 *
 * Returns: the client count
 */
guint
gowl_compositor_get_client_count(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), 0);

	return g_list_length(self->clients);
}

/**
 * gowl_compositor_get_monitor_count:
 * @self: a #GowlCompositor
 *
 * Returns the number of active monitors.
 *
 * Returns: the monitor count
 */
guint
gowl_compositor_get_monitor_count(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), 0);

	return g_list_length(self->monitors);
}

/**
 * gowl_compositor_get_module_manager:
 * @self: a #GowlCompositor
 *
 * Returns the module manager used by the compositor.
 *
 * Returns: (transfer none) (nullable): the #GowlModuleManager, or %NULL
 */
GowlModuleManager *
gowl_compositor_get_module_manager(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->module_mgr;
}

/**
 * gowl_compositor_is_locked:
 * @self: a #GowlCompositor
 *
 * Returns whether the session is currently locked.
 *
 * Returns: %TRUE if the session is locked
 */
gboolean
gowl_compositor_is_locked(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	return self->locked;
}

/*
 * lock_take_pointer:
 * @self: the compositor, just locked
 *
 * Takes the pointer off the desktop as the lock comes up.  A move or
 * resize still running is ended where the pointer is -- a window went
 * on following the pointer behind the lock, and was dropped wherever
 * the pointer happened to be at unlock -- and the pointer focus is
 * resolved again, which while locked finds a lock surface or nothing
 * (see xytonode()), so the window that had it is sent leave rather than
 * the next click.
 *
 * Pens first: a stroke holds wlroots' implicit tool grab, which kept
 * sending every pen motion, pressure change and barrel button to the
 * window behind the lock until the pen was lifted.  Each is ended the
 * way it went down and the tool taken out of proximity; the hit test
 * then routes the pen to the lock surface like the mouse.
 */
static void
lock_take_pointer(GowlCompositor *self)
{
	if (self->wlr_seat == NULL || self->wlr_cursor == NULL)
		return;
	gowl_tablet_end_strokes(self, 0);
	end_interactive(self, 0);
	gowl_compositor_motionnotify(self, 0);
}

/*
 * lock_restore_input:
 * @self: the compositor, just unlocked (`locked' already FALSE)
 *
 * Hands the keyboard and pointer back after an unlock -- all three
 * unlock paths (a lock client's unlock, the built-in module's, the
 * administrative override) come here.  Locking dropped any layer
 * surface's keyboard grab, and nothing re-grants it by itself: a
 * launcher (or the Super+space menu) open when the lock came up was
 * left on screen after unlock with every key, Escape included, going
 * to the window under it.  So the layers are arranged again first,
 * which re-grants the grab to a keyboard-interactive surface, and only
 * when none takes it does the top window get the focus.
 */
static void
lock_restore_input(GowlCompositor *self)
{
	GList *l;

	for (l = self->monitors; l != NULL; l = l->next)
		gowl_compositor_arrangelayers(self, (GowlMonitor *)l->data);
	if (self->exclusive_layer == NULL)
		gowl_compositor_focus_client(self,
			focustop(self, self->selmon), TRUE);
	gowl_compositor_motionnotify(self, 0);
}

/**
 * gowl_compositor_set_locked:
 * @self: a #GowlCompositor
 * @locked: %TRUE to lock, %FALSE to unlock
 *
 * Sets the compositor lock state.  When locking, enables the locked
 * background and unfocuses all clients.  When unlocking, disables
 * the locked background and restores focus to the top client on
 * the selected monitor.
 *
 * This is used by built-in lock handler modules.  External session
 * lock clients use the ext-session-lock-v1 protocol instead.
 *
 * Locking a session that is already locked does nothing, and unlocking
 * one that a lock client holds is refused: see GowlLockHolder.
 */
void
gowl_compositor_set_locked(
	GowlCompositor *self,
	gboolean        locked
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->locked == locked)
		return;

	/* Only a module's own lock is a module's to release.  A lock
	 * client, or the one that died and left the session sealed, is
	 * released by its own unlock request or by
	 * gowl_compositor_unlock_session(), never from here. */
	if (!locked && self->lock_holder != GOWL_LOCK_HOLDER_MODULE) {
		g_warning("a lock module asked to release a lock it does not "
		          "hold; the session stays locked");
		return;
	}

	if (locked) {
		/* Enable locked background */
		wlr_scene_node_set_enabled(&self->locked_bg->node, TRUE);
		/* Drop any layer-surface keyboard grab: the lock owns
		 * input now, and a grab left standing would refuse the
		 * focus restore on unlock. */
		self->exclusive_layer = NULL;
		/* And an X11 popup's grab: the focus gate refuses a clear
		 * while one holds the keyboard (DENY_EXCLUSIVE_CLIENT), so
		 * the menu and its window kept wl_keyboard focus and their
		 * text-input under the lock. */
		self->exclusive_focus = NULL;
		/* Unfocus all clients -- BEFORE `locked' is set, as
		 * on_new_session_lock() does.  The focus gate refuses every
		 * change while locked (DENY_LOCKED), so clearing after it
		 * was a no-op: the window behind the lock kept wl_keyboard
		 * focus, its activated state, X focus and its text-input,
		 * and an IME commit still landed in it. */
		/* Let go of a confinement first, so it is released for the
		 * lock: clearing focus below would otherwise release it as
		 * "focus", and whoever watches the reason would not learn
		 * that a lock took it. */
		gowl_compositor_release_pointer_confine(self, "lock");
		gowl_compositor_focus_client(self, NULL, FALSE);
		/* Releases go to the lock from here, so the presses recorded
		 * as sent to a client would never be cleared. */
		gowl_text_input_forget_presses(self);
		self->locked = TRUE;
		self->lock_holder = GOWL_LOCK_HOLDER_MODULE;
		/* The pointer too: see lock_take_pointer(). */
		lock_take_pointer(self);
		/* The backdrop is what hides the desktop behind the module's
		 * per-monitor surfaces, and what covers an output that has no
		 * surface yet -- one plugged in mid-lock. */
		backdrops_sync(self);
		g_debug("Session locked (built-in)");
	} else {
		self->locked = FALSE;
		self->lock_holder = GOWL_LOCK_HOLDER_NONE;
		/* Disable locked background */
		wlr_scene_node_set_enabled(&self->locked_bg->node, FALSE);
		/* And the producer's last frames, which it would otherwise
		 * only take back when it next looks. */
		gowl_compositor_clear_lock_frame(self, NULL);
		/* Restore the keyboard (a launcher's grab first) and the
		 * cursor. */
		lock_restore_input(self);
		g_debug("Session unlocked (built-in)");
	}
	gowl_compositor_notify_lock_state(self, locked);
}

/**
 * gowl_compositor_notify_lock_state:
 * @self: a #GowlCompositor
 * @locked: the state it is in now
 *
 * Announce a lock-state change once, on every channel: the GObject
 * signal, the IPC event stream, and logind's locked hint.  Called from
 * each of the four places the state can turn over -- the built-in
 * module's lock and unlock, and a lock client arriving and leaving --
 * so that nothing has to know which of them it was.
 */
void
gowl_compositor_notify_lock_state(GowlCompositor *self, gboolean locked)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	/* Locking lets go of a pointer confinement, by every route a lock
	 * can take -- which is why it is here and not in each of them. */
	if (locked)
		gowl_compositor_release_pointer_confine(self, "lock");

	/* And ends every window capture: a window source renders the
	 * window's own tree, so a share started before the lock would go
	 * on streaming what the lock hides.  Here for the same reason. */
	if (locked && self->capture_provider != NULL
	    && GOWL_IS_CAPTURE_WLROOTS(self->capture_provider)) {
		guint n = gowl_capture_wlroots_stop_window_captures(
			GOWL_CAPTURE_WLROOTS(self->capture_provider));

		if (n > 0)
			g_message("lock: stopped %u window capture%s",
			          n, n == 1 ? "" : "s");
	}

	g_signal_emit_by_name(self, "lock-changed", locked);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT lock %s",
		                    locked ? "locked" : "unlocked");
	if (self->logind != NULL)
		gowl_logind_set_locked(self->logind, locked);
}

/*
 * Whether another lock client may be started right now.
 *
 * A lock program that dies without unlocking leaves a sealed session
 * with no password prompt on it, which is worse than either a locked
 * screen or an unlocked one: the only way out is a VT switch.  So it is
 * restarted -- but a lock binary that crashes on startup would then be
 * restarted forever, so at most GOWL_LOCK_RESPAWN_MAX attempts in a
 * minute, after which the session stays sealed and says so.
 */
static gboolean
lock_respawn_allowed(GowlCompositor *self)
{
	gint64 now = g_get_monotonic_time();
	gint   i, recent = 0;

	for (i = 0; i < GOWL_LOCK_RESPAWN_MAX; i++) {
		if (self->lock_respawns[i] != 0
		    && now - self->lock_respawns[i] < GOWL_LOCK_RESPAWN_WINDOW_US)
			recent++;
	}
	if (recent >= GOWL_LOCK_RESPAWN_MAX)
		return FALSE;

	self->lock_respawns[self->lock_respawn_next] = now;
	self->lock_respawn_next =
		(self->lock_respawn_next + 1) % GOWL_LOCK_RESPAWN_MAX;
	return TRUE;
}

/*
 * Start the configured lock program.  Returns FALSE when there is none
 * configured or it could not be started, which is the caller's cue to
 * fall back to the in-process module rather than leave the screen open.
 */
static gboolean
lock_spawn_command(GowlCompositor *self)
{
	const gchar *cmd;
	GError *err = NULL;

	if (self->config == NULL)
		return FALSE;
	cmd = gowl_config_get_lock_command(self->config);
	if (cmd == NULL || cmd[0] == '\0')
		return FALSE;

	if (!g_spawn_command_line_async(cmd, &err)) {
		g_warning("lock-command '%s' did not start: %s -- falling back "
		          "to the built-in lock", cmd, err->message);
		g_error_free(err);
		return FALSE;
	}
	g_debug("lock: started '%s'", cmd);
	return TRUE;
}

gboolean
gowl_renderer_can_color_manage(struct wlr_renderer *renderer)
{
	if (renderer == NULL)
		return FALSE;
#if GOWL_HAVE_COLOR_TRANSFORMS
	return renderer->features.input_color_transform
	    && renderer->features.output_color_transform;
#else
	/* wlroots 0.19 renderers have no input colour transform. */
	return FALSE;
#endif
}

/* ── What shows through translucent windows ──────────────────────── */

GowlBackdropStyle
gowl_compositor_get_backdrop_style(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), GOWL_BACKDROP_GLASS);

	if (self->config == NULL)
		return GOWL_BACKDROP_GLASS;
	return gowl_config_get_backdrop_style(self->config);
}

/*
 * Tell every backdrop module to look again.
 *
 * Both modules add and drop their node from client_placed, and nothing
 * else here is going to place these windows -- they have not moved.  So
 * say so for each of them, which is the whole mechanism by which a
 * change appears at once rather than the next time somebody drags
 * something.
 *
 * BROADCAST, so it reaches every provider whatever its priority: the
 * blur module has to hear it too, to take its backdrop down when the
 * glass takes over.
 */
static void
compositor_replace_backdrops(GowlCompositor *self)
{
	GList *l;

	for (l = self->clients; l != NULL; l = l->next)
		gowl_effects_client_placed(self, (GowlClient *)l->data);
}

/*
 * The deferred half of gowl_compositor_backdrop_changed().
 *
 * Not done in place because the background changes from inside other
 * dispatches -- the wallpaper's fade settles in its own frame hook, and
 * a new wallpaper arrives in the middle of an output reconfiguration --
 * and re-placing a window can make an effect capture the whole output.
 * The idle is the first moment nothing else is half done.
 */
static void
compositor_backdrop_idle(void *data)
{
	GowlCompositor *self = data;
	GList *l;

	self->backdrop_idle = NULL;
	compositor_replace_backdrops(self);

	/* An output with nothing moving on it has stopped asking for frames,
	 * and the new backdrops have to reach the glass. */
	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;

		if (m->wlr_output != NULL && m->in_layout)
			wlr_output_schedule_frame(m->wlr_output);
	}
}

void
gowl_compositor_backdrop_changed(GowlCompositor *self, GowlMonitor *monitor)
{
	GList *l;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (monitor != NULL) {
		monitor->backdrop_serial++;
	} else {
		for (l = self->monitors; l != NULL; l = l->next)
			((GowlMonitor *)l->data)->backdrop_serial++;
	}

	if (self->event_loop != NULL && self->backdrop_idle == NULL)
		self->backdrop_idle = wl_event_loop_add_idle(
			self->event_loop, compositor_backdrop_idle, self);
}

/*
 * The tube, without the announcement.
 *
 * Split out because the backdrop cycle drives it too, and there the
 * toast that belongs on screen is the cycle's own ("CRT") rather than a
 * second one saying the same thing.
 */
static void
compositor_apply_crt(GowlCompositor *self, gboolean on, gboolean announce)
{
	GList *l;

	if (self->config == NULL)
		return;
	if (gowl_config_get_crt(self->config) == on)
		return;
	gowl_config_set_crt(self->config, on);

	/*
	 * Ask every output for a frame.
	 *
	 * modules/crt only draws from its frame hook, and an output with
	 * nothing moving on it has stopped scheduling frames -- so switching
	 * the tube ON from a still desktop would do nothing at all until
	 * something else happened to repaint.  Switching it OFF needs the
	 * same push, to get one frame in which the module can put its sheet
	 * away.
	 */
	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;

		if (m->wlr_output != NULL)
			wlr_output_schedule_frame(m->wlr_output);
	}

	if (announce && self->selmon != NULL) {
		g_signal_emit_by_name(self, "toast-requested", self->selmon,
		                      on ? "CRT on" : "CRT off");
	}
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT crt %s", on ? "on" : "off");
	g_info("crt: %s", on ? "on" : "off");
}

void
gowl_compositor_set_backdrop_style(GowlCompositor *self,
                                   GowlBackdropStyle style)
{
	GowlBackdropStyle was;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->config == NULL)
		return;
	was = gowl_config_get_backdrop_style(self->config);
	gowl_config_set_backdrop_style(self->config, style);

	/*
	 * The tube is not a backdrop, and this is the one place the two
	 * settings touch.
	 *
	 * `crt' is an independent switch: it can be on beside the rain, and
	 * the config key or the `toggle_crt' action is how somebody asks for
	 * that.  But the key that tours the looks is how anybody discovers a
	 * look exists, so the tour has a stop of its own for it -- and the
	 * ONLY thing that stop does is turn the tube on when the tour
	 * arrives and off when it leaves.
	 *
	 * Deliberately not "every other stop turns it off".  That would take
	 * a hand-set tube away the next time somebody changed the rain,
	 * which is the sort of action at a distance nobody can predict from
	 * the key they pressed.
	 */
	if (style == GOWL_BACKDROP_CRT && was != GOWL_BACKDROP_CRT)
		compositor_apply_crt(self, TRUE, FALSE);
	else if (style != GOWL_BACKDROP_CRT && was == GOWL_BACKDROP_CRT)
		compositor_apply_crt(self, FALSE, FALSE);

	compositor_replace_backdrops(self);

	/*
	 * Say so on screen, the way a layout change does.
	 *
	 * The backdrop is the one setting whose effect can be genuinely hard
	 * to see -- a calm water or a subtle glass over a busy wallpaper
	 * looks a lot like the blur it replaced, and the key that changes it
	 * is one press among four.  `toast-requested' is the same signal the
	 * layout indicator already draws, so this needs no new drawing code
	 * and looks identical to the layout toast, which is what somebody
	 * pressing the key expects.
	 */
	if (self->selmon != NULL) {
		const gchar *label = NULL;

		switch (style) {
		case GOWL_BACKDROP_GLASS:  label = "Liquid glass";   break;
		case GOWL_BACKDROP_WATER:  label = "Liquid water";   break;
		case GOWL_BACKDROP_RAIN:   label = "Liquid rain";    break;
		case GOWL_BACKDROP_SNOW:   label = "Snow";           break;
		case GOWL_BACKDROP_LEAVES: label = "Falling leaves"; break;
		/* Named for the thing rather than for the key: the setting is
		   `fizz' because every one of its ninety config keys would
		   otherwise start with eleven characters of "carbonation", but
		   what somebody sees when they press the key is a glass of
		   something fizzy. */
		case GOWL_BACKDROP_FIZZ:   label = "Carbonation";    break;
		case GOWL_BACKDROP_STORM:  label = "Thunderstorm";   break;
		case GOWL_BACKDROP_SOAP:   label = "Soap film";      break;
		case GOWL_BACKDROP_SUBMERGED: label = "Submerged";   break;
		case GOWL_BACKDROP_EMBERS: label = "Embers";         break;
		case GOWL_BACKDROP_DEW:    label = "Dew on a web";   break;
		case GOWL_BACKDROP_BOKEH:  label = "Bokeh";          break;
		case GOWL_BACKDROP_BLUR:   label = "Blur";           break;
		/* The only stop on the tour that is not a backdrop: nothing
		   behind the windows, and the whole screen on a tube. */
		case GOWL_BACKDROP_CRT:    label = "CRT";            break;
		default:                   label = "No backdrop";    break;
		}
		g_signal_emit_by_name(self, "toast-requested", self->selmon, label);
	}

	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT backdrop %s",
		                    gowl_config_backdrop_style_name(style));
	g_info("window backdrop: %s", gowl_config_backdrop_style_name(style));
}

gboolean
gowl_compositor_get_tray(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	return gowl_tray_is_serving(gowl_tray_get_default());
}

void
gowl_compositor_set_tray(GowlCompositor *self, gboolean on)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->config != NULL)
		gowl_config_set_tray(self->config, on);

	if (on) {
		GError *error = NULL;

		if (!gowl_tray_start(gowl_tray_get_default(), self->event_loop,
		                     &error)) {
			g_warning("tray: not started: %s", error->message);
			g_clear_error(&error);
		}
	} else {
		gowl_tray_stop(gowl_tray_get_default());
	}
}

gboolean
gowl_compositor_get_crt(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	return self->config != NULL && gowl_config_get_crt(self->config);
}

void
gowl_compositor_set_crt(GowlCompositor *self, gboolean on)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->config == NULL)
		return;
	compositor_apply_crt(self, on, TRUE);

	/*
	 * Switching the tube off while the tour is parked on its stop would
	 * otherwise leave a dead setting: `window-backdrop: crt' with no
	 * tube, which draws nothing anywhere and reads as the key having
	 * broken.  Step the tour off it.
	 */
	if (!on && gowl_config_get_backdrop_style(self->config)
	           == GOWL_BACKDROP_CRT) {
		gowl_config_set_backdrop_style(self->config, GOWL_BACKDROP_NONE);
		compositor_replace_backdrops(self);
	}
}

void
gowl_compositor_cycle_backdrop_style(GowlCompositor *self, gint direction)
{
	/*
	 * The order the key steps through, written out rather than derived
	 * from the enum -- because it is NOT the enum's order.
	 *
	 * Everything that draws something comes first and the liveliest first
	 * of all, so from either shipped default (rain under cmacs, glass
	 * standalone) one press lands on another LOOK rather than on nothing,
	 * and turning the backdrop off takes the full way round rather than a
	 * single press somebody did not mean.
	 *
	 * The ones that MOVE lead, grouped by what they are:
	 *
	 *   the weather at the window   rain, storm, snow, leaves
	 *   a medium, not a pane        fizz, submerged, embers
	 *   quiet, but not still        soap, dew
	 *   liquid in a pane            water, glass
	 *   still                       bokeh, blur, none
	 *
	 * STORM IS SECOND, immediately after the rain, and deliberately so:
	 * it is the same effect with the lightning switched on, so the
	 * comparison somebody wants to make is with the press they just
	 * came from.  It is a style rather than only `rain-lightning: true'
	 * because the cycle key is how anybody discovers a backdrop exists.
	 *
	 * Adding to this list is the whole cost of adding a backdrop to the
	 * key.  It is NOT derived from the enum precisely so that the order
	 * can be a judgement rather than an accident of declaration order.
	 */
	static const GowlBackdropStyle order[] = {
		GOWL_BACKDROP_RAIN,  GOWL_BACKDROP_STORM,
		GOWL_BACKDROP_SNOW,  GOWL_BACKDROP_LEAVES,
		GOWL_BACKDROP_FIZZ,  GOWL_BACKDROP_SUBMERGED,
		GOWL_BACKDROP_EMBERS,
		GOWL_BACKDROP_SOAP,  GOWL_BACKDROP_DEW,
		GOWL_BACKDROP_WATER, GOWL_BACKDROP_GLASS,
		GOWL_BACKDROP_BOKEH, GOWL_BACKDROP_BLUR,
		GOWL_BACKDROP_NONE,
		/*
		 * And last, the one that is not a backdrop: the whole screen
		 * on a tube, with nothing behind the windows at all.
		 *
		 * After `none' rather than among the looks, because it is a
		 * different KIND of thing -- every stop before it changes what
		 * is behind a window and this one changes the screen -- and
		 * because it is the most drastic of them.  Somebody stepping
		 * the key to see what is there should meet it at the end of the
		 * tour rather than fall into it on the way past the rain.
		 */
		GOWL_BACKDROP_CRT
	};
	GowlBackdropStyle now;
	gint i, at = 0;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	now = gowl_compositor_get_backdrop_style(self);
	for (i = 0; i < (gint)G_N_ELEMENTS(order); i++) {
		if (order[i] == now)
			at = i;
	}
	/* N-1 rather than -1 keeps the modulus positive without a branch. */
	at = (at + (direction < 0 ? (gint)G_N_ELEMENTS(order) - 1 : 1))
	     % (gint)G_N_ELEMENTS(order);
	gowl_compositor_set_backdrop_style(self, order[at]);
}

/**
 * gowl_compositor_lock_session:
 * @self: a #GowlCompositor
 *
 * Lock the screen.
 *
 * Runs `lock-command' when one is configured -- a separate program
 * speaking ext-session-lock-v1, which is where the password and the PAM
 * modules belong -- and otherwise dispatches to a lock-handler module.
 * A failure to start the program falls back to the module rather than
 * leaving the desktop open, because a lock that silently does nothing is
 * the one failure mode a lock must not have.
 *
 * Idempotent: locking a locked session does nothing.
 */
void
gowl_compositor_lock_session(GowlCompositor *self)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->locked)
		return;

	/* Counted like a respawn, so a lock binary that dies on startup
	 * cannot be re-launched without limit by a keybind held down
	 * either. */
	if (lock_respawn_allowed(self) && lock_spawn_command(self))
		return;

	if (self->module_mgr != NULL)
		gowl_module_manager_dispatch_lock(self->module_mgr,
		                                  (gpointer)self);
	else
		g_warning("nothing to lock the session with: no lock-command "
		          "and no lock handler");
}

/**
 * gowl_compositor_apply_lock_config:
 * @self: a #GowlCompositor
 *
 * Re-read `lock-on-suspend' and reconfigure the logind client.
 *
 * The sleep inhibitor is taken when the compositor starts, so turning
 * the setting off afterwards -- from Lisp, from a reload -- would
 * otherwise leave the inhibitor held and the machine still locking
 * before a suspend.  The bus thread is asked to take or drop it; it is
 * never stopped and joined here, because this runs on the compositor
 * thread (under cmacs, under the gowl lock) and the join waits for
 * whatever the bus thread is doing -- its startup's synchronous bus
 * calls, or a suspend's wait for the lock this very thread must put
 * up.  Unchanged, it does nothing.
 */
void
gowl_compositor_apply_lock_config(GowlCompositor *self)
{
	gboolean inhibit;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->logind == NULL)
		return;
	inhibit = self->config == NULL
		|| gowl_config_get_lock_on_suspend(self->config);
	gowl_logind_set_inhibit_sleep(self->logind, inhibit);
}

/**
 * gowl_compositor_unlock_session:
 * @self: a #GowlCompositor
 *
 * Unlock the screen administratively -- the override behind
 * `M-x gowl-unlock' and `gowl-msg unlock', not the password path.
 *
 * A lock CLIENT is told to go away and the session is opened behind it;
 * the client's own exit is then just tidying up.  This deliberately
 * bypasses PAM, which is why it is reachable only from inside the
 * session that is already locked (a keybind marked `locked', the IPC
 * socket, Emacs) and never from the lock screen itself.
 */
void
gowl_compositor_unlock_session(GowlCompositor *self)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (!self->locked)
		return;

	if (self->cur_lock != NULL) {
		/* Destroying the lock makes wlroots take its surfaces down and
		 * fires ::destroy, which normally means "the client died,
		 * restart it".  The flag says otherwise. */
		self->lock_override = TRUE;
		wlr_session_lock_v1_destroy(self->cur_lock);
		self->cur_lock = NULL;
		self->lock_override = FALSE;
	} else if (self->module_mgr != NULL) {
		/* A lock-handler module may own this one; its unlock clears
		 * `locked' through gowl_compositor_set_locked(). */
		gowl_module_manager_dispatch_unlock(self->module_mgr,
		                                    (gpointer)self);
	}

	if (!self->locked)
		return;

	/*
	 * Still locked with nobody holding it.
	 *
	 * This is the state a lock client that died leaves behind, and it is
	 * the RIGHT state -- the screen must not open because a program
	 * crashed.  But it is also the state an administrative unlock has to
	 * be able to clear, or a session whose lock program is broken can
	 * only be recovered from another VT.
	 */
	self->locked = FALSE;
	self->lock_holder = GOWL_LOCK_HOLDER_NONE;
	if (self->locked_bg != NULL)
		wlr_scene_node_set_enabled(&self->locked_bg->node, FALSE);
	gowl_compositor_clear_lock_frame(self, NULL);
	lock_restore_input(self);
	gowl_compositor_notify_lock_state(self, FALSE);
}

/**
 * gowl_compositor_find_client_by_app_id:
 * @self: a #GowlCompositor
 * @pattern: a glob pattern to match against app_id values
 *
 * Searches the client list for the first client whose app_id matches
 * @pattern using g_pattern_match_simple().
 *
 * Returns: (transfer none) (nullable): the matching #GowlClient, or %NULL
 */
GowlClient *
gowl_compositor_find_client_by_app_id(
	GowlCompositor *self,
	const gchar    *pattern
){
	GList *l;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(pattern != NULL, NULL);

	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c;
		const gchar *app_id;

		c = GOWL_CLIENT(l->data);
		app_id = gowl_client_get_app_id(c);

		if (app_id != NULL && g_pattern_match_simple(pattern, app_id))
			return c;
	}

	return NULL;
}

/**
 * gowl_compositor_find_client_by_title:
 * @self: a #GowlCompositor
 * @pattern: a glob pattern to match against title values
 *
 * Searches the client list for the first client whose title matches
 * @pattern using g_pattern_match_simple().
 *
 * Returns: (transfer none) (nullable): the matching #GowlClient, or %NULL
 */
GowlClient *
gowl_compositor_find_client_by_title(
	GowlCompositor *self,
	const gchar    *pattern
){
	GList *l;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(pattern != NULL, NULL);

	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c;
		const gchar *title;

		c = GOWL_CLIENT(l->data);
		title = gowl_client_get_title(c);

		if (title != NULL && g_pattern_match_simple(pattern, title))
			return c;
	}

	return NULL;
}

/**
 * gowl_compositor_get_seat:
 * @self: a #GowlCompositor
 *
 * Returns the #GowlSeat wrapping the Wayland seat.  The seat is
 * created during gowl_compositor_start() and owned by the compositor.
 *
 * Returns: (transfer none) (nullable): the #GowlSeat, or %NULL if
 *   the compositor has not been started
 */
GowlSeat *
gowl_compositor_get_seat(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->seat;
}

gboolean
gowl_compositor_has_exclusive_keyboard_layer(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	return layer_grab_active(self);
}

gboolean
gowl_compositor_keyboard_is_grabbed(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	/*
	 * Both grabs the focus gate refuses for, and only those: the
	 * layer one and the X11 popup one.  An embedder asking "may I move
	 * the keyboard" needs the same answer focus_client() would give,
	 * and it was getting half of it -- the launcher half -- so a Zoom
	 * "Leave meeting" panel, which is an override-redirect that wants
	 * the keyboard, lost it to the next command Emacs ran.
	 */
	if (layer_grab_active(self))
		return TRUE;
	return self->exclusive_focus != NULL
	       && client_wants_focus(self->exclusive_focus);
}

/**
 * gowl_compositor_set_prefix_key_policy:
 *
 * Installs or replaces the runtime prefix-key policy.  Takes a
 * reference on @policy; releases any previous reference.  Emits
 * `notify::prefix-key-policy` when the pointer actually changes.
 * Passing %NULL is valid and removes the policy.
 */
void
gowl_compositor_set_prefix_key_policy(GowlCompositor      *self,
                                       GowlPrefixKeyPolicy *policy)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->prefix_key_policy == policy)
		return;

	if (policy != NULL)
		g_object_ref(policy);
	g_clear_object(&self->prefix_key_policy);
	self->prefix_key_policy = policy;

	g_object_notify_by_pspec(
		G_OBJECT(self),
		compositor_props[COMPOSITOR_PROP_PREFIX_KEY_POLICY]);
}

/**
 * gowl_compositor_get_prefix_key_policy:
 *
 * Returns: (transfer none) (nullable): the installed policy, or %NULL
 */
GowlPrefixKeyPolicy *
gowl_compositor_get_prefix_key_policy(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->prefix_key_policy;
}

/**
 * gowl_compositor_set_workspace_provider:
 *
 * Takes a reference on @provider and releases any previous
 * reference.  Emits `notify::workspace-provider` when the pointer
 * actually changes.  %NULL uninstalls workspaces entirely.
 */
void
gowl_compositor_set_workspace_provider(GowlCompositor        *self,
                                        GowlWorkspaceProvider *provider)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->workspace_provider == provider)
		return;

	if (provider != NULL)
		g_object_ref(provider);
	g_clear_object(&self->workspace_provider);
	self->workspace_provider = provider;

	g_object_notify_by_pspec(
		G_OBJECT(self),
		compositor_props[COMPOSITOR_PROP_WORKSPACE_PROVIDER]);
}

/**
 * gowl_compositor_get_workspace_provider:
 *
 * Returns: (transfer none) (nullable): the installed provider,
 *          or %NULL
 */
GowlWorkspaceProvider *
gowl_compositor_get_workspace_provider(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->workspace_provider;
}

void
gowl_compositor_emit_workspace_created(GowlCompositor *self,
                                        GowlWorkspace  *workspace)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_WORKSPACE(workspace));

	g_signal_emit(self,
	              compositor_signals[SIGNAL_WORKSPACE_CREATED], 0,
	              workspace);
}

void
gowl_compositor_emit_workspace_switched(GowlCompositor *self,
                                         GowlWorkspace  *from,
                                         GowlWorkspace  *to)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	g_signal_emit(self,
	              compositor_signals[SIGNAL_WORKSPACE_SWITCHED], 0,
	              from, to);
}

void
gowl_compositor_emit_workspace_destroyed(GowlCompositor *self,
                                          GowlWorkspace  *workspace)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_WORKSPACE(workspace));

	g_signal_emit(self,
	              compositor_signals[SIGNAL_WORKSPACE_DESTROYED], 0,
	              workspace);
}

/**
 * gowl_compositor_get_cursor:
 * @self: a #GowlCompositor
 *
 * Returns the #GowlCursor wrapping the wlroots cursor and
 * xcursor manager.
 *
 * Returns: (transfer none) (nullable): the #GowlCursor, or %NULL
 *   if the compositor has not been started
 */
GowlCursor *
gowl_compositor_get_cursor(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->cursor_obj;
}

/**
 * gowl_compositor_get_cursor_position:
 * @self: a #GowlCompositor
 * @x: (out) (optional): layout x, in pixels
 * @y: (out) (optional): layout y, in pixels
 *
 * Where the pointer is, in output-layout coordinates -- the space
 * gowl_compositor_inject_pointer_warp() takes, so an embedder that
 * injects input can read back where it ended up (a constraint may have
 * held or clamped it).
 *
 * Returns: %FALSE (and 0, 0) before the compositor has a cursor
 */
gboolean
gowl_compositor_get_cursor_position(GowlCompositor *self,
                                    gdouble        *x,
                                    gdouble        *y)
{
	gdouble cx = 0.0, cy = 0.0;
	gboolean ok;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	ok = self->wlr_cursor != NULL;
	if (ok) {
		cx = self->wlr_cursor->x;
		cy = self->wlr_cursor->y;
	}
	if (x != NULL)
		*x = cx;
	if (y != NULL)
		*y = cy;
	return ok;
}

/**
 * gowl_compositor_get_keyboard_group:
 * @self: a #GowlCompositor
 *
 * Returns the #GowlKeyboardGroup wrapping the XKB keyboard group,
 * including repeat rate and delay settings.
 *
 * Returns: (transfer none) (nullable): the #GowlKeyboardGroup,
 *   or %NULL if the compositor has not been started
 */
GowlKeyboardGroup *
gowl_compositor_get_keyboard_group(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->kb_group_obj;
}

/**
 * gowl_compositor_get_idle_manager:
 * @self: a #GowlCompositor
 *
 * Returns the #GowlIdleManager wrapping the idle notification
 * and idle-inhibit subsystems.
 *
 * Returns: (transfer none) (nullable): the #GowlIdleManager,
 *   or %NULL if the compositor has not been started
 */
GowlIdleManager *
gowl_compositor_get_idle_manager(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->idle_mgr;
}

/**
 * gowl_compositor_get_bar:
 * @self: a #GowlCompositor
 *
 * Returns the #GowlBar status bar for the compositor, or %NULL
 * if no bar module is active.
 *
 * Returns: (transfer none) (nullable): the #GowlBar, or %NULL
 */
GowlBar *
gowl_compositor_get_bar(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->bar;
}

/**
 * gowl_compositor_set_bar:
 * @self: a #GowlCompositor
 * @bar: (nullable): a #GowlBar to set, or %NULL to clear
 *
 * Sets or clears the compositor's status bar.  The compositor
 * takes a reference on @bar which is released on dispose or
 * when a new bar is set.
 */
void
gowl_compositor_set_bar(
	GowlCompositor *self,
	GowlBar        *bar
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->bar == bar)
		return;

	g_clear_object(&self->bar);

	if (bar != NULL)
		self->bar = g_object_ref(bar);
}

void
gowl_compositor_move_stack(GowlCompositor *self, gint direction)
{
	GowlClient *focused, *candidate;
	GList *start, *link;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	focused = focustop(self, self->selmon);
	if (direction == 0 || focused == NULL || focused->isfloating
	    || focused->isfullscreen || focused->isembedded || focused->isoverlay)
		return;
	start = g_list_find(self->clients, focused);
	if (start == NULL)
		return;
	link = start;
	for (;;) {
		link = direction > 0 ? link->next : link->prev;
		if (link == NULL)
			link = direction > 0 ? self->clients : g_list_last(self->clients);
		if (link == start)
			return;
		candidate = link->data;
		if (VISIBLEON(candidate, focused->mon) && !candidate->isfloating
		    && !candidate->isfullscreen && !candidate->isembedded && !candidate->isoverlay) {
			gowl_compositor_swap_clients(self, focused, candidate);
			return;
		}
	}
}

/**
 * gowl_compositor_swap_clients:
 * @self: a #GowlCompositor
 * @c1: a #GowlClient
 * @c2: a #GowlClient
 *
 * Swaps the positions of @c1 and @c2 in the tiling client list
 * and re-arranges the layout on each affected monitor.
 */
void
gowl_compositor_swap_clients(
	GowlCompositor *self,
	GowlClient     *c1,
	GowlClient     *c2
){
	GList *l1, *l2;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(c1 != NULL);
	g_return_if_fail(c2 != NULL);

	if (c1 == c2)
		return;

	l1 = g_list_find(self->clients, c1);
	l2 = g_list_find(self->clients, c2);

	if (l1 == NULL || l2 == NULL)
		return;

	/* Swap data pointers (faster than relinking) */
	l1->data = c2;
	l2->data = c1;

	/* Re-arrange affected monitors */
	gowl_compositor_arrange(self, c1->mon);
	if (c2->mon != c1->mon)
		gowl_compositor_arrange(self, c2->mon);
}

/**
 * gowl_compositor_zoom_client:
 * @self: a #GowlCompositor
 * @client: (nullable): the client to zoom, or %NULL for focused
 *
 * Promotes @client to the head of the tiling list (master
 * position).  If @client is already master, promotes the second
 * visible tiled client instead.  Floating clients are ignored.
 *
 * Ported from dwl's zoom().
 */
void
gowl_compositor_zoom_client(
	GowlCompositor *self,
	GowlClient     *client
){
	GowlClient *sel, *first_visible;
	GList *l;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	sel = client;
	if (sel == NULL)
		sel = focustop(self, self->selmon);

	if (sel == NULL || sel->isfloating)
		return;

	/* Find the first visible tiled client on this monitor */
	first_visible = NULL;
	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *tc = (GowlClient *)l->data;
		if (VISIBLEON(tc, self->selmon) && !tc->isfloating) {
			first_visible = tc;
			break;
		}
	}

	/* If sel is already master, swap with next visible */
	if (sel == first_visible) {
		for (l = g_list_find(self->clients, sel)->next;
		     l != NULL; l = l->next) {
			GowlClient *tc = (GowlClient *)l->data;
			if (VISIBLEON(tc, self->selmon) && !tc->isfloating) {
				sel = tc;
				break;
			}
		}
	}

	/* Move sel to the front of the client list */
	if (sel != first_visible) {
		self->clients = g_list_remove(self->clients, sel);
		self->clients = g_list_prepend(self->clients, sel);
		gowl_compositor_focus_client(self, sel, TRUE);
		gowl_compositor_arrange(self, self->selmon);
	}
}

/**
 * gowl_compositor_emit_stage_changed:
 * @self: the compositor
 * @c: the window
 * @what: what happened
 * @note: (nullable): the ready note
 *
 * Emits #GowlCompositor::stage-changed for gowl-stage.c, which cannot
 * see this file's signal table.
 */
void
gowl_compositor_emit_stage_changed(
	GowlCompositor *self,
	GowlClient     *c,
	const gchar    *what,
	const gchar    *note
){
	g_signal_emit(self, compositor_signals[SIGNAL_STAGE_CHANGED], 0,
	              c, what, note);
}

/*
 * screenshot_pack:
 * @data: a buffer's pixels, as wlr_buffer_begin_data_ptr_access()
 *   handed them over
 * @width: its width in pixels
 * @height: its height in pixels
 * @stride: its stride in bytes
 * @fmt: the DRM format the buffer said it is
 *
 * Every screenshot is ARGB8888 ([B, G, R, A] in memory, cairo's
 * ARGB32), tightly packed (stride = width * 4), from here on: every
 * consumer -- gowl_compositor_save_png(), the IPC result, the
 * screenshot module, the recorder's ffmpeg pipe -- reads width * 4
 * bytes a row.  A buffer read straight from memory is in whatever
 * format it has.  A client may attach an RGB565 or BGR888 shm buffer
 * (the renderers accept them), and copying that verbatim handed every
 * consumer a buffer half or three quarters the size it reads: a heap
 * over-read, into a PNG a model was then shown.  So only the four
 * 8888 formats are copied here, and anything else returns %NULL for
 * the caller to read through the renderer in ARGB8888 instead.
 *
 * An X format's fourth byte is padding, not alpha: a pixman output is
 * XRGB8888, so an XRGB8888 client (Xwayland, weston-simple-shm) copied
 * into it left that byte at 0, and the screenshot came out fully
 * transparent where the window was.  X formats get an opaque alpha;
 * the ABGR/XBGR byte orders get their red and blue swapped.
 *
 * Returns: (transfer full) (nullable): width * height * 4 bytes, or
 *   %NULL when @fmt is not an 8888 format or the sizes are nonsense
 */
static guint8 *
screenshot_pack(
	const void *data,
	gint        width,
	gint        height,
	size_t      stride,
	uint32_t    fmt
){
	gboolean opaque;
	gboolean swap;
	guint8 *pixels;
	gsize row_bytes;
	gint x, y;

	if (fmt != DRM_FORMAT_ARGB8888 && fmt != DRM_FORMAT_XRGB8888 &&
	    fmt != DRM_FORMAT_ABGR8888 && fmt != DRM_FORMAT_XBGR8888)
		return NULL;
	if (width <= 0 || height <= 0)
		return NULL;
	row_bytes = (gsize)width * 4;
	if (stride < row_bytes)
		return NULL;

	opaque = fmt == DRM_FORMAT_XRGB8888 || fmt == DRM_FORMAT_XBGR8888;
	swap = fmt == DRM_FORMAT_ABGR8888 || fmt == DRM_FORMAT_XBGR8888;
	pixels = g_malloc(row_bytes * (gsize)height);
	for (y = 0; y < height; y++) {
		guint8 *row = pixels + (gsize)y * row_bytes;

		memcpy(row, (const guint8 *)data + (gsize)y * stride,
		       row_bytes);
		if (!opaque && !swap)
			continue;
		for (x = 0; x < width; x++) {
			guint8 *px = row + (gsize)x * 4;

			if (swap) {
				guint8 t = px[0];

				px[0] = px[2];
				px[2] = t;
			}
			if (opaque)
				px[3] = 0xff;
		}
	}
	return pixels;
}

/*
 * screenshot_read_texture:
 * @tex: a texture
 *
 * Reads @tex back as tightly packed ARGB8888 through the renderer,
 * whatever the format of the buffer behind it.
 *
 * Returns: (transfer full) (nullable): width * height * 4 bytes
 */
static guint8 *
screenshot_read_texture(
	struct wlr_texture *tex
){
	struct wlr_texture_read_pixels_options opts;
	guint8 *pixels;
	size_t stride;

	if (tex == NULL || tex->width == 0 || tex->height == 0)
		return NULL;
	stride = (size_t)tex->width * 4;
	pixels = g_malloc(stride * (size_t)tex->height);
	memset(&opts, 0, sizeof(opts));
	opts.data   = pixels;
	opts.format = DRM_FORMAT_ARGB8888;
	opts.stride = (uint32_t)stride;
	if (!wlr_texture_read_pixels(tex, &opts)) {
		g_free(pixels);
		return NULL;
	}
	return pixels;
}

/*
 * screenshot_upright:
 * @output: (nullable): the output the pixels were rendered for
 * @pixels: (transfer full): the output buffer, packed ARGB8888, in
 *   the buffer's own (native) orientation
 * @width: (inout): the buffer's width on entry, the picture's on return
 * @height: (inout): the buffer's height on entry, the picture's on return
 *
 * An output's buffer has the output transform already applied: on a
 * quarter-turned 1080x1920 panel it is 1920x1080 and sideways.  Every
 * screenshot reader works in layout (logical) coordinates -- the
 * region crop, screenshot_all's placement, the recorder, pick-colour
 * and OCR -- so this undoes the transform once, here, as
 * gowl_fx_capture() does for the fx captures.
 *
 * wlr_scene places a logical box in the buffer with
 * wlr_box_transform(box, invert(transform), logical size), so the same
 * call answers where an upright pixel came from; since every transform
 * is an axis swap plus reflections, that mapping is affine and three
 * calls (the origin and one step along each axis) give all of it.
 *
 * Returns: (transfer full): the upright picture as a #GBytes
 */
static GBytes *
screenshot_upright(
	struct wlr_output *output,
	guint8            *pixels,
	gint              *width,
	gint              *height
){
	enum wl_output_transform t;
	enum wl_output_transform inv;
	struct wlr_box o, sx, sy, in;
	guint32 *src, *dst;
	gint bw, bh, lw, lh;
	gint ux, uy;
	glong ax, ay, dxx, dxy, dyx, dyy;

	bw = *width;
	bh = *height;
	t = output != NULL ? output->transform : WL_OUTPUT_TRANSFORM_NORMAL;
	if (t == WL_OUTPUT_TRANSFORM_NORMAL || bw <= 0 || bh <= 0)
		return g_bytes_new_take(pixels, (gsize)bw * 4 * (gsize)bh);

	/* Odd transforms are the quarter turns, which swap the axes. */
	lw = (t & WL_OUTPUT_TRANSFORM_90) ? bh : bw;
	lh = (t & WL_OUTPUT_TRANSFORM_90) ? bw : bh;
	inv = wlr_output_transform_invert(t);

	in.x = 0; in.y = 0; in.width = 1; in.height = 1;
	wlr_box_transform(&o, &in, inv, lw, lh);
	in.x = lw > 1 ? 1 : 0;
	wlr_box_transform(&sx, &in, inv, lw, lh);
	in.x = 0;
	in.y = lh > 1 ? 1 : 0;
	wlr_box_transform(&sy, &in, inv, lw, lh);
	ax = o.x;
	ay = o.y;
	dxx = sx.x - o.x;
	dxy = sx.y - o.y;
	dyx = sy.x - o.x;
	dyy = sy.y - o.y;

	src = (guint32 *)pixels;
	dst = g_malloc((gsize)lw * 4 * (gsize)lh);
	for (uy = 0; uy < lh; uy++) {
		for (ux = 0; ux < lw; ux++) {
			glong nx = ax + ux * dxx + uy * dyx;
			glong ny = ay + ux * dxy + uy * dyy;

			/* Cannot be outside for a real transform; a guard
			 * costs less than trusting that. */
			if (nx < 0 || ny < 0 || nx >= bw || ny >= bh) {
				dst[(gsize)uy * lw + ux] = 0;
				continue;
			}
			dst[(gsize)uy * lw + ux] = src[(gsize)ny * bw + nx];
		}
	}
	g_free(pixels);
	*width = lw;
	*height = lh;
	return g_bytes_new_take(dst, (gsize)lw * 4 * (gsize)lh);
}

/**
 * gowl_compositor_read_scene_output:
 * @self: a #GowlCompositor
 * @so: the scene output to render
 * @width: (out): receives the width
 * @height: (out): receives the height
 * @error: (nullable): return location for a #GError
 *
 * Renders @so once with full damage and reads the pixels back: a CPU
 * read for SHM-backed buffers, a texture read otherwise.  Shared by
 * the output screenshot and the stage capture (gowl-stage.c), whose
 * outputs are scene outputs with no #GowlMonitor.
 *
 * Returns: (transfer full) (nullable): the pixels, 4 bytes each
 */
GBytes *
gowl_compositor_read_scene_output(
	GowlCompositor           *self,
	struct wlr_scene_output  *so,
	gint                     *width,
	gint                     *height,
	GError                  **error
){
	{
		struct wlr_output_state state;
		struct wlr_buffer *buffer;
		void *data;
		uint32_t fmt;
		size_t stride;
		guint8 *pixels;
		GBytes *shot;
		gint bw, bh;

		if (so == NULL) {
			if (width != NULL)  *width  = 0;
			if (height != NULL) *height = 0;
			g_set_error_literal(error, G_IO_ERROR,
			                    G_IO_ERROR_FAILED,
			                    "Monitor has no scene output");
			return NULL;
		}

		wlr_output_state_init(&state);

		/* Force full damage so build_state always produces a buffer,
		 * even when the scene hasn't changed since the last frame.
		 * Required for recording (repeated captures). */
		wlr_damage_ring_add_whole(&so->damage_ring);

		if (!wlr_scene_output_build_state(so,
		                                   &state, NULL)) {
			wlr_output_state_finish(&state);
			if (width != NULL)  *width  = 0;
			if (height != NULL) *height = 0;
			g_set_error_literal(error, G_IO_ERROR,
			                    G_IO_ERROR_FAILED,
			                    "Failed to render scene for screenshot");
			return NULL;
		}

		if (!(state.committed & WLR_OUTPUT_STATE_BUFFER) ||
		    state.buffer == NULL) {
			wlr_output_state_finish(&state);
			if (width != NULL)  *width  = 0;
			if (height != NULL) *height = 0;
			g_set_error_literal(error, G_IO_ERROR,
			                    G_IO_ERROR_FAILED,
			                    "Scene render produced no buffer");
			return NULL;
		}

		buffer = state.buffer;

		bw = buffer->width;
		bh = buffer->height;
		pixels = NULL;

		/* Try direct CPU readback first (works for SHM buffers).  A
		 * 10-bit or other non-8888 swapchain is not copied as is
		 * (screenshot_pack refuses it): it falls through to the
		 * texture read, which converts to ARGB8888. */
		if (wlr_buffer_begin_data_ptr_access(buffer,
		        WLR_BUFFER_DATA_PTR_ACCESS_READ,
		        &data, &fmt, &stride)) {
			pixels = screenshot_pack(data, bw, bh, stride, fmt);
			wlr_buffer_end_data_ptr_access(buffer);
		}

		/* Fallback: GPU texture readback (for DMA-BUF / nested) */
		if (pixels == NULL) {
			struct wlr_texture *tex;

			tex = wlr_texture_from_buffer(self->renderer, buffer);
			pixels = screenshot_read_texture(tex);
			if (tex != NULL)
				wlr_texture_destroy(tex);
		}

		wlr_output_state_finish(&state);
		if (pixels != NULL) {
			shot = screenshot_upright(so->output, pixels, &bw, &bh);
			if (width != NULL)  *width  = bw;
			if (height != NULL) *height = bh;
			return shot;
		}
		if (width != NULL)  *width  = 0;
		if (height != NULL) *height = 0;
		g_set_error_literal(error, G_IO_ERROR,
		                    G_IO_ERROR_FAILED,
		                    "Cannot read output buffer pixels");
		return NULL;
	}
}

/**
 * gowl_compositor_screenshot_output:
 * @self: a #GowlCompositor
 * @output_name: (nullable): output name, or %NULL for focused monitor
 * @width: (out): receives the screenshot width
 * @height: (out): receives the screenshot height
 * @error: (nullable): return location for a #GError
 *
 * Captures a screenshot of the specified output by reading back
 * pixels from the output's framebuffer.
 *
 * Returns: (transfer full) (nullable): a #GBytes containing RGBA
 *   pixel data (4 bytes per pixel, row-major), or %NULL on error
 */
GBytes *
gowl_compositor_screenshot_output(
	GowlCompositor  *self,
	const gchar     *output_name,
	gint            *width,
	gint            *height,
	GError         **error
){
	GowlMonitor *mon;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	/* Find the target output */
	if (output_name != NULL) {
		GList *l;

		mon = NULL;
		for (l = self->monitors; l != NULL; l = l->next) {
			GowlMonitor *m = GOWL_MONITOR(l->data);
			if (g_strcmp0(m->wlr_output->name, output_name) == 0) {
				mon = m;
				break;
			}
		}
	} else {
		mon = self->selmon;
	}

	if (mon == NULL || mon->wlr_output == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "No output found for screenshot");
		return NULL;
	}

	return gowl_compositor_read_scene_output(self, mon->scene_output,
	                                         width, height, error);
}

/**
 * gowl_compositor_screenshot_client:
 * @self: a #GowlCompositor
 * @client: the #GowlClient to capture
 * @width: (out): receives the screenshot width
 * @height: (out): receives the screenshot height
 * @error: (nullable): return location for a #GError
 *
 * Captures a screenshot of a specific client surface.
 *
 * Returns: (transfer full) (nullable): a #GBytes of ARGB8888 pixels,
 *   tightly packed (width * height * 4 bytes, whatever format the
 *   client's buffer is in), or %NULL on error
 */
GBytes *
gowl_compositor_screenshot_client(
	GowlCompositor  *self,
	GowlClient      *client,
	gint            *width,
	gint            *height,
	GError         **error
){
	struct wlr_surface *surface;
	struct wlr_buffer *buffer;
	void *data;
	uint32_t fmt;
	size_t stride, size;
	guint8 *pixels;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), NULL);

	/* A staged window has an output of its own: render that, which
	 * takes in its popups and subsurfaces and any kind of buffer. */
	if (client->isstaged)
		return gowl_compositor_screenshot_staged(self, client,
		                                         width, height, error);

	surface = gowl_client_get_wlr_surface(client);
	if (surface == NULL || surface->buffer == NULL) {
		if (width != NULL)  *width  = 0;
		if (height != NULL) *height = 0;
		g_set_error_literal(error, G_IO_ERROR,
		                    G_IO_ERROR_NOT_FOUND,
		                    "Client has no surface buffer");
		return NULL;
	}

	buffer = &surface->buffer->base;
	pixels = NULL;

	/* The client chose this buffer's format.  An 8888 shm buffer is
	 * copied straight out; anything else (RGB565, BGR888, 10-bit, a
	 * dmabuf) is read through the surface's texture in ARGB8888, so
	 * the result is always width * height * 4 bytes, packed. */
	if (wlr_buffer_begin_data_ptr_access(buffer,
	        WLR_BUFFER_DATA_PTR_ACCESS_READ,
	        &data, &fmt, &stride)) {
		pixels = screenshot_pack(data, buffer->width, buffer->height,
		                         stride, fmt);
		wlr_buffer_end_data_ptr_access(buffer);
	}
	if (pixels == NULL) {
		struct wlr_texture *tex;

		tex = wlr_surface_get_texture(surface);
		if (tex != NULL && (gint)tex->width == buffer->width &&
		    (gint)tex->height == buffer->height)
			pixels = screenshot_read_texture(tex);
	}
	if (pixels == NULL) {
		if (width != NULL)  *width  = 0;
		if (height != NULL) *height = 0;
		g_set_error_literal(error, G_IO_ERROR,
		                    G_IO_ERROR_FAILED,
		                    "Cannot read the client's buffer");
		return NULL;
	}

	if (width != NULL)  *width  = buffer->width;
	if (height != NULL) *height = buffer->height;
	size = (size_t)buffer->width * 4 * (size_t)buffer->height;
	return g_bytes_new_take(pixels, size);
}

void
gowl_compositor_screenshot_content(
	GowlCompositor  *self,
	GowlClient      *client,
	gint             width,
	gint             height,
	gint            *out_x,
	gint            *out_y,
	gint            *out_width,
	gint            *out_height
){
	struct wlr_surface *surface;
	struct wlr_box geo;
	gdouble sx, sy;
	gint x0, y0, x1, y1;

	*out_x = 0;
	*out_y = 0;
	*out_width = width;
	*out_height = height;
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(client));

	/* A staged picture is a render of the stage, not the buffer; an
	 * X11 window has no xdg geometry: both are the whole picture. */
	if (client->isstaged || client->xdg_toplevel == NULL
	    || client->xdg_toplevel->base == NULL || width <= 0 || height <= 0)
		return;
	surface = gowl_client_get_wlr_surface(client);
	geo = client->xdg_toplevel->base->geometry;
	if (surface == NULL || surface->current.width <= 0
	    || surface->current.height <= 0 || geo.width <= 0
	    || geo.height <= 0)
		return;

	/* The geometry is in the surface's logical pixels; the picture is
	 * the buffer, scaled by the buffer scale (or a viewport). */
	sx = (gdouble)width / (gdouble)surface->current.width;
	sy = (gdouble)height / (gdouble)surface->current.height;
	x0 = CLAMP((gint)(geo.x * sx + 0.5), 0, width);
	y0 = CLAMP((gint)(geo.y * sy + 0.5), 0, height);
	x1 = CLAMP((gint)((geo.x + geo.width) * sx + 0.5), x0, width);
	y1 = CLAMP((gint)((geo.y + geo.height) * sy + 0.5), y0, height);
	if (x1 <= x0 || y1 <= y0)
		return;
	*out_x = x0;
	*out_y = y0;
	*out_width = x1 - x0;
	*out_height = y1 - y0;
}

/**
 * gowl_compositor_screenshot_region:
 * @self: a #GowlCompositor
 * @output_name: (nullable): output name, or %NULL to pick the monitor
 *   the region starts on
 * @rx: the region's X in LAYOUT coordinates
 * @ry: the region's Y in LAYOUT coordinates
 * @rw: the region's width in layout coordinates
 * @rh: the region's height in layout coordinates
 * @out_width: (out): receives the cropped width, in device pixels
 * @out_height: (out): receives the cropped height, in device pixels
 * @error: (nullable): return location for a #GError
 *
 * Captures a rectangular region of the desktop.  The region is given
 * in layout coordinates --- the same ones the cursor, a client's
 * geometry and the selection rubber band are in --- and is clamped to
 * the monitor it lands on.
 *
 * The image that comes back is in that monitor's device pixels, so on
 * a scaled output it is larger than the region asked for: a 400x300
 * selection on a scale-2 screen is 800x600 real pixels, which is the
 * detail that was on the screen.  Callers that have to know the size
 * in advance must read it back from @out_width and @out_height rather
 * than assume it equals @rw by @rh.
 *
 * Returns: (transfer full) (nullable): cropped RGBA pixel data
 */
GBytes *
gowl_compositor_screenshot_region(
	GowlCompositor  *self,
	const gchar     *output_name,
	gint             rx,
	gint             ry,
	gint             rw,
	gint             rh,
	gint            *out_width,
	gint            *out_height,
	GError         **error
){
	g_autoptr(GBytes) full = NULL;
	GowlMonitor *mon;
	const guint8 *src;
	guint8 *dst;
	gsize full_size;
	gint mx, my, mw, mh;
	gint fw, fh, stride, y;
	gint cx, cy, cw, ch;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	/*
	 * Which screen is this region on?  Named outputs win; otherwise
	 * the one under the region's top-left corner, which for a
	 * selection is where the drag started.  xytomon() falls back to
	 * the focused monitor when the point is in a gap between
	 * outputs.
	 */
	mon = NULL;
	if (output_name != NULL) {
		GList *l;

		for (l = self->monitors; l != NULL; l = l->next) {
			GowlMonitor *m = GOWL_MONITOR(l->data);
			if (m->wlr_output != NULL &&
			    g_strcmp0(m->wlr_output->name, output_name) == 0) {
				mon = m;
				break;
			}
		}
	} else {
		mon = xytomon(self, (gdouble)rx, (gdouble)ry);
	}

	if (mon == NULL || mon->wlr_output == NULL) {
		if (out_width != NULL)  *out_width  = 0;
		if (out_height != NULL) *out_height = 0;
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                    "No output found for region screenshot");
		return NULL;
	}

	gowl_monitor_get_geometry(mon, &mx, &my, &mw, &mh);

	full = gowl_compositor_screenshot_output(self,
	                                         mon->wlr_output->name,
	                                         &fw, &fh, error);
	if (full == NULL)
		return NULL;

	/*
	 * The region is logical and the image is physical.  On an
	 * unscaled output those are the same numbers, which is why
	 * cropping with the raw layout coordinates looked right for
	 * years; on a scaled one it photographs the wrong place.
	 */
	if (!gowl_capture_scale_crop(mx, my, mw, mh, fw, fh,
	                             rx, ry, rw, rh, &cx, &cy, &cw, &ch)) {
		if (out_width != NULL)  *out_width  = 0;
		if (out_height != NULL) *out_height = 0;
		g_set_error_literal(error, G_IO_ERROR,
		                    G_IO_ERROR_INVALID_ARGUMENT,
		                    "Region is empty after clamping");
		return NULL;
	}

	src = g_bytes_get_data(full, &full_size);
	stride = (gint)(full_size / (gsize)fh);  /* bytes per row */

	dst = g_malloc((gsize)cw * 4 * (gsize)ch);
	for (y = 0; y < ch; y++) {
		memcpy(dst + (gsize)y * (gsize)cw * 4,
		       src + (gsize)(cy + y) * (gsize)stride + (gsize)cx * 4,
		       (gsize)cw * 4);
	}

	if (out_width != NULL)  *out_width  = cw;
	if (out_height != NULL) *out_height = ch;

	return g_bytes_new_take(dst, (gsize)cw * 4 * (gsize)ch);
}

/*
 * One captured output on its way into the stitched image: the pixels,
 * how many of them there are, and where the layout puts them.  The
 * capture has to happen before the canvas can be sized --- its scale
 * is read off the images --- so the results are held here in between.
 *
 * That does mean every output's framebuffer is in memory at once,
 * alongside the canvas.  It is deliberate: taking the scale from
 * wlr_output instead would save the peak, but a fractional scale
 * rounds the layout size, and the image would then disagree with its
 * own place on the canvas by a pixel and need resampling to fit.
 * Three 4K screens is about 100 MB held for the length of one call.
 */
typedef struct {
	GBytes     *shot;       /* owned */
	gint        img_w;      /* device pixels */
	gint        img_h;      /* device pixels */
	struct wlr_box box;     /* layout coordinates */
} GowlStitchPiece;

/**
 * gowl_compositor_screenshot_all:
 * @self: a #GowlCompositor
 * @width: (out): receives the stitched image width, in device pixels
 * @height: (out): receives the stitched image height, in device pixels
 * @error: (nullable): return location for a #GError
 *
 * Captures every monitor and stitches them into one image, laid out
 * the way the output layout lays them out.
 *
 * The canvas is in device pixels at the highest scale any monitor
 * runs, so the sharpest screen keeps every pixel it rendered.  A
 * monitor at a lower scale is stretched to the area it occupies,
 * which is what makes its windows the same apparent size on the
 * canvas as they are on the desktop.  On the ordinary desktop, where
 * every output shares one scale, nothing is resampled at all.
 *
 * Returns: (transfer full) (nullable): stitched RGBA pixel data
 */
GBytes *
gowl_compositor_screenshot_all(
	GowlCompositor  *self,
	gint            *width,
	gint            *height,
	GError         **error
){
	GList *l;
	GArray *pieces;
	guint i;
	gint min_x, min_y, max_x, max_y, cw, ch;
	gdouble canvas_scale;
	guint8 *canvas;
	gsize canvas_size;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	if (self->monitors == NULL) {
		if (width != NULL)  *width  = 0;
		if (height != NULL) *height = 0;
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                    "No monitors available");
		return NULL;
	}

	pieces = g_array_new(FALSE, FALSE, sizeof(GowlStitchPiece));

	min_x = min_y = G_MAXINT;
	max_x = max_y = G_MININT;
	canvas_scale = 1.0;

	/* Capture every output, and learn the canvas from what came back. */
	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = GOWL_MONITOR(l->data);
		GowlStitchPiece p;
		gdouble s;

		if (m->wlr_output == NULL)
			continue;
		wlr_output_layout_get_box(self->output_layout,
		                          m->wlr_output, &p.box);
		if (p.box.width <= 0 || p.box.height <= 0)
			continue;

		p.img_w = 0;
		p.img_h = 0;
		p.shot = gowl_compositor_screenshot_output(self,
		           m->wlr_output->name, &p.img_w, &p.img_h, NULL);
		if (p.shot == NULL || p.img_w <= 0 || p.img_h <= 0) {
			g_clear_pointer(&p.shot, g_bytes_unref);
			continue;
		}
		g_array_append_val(pieces, p);

		s = gowl_capture_scale_factor(p.box.width, p.box.height,
		                              p.img_w, p.img_h);
		if (s > canvas_scale)
			canvas_scale = s;

		if (p.box.x < min_x) min_x = p.box.x;
		if (p.box.y < min_y) min_y = p.box.y;
		if (p.box.x + p.box.width > max_x)
			max_x = p.box.x + p.box.width;
		if (p.box.y + p.box.height > max_y)
			max_y = p.box.y + p.box.height;
	}

	if (pieces->len == 0) {
		g_array_free(pieces, TRUE);
		if (width != NULL)  *width  = 0;
		if (height != NULL) *height = 0;
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                    "No active outputs found");
		return NULL;
	}

	cw = (gint)lround((gdouble)(max_x - min_x) * canvas_scale);
	ch = (gint)lround((gdouble)(max_y - min_y) * canvas_scale);
	canvas_size = (gsize)cw * 4 * (gsize)ch;
	canvas = g_malloc0(canvas_size);

	/* Blit each output into the canvas */
	for (i = 0; i < pieces->len; i++) {
		GowlStitchPiece *p = &g_array_index(pieces, GowlStitchPiece, i);
		const guint8 *src;
		gsize src_size;
		gint src_stride, y, x;
		gint dx, dy, dw, dh;

		if (!gowl_capture_scale_place(p->box.x, p->box.y,
		                              p->box.width, p->box.height,
		                              min_x, min_y, canvas_scale,
		                              &dx, &dy, &dw, &dh))
			continue;

		src = g_bytes_get_data(p->shot, &src_size);
		src_stride = (gint)(src_size / (gsize)p->img_h);

		if (dx + dw > cw) dw = cw - dx;
		if (dy + dh > ch) dh = ch - dy;
		if (dw <= 0 || dh <= 0)
			continue;

		/*
		 * A straight row copy when the sizes already agree --- the
		 * single-scale desktop, and the only path most people take.
		 * Otherwise nearest-neighbour, which keeps this to honest
		 * arithmetic in the compositor core rather than dragging a
		 * resampling library into it.
		 */
		if (dw == p->img_w && dh == p->img_h) {
			for (y = 0; y < dh; y++) {
				memcpy(canvas + (gsize)(dy + y) * (gsize)cw * 4
				              + (gsize)dx * 4,
				       src + (gsize)y * (gsize)src_stride,
				       (gsize)dw * 4);
			}
			continue;
		}

		for (y = 0; y < dh; y++) {
			gint sy = (gint)((gint64)y * p->img_h / dh);
			const guint8 *srow;
			guint8 *drow;

			if (sy >= p->img_h) sy = p->img_h - 1;
			srow = src + (gsize)sy * (gsize)src_stride;
			drow = canvas + (gsize)(dy + y) * (gsize)cw * 4
			              + (gsize)dx * 4;

			for (x = 0; x < dw; x++) {
				gint sx = (gint)((gint64)x * p->img_w / dw);

				if (sx >= p->img_w) sx = p->img_w - 1;
				memcpy(drow + (gsize)x * 4,
				       srow + (gsize)sx * 4, 4);
			}
		}
	}

	for (i = 0; i < pieces->len; i++)
		g_bytes_unref(g_array_index(pieces, GowlStitchPiece, i).shot);
	g_array_free(pieces, TRUE);

	if (width != NULL)  *width  = cw;
	if (height != NULL) *height = ch;

	return g_bytes_new_take(canvas, canvas_size);
}

/*
 * png_write_fd:
 *
 * cairo's write callback for gowl_compositor_save_png(): the whole
 * chunk, through short writes and EINTR.  Anything else is a write
 * error, EAGAIN included -- a regular file never says it, and anything
 * that does is not where a PNG should be waited on.
 */
static cairo_status_t
png_write_fd(
	void                *closure,
	const unsigned char *data,
	unsigned int         length
){
	gint fd = *(gint *)closure;

	while (length > 0) {
		ssize_t n;

		n = write(fd, data, length);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return CAIRO_STATUS_WRITE_ERROR;
		}
		data += n;
		length -= (unsigned int)n;
	}
	return CAIRO_STATUS_SUCCESS;
}

/**
 * gowl_compositor_save_png:
 * @rgba_data: (transfer none): raw RGBA pixel data
 * @width: image width in pixels
 * @height: image height in pixels
 * @path: output file path
 * @error: (nullable): return location for a #GError
 *
 * Saves RGBA pixel data to a PNG file using cairo.  The RGBA data
 * is swizzled to cairo's ARGB32 format before writing.
 *
 * This runs on the compositor thread -- the IPC screenshot methods, the
 * screenshot module and the MCP grab all call it there -- so it must
 * never wait on anything but the disk.  cairo_surface_write_to_png()
 * opened @path with fopen(): a FIFO with no reader blocked the open
 * forever, a FIFO with one handed the picture to whoever was reading,
 * and a symlink in a shared directory wrote wherever it pointed.  So
 * the file is opened non-blocking (a FIFO with no reader fails at
 * once), without following a final symlink, and refused unless it is a
 * regular file; only then is it truncated and written.  A path on a
 * hung network mount can still block in open(): nothing short of
 * another thread avoids that.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
gowl_compositor_save_png(
	GBytes       *rgba_data,
	gint          width,
	gint          height,
	const gchar  *path,
	GError      **error
){
	cairo_surface_t *surface;
	cairo_status_t status;
	const guint8 *src;
	guint8 *dst;
	gsize src_size;
	gint x, y, src_stride, dst_stride;
	gint fd;
	struct stat st;

	g_return_val_if_fail(rgba_data != NULL, FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	src = g_bytes_get_data(rgba_data, &src_size);

	/* The sizes come from callers that cannot all be trusted to agree
	 * with the data (a Lisp DEFUN takes all three as arguments): a 0
	 * height divided below, and a height or width larger than the
	 * data read past its end row by row.  Every row is width * 4
	 * bytes, so the data must hold at least height of them. */
	if (width <= 0 || height <= 0 || width > 32767 || height > 32767 ||
	    src_size / (gsize)height < (gsize)width * 4) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		            "screenshot data (%" G_GSIZE_FORMAT " bytes) does "
		            "not hold a %dx%d ARGB8888 image",
		            src_size, width, height);
		return FALSE;
	}
	src_stride = (gint)(src_size / (gsize)height);

	surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
	                                     width, height);
	if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "Failed to create cairo surface");
		cairo_surface_destroy(surface);
		return FALSE;
	}

	dst = cairo_image_surface_get_data(surface);
	dst_stride = cairo_image_surface_get_stride(surface);

	cairo_surface_flush(surface);

	/*
	 * Swizzle from RGBA/BGRA (GPU format) to cairo ARGB32.
	 * wlroots typically returns DRM_FORMAT_ARGB8888 which in
	 * little-endian memory is [B, G, R, A] — matching cairo's
	 * ARGB32.  So we can memcpy row-by-row.
	 */
	for (y = 0; y < height; y++) {
		memcpy(dst + (gsize)y * (gsize)dst_stride,
		       src + (gsize)y * (gsize)src_stride,
		       (gsize)width * 4);
	}

	(void)x; /* suppress unused warning */

	cairo_surface_mark_dirty(surface);

	/* Opened without O_TRUNC: nothing is changed until fstat() has
	 * said what the path is (O_TRUNC on a device would not be
	 * harmless), and then the truncate is ours. */
	fd = open(path, O_WRONLY | O_CREAT | O_NONBLOCK | O_NOFOLLOW
	                | O_CLOEXEC, 0666);
	if (fd < 0) {
		gint saved = errno;

		cairo_surface_destroy(surface);
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
		            "cannot open %s for the screenshot: %s", path,
		            saved == ENXIO
		            ? "it is a FIFO nobody is reading"
		            : saved == ELOOP
		            ? "it is a symbolic link"
		            : g_strerror(saved));
		return FALSE;
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		cairo_surface_destroy(surface);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE,
		            "refusing to write the screenshot to %s: "
		            "not a regular file", path);
		return FALSE;
	}
	if (ftruncate(fd, 0) != 0) {
		gint saved = errno;

		close(fd);
		cairo_surface_destroy(surface);
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
		            "cannot truncate %s: %s", path,
		            g_strerror(saved));
		return FALSE;
	}

	status = cairo_surface_write_to_png_stream(surface, png_write_fd, &fd);
	cairo_surface_destroy(surface);
	if (close(fd) != 0 && status == CAIRO_STATUS_SUCCESS)
		status = CAIRO_STATUS_WRITE_ERROR;

	if (status != CAIRO_STATUS_SUCCESS) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		            "cairo PNG write failed: %s",
		            cairo_status_to_string(status));
		return FALSE;
	}

	return TRUE;
}

/**
 * gowl_compositor_start:
 * @self: a #GowlCompositor
 * @error: (nullable): return location for a #GError
 *
 * Initialises the full wlroots stack following dwl's setup() order:
 * display -> backend -> scene -> renderer -> allocator -> protocols
 * -> output_layout -> input -> socket -> backend_start.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
gowl_compositor_start(
	GowlCompositor  *self,
	GError          **error
){
	gint i;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	/* Parse border colours from config */
	if (self->config != NULL) {
		gowl_color_parse_to_floats(
			gowl_config_get_border_color_focus(self->config),
			self->focus_color);
		gowl_color_parse_to_floats(
			gowl_config_get_border_color_unfocus(self->config),
			self->unfocus_color);
		gowl_color_parse_to_floats(
			gowl_config_get_border_color_urgent(self->config),
			self->urgent_color);
	} else {
		/* sensible defaults if no config */
		gowl_color_parse_to_floats("#bbbbbb", self->focus_color);
		gowl_color_parse_to_floats("#444444", self->unfocus_color);
		gowl_color_parse_to_floats("#ff0000", self->urgent_color);
	}

	/* 1. Create the Wayland display */
	self->wl_display = wl_display_create();
	if (self->wl_display == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "Failed to create wl_display");
		return FALSE;
	}
	self->event_loop = wl_display_get_event_loop(self->wl_display);

	/* 2. Create the backend (DRM/libinput on bare metal, or nested) */
	self->backend = wlr_backend_autocreate(self->event_loop, &self->session);
	if (self->backend == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "Failed to create wlr_backend");
		return FALSE;
	}

	/* 2b. The stage: a headless backend of our own beside it, before
	 * start (gowl-stage.c). */
	gowl_stage_init(self);

	/* 3. Create the scene graph with layer trees */
	self->scene = wlr_scene_create();
	self->root_bg = wlr_scene_rect_create(&self->scene->tree,
	                                       0, 0, self->root_color);
	for (i = 0; i < GOWL_SCENE_LAYER_COUNT; i++)
		self->layers[i] = wlr_scene_tree_create(&self->scene->tree);
	self->drag_icon = wlr_scene_tree_create(&self->scene->tree);
	wlr_scene_node_place_below(&self->drag_icon->node,
	                           &self->layers[GOWL_SCENE_LAYER_BLOCK]->node);

	/* 4. Create the renderer */
	self->renderer = wlr_renderer_autocreate(self->backend);
	if (self->renderer == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "Failed to create wlr_renderer");
		return FALSE;
	}
	LISTEN(&self->renderer->events.lost, &self->gpu_reset, on_gpu_reset);

	/* Init SHM and DMA-BUF buffer interfaces */
	wlr_renderer_init_wl_shm(self->renderer, self->wl_display);
	if (wlr_renderer_get_texture_formats(self->renderer,
	                                     WLR_BUFFER_CAP_DMABUF)) {
		wlr_drm_create(self->wl_display, self->renderer);
		wlr_scene_set_linux_dmabuf_v1(self->scene,
			wlr_linux_dmabuf_v1_create_with_renderer(
				self->wl_display, 5, self->renderer));
	}

	/* 5. Create the allocator */
	self->allocator = wlr_allocator_autocreate(self->backend,
	                                           self->renderer);
	if (self->allocator == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "Failed to create wlr_allocator");
		return FALSE;
	}

	/* 6. Create Wayland protocol globals */
	self->wlr_compositor = wlr_compositor_create(self->wl_display, 6,
	                                             self->renderer);
	wlr_subcompositor_create(self->wl_display);
	wlr_data_device_manager_create(self->wl_display);
	wlr_export_dmabuf_manager_v1_create(self->wl_display);
	/* Screencast capture (monitor always; windows on wlroots >= 0.20)
	 * goes through the GowlCaptureProvider seam, which creates the
	 * wlr-screencopy / ext-image-copy-capture / foreign-toplevel globals
	 * appropriate to the compiled wlroots version. */
	self->capture_provider = gowl_capture_wlroots_new(self);
	gowl_capture_provider_create_globals(
		(GowlCaptureProvider *)self->capture_provider, self->wl_display);
	/*
	 * Colour management.  wp-color-management-v1 is how a client says
	 * what colour space its surface is in -- a video player declaring
	 * PQ/BT.2020 content -- and how it learns what the output it is on
	 * prefers.  Without it an HDR output shows HDR content as if it
	 * were sRGB, which is the washed-out picture people mean when they
	 * say HDR "does not work".
	 *
	 * What is advertised comes from the RENDERER, not from a list
	 * written here.  The protocol says a compositor must send one
	 * supported_primaries_named / supported_tf_named event for every
	 * name it supports, and a client is entitled to read an absent
	 * name as unsupported -- there is no "sRGB is implied" in the
	 * spec.  A hand-written list of BT.2020 alone therefore told every
	 * client that gowl could not handle ORDINARY colour: Chromium's
	 * "Unable to set image primaries / Failed to populate image
	 * description for {primaries:BT709, transfer:SRGB}" is an
	 * application being refused plain sRGB, and a video player is
	 * refused in the same way for anything the list left out.
	 *
	 * ICC is still not offered, because we do not implement it, and
	 * claiming it would have clients hand us profiles we then ignore.
	 */
	{
		static const enum wp_color_manager_v1_render_intent intents[] = {
			WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL,
		};
		/* What a compositor that converts NOTHING can honestly say it
		 * takes: ordinary colour, and no more. */
		static const enum wp_color_manager_v1_transfer_function passthrough_tfs[] = {
			WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22,
		};
		static const enum wp_color_manager_v1_primaries passthrough_prims[] = {
			WP_COLOR_MANAGER_V1_PRIMARIES_SRGB,
		};
		/* And what it says on `hdr-unmanaged', where the user has
		 * accepted that everything is passed through as it is: enough
		 * for an HDR video player, which is the case this protocol
		 * exists for. */
		static const enum wp_color_manager_v1_transfer_function unmanaged_tfs[] = {
			WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ,
			WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR,
			WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22,
			WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886,
		};
		static const enum wp_color_manager_v1_primaries unmanaged_prims[] = {
			WP_COLOR_MANAGER_V1_PRIMARIES_SRGB,
			WP_COLOR_MANAGER_V1_PRIMARIES_BT2020,
		};
		const enum wp_color_manager_v1_transfer_function *fallback_tfs;
		const enum wp_color_manager_v1_primaries *fallback_prims;
		size_t n_fallback_tfs, n_fallback_prims;
		gboolean unmanaged;
		enum wp_color_manager_v1_transfer_function *tfs = NULL;
		enum wp_color_manager_v1_primaries *prims = NULL;
		size_t n_tfs = 0;
		size_t n_prims = 0;
		struct wlr_color_manager_v1_options opts;

		/* The ADVERTISEMENT is its own setting, not a consequence of
		 * HDR being allowed.  Telling clients we take PQ on a renderer
		 * that cannot encode it is what makes a colour-managed one the
		 * odd window out, and that is true whether or not anybody has
		 * switched HDR on. */
		unmanaged = self->config != NULL
			&& gowl_config_get_hdr_advertise_pq(self->config);
		fallback_tfs   = unmanaged ? unmanaged_tfs : passthrough_tfs;
		fallback_prims = unmanaged ? unmanaged_prims : passthrough_prims;
		n_fallback_tfs = unmanaged ? G_N_ELEMENTS(unmanaged_tfs)
		                           : G_N_ELEMENTS(passthrough_tfs);
		n_fallback_prims = unmanaged ? G_N_ELEMENTS(unmanaged_prims)
		                             : G_N_ELEMENTS(passthrough_prims);

		/*
		 * AND WHAT IS ADVERTISED HAS TO BE WHAT IS IMPLEMENTED.
		 *
		 * The two lists above are asked of the renderer, and a
		 * renderer that cannot convert colour at all answers with
		 * nothing -- at which point the built-in list was substituted,
		 * and gowl told every client it could take PQ and BT.2020 on a
		 * renderer that would pass both through untouched.  Chromium
		 * believes that, re-encodes its interface into PQ at the
		 * protocol's 203 cd/m2 reference white, and is then the only
		 * correctly scaled thing on a screen where everything else is
		 * being emitted at the panel's peak -- which is what "Element
		 * goes dim in HDR" actually is.
		 *
		 * So the built-in list is now what a PASS-THROUGH compositor
		 * can honestly offer: sRGB primaries and gamma 2.2.  (The sRGB
		 * transfer function is left out of every list here because
		 * wlroots adds it itself and asserts if handed it.)  A user who
		 * has asked for HDR anyway with `hdr-unmanaged' gets the old
		 * list, because on that setting pass-through is the point.
		 */
#if GOWL_HAVE_COLOR_TRANSFORMS
		if (self->renderer != NULL
		    && gowl_renderer_can_color_manage(self->renderer)) {
			size_t i, keep;

			tfs = wlr_color_manager_v1_transfer_function_list_from_renderer(
				self->renderer, &n_tfs);
			prims = wlr_color_manager_v1_primaries_list_from_renderer(
				self->renderer, &n_prims);

			/* wlroots adds the sRGB transfer function itself and
			 * ASSERTS if it is also handed one -- so the list the
			 * renderer hands back cannot be passed through as it
			 * stands.  Dropping it here is not under-advertising:
			 * the manager still sends the event for it. */
			for (i = 0, keep = 0; i < n_tfs; i++) {
				if (tfs[i] == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB)
					continue;
				tfs[keep++] = tfs[i];
			}
			n_tfs = keep;
		}
#endif

		memset(&opts, 0, sizeof opts);
		opts.features.parametric = true;
		opts.features.set_mastering_display_primaries = true;
		/* set_luminances is deliberately off: wlroots asserts on it,
		 * because it does not yet honour a client-supplied luminance
		 * range.  Advertising it would have players hand us numbers
		 * we then ignore, which is worse than not offering. */
		opts.render_intents = intents;
		opts.render_intents_len = G_N_ELEMENTS(intents);
		opts.transfer_functions = (tfs != NULL && n_tfs > 0)
			? (const enum wp_color_manager_v1_transfer_function *)tfs
			: fallback_tfs;
		opts.transfer_functions_len = (tfs != NULL && n_tfs > 0)
			? n_tfs : n_fallback_tfs;
		opts.primaries = (prims != NULL && n_prims > 0)
			? (const enum wp_color_manager_v1_primaries *)prims
			: fallback_prims;
		opts.primaries_len = (prims != NULL && n_prims > 0)
			? n_prims : n_fallback_prims;

		self->color_manager = wlr_color_manager_v1_create(self->wl_display,
		                                                  1, &opts);
		/* The manager copies what it was given. */
		free(tfs);
		free(prims);
		/* The scene graph does the per-surface colour conversion; it
		 * needs the manager to know what each surface declared. */
		if (self->color_manager != NULL) {
#if GOWL_HAVE_COLOR_TRANSFORMS
			wlr_scene_set_color_manager_v1(self->scene,
			                               self->color_manager);
#endif
			/* Logged because "the player will not play HDR" and
			 * "the browser cannot declare sRGB" are the same
			 * question -- what did we tell clients we can do --
			 * and it is otherwise only visible from inside a
			 * client. */
			g_debug("colour management: %zu primaries, %zu transfer "
			        "functions advertised%s",
			        opts.primaries_len, opts.transfer_functions_len,
			        (tfs != NULL && n_tfs > 0)
			        ? " (from the renderer, which converts colour)"
			        : unmanaged
			        ? " (pass-through, hdr-advertise-pq)"
			        : " (pass-through: this renderer converts no "
			          "colour, so PQ and BT.2020 are not offered)");
		}
	}

	wlr_data_control_manager_v1_create(self->wl_display);
	wlr_primary_selection_v1_device_manager_create(self->wl_display);
	wlr_viewporter_create(self->wl_display);
	wlr_single_pixel_buffer_manager_v1_create(self->wl_display);
	wlr_fractional_scale_manager_v1_create(self->wl_display, 1);
	wlr_presentation_create(self->wl_display, self->backend, 2);

	/* 7. Output layout */
	self->output_layout = wlr_output_layout_create(self->wl_display);
	LISTEN(&self->output_layout->events.change,
	       &self->layout_change, on_layout_change);
	wlr_xdg_output_manager_v1_create(self->wl_display,
	                                  self->output_layout);

	/* Bind the scene graph to the output layout so each scene_output we
	 * create (on_new_output / lid re-enable) auto-tracks its
	 * output_layout_output's position.  Without this scene_outputs default
	 * to (0,0) and any off-origin monitor renders offscreen.  Auto-freed
	 * with the scene/layout, so no manual cleanup. */
	self->scene_output_layout =
		wlr_scene_attach_output_layout(self->scene, self->output_layout);

	/* 8. Listen for new outputs */
	LISTEN(&self->backend->events.new_output,
	       &self->new_output, on_new_output);

	/* 9. XDG shell (client windows) */
	self->xdg_shell = wlr_xdg_shell_create(self->wl_display, 6);
	LISTEN(&self->xdg_shell->events.new_toplevel,
	       &self->new_xdg_toplevel, on_new_xdg_toplevel);
	LISTEN(&self->xdg_shell->events.new_popup,
	       &self->new_xdg_popup, on_new_xdg_popup);

	/* 10. Layer shell (panels, overlays).  Version 4 is on_demand
	 * keyboard interactivity, which gowl handles as the protocol means
	 * it (focus when picked, no grab: layer_grant_keyboard).  At 3 a
	 * panel or drawer that wants on_demand could only ask for
	 * exclusive, and then held the keyboard for as long as it was up. */
	self->layer_shell = wlr_layer_shell_v1_create(self->wl_display, 4);
	LISTEN(&self->layer_shell->events.new_surface,
	       &self->new_layer_surface, on_new_layer_surface);

	/* 11. Idle notification */
	self->idle_notifier = wlr_idle_notifier_v1_create(self->wl_display);

	/* 12. Session lock */
	self->session_lock_mgr =
		wlr_session_lock_manager_v1_create(self->wl_display);
	LISTEN(&self->session_lock_mgr->events.new_lock,
	       &self->new_session_lock, on_new_session_lock);
	self->locked_bg = wlr_scene_rect_create(
		self->layers[GOWL_SCENE_LAYER_BLOCK], 0, 0,
		(float [4]){0.1f, 0.1f, 0.1f, 1.0f});
	wlr_scene_node_set_enabled(&self->locked_bg->node, 0);

	/* 13. Decoration negotiation (server-side borders) */
	wlr_server_decoration_manager_set_default_mode(
		wlr_server_decoration_manager_create(self->wl_display),
		WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
	self->xdg_decoration_mgr =
		wlr_xdg_decoration_manager_v1_create(self->wl_display);
	LISTEN(&self->xdg_decoration_mgr->events.new_toplevel_decoration,
	       &self->new_xdg_decoration, on_new_xdg_decoration);

	/* 14. Cursor */
	self->wlr_cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(self->wlr_cursor,
	                                self->output_layout);
	self->xcursor_mgr = wlr_xcursor_manager_create(NULL, 24);
	setenv("XCURSOR_SIZE", "24", 1);

	LISTEN(&self->wlr_cursor->events.motion,
	       &self->cursor_motion, on_cursor_motion);
	LISTEN(&self->wlr_cursor->events.motion_absolute,
	       &self->cursor_motion_absolute, on_cursor_motion_abs);
	LISTEN(&self->wlr_cursor->events.button,
	       &self->cursor_button, on_cursor_button);
	LISTEN(&self->wlr_cursor->events.axis,
	       &self->cursor_axis, on_cursor_axis);
	LISTEN(&self->wlr_cursor->events.frame,
	       &self->cursor_frame, on_cursor_frame);

	/* Touchpad gestures: wlr_cursor aggregates swipe/pinch/hold events
	 * from every attached pointer; relay them to clients through the
	 * pointer-gestures protocol so apps get 3-finger swipe, pinch-zoom,
	 * etc. */
	self->pointer_gestures = wlr_pointer_gestures_v1_create(self->wl_display);
	LISTEN(&self->wlr_cursor->events.swipe_begin,
	       &self->cursor_swipe_begin, on_cursor_swipe_begin);
	LISTEN(&self->wlr_cursor->events.swipe_update,
	       &self->cursor_swipe_update, on_cursor_swipe_update);
	LISTEN(&self->wlr_cursor->events.swipe_end,
	       &self->cursor_swipe_end, on_cursor_swipe_end);
	LISTEN(&self->wlr_cursor->events.pinch_begin,
	       &self->cursor_pinch_begin, on_cursor_pinch_begin);
	LISTEN(&self->wlr_cursor->events.pinch_update,
	       &self->cursor_pinch_update, on_cursor_pinch_update);
	LISTEN(&self->wlr_cursor->events.pinch_end,
	       &self->cursor_pinch_end, on_cursor_pinch_end);
	LISTEN(&self->wlr_cursor->events.hold_begin,
	       &self->cursor_hold_begin, on_cursor_hold_begin);
	LISTEN(&self->wlr_cursor->events.hold_end,
	       &self->cursor_hold_end, on_cursor_hold_end);

	/* Cursor shape manager */
	{
		struct wlr_cursor_shape_manager_v1 *shape_mgr;

		shape_mgr = wlr_cursor_shape_manager_v1_create(
			self->wl_display, 1);
		if (shape_mgr != NULL)
			LISTEN(&shape_mgr->events.request_set_shape,
			       &self->request_set_shape, on_request_set_shape);
	}

	/* 15. Input device listener */
	LISTEN(&self->backend->events.new_input,
	       &self->new_input, on_new_input);

	/* Virtual pointer manager.  (The virtual KEYBOARD manager is
	 * created with the input-method relay, which is what listens to
	 * it -- see gowl-text-input.c.) */
	wlr_virtual_pointer_manager_v1_create(self->wl_display);

	/* Pointer lock/confinement and the relative motion stream that goes
	 * with it.  Without these an FPS, a VM console, an RDP or VNC
	 * client and anything else that wants to hide the cursor and read
	 * raw deltas simply does not work -- the pointer walks off the
	 * window and the view stops turning. */
	/* Graphics tablets.  Before this a pen did nothing at all: the
	 * new-input switch handled keyboard, pointer and switch, and every
	 * other device type fell into `default: break;'. */
	gowl_tablet_manager_init(self);

	/* The layout registry, before any monitor exists so a monitor
	 * created during backend start already has layouts to pick from. */
	gowl_layout_registry_init(self);
	gowl_layout_adopt_providers(self);

	/* Gamma control, so gammastep / wlsunset can warm the screen at
	 * night.  Without this global they refuse to start at all. */
	self->gamma_control_mgr =
		wlr_gamma_control_manager_v1_create(self->wl_display);
	if (self->gamma_control_mgr != NULL) {
		self->gamma_set.notify = on_gamma_control_set_gamma;
		wl_signal_add(&self->gamma_control_mgr->events.set_gamma,
		              &self->gamma_set);
	}

	self->relative_pointer_mgr =
		wlr_relative_pointer_manager_v1_create(self->wl_display);
	self->pointer_constraints =
		wlr_pointer_constraints_v1_create(self->wl_display);
	if (self->pointer_constraints != NULL) {
		self->new_pointer_constraint.notify = on_new_pointer_constraint;
		wl_signal_add(&self->pointer_constraints->events.new_constraint,
		              &self->new_pointer_constraint);
	}

	/* 16. Seat */
	self->wlr_seat = wlr_seat_create(self->wl_display, "seat0");
	LISTEN(&self->wlr_seat->events.request_set_cursor,
	       &self->request_cursor, on_request_cursor);
	LISTEN(&self->wlr_seat->events.request_set_selection,
	       &self->request_set_sel, on_request_set_sel);
	LISTEN(&self->wlr_seat->events.request_set_primary_selection,
	       &self->request_set_psel, on_request_set_psel);
	/* A selection cleared without a request -- its owner exited or
	 * destroyed its source -- is announced from here (see
	 * on_seat_set_sel()). */
	LISTEN(&self->wlr_seat->events.set_selection,
	       &self->seat_set_sel, on_seat_set_sel);
	LISTEN(&self->wlr_seat->events.set_primary_selection,
	       &self->seat_set_psel, on_seat_set_psel);
	LISTEN(&self->wlr_seat->events.request_start_drag,
	       &self->request_start_drag, on_request_start_drag);
	LISTEN(&self->wlr_seat->events.start_drag,
	       &self->start_drag, on_start_drag);

	/* 17. Keyboard group (XKB context + keymap) */
	{
		struct xkb_keymap  *keymap;
		gint repeat_rate  = 25;
		gint repeat_delay = 600;

		if (self->config != NULL) {
			repeat_rate  = gowl_config_get_repeat_rate(self->config);
			repeat_delay = gowl_config_get_repeat_delay(self->config);
		}

		self->wlr_kb_group = wlr_keyboard_group_create();

		keymap = build_keymap(self);
		if (keymap == NULL) {
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
			                    "Failed to compile XKB keymap");
			return FALSE;
		}

		wlr_keyboard_set_keymap(&self->wlr_kb_group->keyboard, keymap);
		xkb_keymap_unref(keymap);

		wlr_keyboard_set_repeat_info(&self->wlr_kb_group->keyboard,
		                             repeat_rate, repeat_delay);

		LISTEN(&self->wlr_kb_group->keyboard.events.key,
		       &self->kb_key, on_kb_key);
		LISTEN(&self->wlr_kb_group->keyboard.events.modifiers,
		       &self->kb_modifiers, on_kb_modifiers);

		self->key_repeat_source =
			wl_event_loop_add_timer(self->event_loop,
			                        on_key_repeat, self);

		wlr_seat_set_keyboard(self->wlr_seat,
		                      &self->wlr_kb_group->keyboard);
	}

	/* 17b. GObject sub-object wrappers */
	self->seat = gowl_seat_new();
	self->seat->wlr_seat = self->wlr_seat;

	self->cursor_obj = gowl_cursor_new();
	self->cursor_obj->wlr_cursor      = self->wlr_cursor;
	self->cursor_obj->xcursor_manager = self->xcursor_mgr;
	self->cursor_obj->compositor      = self;

	self->kb_group_obj = gowl_keyboard_group_new();
	self->kb_group_obj->wlr_group = self->wlr_kb_group;

	/*
	 * The system tray, if this session is to be the one that keeps it.
	 *
	 * Started here rather than by the bar, because owning the register
	 * and drawing it are different jobs: an application that cannot
	 * find a watcher when it starts hides its icon and does not look
	 * again, so the watcher has to exist whether or not anything is
	 * currently displaying it.
	 *
	 * Failing to get the name is not a failure to start -- somebody
	 * else's tray already has it, and gowl_tray_start() says so in the
	 * log rather than fighting for it.
	 */
	if (self->config != NULL && gowl_config_get_tray(self->config)) {
		GError *tray_error = NULL;

		if (!gowl_tray_start(gowl_tray_get_default(), self->event_loop,
		                     &tray_error)) {
			g_warning("tray: not started: %s", tray_error->message);
			g_clear_error(&tray_error);
		}
	}

	self->idle_mgr = gowl_idle_manager_new();
	/* idle-inhibit, the idle and dpms timers: the manager owns them
	 * from here (gowl-idle-manager.c). */
	gowl_idle_manager_attach(self->idle_mgr, self);

	/* The rest of the "any app expects it" set.  Each is a global a
	 * class of program probes for on connect and gives up without:
	 * wlopm/swayidle (output power), a VM viewer or a game
	 * (shortcuts inhibit, tearing), a taskbar (foreign toplevel), a
	 * portal file chooser parenting itself to a sandboxed app
	 * (xdg-foreign), a video player declaring what it shows
	 * (content-type). */
	gowl_output_power_init(self);
	/* What a sandboxed client may bind: every privileged global above
	 * and below is filtered by name, so the order does not matter. */
	gowl_security_context_init(self);
	gowl_shortcuts_inhibit_init(self);
	gowl_foreign_toplevel_init(self);
	gowl_text_input_init(self);
	/* Announce the seat now rather than when the first device is
	 * plugged in: on a backend with no input devices (headless, a
	 * tablet before its on-screen keyboard starts) that moment never
	 * comes, and a forced keyboard capability has to be there for the
	 * first client that connects. */
	gowl_compositor_update_seat_capabilities(self);
	self->tearing_control_mgr =
		wlr_tearing_control_manager_v1_create(self->wl_display, 1);
	self->content_type_mgr =
		wlr_content_type_manager_v1_create(self->wl_display, 1);
	{
		struct wlr_xdg_foreign_registry *reg;

		reg = wlr_xdg_foreign_registry_create(self->wl_display);
		if (reg != NULL) {
			wlr_xdg_foreign_v1_create(self->wl_display, reg);
			wlr_xdg_foreign_v2_create(self->wl_display, reg);
		}
	}
	/* Explicit sync (linux-drm-syncobj-v1), when the renderer can
	 * wait on and signal timelines.  Vulkan clients and the NVIDIA
	 * driver are the ones that flicker or stall without it. */
	if (self->renderer != NULL && self->renderer->features.timeline) {
		int drm_fd = wlr_renderer_get_drm_fd(self->renderer);

		if (drm_fd >= 0)
			wlr_linux_drm_syncobj_manager_v1_create(
				self->wl_display, 1, drm_fd);
	}

	/* Wire cross-references */
	self->seat->keyboard_group = self->kb_group_obj;
	self->seat->cursor         = self->cursor_obj;

	/* 18. Output manager */
	self->output_mgr = wlr_output_manager_v1_create(self->wl_display);
	/* Wire apply/test so output-management clients (wlr-randr,
	 * xdg-desktop-portal-wlr display config) get feedback instead of
	 * hanging.  gowl_compositor_publish_output_config() (called from
	 * on_layout_change) supplies the current configuration the portal
	 * needs to enumerate outputs for ScreenCast. */
	if (self->output_mgr != NULL) {
		LISTEN(&self->output_mgr->events.apply,
		       &self->output_mgr_apply, on_output_mgr_apply);
		LISTEN(&self->output_mgr->events.test,
		       &self->output_mgr_test, on_output_mgr_test);
	}

	/* 18c. XDG activation.  Lets clients request focus for transient
	 * surfaces (e.g. dialog/modal popups) so they actually receive
	 * keyboard focus instead of being silently dismissed. */
	{
		struct wlr_xdg_activation_v1 *act;

		act = wlr_xdg_activation_v1_create(self->wl_display);
		self->xdg_activation = act;
		if (act != NULL) {
			LISTEN(&act->events.request_activate,
			       &self->xdg_activation_request,
			       on_xdg_activation_request);
		}
	}

	/*
	 * Note whether we are inside another graphical session before
	 * unsetting the evidence.  Both variables are about to be replaced
	 * with gowl's own, so this is the last moment either can be read.
	 *
	 * A seat session --- gowl launched by a display manager on a VT ---
	 * has neither.  Anything else (nested in GNOME, headless under a
	 * desktop, run from a terminal for a quick test) has at least one,
	 * and must keep its hands off the host's systemd session.
	 */
	self->inside_foreign_session =
		!gowl_systemd_should_manage_session (FALSE,
		                                     g_getenv("WAYLAND_DISPLAY"),
		                                     g_getenv("DISPLAY"));

	/* Unset any inherited parent DISPLAY before XWayland (if built)
	 * sets its own.  Without XWayland this leaves X11 unavailable. */
	unsetenv("DISPLAY");

#ifdef GOWL_HAVE_XWAYLAND
	/* 18b. XWayland.  Created lazily: the server only spawns when the
	 * first X11 client connects.  Requires the wlr_compositor and the
	 * seat, both created above.  Sets DISPLAY so X11 children find it. */
	self->xwayland = wlr_xwayland_create(self->wl_display,
	                                     self->wlr_compositor,
	                                     TRUE /* lazy */);
	if (self->xwayland != NULL) {
		LISTEN(&self->xwayland->events.ready,
		       &self->xwayland_ready, on_xwayland_ready);
		LISTEN(&self->xwayland->events.new_surface,
		       &self->new_xwayland_surface, on_new_xwayland_surface);
		wlr_xwayland_set_seat(self->xwayland, self->wlr_seat);
		if (self->xwayland->display_name != NULL)
			setenv("DISPLAY", self->xwayland->display_name, 1);
	} else {
		g_warning("gowl: failed to start XWayland; "
		          "X11 apps unavailable");
	}
#endif

	/* 19. Add Wayland socket */
	self->socket_name = wl_display_add_socket_auto(self->wl_display);
	if (self->socket_name == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "Failed to add Wayland socket");
		return FALSE;
	}

	/* libwayland removes this file in wl_display_destroy(), which
	 * neither gowl's main() nor cmacs reaches: both exit() with the
	 * compositor still alive.  The leftover is not merely untidy --- it
	 * is indistinguishable from a running compositor to anything that
	 * tests for the file, and that is what wedges the next login. */
	gowl_wayland_socket_unlink_on_exit(self->socket_name);
#ifdef GOWL_HAVE_LIBDECOR
	/* Save the parent compositor's display name before we overwrite it.
	 * libdecor's GTK plugin calls gtk_init_check() which connects to
	 * $WAYLAND_DISPLAY — if it points to gowl's socket instead of the
	 * parent, GTK connects back to us and deadlocks. */
	self->parent_wl_display = g_strdup(g_getenv("WAYLAND_DISPLAY"));
#endif
	setenv("WAYLAND_DISPLAY", self->socket_name, 1);

	/* Determine the lid state before the backend enumerates outputs,
	 * so a boot-with-lid-shut leaves the internal panel off from the
	 * first frame.  libinput sends no toggle for a resting switch. */
	self->lid_closed = read_initial_lid_closed();

	/* 20. Start the backend (enumerates outputs and inputs) */
	if (!wlr_backend_start(self->backend)) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "Failed to start wlr_backend");
		return FALSE;
	}

#ifdef GOWL_HAVE_LIBDECOR
	/* Now that start() has returned, set up libdecor if we detected
	 * a nested Wayland session in on_new_output().  We could not do
	 * this inside the callback because roundtripping the parent
	 * display from within wlr_backend_start() would deadlock. */
	if (self->nested_wl_backend != NULL) {
		self->decor = gowl_decor_new(self, self->nested_wl_backend);
		if (self->decor != NULL && gowl_decor_setup(self->decor)) {
			/* Success — destroy the undecorated default output */
			if (self->default_wl_output != NULL) {
				wlr_output_destroy(self->default_wl_output);
				self->default_wl_output = NULL;
			}
		} else {
			/* Failed — fall back to undecorated output */
			g_warning("gowl: libdecor setup failed, "
			          "falling back to undecorated output");
			gowl_decor_destroy(self->decor);
			self->decor = NULL;
			/* Destroy the skipped default and create a fresh one.
			 * on_new_output will handle it normally this time. */
			if (self->default_wl_output != NULL) {
				wlr_output_destroy(self->default_wl_output);
				self->default_wl_output = NULL;
			}
			wlr_wl_output_create(self->nested_wl_backend);
		}
	}
#endif

#ifdef GOWL_HAVE_XWAYLAND
	/* Re-assert DISPLAY after the libdecor/GTK setup above, which
	 * connects to the parent compositor and can perturb the process
	 * environment.  This guarantees X11 children spawned from gowl
	 * inherit gowl's own XWayland display (not an inherited :0 nor the
	 * parent session's), so e.g. raylib/GLFW apps find a usable X
	 * server.  display_name is assigned at create time even in lazy
	 * mode (the socket is reserved up front). */
	if (self->xwayland != NULL && self->xwayland->display_name != NULL)
		setenv("DISPLAY", self->xwayland->display_name, 1);
#endif

	/* Set default cursor image */
	wlr_cursor_set_xcursor(self->wlr_cursor, self->xcursor_mgr,
	                       "default");

	/* ext-workspace-v1: register the global unconditionally.  When
	 * no workspace provider is installed the broadcast set is
	 * empty; bars still bind cleanly and update when workspaces
	 * appear later. */
	self->ext_workspace_manager =
		gowl_ext_workspace_manager_register(self, self->wl_display);

	/* gowl-input-capture-v1: register the private global for the
	 * xdg-desktop-portal-gowl backend (InputCapture + RemoteDesktop).
	 * Harmless when no portal binds it. */
	self->input_capture_protocol =
		gowl_input_capture_protocol_register(self, self->wl_display);

	self->running = TRUE;
	g_signal_emit(self, compositor_signals[SIGNAL_STARTUP], 0);

	g_message("Compositor started on WAYLAND_DISPLAY=%s",
	          self->socket_name);

	/* Bootstrap the systemd user session: import the live environment
	 * into the user manager and pull in graphical-session.target (via
	 * the shipped gowl-session.target) so DBus-activated graphical
	 * services -- xdg-desktop-portal, flatpak helpers, gvfs -- bind to
	 * the right session instead of a stale prior one.  Best-effort; a
	 * non-systemd host is a silent no-op.
	 *
	 * Only when gowl IS the session.  A gowl nested in GNOME, or run
	 * headless from a terminal, shares the user's systemd manager with
	 * the desktop that launched it --- importing our WAYLAND_DISPLAY
	 * into it would point every later D-Bus-activated app at our
	 * socket, and stopping graphical-session.target on the way out
	 * takes the whole host desktop down with us.
	 *
	 * nested_wl_backend alone is not enough to decide this: it is set
	 * from the output handler, so it is still NULL here for a headless
	 * backend, and headless under a desktop is just as foreign a
	 * session as nested is. */
	gowl_systemd_start(self->nested_wl_backend == NULL
	                   && !self->inside_foreign_session);

	/* The seat side of locking: lock before a suspend, honour
	 * `loginctl lock-session', report the locked hint.  Started after
	 * gowl_systemd_start() because that is what decides whether this is
	 * our session to report on.  Best-effort -- a machine without
	 * logind logs a line and carries on. */
	if (self->logind == NULL)
		self->logind = gowl_logind_new(self);
	if (self->logind != NULL)
		gowl_logind_start(self->logind,
			self->config == NULL
			|| gowl_config_get_lock_on_suspend(self->config));

	return TRUE;
}

/**
 * gowl_compositor_run:
 * @self: a #GowlCompositor
 *
 * Enters the Wayland event loop.  Blocks until quit() is called.
 */
void
gowl_compositor_run(GowlCompositor *self)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(self->wl_display != NULL);

	wl_display_run(self->wl_display);
}

/**
 * gowl_compositor_quit:
 * @self: a #GowlCompositor
 *
 * Terminates the Wayland event loop.
 */
void
gowl_compositor_quit(GowlCompositor *self)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	g_signal_emit(self, compositor_signals[SIGNAL_SHUTDOWN], 0);
	self->running = FALSE;

	/* Let go of the sleep inhibitor and join the bus thread before the
	 * event loop it wakes goes away. */
	if (self->logind != NULL)
		gowl_logind_stop(self->logind);

	/* Tear down the session target we pulled in at start; best-effort
	 * and non-blocking so a wedged user manager can't hang quit. */
	gowl_systemd_stop();

	if (self->wl_display != NULL)
		wl_display_terminate(self->wl_display);
}

/* -----------------------------------------------------------
 * Internal helpers (Phase 4 - full implementations)
 * ----------------------------------------------------------- */

/**
 * xytomon:
 *
 * Returns the monitor at the given layout coordinates.
 */
static GowlMonitor *
xytomon(
	GowlCompositor *self,
	gdouble         x,
	gdouble         y
){
	struct wlr_output *o;

	o = wlr_output_layout_output_at(self->output_layout, x, y);
	if (o != NULL)
		return (GowlMonitor *)o->data;
	return self->selmon;
}

/**
 * focustop:
 *
 * Returns the top client on the focus stack that is visible
 * on monitor @m.  Does not change focus.
 * Ported from dwl's focustop().
 */
static GowlClient *
focustop(
	GowlCompositor *self,
	GowlMonitor    *m
){
	GList *l;

	for (l = self->fstack; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;
		if (VISIBLEON(c, m))
			return c;
	}
	return NULL;
}

/*
 * The largest window side, and the furthest a window's corner may be
 * from the origin, that the core does arithmetic on.  Far past any
 * output (a 16K panel is 15360 wide), and small enough that position
 * plus size cannot leave a gint whoever asked for the geometry.
 */
#define GOWL_GEOM_MAX_EXTENT (1 << 20)

/**
 * applybounds:
 *
 * Ensures client @c stays within the bounding box @bbox.
 * Ported from dwl's applybounds().
 *
 * dwl does this in int, and so did this: x + width with either near
 * G_MAXINT wrapped, the window landed somewhere absurd, and the
 * renderer aborted on the rectangle (wlr_render_pass_add_rect()).  The
 * IPC clamps what it is sent, but layouts, modules and embedders call
 * resize_client() too, so the bounds are kept here, for all of them:
 * sizes and positions are clamped to GOWL_GEOM_MAX_EXTENT and the
 * comparisons done in 64 bits.
 */
static void
applybounds(
	GowlClient  *c,
	struct wlr_box *bbox
){
	gint64 bw2, x, y, w, h, bx, by, bw, bh;

	bw2 = 2 * (gint64)c->bw;
	x = CLAMP((gint64)c->geom.x, -GOWL_GEOM_MAX_EXTENT, GOWL_GEOM_MAX_EXTENT);
	y = CLAMP((gint64)c->geom.y, -GOWL_GEOM_MAX_EXTENT, GOWL_GEOM_MAX_EXTENT);
	w = MIN((gint64)c->geom.width, GOWL_GEOM_MAX_EXTENT);
	h = MIN((gint64)c->geom.height, GOWL_GEOM_MAX_EXTENT);
	bx = bbox->x;
	by = bbox->y;
	bw = bbox->width;
	bh = bbox->height;

	/* set minimum possible */
	if (w < 1 + bw2)
		w = 1 + bw2;
	if (h < 1 + bw2)
		h = 1 + bw2;

	if (x >= bx + bw)
		x = bx + bw - w;
	if (y >= by + bh)
		y = by + bh - h;
	if (x + w <= bx)
		x = bx;
	if (y + h <= by)
		y = by;

	c->geom.x = (gint)CLAMP(x, -GOWL_GEOM_MAX_EXTENT, GOWL_GEOM_MAX_EXTENT);
	c->geom.y = (gint)CLAMP(y, -GOWL_GEOM_MAX_EXTENT, GOWL_GEOM_MAX_EXTENT);
	c->geom.width = (gint)w;
	c->geom.height = (gint)h;
}

/**
 * client_is_x11:
 *
 * Returns %TRUE if @c is an XWayland (X11) client rather than an XDG
 * toplevel.  Always %FALSE when gowl is built without XWayland support.
 */
static gboolean
client_is_x11(GowlClient *c)
{
#ifdef GOWL_HAVE_XWAYLAND
	return c->xwayland_surface != NULL;
#else
	(void)c;
	return FALSE;
#endif
}

/**
 * client_is_unmanaged:
 *
 * Returns %TRUE if @c is an X11 override-redirect surface.  These are
 * popup menus, tooltips, combo-box dropdowns and drag icons that the
 * client positions itself and that the window manager must not tile,
 * reparent into the managed hierarchy, or move.  Always %FALSE for
 * Wayland (xdg) clients and when built without XWayland.
 * Ported from dwl's client_is_unmanaged().
 *
 * While the client is mapped (it has a scene tree) the answer is the
 * one on_client_map acted on, not the live override_redirect bit.  An
 * X client can change that bit at any time, mapped or not -- SteamVR's
 * vrmonitor is created ordinary and mapped override-redirect -- and
 * every path that asks must agree with the map: an unmanaged-mapped
 * window is in no list and gets no decoration, and its unmap must tear
 * down only what the unmanaged map built.  Unmapped, the live bit is
 * all there is.
 */
static gboolean
client_is_unmanaged(GowlClient *c)
{
#ifdef GOWL_HAVE_XWAYLAND
	if (c->scene != NULL)
		return c->isunmanaged;
	return c->xwayland_surface != NULL
	       && c->xwayland_surface->override_redirect;
#else
	(void)c;
	return FALSE;
#endif
}

/**
 * client_wants_focus:
 *
 * Returns %TRUE if an X11 override-redirect surface wants keyboard
 * focus (e.g. an active popup menu doing a grab), as opposed to a
 * passive tooltip or drag icon that must never take focus.  Wraps
 * wlr_xwayland_surface_override_redirect_wants_focus().
 * Ported from dwl's client_wants_focus().
 */
static gboolean
client_wants_focus(GowlClient *c)
{
#ifdef GOWL_HAVE_XWAYLAND
	return client_is_unmanaged(c)
	       && wlr_xwayland_surface_override_redirect_wants_focus(
	              c->xwayland_surface);
#else
	(void)c;
	return FALSE;
#endif
}

/**
 * client_get_parent:
 *
 * The window @c is a dialog of, or %NULL.  An X11 window says so with
 * WM_TRANSIENT_FOR, an xdg-toplevel with set_parent; either way the
 * answer is the mapped #GowlClient behind that surface, and only a
 * managed one -- a popup's parent is not something to tile against.
 * Ported from dwl's client_get_parent().
 */
static GowlClient *
client_get_parent(GowlClient *c)
{
	GowlClient *p = NULL;

#ifdef GOWL_HAVE_XWAYLAND
	if (c->xwayland_surface != NULL) {
		if (c->xwayland_surface->parent != NULL)
			p = (GowlClient *)c->xwayland_surface->parent->data;
	} else
#endif
	if (c->xdg_toplevel != NULL && c->xdg_toplevel->parent != NULL
	    && c->xdg_toplevel->parent->base != NULL)
		p = (GowlClient *)c->xdg_toplevel->parent->base->data;

	if (p == NULL || p->scene == NULL || p->mon == NULL
	    || client_is_unmanaged(p))
		return NULL;
	return p;
}

/* The layer number gowl-focus-rules.h reasons about must stay the
 * protocol's TOP layer.  Asserted here rather than in the rules file
 * so that header can stay free of protocol includes; a renumbering in
 * zwlr_layer_shell_v1 breaks the build instead of silently letting
 * bars and wallpapers grab the keyboard. */
G_STATIC_ASSERT(ZWLR_LAYER_SHELL_V1_LAYER_TOP == GOWL_LAYER_KEYBOARD_MIN);

/**
 * layer_grab_active:
 *
 * Returns %TRUE if a keyboard-interactive layer surface currently owns
 * the keyboard and must not have it taken away.
 *
 * Deliberately re-derived from live state rather than trusting the
 * @exclusive_layer pointer alone: a surface that commits
 * `keyboard_interactive = 0', drops below the TOP layer, or unmaps
 * releases the grab on the spot, so a missed clear can never wedge the
 * keyboard.  The pointer is still cleared on unmap / destroy / lock,
 * because reading a freed #GowlLayerSurface is not an option.
 */
static gboolean
layer_grab_active(GowlCompositor *self)
{
	GowlLayerSurface *ls;

	ls = self->exclusive_layer;
	if (ls == NULL || ls->wlr_layer_surface == NULL)
		return FALSE;

	return gowl_layer_takes_keyboard(
		self->locked,
		ls->mapped,
		(guint32)ls->wlr_layer_surface->current.keyboard_interactive,
		(gint)ls->wlr_layer_surface->current.layer);
}

/**
 * client_surface:
 *
 * Returns the wlr_surface backing @c, branching on its surface type.
 * For X11 clients this may be %NULL before the associate event and
 * after dissociate.
 */
static struct wlr_surface *
client_surface(GowlClient *c)
{
#ifdef GOWL_HAVE_XWAYLAND
	if (c->xwayland_surface != NULL)
		return c->xwayland_surface->surface;
#endif
	if (c->xdg_toplevel == NULL || c->xdg_toplevel->base == NULL)
		return NULL;
	return c->xdg_toplevel->base->surface;
}

/**
 * resize_client:
 *
 * Positions and sizes a client in the scene graph, updates borders,
 * and sends a configure request.  If @interact is TRUE, the bounding
 * box is the full output layout; otherwise it's the monitor's window area.
 * Ported from dwl's resize().
 */
/**
 * gowl_compositor_apply_frame_geometry:
 * @self: a #GowlCompositor
 * @c: the client
 * @width: the frame width to draw
 * @height: the frame height
 *
 * Lays out a client's borders at @width x @height.
 *
 * Split out because it is called from two places that must agree: the
 * layout, with the final geometry, and the animation tick, with an
 * interpolated one.  A border that keeps the final size while the
 * content morphs is the same incoherence this animation exists to fix,
 * one layer out.
 */
void
gowl_compositor_apply_frame_geometry(
	GowlCompositor *self,
	GowlClient     *c,
	gint            width,
	gint            height
){
	GowlClientDecorator *dec;
	gint bi;

	float color[4];

	/*
	 * Record the frame as drawn.  This is the only place that knows both
	 * the position the scene node was given and the size the decoration
	 * was built at, and effect modules need it: c->geom is the layout's
	 * idea of the window and can hang off the output entirely.
	 */
	c->frame.width  = width;
	c->frame.height = height;
	c->frame.x      = c->scene != NULL ? c->scene->node.x : c->geom.x;
	c->frame.y      = c->scene != NULL ? c->scene->node.y : c->geom.y;

	for (bi = 0; bi < 4; bi++)
		color[bi] = c->border_color[bi] * c->effect_alpha;

	/* A compositor with no module manager -- a test fixture, or an
	 * embedder that loads none -- has no decorator, and asking for one
	 * is a critical rather than a NULL. */
	dec = self->module_mgr != NULL
	      ? (GowlClientDecorator *)gowl_module_manager_get_decorator(
	            self->module_mgr)
	      : NULL;
	if (client_is_unmanaged(c)) {
		/* An override-redirect popup carries no frame of either
		 * kind: on_client_map's unmanaged path made no border rects,
		 * and a decorator frame would be a child of a scene tree its
		 * unmap tears down without being arranged.  Nothing to draw. */
	} else if (dec != NULL) {
		/* Hide rect borders when a decorator is active */
		for (bi = 0; bi < 4; bi++) {
			if (c->border[bi] != NULL)
				wlr_scene_node_set_enabled(
					&c->border[bi]->node, FALSE);
		}
		/* Decorator renders the rounded frame */
		gowl_client_decorator_render_decoration(
			dec, c, width, height, c->bw,
			color);
	} else {
		/* Re-enable rect borders if a decorator was deactivated */
		for (bi = 0; bi < 4; bi++) {
			if (c->border[bi] != NULL)
				wlr_scene_node_set_enabled(
					&c->border[bi]->node, TRUE);
		}

		/* top, bottom, left, right */
		wlr_scene_rect_set_size(c->border[0], width, c->bw);
		wlr_scene_rect_set_size(c->border[1], width, c->bw);
		wlr_scene_rect_set_size(c->border[2], c->bw,
		                        MAX(0, height - 2 * (gint)c->bw));
		wlr_scene_rect_set_size(c->border[3], c->bw,
		                        MAX(0, height - 2 * (gint)c->bw));
		wlr_scene_node_set_position(&c->border[1]->node, 0,
		                            height - (gint)c->bw);
		wlr_scene_node_set_position(&c->border[2]->node, 0, c->bw);
		wlr_scene_node_set_position(&c->border[3]->node,
		                            width - (gint)c->bw, c->bw);
	}

	/*
	 * Then tell every effect provider where the window is drawn now.
	 *
	 * Every drawn frame comes through here: the compositor's own
	 * placement, the placement of an effect that claimed GEOMETRY
	 * instead, each step of an animation and the step that lands it.
	 * GEOMETRY stops at its claimant -- the animation module, for every
	 * tile -- so a provider that only decorates a window, like the blur
	 * module's shadow and backdrop, never heard that one had been resized
	 * and went on drawing the old size across the neighbour.  After the
	 * borders, so the frame a provider sees is finished, and from both
	 * branches: cmacs draws every frame through its decorator (rounded
	 * borders), where an early return used to end this function.
	 */
	gowl_effects_client_placed(self, c);
}

/*
 * client_place_popups:
 *
 * Puts @c's popup tree where its content is.  @c->scene_surface's
 * origin is the window geometry origin (wlr_scene_xdg_surface offsets
 * the surface inside it), which is what an xdg popup's position is
 * relative to; every place that moves the content calls this after.
 */
static void
client_place_popups(GowlClient *c)
{
	if (c->popups == NULL || c->scene_surface == NULL)
		return;
	wlr_scene_node_set_position(&c->popups->node,
		c->scene_surface->node.x, c->scene_surface->node.y);
	/* Moving the content is also when a decorator redraws its frame. */
	wlr_scene_node_raise_to_top(&c->popups->node);
}

/*
 * raise_all_client_popups:
 *
 * Puts every window's popup tree back on top of its frame.  Modules
 * draw into c->scene too -- floatdesk's title bar, a decorator's frame
 * -- and they raise their own node to the top whenever they redraw
 * (a title change, a focus change, an arrange), which put it over any
 * menu the window had open: the part of a header-bar menu that hung
 * over the title bar vanished behind it and its clicks went to the
 * bar.  Run after each signal those redraws hang off, so the popups
 * are last whatever a handler restacked; a raise of a node that is
 * already on top costs nothing.
 */
static void
raise_all_client_popups(GowlCompositor *self)
{
	GList *l;

	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;

		if (c->popups != NULL)
			wlr_scene_node_raise_to_top(&c->popups->node);
	}
}

gboolean
gowl_compositor_clip_client_geometry(GowlCompositor *self, GowlClient *c, const struct wlr_box *box)
{
	struct wlr_box visible, content, clip;
	gint gx = 0, gy = 0;
	if (!c->isoverlay && (c->isfloating || c->isfullscreen
	    || !gowl_layout_allows_overflow(self, c->mon)))
		return FALSE;

	if (c->mon == NULL || (!c->isoverlay && !VISIBLEON(c, c->mon))
	    || !wlr_box_intersection(&visible, box, &c->mon->w)
	    || visible.width <= 2 * (gint)c->bw || visible.height <= 2 * (gint)c->bw) {
		wlr_scene_node_set_enabled(&c->scene->node, FALSE);
		return TRUE;
	}
	wlr_scene_node_set_enabled(&c->scene->node, TRUE);
	wlr_scene_node_set_position(&c->scene->node, visible.x, visible.y);
	gowl_compositor_apply_frame_geometry(self, c, visible.width, visible.height);
	content = (struct wlr_box){box->x + c->bw,
		box->y + c->bw + GOWL_CLIENT_INSET_TOP(c),
		box->width - 2 * (gint)c->bw,
		box->height - 2 * (gint)c->bw - GOWL_CLIENT_INSET_TOP(c)};
	if (c->scene_surface == NULL)
		return TRUE;
	if (!wlr_box_intersection(&clip, &content, &c->mon->w)) {
		wlr_scene_node_set_enabled(&c->scene_surface->node, FALSE);
		return TRUE;
	}
	if (c->xdg_toplevel != NULL) {
		gx = c->xdg_toplevel->base->geometry.x;
		gy = c->xdg_toplevel->base->geometry.y;
	}
	clip.x += gx - content.x;
	clip.y += gy - content.y;
	wlr_scene_node_set_position(&c->scene_surface->node,
		content.x - visible.x, content.y - visible.y);
	client_place_popups(c);
	wlr_scene_subsurface_tree_set_clip(&c->scene_surface->node, &clip);
	wlr_scene_node_set_enabled(&c->scene_surface->node, TRUE);
	return TRUE;
}


static void
resize_client(
	GowlCompositor *self,
	GowlClient     *c,
	struct wlr_box  geo,
	gboolean        interact
){
	struct wlr_box prev_geom;
	struct wlr_box *bbox;
	struct wlr_box sgeom;
	struct wlr_box clip;
	gboolean animated;
	gint top;

	if (c->mon == NULL || (c->isoverlay && interact))
		return;

	if (interact) {
		wlr_output_layout_get_box(self->output_layout, NULL, &sgeom);
		bbox = &sgeom;
	} else {
		bbox = &c->mon->w;
	}

	/* The rect the window occupied before this call, for the animation
	 * to start from --- c->geom is about to become the new one. */
	prev_geom = c->geom;

	c->geom = geo;
	/* A staged window is on a cell no monitor covers, on purpose. */
	if (!c->isoverlay && !c->isstaged
	    && (interact || c->isfloating || c->isfullscreen
	        || !gowl_layout_allows_overflow(self, c->mon)))
		applybounds(c, bbox);
	/* A layout allowed to overflow the output (scrolling) skips
	 * applybounds, and with it the one minimum size every other path
	 * gets: a narrow column under wide gaps came out smaller than its
	 * own borders, and the content size below went negative. */
	c->geom.width = MAX(c->geom.width, 1 + 2 * (gint)c->bw);
	c->geom.height = MAX(c->geom.height, 1 + 2 * (gint)c->bw);

	/* A scene-effect provider may own presentation, while the client
	 * still receives exactly one configure for the final layout size. */
	animated = gowl_effects_client_event(self, c, GOWL_SCENE_EFFECT_GEOMETRY,
	                                      &prev_geom, interact);
	if (!animated) {
		wlr_scene_node_set_position(&c->scene->node, c->geom.x, c->geom.y);
		gowl_compositor_apply_frame_geometry(self, c, c->geom.width, c->geom.height);
	}
	/* The content sits inside the border and below any decoration a
	 * module keeps space for at the top (GOWL_CLIENT_INSET_TOP). */
	top = GOWL_CLIENT_INSET_TOP(c);
	wlr_scene_node_set_position(&c->scene_surface->node, c->bw,
	                            (gint)c->bw + top);
	client_place_popups(c);

	/* Send configure to the underlying surface */
#ifdef GOWL_HAVE_XWAYLAND
	if (client_is_x11(c)) {
		/* X11 has no client-side configure serial; position the
		 * surface in absolute layout coordinates (X11 windows are
		 * absolutely positioned) and clear the pending resize. */
		wlr_xwayland_surface_configure(
			c->xwayland_surface,
			(gint16)(c->geom.x + (gint)c->bw),
			(gint16)(c->geom.y + (gint)c->bw + top),
			(guint16)MAX(1, c->geom.width  - 2 * (gint)c->bw),
			(guint16)MAX(1, c->geom.height - 2 * (gint)c->bw - top));
		c->resize = 0;
	} else
#endif
	{
		gint cw = MAX(1, c->geom.width - 2 * (gint)c->bw);
		gint ch = MAX(1, c->geom.height - 2 * (gint)c->bw - top);

		/* A pointer MOVE tells an xdg client nothing -- it has no
		 * position to be told -- so the configure with an unchanged
		 * size it used to get on every motion event is skipped. */
		if (!(self->cursor_mode == GOWL_CURSOR_MODE_MOVE
		      && self->grabbed_client == c
		      && c->xdg_toplevel->scheduled.width == cw
		      && c->xdg_toplevel->scheduled.height == ch))
			c->resize = wlr_xdg_toplevel_set_size(
				c->xdg_toplevel, cw, ch);
	}

	/*
	 * Clip the surface to the geometry minus border.
	 * Matches dwl's client_get_clip(): origin at the XDG geometry
	 * offset so CSD shadow areas are excluded but content is not
	 * cut off.  GTK apps (Firefox, Ptyxis) have non-zero geometry.x/y
	 * due to invisible resize-grab shadows around the content.
	 * X11 surfaces have no CSD geometry offset, so the origin is 0,0.
	 */
	if (client_is_x11(c)) {
		clip.x = 0;
		clip.y = 0;
	} else {
		clip.x = c->xdg_toplevel->base->geometry.x;
		clip.y = c->xdg_toplevel->base->geometry.y;
	}
	clip.width  = c->geom.width - (gint)c->bw;
	clip.height = c->geom.height - (gint)c->bw - top;
	wlr_scene_subsurface_tree_set_clip(&c->scene_surface->node, &clip);
	{
		struct wlr_box shown = animated ? gowl_effects_geometry(c) : c->geom;
		if (c->isoverlay && !c->overlay_visible)
			wlr_scene_node_set_enabled(&c->scene->node, FALSE);
		else
			gowl_compositor_clip_client_geometry(self, c, &shown);
	}
}

/**
 * client_scene_layer:
 *
 * Which of the scene layers a managed client belongs in.
 *
 * Three states and not two: fullscreen is above everything, floating is
 * above the tiling, and a floating window the user pushed BELOW goes
 * into the tiling layer so the tiles can cover it.  There is nowhere
 * else to put it -- the FLOAT layer is above the whole TILE layer, so
 * lowering within FLOAT would still leave it over every tile.
 *
 * Everything that re-parents a managed client asks this, so the answer
 * cannot drift between the three places that used to spell it out.
 */
static struct wlr_scene_tree *
client_scene_layer(
	GowlCompositor *self,
	GowlClient     *c
){
	if (c->isfullscreen)
		return self->layers[GOWL_SCENE_LAYER_FS];
	if (c->isfloating && c->isabove)
		return self->layers[GOWL_SCENE_LAYER_ABOVE];
	if (c->isfloating && !c->isbelow)
		return self->layers[GOWL_SCENE_LAYER_FLOAT];
	return self->layers[GOWL_SCENE_LAYER_TILE];
}

/**
 * client_restack:
 *
 * Put a client's scene tree in the layer it belongs in, and at the
 * bottom of it when it is a window pushed below the tiling.
 *
 * The two steps belong together.  wlr_scene_node_reparent() places the
 * node at the TOP of its new parent, so a re-parent into the tiling
 * layer without the lowering that follows it draws the window over
 * every tile -- which is the opposite of what was asked for, and looks
 * like the key having done nothing.
 *
 * Re-parenting into the layer a node is ALREADY in leaves its position
 * alone, so calling this from arrange() -- which runs for every client
 * on the monitor, several times a keystroke -- costs nothing and keeps
 * the answer in one place.
 */
static void
client_restack(
	GowlCompositor *self,
	GowlClient     *c
){
	if (c->scene == NULL)
		return;
	wlr_scene_node_reparent(&c->scene->node, client_scene_layer(self, c));
	if (c->isbelow && c->isfloating && !c->isfullscreen)
		wlr_scene_node_lower_to_bottom(&c->scene->node);
}

/**
 * setfloating:
 *
 * Sets the floating state of a client and re-parents it in the
 * scene graph to the appropriate layer.
 * Ported from dwl's setfloating().
 */
static void
setfloating(
	GowlCompositor *self,
	GowlClient     *c,
	gboolean        floating
){
	if (c->isoverlay)
		return;
	c->isfloating = floating;
	/* "Behind the tiling" is a floating-window state.  A window
	 * rejoining the layout is one of the tiles, so there is nothing
	 * left for the flag to mean.  Pinned to every tag is one too (see
	 * gowl_client_set_sticky): left set on a tile it would do nothing
	 * until the window next floated, and then pin it out of nowhere. */
	if (!floating) {
		c->isbelow = FALSE;
		c->isabove = FALSE;
		c->issticky = FALSE;
	}

	if (c->mon == NULL)
		return;

	/* Re-parent in the scene graph */
	client_restack(self, c);
	gowl_compositor_arrange(self, c->mon);
}

/**
 * setfullscreen:
 *
 * Toggles fullscreen for a client.  Saves/restores geometry.
 * Ported from dwl's setfullscreen().
 */
static void
setfullscreen(
	GowlCompositor *self,
	GowlClient     *c,
	gboolean        fullscreen
){
	gint border_width;
	gboolean was_fullscreen;

	if (c->isoverlay)
		return;
	/* An embedded window's place belongs to Emacs: fullscreen would
	 * reparent it into the FS layer and size it to the output, on top
	 * of the editor and fighting the embed geometry.  Refused from
	 * every source (a taskbar, the socket, Lisp, the client itself);
	 * leaving fullscreen is still allowed, for a window embedded while
	 * it was fullscreen. */
	if (fullscreen && c->isembedded)
		return;
	/* This is also the "re-apply" path: setmon() calls it with the
	 * state the window already has, and a taskbar or the socket may
	 * ask for fullscreen twice.  Only a real transition may touch the
	 * restore box, or it is overwritten with the fullscreen box and
	 * leaving fullscreen keeps the window covering the output. */
	was_fullscreen = c->isfullscreen;
	c->isfullscreen = fullscreen;
	gowl_foreign_toplevel_client_fullscreen(c, fullscreen);

	/* Fullscreen mid-drag (F11, a video player's double-click) drops
	 * the move or resize: every motion would otherwise drag or resize
	 * the fullscreen window off its output until the button came up.
	 * begin_interactive() refuses a fullscreen window at the start;
	 * this is the same rule for one that became fullscreen after. */
	if (fullscreen)
		gowl_compositor_abandon_interactive(self, c);

	if (c->mon == NULL)
		return;

	/* Get border width from config */
	border_width = 1;
	if (self->config != NULL)
		g_object_get(self->config, "border-width", &border_width, NULL);

	c->bw = fullscreen ? 0 : (guint)border_width;
#ifdef GOWL_HAVE_XWAYLAND
	if (client_is_x11(c))
		wlr_xwayland_surface_set_fullscreen(c->xwayland_surface,
		                                    fullscreen);
	else
#endif
		wlr_xdg_toplevel_set_fullscreen(c->xdg_toplevel, fullscreen);

	/* Going fullscreen is the loudest possible "bring this forward",
	 * so it also cancels having been pushed behind the tiling. */
	if (fullscreen)
		c->isbelow = FALSE;

	/* Re-parent to appropriate layer */
	client_restack(self, c);

	if (fullscreen) {
		if (!was_fullscreen) {
			c->prev = c->geom;
			/* A pinned window is on every tag only while it is not
			 * fullscreen (GOWL_CLIENT_PINNED); going fullscreen it
			 * stays on the tag it is being looked at on, not on
			 * whichever tag it was first pinned from. */
			if (c->issticky && c->isfloating
			    && c->mon->tagset[c->mon->seltags] != 0)
				c->tags = c->mon->tagset[c->mon->seltags];
		}
		resize_client(self, c, c->mon->m, FALSE);
	} else if (!was_fullscreen) {
		/* Not leaving anything: keep the box it has (the border
		 * width above still has to be applied to it). */
		resize_client(self, c, c->geom, FALSE);
	} else {
		/*
		 * A window that mapped straight into fullscreen -- which is
		 * what a game launched fullscreen does -- has no earlier
		 * geometry to go back to, and restoring an empty box leaves
		 * it 0x0 and invisible.  Half the usable area, centred, is
		 * somewhere it can be seen and grabbed; a tiled window is
		 * re-placed by the arrange() below either way.
		 */
		if (wlr_box_empty(&c->prev)) {
			gint aw = c->mon->w.width / 2;
			gint ah = c->mon->w.height / 2;

			c->prev.width = aw > 0 ? aw : c->mon->w.width;
			c->prev.height = ah > 0 ? ah : c->mon->w.height;
			c->prev.x = c->mon->w.x + (c->mon->w.width - c->prev.width) / 2;
			c->prev.y = c->mon->w.y + (c->mon->w.height - c->prev.height) / 2;
		}
		resize_client(self, c, c->prev, FALSE);
	}
	gowl_compositor_arrange(self, c->mon);
}

void
gowl_compositor_set_client_fullscreen(
	GowlCompositor *self,
	GowlClient     *c,
	gboolean        fullscreen
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(c));

	/*
	 * Everything that reaches this is acting for the user -- the
	 * keybind, Lisp, the socket -- so taking a window OUT of
	 * fullscreen also refuses the client's own requests to go back in.
	 * A game re-asserts fullscreen the instant it loses it, some
	 * engines every frame, and without this the window cannot be
	 * recovered.  Putting it back in lifts the refusal.
	 */
	c->fullscreen_denied = fullscreen ? FALSE : TRUE;
	if (c->scene != NULL)
		setfullscreen(self, c, fullscreen);
}

void
gowl_compositor_set_client_floating(
	GowlCompositor *self,
	GowlClient     *c,
	gboolean        floating
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(c));

	if (c->scene != NULL && !c->isfullscreen)
		setfloating(self, c, floating);
}

/**
 * setmon:
 *
 * Assigns a client to a monitor with optional new tags.
 * Ported from dwl's setmon().
 */
static void
setmon(
	GowlCompositor *self,
	GowlClient     *c,
	GowlMonitor    *m,
	guint32         newtags
){
	GowlMonitor *oldmon;

	oldmon = c->mon;

	if (oldmon == m)
		return;

	c->mon = m;
	/* The box to leave fullscreen to.  A fullscreen window's geom is
	 * the output it covers, so it must not become the restore box: it
	 * moves with the window to the new output instead. */
	if (!c->isfullscreen) {
		c->prev = c->geom;
	} else if (oldmon != NULL && m != NULL) {
		c->prev.x += m->m.x - oldmon->m.x;
		c->prev.y += m->m.y - oldmon->m.y;
	} else if (wlr_box_empty(&c->prev)) {
		c->prev = c->geom;
	}
	gowl_foreign_toplevel_client_monitor(c, oldmon, m);

	/* Arrange old monitor */
	if (oldmon != NULL)
		gowl_compositor_arrange(self, oldmon);

	if (m != NULL) {
		/* Make sure window overlaps with the new monitor */
		resize_client(self, c, c->geom, FALSE);
		/* Assign tags of target monitor -- except to a hidden
		 * overlay, which is on no tag wherever it is. */
		c->tags = newtags ? newtags : m->tagset[m->seltags];
		if ((c->isoverlay && !c->overlay_visible) || c->isstaged)
			c->tags = 0;
		/* Nor a minimized window, which stays minimized on its new
		 * output.  It is on no tag (minimize keeps the tags it came
		 * from in minimized_tags), so every caller that passes its
		 * tags passes 0, and 0 meant "what the new output views":
		 * unplugging the output a window was minimized on brought it
		 * back visible and focused, still flagged minimized.  Tags
		 * asked for explicitly become the ones it restores to. */
		if (c->isminimized) {
			if (newtags != 0)
				c->minimized_tags = newtags;
			c->tags = 0;
		}
		/* A swallowed terminal stays hidden wherever it goes. */
		if (c->isswallowed)
			c->tags = 0;
		setfullscreen(self, c, c->isfullscreen);
		setfloating(self, c, c->isfloating);
	}
	gowl_compositor_focus_client(self, focustop(self, self->selmon), TRUE);
}

/**
 * gowl_compositor_move_client:
 * @self: a #GowlCompositor
 * @client: the window
 * @monitor: (nullable): the output to move it to, %NULL to stay
 * @tags: the tags to put it on, 0 for the destination's current view
 *   (or, staying put, to keep its tags)
 *
 * Moves a window to another output and/or other tags, the way the
 * move-to-monitor and tag-set actions do, and re-tiles.  For macros and
 * embedders; the raw gowl_client_set_tags()/set_monitor() setters do
 * not re-arrange anything.
 */
void
gowl_compositor_move_client(
	GowlCompositor *self,
	GowlClient     *client,
	GowlMonitor    *monitor,
	guint32         tags
){
	GowlMonitor *target;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(client));

	/* Only tags that exist; a mask naming none of them moves nothing
	 * (setmon() would read 0 as "what the output views"). */
	if (tags != 0) {
		tags &= gowl_compositor_get_tag_mask(self);
		if (tags == 0)
			return;
	}

	target = monitor != NULL ? monitor : client->mon;
	if (target != client->mon) {
		setmon(self, client, target, tags);
		return;
	}
	if (tags == 0 || tags == client->tags || target == NULL)
		return;
	gowl_client_set_tags(client, tags);
	gowl_compositor_focus_client(self, focustop(self, self->selmon), TRUE);
	gowl_compositor_arrange(self, target);
}

/**
 * xytonode:
 *
 * Finds the client and wlr_surface under the given coordinates
 * by walking the scene graph from top layer to bottom.
 * Ported from dwl's xytonode().
 */
static void
xytonode(
	GowlCompositor    *self,
	gdouble            x,
	gdouble            y,
	struct wlr_surface **psurface,
	GowlClient        **pc,
	gdouble            *nx,
	gdouble            *ny
){
	struct wlr_scene_node *node, *pnode;
	struct wlr_surface *surface;
	GowlClient *c;
	gint layer, bottom;
	gdouble lx, ly;

	surface = NULL;
	c = NULL;
	lx = ly = 0;

	/*
	 * While locked, only the lock's own layer is searched, and only a
	 * lock surface is ever found there (the backdrop and the built-in
	 * lock's pictures are scene rects and buffers, not surfaces).
	 * The backdrop has no surface, so searching on downwards found
	 * the window behind it: a click on the lock screen was forwarded
	 * to that window, and so was the wheel, and the pen.  An
	 * ext-session-lock client that has not mapped yet, or has died,
	 * leaves nothing to find at all -- which is the answer, not a
	 * reason to look further.
	 */
	bottom = self->locked ? GOWL_SCENE_LAYER_BLOCK : 0;

	/* Search from top layer down */
	for (layer = GOWL_SCENE_LAYER_COUNT - 1; surface == NULL && layer >= bottom; layer--) {
		node = wlr_scene_node_at(&self->layers[layer]->node, x, y, &lx, &ly);
		if (node == NULL)
			continue;

		if (node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *buf;
			struct wlr_scene_surface *ss;

			buf = wlr_scene_buffer_from_node(node);
			ss = wlr_scene_surface_try_from_buffer(buf);
			if (ss != NULL)
				surface = ss->surface;
		}

		/* Walk the tree upward to find a node with client data.
		 * Layer surfaces (e.g. gowlbar) store GowlLayerSurface in
		 * node.data, so we must verify the type with GOWL_IS_CLIENT.
		 * The walk may also reach the root where parent is NULL. */
		for (pnode = node; pnode != NULL && c == NULL;
		     pnode = pnode->parent ? &pnode->parent->node : NULL) {
			if (pnode->data != NULL && GOWL_IS_CLIENT(pnode->data))
				c = (GowlClient *)pnode->data;
		}
		if (c != NULL && c->isoverlay && !c->overlay_visible) {
			c = NULL;
			surface = NULL;
			continue;
		}
		/* A snapshot has no wlr_scene_surface addon. Resolve its input
		 * through the live surface at the displayed scale, rather than
		 * clearing focus or sending the click to a lower layer. */
		if (surface == NULL && c != NULL)
			surface = gowl_effects_surface_at(c, x, y, &lx, &ly);
	}

	if (psurface != NULL) *psurface = surface;
	if (pc != NULL)       *pc = c;
	if (nx != NULL)       *nx = lx;
	if (ny != NULL)       *ny = ly;
}

/**
 * pointerfocus:
 *
 * Handles pointer focus: notifies the seat of pointer enter/motion,
 * and optionally applies sloppy focus.
 * Ported from dwl's pointerfocus().
 */
static void
pointerfocus(
	GowlCompositor    *self,
	GowlClient        *c,
	struct wlr_surface *surface,
	gdouble             sx,
	gdouble             sy,
	guint32             time_msec
){
	struct timespec now;
	gboolean sloppy;

	/* Check sloppy focus config */
	sloppy = FALSE;
	if (self->config != NULL)
		sloppy = gowl_config_get_sloppyfocus(self->config);

	/* Sloppy focus is the automatic focus change that confinement's
	 * focus pin exists to stop: a window overlapping the confined one
	 * must not take the keyboard just because the pointer is over it. */
	/* A focus policy module may refuse it too: the floating desktop
	 * makes focus follow the click on its workspaces, where windows
	 * overlap and a pointer crossing one on the way to another would
	 * otherwise hand it the keyboard. */
	if (surface != self->wlr_seat->pointer_state.focused_surface &&
	    sloppy && time_msec && c != NULL &&
	    !gowl_client_get_embedded(c) &&
	    !pointer_confine_pin_blocks_client(self, c) &&
	    (self->module_mgr == NULL
	     || gowl_module_manager_focus_on_hover(self->module_mgr, c)))
		gowl_compositor_focus_client(self, c, FALSE);

	/* If no surface, clear pointer focus */
	if (surface == NULL) {
		wlr_seat_pointer_notify_clear_focus(self->wlr_seat);
		return;
	}

	if (time_msec == 0) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		time_msec = (guint32)(now.tv_sec * 1000 + now.tv_nsec / 1000000);
	}

	wlr_seat_pointer_notify_enter(self->wlr_seat, surface, sx, sy);
	wlr_seat_pointer_notify_motion(self->wlr_seat, time_msec, sx, sy);
}

/**
 * client_drop_decoration:
 * @self: the compositor
 * @c: the client whose decoration goes
 *
 * Has the active decorator module (roundcorners) release whatever it
 * holds for @c: its frame scene node and the client reference it took.
 * The frame is a child of c->scene, so every path that destroys the
 * scene tree calls this first.  Idempotent, and a no-op without a
 * module manager or a decorator.
 */
static void
client_drop_decoration(
	GowlCompositor *self,
	GowlClient     *c
){
	GowlClientDecorator *dec;

	/* A compositor with no module manager -- a test fixture, or an
	 * embedder that loads none -- has no decorator, and asking for one
	 * is a critical rather than a NULL. */
	if (self->module_mgr == NULL)
		return;
	dec = (GowlClientDecorator *)gowl_module_manager_get_decorator(
	          self->module_mgr);
	if (dec != NULL)
		gowl_client_decorator_destroy_decoration(dec, c);
}

/**
 * client_set_border_color:
 *
 * Sets the border colour of all 4 border rects on a client.
 */
static void
client_set_border_color(
	GowlCompositor *self,
	GowlClient     *c,
	float           color[4]
){
	gint i;
	GowlClientDecorator *dec;

	float faded[4];

	memcpy(c->border_color, color, sizeof(c->border_color));

	/* An override-redirect popup has no border to colour: no rects,
	 * and no decorator frame (see gowl_compositor_apply_frame_geometry). */
	if (client_is_unmanaged(c))
		return;
	for (i = 0; i < 4; i++)
		faded[i] = color[i] * c->effect_alpha;
	color = faded;

	/* If a decorator module is active, delegate to it */
	/* A compositor with no module manager -- a test fixture, or an
	 * embedder that loads none -- has no decorator, and asking for one
	 * is a critical rather than a NULL. */
	dec = self->module_mgr != NULL
	      ? (GowlClientDecorator *)gowl_module_manager_get_decorator(
	            self->module_mgr)
	      : NULL;
	if (dec != NULL) {
		struct wlr_box box = gowl_effects_geometry(c);
		if (c->mon != NULL && !c->isfloating && !c->isfullscreen
		    && gowl_layout_allows_overflow(self, c->mon)) {
			struct wlr_box clipped;
			if (!wlr_box_intersection(&clipped, &box, &c->mon->w)) return;
			box = clipped;
		}
		gowl_client_decorator_render_decoration(
			dec, c, box.width, box.height, c->bw, color);
		return;
	}

	for (i = 0; i < 4; i++) {
		if (c->border[i] != NULL)
			wlr_scene_rect_set_color(c->border[i], color);
	}
}

/**
 * gowl_compositor_arrange:
 *
 * Arranges all clients on monitor @m: enables/disables scene nodes
 * for visibility, re-parents floaters to the correct layer, and
 * calls the layout function (tile or monocle).
 * Ported from dwl's arrange().
 */
void
gowl_compositor_arrange(
	GowlCompositor *self,
	GowlMonitor    *m
){
	GowlClient *c, *top;
	GList *l;
	GList *revealed = NULL;

	if (m == NULL || m->wlr_output == NULL)
		return;

	/* Before anything is decided: a module may still change which
	 * windows float for this arrange (the floating desktop does). */
	g_signal_emit_by_name(self, "pre-arrange", m);

	/*
	 * Enable/disable client scene nodes based on tag visibility, in TWO
	 * passes: settle the whole monitor first, announce afterwards.
	 *
	 * The announcement must not happen while other clients still carry
	 * their previous visibility.  An effect handling REVEAL may capture
	 * the output -- the blur module does exactly that, to build the
	 * frosted backdrop a translucent window shows through -- and a
	 * capture taken mid-loop contains whichever windows the loop has not
	 * reached yet.  Switching from tag 4 back to tag 2 then blurred
	 * tag 4's windows into tag 2's backdrop, and only when the stale
	 * client sorted after the revealed one in self->clients, which made
	 * it look intermittent.
	 *
	 * Embedded clients are externally managed --- skip them.
	 */
	for (l = self->clients; l != NULL; l = l->next) {
		c = (GowlClient *)l->data;
		if (c->isembedded || c->isoverlay)
			continue;
		if (c->mon == m) {
			gboolean vis = VISIBLEON(c, m);

			/* Held down by an effect sheet (a fullscreen window
			 * under a running transition or the overview): the
			 * sheet restores it when it goes, by this answer.
			 * Turning it on here popped it over the effect. */
			if (gowl_fx_sheet_claim_visibility(c, vis))
				continue;

			/* A window becoming visible fades in rather than
			 * appearing.  Only on the transition --- arrange runs on
			 * every layout change, and re-fading an already-visible
			 * window on each of them would make the whole tag flicker
			 * whenever anything moved. */
			if (vis && !c->scene->node.enabled)
				revealed = g_list_prepend(revealed, c);

			wlr_scene_node_set_enabled(&c->scene->node, vis);
		}
	}
	for (l = revealed; l != NULL; l = l->next)
		gowl_effects_client_event(self, (GowlClient *)l->data,
		                          GOWL_SCENE_EFFECT_REVEAL, NULL, FALSE);
	g_list_free(revealed);
	revealed = NULL;

	/* Fullscreen background */
	top = focustop(self, m);
	wlr_scene_node_set_enabled(&m->fullscreen_bg->node,
	                           top != NULL && top->isfullscreen);


	/* Re-parent floaters to correct layer.
	 * Embedded clients are externally managed — skip them. */
	for (l = self->clients; l != NULL; l = l->next) {
		c = (GowlClient *)l->data;
		if (c->isembedded || c->isoverlay)
			continue;
		if (c->mon != m)
			continue;
		if (c->scene->node.parent == self->layers[GOWL_SCENE_LAYER_FS])
			continue;

		client_restack(self, c);
	}

	/* Run the monitor's selected layout, which also sets its symbol.
	 * This used to be `if (sellt == 0) tile else monocle', with the
	 * symbol hardcoded above it -- so only two layouts existed and
	 * every surface reported the wrong one. */
	gowl_layout_apply(self, m);

	/* Re-size fullscreen clients to the current monitor area.
	 * Tile/monocle skip fullscreen clients, so after a mode or
	 * scale change they would remain at the old dimensions. */
	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;
		if (c->mon == m && c->isfullscreen && VISIBLEON(c, m))
			resize_client(self, c, m->m, FALSE);
	}

	/* A workspace change lets go of a pointer confinement -- here,
	 * after visibility settled, because every way of changing what an
	 * output shows (a key, IPC, cmacs, a rule viewing a tag) ends in
	 * an arrange. */
	pointer_confine_check_view(self);

	/* Restore pointer focus */
	gowl_compositor_motionnotify(self, 0);

	/* An inhibitor only counts on a visible surface, and this is where
	 * visibility changes. */
	if (self->idle_mgr != NULL)
		gowl_idle_manager_check_inhibitors(self->idle_mgr);

	g_signal_emit_by_name(self, "arranged", m);
	raise_all_client_popups(self);
}

/**
 * gowl_compositor_prefloat_pid:
 *
 * Registers @pid so that when a client owned by that process maps
 * it is immediately made floating and hidden.  The entry is consumed
 * on first match.
 */
void
gowl_compositor_prefloat_pid(
	GowlCompositor *self,
	pid_t           pid
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_array_append_val(self->prefloat_pids, pid);
}

/**
 * gowl_compositor_pretag_pid:
 * @self: the #GowlCompositor
 * @pid: the process id whose first mapped client to retag
 * @tags: the tag bitmask the client should adopt on map
 * @monitor: target monitor index, or -1 to leave on the focused monitor
 *
 * Registers @pid so that when a client owned by that process maps it
 * is placed on @tags (and, when @monitor >= 0, on that monitor)
 * instead of the currently-viewed tag set / focused monitor.  The
 * entry is consumed on first match.  Used to launch an application
 * directly into a tag (workspace) on its monitor without it flashing
 * on the active tag/monitor first.
 */
void
gowl_compositor_pretag_pid(
	GowlCompositor *self,
	pid_t           pid,
	guint32         tags,
	gint            monitor
){
	GowlPretagEntry entry;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	entry.pid     = pid;
	entry.tags    = tags;
	entry.monitor = monitor;
	g_array_append_val(self->pretag_pids, entry);
}

gchar *
gowl_compositor_run_command(GowlCompositor *self, const gchar *line)
{
	g_autofree gchar *word = NULL;
	const gchar *args = NULL;
	const gchar *space;
	gchar *reply = NULL;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(line != NULL, NULL);

	/* Split on the first space: the command word is what a module
	 * matches on, the remainder is its argument, uninterpreted. */
	space = strchr(line, ' ');
	if (space != NULL) {
		word = g_strndup(line, (gsize)(space - line));
		args = space + 1;
	} else {
		word = g_strdup(line);
	}

	if (self->module_mgr != NULL)
		reply = gowl_module_manager_dispatch_command(self->module_mgr,
		                                              word, args);

	/* Announced whether or not a module claimed it: a listener on the
	 * socket is watching what the session does, not what it handled. */
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT command %s", line);

	return reply;
}

/**
 * gowl_compositor_get_tag_mask:
 * @self: the #GowlCompositor
 *
 * See the header.
 *
 * Returns: the bitmask of the configured tags
 */
guint32
gowl_compositor_get_tag_mask(GowlCompositor *self)
{
	gint count;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self),
	                     GOWL_TAGMASK_ALL(GOWL_DEFAULT_TAG_COUNT));

	count = self->config != NULL
	        ? gowl_config_get_tag_count(self->config)
	        : GOWL_DEFAULT_TAG_COUNT;
	if (count < 1)
		count = 1;
	if (count > GOWL_MAX_TAGS)
		count = GOWL_MAX_TAGS;
	return GOWL_TAGMASK_ALL(count);
}

/**
 * gowl_compositor_view_tags:
 * @self: the #GowlCompositor
 * @monitor: the monitor whose view to switch (%NULL is a no-op)
 * @tags: the tag bitmask to view (0 is a no-op)
 *
 * Canonical dwm view(): switches @monitor to show @tags, makes it the
 * selected monitor, focuses its top visible client, and re-tiles.
 * Unlike a bare gowl_monitor_set_tags(), this actually shows/hides
 * clients and moves keyboard focus — the same effect as the TAG_VIEW
 * keybind, so Elisp/IPC callers behave identically to the keyboard.
 */
void
gowl_compositor_view_tags(
	GowlCompositor *self,
	GowlMonitor    *monitor,
	guint32         tags
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	/* Only tags that exist: a view of tag 11 on a nine-tag config is
	 * an empty screen no keybind leads back from, and a window that
	 * maps meanwhile lands on a tag no bar draws. */
	tags &= gowl_compositor_get_tag_mask(self);
	if (monitor == NULL || tags == 0)
		return;

	gowl_monitor_set_tags(monitor, tags);
	self->selmon = monitor;
	gowl_compositor_focus_client(self, focustop(self, monitor), TRUE);
	gowl_compositor_arrange(self, monitor);
}

/**
 * gowl_compositor_show_client:
 * @self: the #GowlCompositor
 * @client: the client to reveal and focus (%NULL is a no-op)
 *
 * Jumps to @client wherever it lives: switches its monitor to show
 * the client's tags, selects that monitor, gives the client keyboard
 * focus, and re-tiles.  Lets a caller focus a window that is on a tag
 * (workspace) or monitor not currently viewed.  Embedded clients only
 * have their tag revealed (focus stays with the embedder).
 */
void
gowl_compositor_show_client(
	GowlCompositor *self,
	GowlClient     *client
){
	GowlMonitor *mon;
	guint32      tags;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (client == NULL)
		return;

	/* A swallowed terminal is on no tag, hidden behind the program it
	 * launched; focusing it would put the keyboard into a shell nobody
	 * can see.  Going to it means going to that program. */
	if (client->isswallowed) {
		GowlClient *by = g_weak_ref_get(&client->swallowed_by);

		if (by == NULL || by->isswallowed) {
			g_clear_object(&by);
			return;
		}
		gowl_compositor_show_client(self, by);
		g_object_unref(by);
		return;
	}

	/* A minimized window is on no tag either; going to it means taking
	 * it back to the tags it was minimized from. */
	if (client->isminimized) {
		gowl_compositor_unminimize_client(self, client, client->mon,
		                                  client->minimized_tags);
	}

	mon = (GowlMonitor *)gowl_client_get_monitor(client);
	tags = gowl_client_get_tags(client);
	/* A hidden overlay is on no tag, so there is no view to switch to --
	 * and viewing "no tags" would empty the whole output. */
	if (mon != NULL && tags != 0)
		gowl_monitor_set_tags(mon, tags);
	gowl_compositor_focus_client(self, client, TRUE);
	if (mon != NULL) {
		self->selmon = mon;
		gowl_compositor_arrange(self, mon);
	}
}

/**
 * gowl_compositor_minimize_client:
 * @self: a #GowlCompositor
 * @client: the window to minimize
 *
 * See the header.  The window goes onto no tag, the way a hidden
 * overlay does (tags == 0 is already "shown by no view, counted by no
 * layout" everywhere VISIBLEON is asked), with its tags kept for the
 * restore.  The output it was on keeps the selection and is refocused
 * on whatever is left there, so a window opened next lands on the
 * workspace the user is looking at rather than wherever the minimized
 * one lived.
 *
 * Returns: %TRUE if @client was minimized
 */
gboolean
gowl_compositor_minimize_client(
	GowlCompositor *self,
	GowlClient     *client
){
	GowlMonitor *mon;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);

	if (client->isminimized || client->isoverlay || client->isembedded
	    || client->scene == NULL || client->mon == NULL
	    || client->tags == 0 || client_is_unmanaged(client))
		return FALSE;

	/* A drag in progress on the window would go on moving something no
	 * longer on screen until the button came up. */
	gowl_compositor_abandon_interactive(self, client);

	mon = client->mon;
	client->minimized_tags = client->tags;
	client->tags = 0;
	client->isminimized = TRUE;
	client->isurgent = FALSE;
	if (client->foreign_toplevel != NULL)
		wlr_foreign_toplevel_handle_v1_set_minimized(
			client->foreign_toplevel, true);

	self->selmon = mon;
	gowl_compositor_arrange(self, mon);
	gowl_compositor_focus_client(self, focustop(self, mon), TRUE);

	g_signal_emit_by_name(self, "client-minimized", client, TRUE);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT client-minimized %u",
		                     client->id);
	return TRUE;
}

/**
 * gowl_compositor_unminimize_client:
 * @self: a #GowlCompositor
 * @client: a minimized window
 * @monitor: (nullable): the output to restore it on
 * @tags: the tags to put it on, 0 for what @monitor views
 *
 * See the header.  The flag is cleared BEFORE the window is placed, so
 * anything that runs on the arrange this causes (the floating desktop's
 * pre-arrange pass) already sees an ordinary window on its new tags.
 *
 * Returns: %TRUE if @client was restored
 */
gboolean
gowl_compositor_unminimize_client(
	GowlCompositor *self,
	GowlClient     *client,
	GowlMonitor    *monitor,
	guint32         tags
){
	GowlMonitor *target;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);

	if (!client->isminimized)
		return FALSE;

	target = monitor != NULL ? monitor : self->selmon;
	if (target == NULL)
		target = client->mon;
	if (target == NULL)
		return FALSE;
	/* Only tags that exist; none of them falls back like 0 does. */
	tags &= gowl_compositor_get_tag_mask(self);
	if (tags == 0)
		tags = target->tagset[target->seltags];
	if (tags == 0)
		tags = client->minimized_tags != 0 ? client->minimized_tags : 1;

	client->isminimized = FALSE;
	client->minimized_tags = 0;
	if (client->foreign_toplevel != NULL)
		wlr_foreign_toplevel_handle_v1_set_minimized(
			client->foreign_toplevel, false);

	if (client->mon != target) {
		/* setmon() re-arranges both outputs and refocuses. */
		setmon(self, client, target, tags);
	} else {
		client->tags = tags;
		gowl_compositor_arrange(self, target);
	}
	self->selmon = target;
	gowl_compositor_focus_client(self, client, TRUE);

	g_signal_emit_by_name(self, "client-minimized", client, FALSE);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT client-restored %u",
		                     client->id);
	return TRUE;
}

/**
 * gowl_compositor_begin_move:
 * @self: a #GowlCompositor
 * @client: the window to drag
 *
 * Public face of begin_interactive() for a move.
 *
 * Returns: %TRUE if the grab started
 */
gboolean
gowl_compositor_begin_move(
	GowlCompositor *self,
	GowlClient     *client
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);

	begin_interactive(self, client, GOWL_CURSOR_MODE_MOVE, 0);
	return self->grabbed_client == client
	       && self->cursor_mode == GOWL_CURSOR_MODE_MOVE;
}

/**
 * gowl_compositor_begin_resize:
 * @self: a #GowlCompositor
 * @client: the window to resize
 * @edges: the `WLR_EDGE_*` bits being dragged
 *
 * Public face of begin_interactive() for an edge resize.
 *
 * Returns: %TRUE if the grab started
 */
gboolean
gowl_compositor_begin_resize(
	GowlCompositor *self,
	GowlClient     *client,
	guint32         edges
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(client), FALSE);

	if (edges == 0)
		return FALSE;
	begin_interactive(self, client, GOWL_CURSOR_MODE_RESIZE, edges);
	return self->grabbed_client == client
	       && self->cursor_mode == GOWL_CURSOR_MODE_RESIZE;
}

/**
 * gowl_compositor_float_in_place:
 * @self: a #GowlCompositor
 * @client: the window
 * @floating: the floating state to give it
 *
 * setfloating() without its arrange, for callers already inside one.
 */
void
gowl_compositor_float_in_place(
	GowlCompositor *self,
	GowlClient     *client,
	gboolean        floating
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(client));

	if (client->isoverlay)
		return;
	client->isfloating = floating ? TRUE : FALSE;
	if (!floating) {
		client->isbelow = FALSE;
		client->issticky = FALSE;
	}
	if (client->scene != NULL
	    && client->scene->node.parent != self->layers[GOWL_SCENE_LAYER_FS])
		client_restack(self, client);
}

void
gowl_compositor_cancel_prefloat_hint(GowlCompositor *self, pid_t pid)
{
	guint i;
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	for (i = 0; i < self->prefloat_hints->len;) {
		if (g_array_index(self->prefloat_hints, GowlPrefloatHintEntry, i).pid == pid)
			g_array_remove_index_fast(self->prefloat_hints, i);
		else
			i++;
	}
}

/**
 * gowl_compositor_get_selected_monitor:
 * @self: the compositor
 * Returns: (transfer none) (nullable): the currently selected output
 */
GowlMonitor *
gowl_compositor_get_selected_monitor(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	return self->selmon;
}

/**
 * gowl_compositor_present_overlay:
 * @self: the compositor
 * @c: a client owned by an overlay module
 * @monitor: (nullable): destination output, required when showing
 * @x: horizontal position
 * @y: vertical position
 * @width: outer width
 * @height: outer height
 * @anchor: 0 top, 1 bottom, 2 left, 3 right
 * @visible: desired visibility
 *
 * Places a fixed overlay without arranging other clients. Its owner alone
 * controls geometry and visibility. Effects may animate the transition;
 * keyboard focus is transferred immediately and hidden overlays ignore input.
 *
 * Showing a mapped window that is not an overlay takes it as one with
 * the bookkeeping gowl_compositor_adopt_overlay() does (taskbars, the
 * state gowl_compositor_release_overlay() gives back, the output it
 * leaves re-tiled), in overlay group 0.
 */
void
gowl_compositor_present_overlay(GowlCompositor *self, GowlClient *c,
                                GowlMonitor *monitor, gint x, gint y,
                                gint width, gint height, gint anchor, gboolean visible)
{
	struct wlr_box target = { x, y, width, height };
	gboolean handled;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(c));
	if (c->scene == NULL || (visible && monitor == NULL))
		return;

	/* A hidden overlay is on no tag.  Nothing may count it as occupying
	 * the one it was last shown on -- the bar would light that tag up for
	 * a window nobody can see.  Hiding one already hidden settles that. */
	if (!visible && !c->overlay_visible) {
		if (c->isoverlay)
			c->tags = 0;
		return;
	}

	/* Already showing on this output: move it in place.  Running the show
	 * effect again would slide it in from its edge a second time, which
	 * is what re-tiling a shown scratchpad would otherwise look like. */
	if (visible && c->isoverlay && c->overlay_visible && c->mon == monitor) {
		c->overlay_anchor = CLAMP(anchor, 0, 3);
		c->tags = monitor->tagset[monitor->seltags];
		if (!wlr_box_equal(&c->geom, &target))
			resize_client(self, c, target, FALSE);
		wlr_scene_node_raise_to_top(&c->scene->node);
		gowl_compositor_focus_client(self, c, TRUE);
		return;
	}

	if (visible) {
		GowlMonitor *left_mon = NULL;
		gboolean     taken = FALSE;

		/* Taking an ordinary window back as an overlay -- a dropdown
		 * whose module was switched off and on again, or whose window
		 * unmapped and mapped again, both of which release it -- needs
		 * what gowl_compositor_adopt_overlay() does besides the flag:
		 * record what release gives back, leave the taskbars, and
		 * re-tile the output it leaves.  Only the flag used to be set, so
		 * the window stayed on taskbars as a normal one and a later
		 * release restored state recorded for some earlier life. */
		if (!c->isoverlay && g_list_find(self->clients, c) != NULL
		    && c != self->mapping_client) {
			if (c->isfullscreen)
				setfullscreen(self, c, FALSE);
			gowl_compositor_abandon_interactive(self, c);
			c->overlay_was_floating = c->isfloating;
			c->overlay_float_box = c->geom;
			if (c->mon != NULL) {
				c->overlay_float_box.x -= c->mon->w.x;
				c->overlay_float_box.y -= c->mon->w.y;
			}
			c->overlay_group = 0;
			left_mon = c->mon;
			taken = TRUE;
		}
		if (!c->isoverlay || c->mon != monitor || !wlr_box_equal(&c->geom, &target)) {
			gowl_effects_client_event(self, c, GOWL_SCENE_EFFECT_DESTROY, NULL, FALSE);
			c->isoverlay = TRUE;
			c->isfloating = TRUE;
			c->isfullscreen = FALSE;
			c->mon = monitor;
			resize_client(self, c, target, FALSE);
		}
		/* Shown, it is on whatever the output is viewing. */
		c->tags = monitor->tagset[monitor->seltags];
		c->overlay_anchor = CLAMP(anchor, 0, 3);
		wlr_scene_node_reparent(&c->scene->node, self->layers[GOWL_SCENE_LAYER_OVERLAY]);
		wlr_scene_node_raise_to_top(&c->scene->node);
		if (taken) {
			gowl_foreign_toplevel_client_relist(self, c, FALSE);
			if (left_mon != NULL)
				gowl_compositor_arrange(self, left_mon);
		}
	} else {
		c->tags = 0;
	}
	c->overlay_visible = visible;
	handled = gowl_effects_client_event(self, c, visible
		? GOWL_SCENE_EFFECT_OVERLAY_SHOW : GOWL_SCENE_EFFECT_OVERLAY_HIDE, NULL, FALSE);
	if (!handled)
		wlr_scene_node_set_enabled(&c->scene->node, visible);
	if (visible) {
		gowl_compositor_focus_client(self, c, TRUE);
	} else if (self->wlr_seat != NULL
	           && self->wlr_seat->keyboard_state.focused_surface == client_surface(c)) {
		gowl_compositor_focus_client(self, focustop(self, self->selmon), TRUE);
	}
}

/**
 * gowl_compositor_adopt_overlay:
 * @self: the compositor
 * @c: a mapped, managed client
 * @group: overlay group, non-zero
 *
 * Takes @c out of tiling and floating management as a hidden overlay,
 * which its adopter shows and hides with gowl_compositor_present_overlay().
 * What it was -- floating or not, and where -- is recorded for
 * gowl_compositor_release_overlay() to give back.  See the header.
 *
 * Returns: %TRUE if @c was adopted
 */
gboolean
gowl_compositor_adopt_overlay(
	GowlCompositor *self,
	GowlClient     *c,
	guint           group
){
	GowlMonitor *mon;
	gboolean     had_focus;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(c), FALSE);
	g_return_val_if_fail(group != 0, FALSE);

	/* Only an ordinary mapped window: an overlay already has an owner,
	 * an embedded client belongs to its host, an override-redirect popup
	 * to the window that opened it, and a client that is not in the list
	 * is not mapped. */
	if (c->isoverlay || c->isembedded || client_is_unmanaged(c)
	    || g_list_find(self->clients, c) == NULL)
		return FALSE;

	had_focus = gowl_compositor_get_focused_client(self) == c;
	mon = c->mon;

	/* Fullscreen is a layer and a geometry of its own.  Leave it first,
	 * so what is recorded below is the window's own state. */
	if (c->isfullscreen)
		setfullscreen(self, c, FALSE);

	/* A window being dragged is let go of, as it is on unmap. */
	gowl_compositor_abandon_interactive(self, c);

	/* What release gives back: floating or not, and where, relative to
	 * the output's window area so it can come back on another output. */
	c->overlay_was_floating = c->isfloating;
	c->overlay_float_box = c->geom;
	if (mon != NULL) {
		c->overlay_float_box.x -= mon->w.x;
		c->overlay_float_box.y -= mon->w.y;
	}

	/* End any tile animation: from here the overlay's owner presents it. */
	gowl_effects_client_event(self, c, GOWL_SCENE_EFFECT_DESTROY, NULL, FALSE);

	c->isoverlay = TRUE;
	c->overlay_visible = FALSE;
	c->overlay_group = group;
	c->isfloating = TRUE;
	c->tags = 0;
	/* Off the taskbars: an overlay is shown and hidden by its owner,
	 * and an entry for a hidden scratchpad window would be a lie. */
	gowl_foreign_toplevel_client_relist(self, c, FALSE);
	if (c->scene != NULL) {
		wlr_scene_node_reparent(&c->scene->node,
		                        self->layers[GOWL_SCENE_LAYER_OVERLAY]);
		wlr_scene_node_set_enabled(&c->scene->node, FALSE);
	}

	/* Close the gap it leaves, and hand its focus on. */
	gowl_compositor_arrange(self, mon);
	if (had_focus)
		gowl_compositor_focus_client(self, focustop(self, self->selmon), TRUE);
	return TRUE;
}

/**
 * gowl_compositor_release_overlay:
 * @self: the compositor
 * @c: an overlay client
 * @monitor: (nullable): where it goes; %NULL for the selected output
 *
 * The inverse of gowl_compositor_adopt_overlay().  See the header.
 *
 * Returns: %TRUE if @c was an overlay and has been released
 */
gboolean
gowl_compositor_release_overlay(
	GowlCompositor *self,
	GowlClient     *c,
	GowlMonitor    *monitor
){
	struct wlr_box box;
	GowlMonitor *old_mon;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_CLIENT(c), FALSE);

	if (!c->isoverlay)
		return FALSE;

	/* No longer mapped -- the unmap path lands here.  Nothing is on
	 * screen to place, so only the overlay state goes, and a later map
	 * treats the window like any other. */
	if (g_list_find(self->clients, c) == NULL) {
		c->isoverlay = FALSE;
		c->overlay_visible = FALSE;
		c->overlay_group = 0;
		c->isfloating = c->overlay_was_floating;
		return TRUE;
	}

	if (monitor == NULL)
		monitor = self->selmon != NULL ? self->selmon : c->mon;

	/* End the overlay slide: the window is placed from rest. */
	gowl_effects_client_event(self, c, GOWL_SCENE_EFFECT_DESTROY, NULL, FALSE);

	c->isoverlay = FALSE;
	c->overlay_visible = FALSE;
	c->overlay_group = 0;
	c->isfullscreen = FALSE;
	c->isfloating = c->overlay_was_floating;
	/* Back on the taskbars; the handle is made on the output it is
	 * leaving and moved below with the rest of setmon()'s work. */
	gowl_foreign_toplevel_client_relist(self, c, FALSE);
	/* The parts of setmon() that are not placement -- the placement
	 * is below, from the box it floated in: the foreign-toplevel handle
	 * moves to the new output, and the output it leaves re-tiles.  Only
	 * c->mon used to be assigned, so a taskbar went on listing the
	 * window on the output it had left. */
	old_mon = c->mon;
	c->mon = monitor;
	c->tags = monitor != NULL ? monitor->tagset[monitor->seltags] : 0;
	if (old_mon != monitor) {
		gowl_foreign_toplevel_client_monitor(c, old_mon, monitor);
		if (old_mon != NULL)
			gowl_compositor_arrange(self, old_mon);
	}

	if (c->isfloating) {
		/* Back where it floated, on whichever output it lands on. */
		box = c->overlay_float_box;
		if (monitor != NULL) {
			box.x += monitor->w.x;
			box.y += monitor->w.y;
		}
		if (c->scene != NULL) {
			wlr_scene_node_reparent(&c->scene->node,
			                        self->layers[GOWL_SCENE_LAYER_FLOAT]);
			resize_client(self, c, box, FALSE);
		} else {
			c->geom = box;
		}
	} else if (c->scene != NULL) {
		wlr_scene_node_reparent(&c->scene->node,
		                        self->layers[GOWL_SCENE_LAYER_TILE]);
	}

	/* arrange() turns it on -- it is visible on the tags just given --
	 * and the layout gives a tiled window its place. */
	gowl_compositor_arrange(self, monitor);
	return TRUE;
}

/*
 * panel_order:
 *
 * Left to right by where a window is drawn, then top to bottom -- the
 * order a panel's columns are read in.  For g_ptr_array_sort(), which is
 * stable, so windows drawn in the same place keep the client-list order.
 */
static gint
panel_order(
	gconstpointer a,
	gconstpointer b
){
	const GowlClient *ca = *(GowlClient *const *)a;
	const GowlClient *cb = *(GowlClient *const *)b;

	if (ca->geom.x != cb->geom.x)
		return ca->geom.x < cb->geom.x ? -1 : 1;
	if (ca->geom.y != cb->geom.y)
		return ca->geom.y < cb->geom.y ? -1 : 1;
	return 0;
}

/*
 * panel_step:
 * @self: the compositor
 * @from: a window in a panel -- an overlay group other than 0
 * @direction: > 0 to the right, otherwise to the left
 * @wrap: whether a step off either end comes round to the other
 *
 * The window beside @from in its panel: the members of @from's group
 * shown on the selected output, in panel_order().  @from itself when
 * there is nothing that way.
 */
static GowlClient *
panel_step(
	GowlCompositor *self,
	GowlClient     *from,
	gint            direction,
	gboolean        wrap
){
	GPtrArray  *row;
	GowlClient *to;
	GList      *l;
	guint       at;
	guint       i;

	row = g_ptr_array_new();
	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;

		if (c == from
		    || (VISIBLEON(c, self->selmon)
		        && gowl_focus_stack_accepts(from->overlay_group,
		                                    c->overlay_group)))
			g_ptr_array_add(row, c);
	}
	g_ptr_array_sort(row, panel_order);

	at = 0;
	for (i = 0; i < row->len; i++) {
		if (g_ptr_array_index(row, i) == from) {
			at = i;
			break;
		}
	}
	to = from;
	if (direction > 0) {
		if (at + 1 < row->len)
			to = (GowlClient *)g_ptr_array_index(row, at + 1);
		else if (wrap)
			to = (GowlClient *)g_ptr_array_index(row, 0);
	} else {
		if (at > 0)
			to = (GowlClient *)g_ptr_array_index(row, at - 1);
		else if (wrap)
			to = (GowlClient *)g_ptr_array_index(row, row->len - 1);
	}
	g_ptr_array_unref(row);
	return to;
}

/**
 * gowl_compositor_panel_neighbour:
 * @self: the compositor
 * @from: the client a step starts from
 * @direction: > 0 to the right, otherwise to the left
 *
 * See the header.
 *
 * Returns: (transfer none) (nullable): the target, or %NULL if @from is
 *   not in a panel
 */
GowlClient *
gowl_compositor_panel_neighbour(
	GowlCompositor *self,
	GowlClient     *from,
	gint            direction
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(GOWL_IS_CLIENT(from), NULL);

	if (!from->isoverlay || from->overlay_group == 0)
		return NULL;
	return panel_step(self, from, direction, FALSE);
}

/**
 * gowl_compositor_stack_neighbour:
 * @self: the compositor
 * @from: the client a focus-stack step starts from
 * @direction: > 0 forward through the client list, otherwise back
 *
 * See the header.
 *
 * Returns: (transfer none) (nullable): the target, or %NULL if @from is
 *   not in the client list
 */
GowlClient *
gowl_compositor_stack_neighbour(
	GowlCompositor *self,
	GowlClient     *from,
	gint            direction
){
	GList *start;
	GList *l;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(GOWL_IS_CLIENT(from), NULL);

	start = g_list_find(self->clients, from);
	if (start == NULL)
		return NULL;

	/* A panel's windows sit side by side in columns, so a step there goes
	 * to the next column along, the order they are read in -- not the next
	 * in map order, which jumps about once a window was sent out of turn. */
	if (from->isoverlay && from->overlay_group != 0)
		return panel_step(self, from, direction, TRUE);

	/* Walk the client list from @from, wrapping at either end, to the
	 * first client visible on the selected output and in @from's overlay
	 * group.  Arriving back at @from means nothing else qualified. */
	for (l = start;;) {
		GowlClient *found;

		if (direction > 0)
			l = l->next != NULL ? l->next : self->clients;
		else
			l = l->prev != NULL ? l->prev : g_list_last(self->clients);
		if (l == start)
			return from;

		found = (GowlClient *)l->data;
		if (VISIBLEON(found, self->selmon)
		    && gowl_focus_stack_accepts(from->overlay_group,
		                                found->overlay_group))
			return found;
	}
}

/**
 * gowl_compositor_prefloat_pid_with_hint:
 *
 * Registers a pid+geometry+layer hint and optional on_mapped
 * callback.  Dropdown-style: reparents and sizes the client on
 * first map without marking it embedded or hiding it.
 */
void
gowl_compositor_prefloat_pid_with_hint(
	GowlCompositor         *self,
	pid_t                   pid,
	gint                    x,
	gint                    y,
	gint                    width,
	gint                    height,
	gint                    layer,
	GowlPrefloatMappedFunc  on_mapped,
	gpointer                user_data
){
	GowlPrefloatHintEntry entry;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(layer >= 0 && layer < GOWL_SCENE_LAYER_COUNT);

	entry.pid         = pid;
	entry.geom.x      = x;
	entry.geom.y      = y;
	entry.geom.width  = width;
	entry.geom.height = height;
	entry.layer       = layer;
	entry.on_mapped   = on_mapped;
	entry.user_data   = user_data;

	g_array_append_val(self->prefloat_hints, entry);
}

/**
 * gowl_compositor_reparent_client:
 *
 * Moves a client's scene node to the specified scene layer.
 */
void
gowl_compositor_reparent_client(
	GowlCompositor *self,
	GowlClient     *client,
	gint            layer
){
	struct wlr_scene_tree *target;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(client));
	g_return_if_fail(layer >= 0 && layer < GOWL_SCENE_LAYER_COUNT);

	target = self->layers[layer];
	if (target != NULL && client->scene != NULL)
		wlr_scene_node_reparent(&client->scene->node, target);
}

/**
 * gowl_compositor_apply_fx_optout:
 * @self: a #GowlCompositor
 * @client: a client being mapped
 *
 * Switches the window effects off for @client when its process, its
 * ancestry or its app_id says they should be.
 *
 * What it sets is the three rule flags the effect modules already
 * honour -- no backdrop, no shadow, no animation -- rather than a flag
 * of its own, so nothing downstream had to learn about this: a Steam
 * game and a window covered by a `no-blur' rule look identical to the
 * modules, which is right, because they want the same thing.
 *
 * It also pins the window fully opaque (gowl_client_set_pinned_alpha()),
 * so the alpha module's focus dimming leaves it alone -- unless a rule
 * already pinned an opacity of its own.
 *
 * Never CLEARS a flag.  A rule that switched an effect off stays off;
 * this only ever adds.
 */
void
gowl_compositor_apply_fx_optout(
	GowlCompositor *self,
	GowlClient     *client
){
	const gchar *list = NULL;
	guint        flags;
	guint        want;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(client));

	want = GOWL_CLIENT_RULE_NO_BLUR
	       | GOWL_CLIENT_RULE_NO_SHADOW
	       | GOWL_CLIENT_RULE_NO_ANIM;
	flags = client->rule_flags;
	if ((flags & want) == want)
		return;

	if (self->config != NULL)
		list = gowl_config_get_no_fx_apps(self->config);

	if (!gowl_fx_optout_for_pid(gowl_client_get_pid(client),
	                            client->app_id, list))
		return;

	client->rule_flags = flags | want;
	/* No effects includes the translucency of focus dimming: a game
	 * at 90% opacity shows the desktop through it.  Pinned so the
	 * alpha module keeps it -- unless a rule already pinned a value of
	 * its own, which wins as the flags above never clear a rule's. */
	if (gowl_client_get_pinned_alpha(client) <= 0.0f)
		gowl_client_set_pinned_alpha(client, 1.0f);
	g_debug("fx: no effects for '%s' (pid %d)",
	        client->app_id != NULL ? client->app_id : "(no app_id)",
	        (gint)gowl_client_get_pid(client));
}

/**
 * gowl_compositor_get_client_below:
 * @self: a #GowlCompositor
 * @client: (nullable): a client
 *
 * Whether @client is a floating window currently drawn BEHIND the
 * tiling.
 *
 * Returns: %TRUE when it is
 */
gboolean
gowl_compositor_get_client_below(
	GowlCompositor *self,
	GowlClient     *client
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	return client != NULL && client->isbelow;
}

/**
 * gowl_compositor_set_client_below:
 * @self: a #GowlCompositor
 * @client: (nullable): the window to push behind the tiling or pull back
 * @below: %TRUE to put it behind, %FALSE to put it back on top
 *
 * Moves one floating window between "above the tiling" and "below it".
 *
 * Refused, silently, for anything the stacking is not the user's to
 * decide: a TILED window is already in the tiling and has no "behind"
 * to go to; a FULLSCREEN one is by definition in front; an OVERLAY
 * (a scratchpad or a dropdown) is placed by the module that owns it;
 * and an EMBEDDED one is placed by the host. Refusing rather than
 * half-applying matters because the keybind is a toggle -- a flag set
 * on a window that cannot honour it would make the next press appear
 * to do nothing.
 *
 * Focus is deliberately left alone.  The window the user just pushed
 * behind the tiling keeps the keyboard, which is what makes pressing
 * the same key again bring it back.
 */
void
gowl_compositor_set_client_below(
	GowlCompositor *self,
	GowlClient     *client,
	gboolean        below
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (client == NULL || client->isoverlay || client->isembedded)
		return;
	if (!client->isfloating || client->isfullscreen)
		return;
	if (client->isbelow == below)
		return;

	client->isbelow = below;
	/* Behind the tiling and above every floating window cannot both
	 * hold; the request that came last wins. */
	if (below)
		client->isabove = FALSE;
	client_restack(self, client);
}

/**
 * gowl_compositor_get_client_above:
 * @self: a #GowlCompositor
 * @client: (nullable): a window
 *
 * Whether @client is kept above every other floating window.
 *
 * Returns: %TRUE when it is
 */
gboolean
gowl_compositor_get_client_above(
	GowlCompositor *self,
	GowlClient     *client
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	return client != NULL && client->isabove;
}

/**
 * gowl_compositor_set_client_above:
 * @self: a #GowlCompositor
 * @client: (nullable): the window to keep on top, or to let go
 * @above: %TRUE to keep it above every other floating window, %FALSE
 *   to put it back among them
 *
 * Keeps one floating window above the others: "always on top".  It moves
 * to the ABOVE scene layer, so focusing, clicking or raising an ordinary
 * floating window -- which raises that window within the floating layer
 * -- can no longer cover it.  It stays under the top layer-shell layer
 * (bars, notifications), fullscreen windows and the lock: a window that
 * could cover the lock screen would be a way past it.
 *
 * Refused, silently, for the windows gowl_compositor_set_client_below()
 * refuses and for the same reasons: a TILED window has its place in the
 * layout, a FULLSCREEN one is in front already, an OVERLAY is its
 * module's, an EMBEDDED one is its host's.  Setting it clears "below".
 * Focus is left alone, so a bubble asking to stay on top does not take
 * the keyboard from the window the user is typing in.
 */
void
gowl_compositor_set_client_above(
	GowlCompositor *self,
	GowlClient     *client,
	gboolean        above
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (client == NULL || client->isoverlay || client->isembedded)
		return;
	if (!client->isfloating || client->isfullscreen)
		return;
	if (client->isabove == above)
		return;

	client->isabove = above;
	if (above)
		client->isbelow = FALSE;
	client_restack(self, client);
}

/**
 * gowl_compositor_toggle_below_all:
 * @self: a #GowlCompositor
 * @monitor: (nullable): the output to act on; %NULL means the selected one
 *
 * Pushes every floating window VISIBLE on @monitor behind the tiling,
 * or brings them all back.
 *
 * The direction is decided by the windows rather than by a stored flag,
 * so the key does the useful thing from any state: if ANY of them is
 * still on top they all go down, and only once every one of them is
 * down does the key bring them all back.  A remembered "all-down" bit
 * would go out of step the first time one window was toggled on its
 * own, and the next press would then appear to do nothing.
 *
 * Only what is on screen: a floating window on a tag nobody is looking
 * at is not in front of anything, and quietly re-stacking it would be a
 * surprise waiting on the next tag switch.
 */
void
gowl_compositor_toggle_below_all(
	GowlCompositor *self,
	GowlMonitor    *monitor
){
	GList   *l;
	gboolean want = FALSE;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (monitor == NULL)
		monitor = self->selmon;
	if (monitor == NULL)
		return;

	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;

		if (!c->isfloating || c->isfullscreen || c->isoverlay
		    || c->isembedded || !VISIBLEON(c, monitor))
			continue;
		if (!c->isbelow) {
			want = TRUE;
			break;
		}
	}

	gowl_compositor_set_all_below(self, monitor, want);
}

/**
 * gowl_compositor_set_all_below:
 * @self: a #GowlCompositor
 * @monitor: (nullable): the output to act on; %NULL means the selected one
 * @below: %TRUE to push them behind the tiling, %FALSE to bring them back
 *
 * gowl_compositor_toggle_below_all() with the direction decided by the
 * caller rather than by what is on screen -- what a bind with an
 * explicit "on" or "off" argument runs.
 */
void
gowl_compositor_set_all_below(
	GowlCompositor *self,
	GowlMonitor    *monitor,
	gboolean        below
){
	GList *l;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (monitor == NULL)
		monitor = self->selmon;
	if (monitor == NULL)
		return;

	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;

		if (!VISIBLEON(c, monitor))
			continue;
		gowl_compositor_set_client_below(self, c, below);
	}
}

/**
 * gowl_compositor_resize_client:
 *
 * Public wrapper around the internal resize_client().
 * Positions and sizes a client in the scene graph.
 */
void
gowl_compositor_resize_client(
	GowlCompositor *self,
	GowlClient     *client,
	gint            x,
	gint            y,
	gint            width,
	gint            height
){
	struct wlr_box geo;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(client));

	geo.x = x;
	geo.y = y;
	geo.width = width;
	geo.height = height;
	resize_client(self, client, geo, TRUE);
}

/**
 * gowl_compositor_set_floating:
 *
 * Public wrapper around the internal setfloating().  Flips
 * the float flag, reparents the scene node to the appropriate
 * layer, and re-arranges the client's monitor so the tile
 * layout reflects the new state.
 */
gboolean
gowl_compositor_client_is_grabbed(GowlCompositor *self, GowlClient *client)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	if (client == NULL || self->grabbed_client != client)
		return FALSE;
	/* PRESSED is a button held with no drag started, which is not a
	 * grab yet -- treating it as one would freeze a backdrop for as
	 * long as somebody rested a finger on the button. */
	return self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	       || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE;
}

/**
 * gowl_compositor_client_is_resizing:
 * @self: (nullable): a #GowlCompositor
 * @client: (nullable): a #GowlClient
 *
 * See the header.
 *
 * Returns: %TRUE while @client is being resized by the pointer
 */
gboolean
gowl_compositor_client_is_resizing(
	GowlCompositor *self,
	GowlClient     *client
){
	if (self == NULL || !GOWL_IS_COMPOSITOR(self) || client == NULL)
		return FALSE;
	return self->grabbed_client == client
	       && self->cursor_mode == GOWL_CURSOR_MODE_RESIZE;
}

void
gowl_compositor_set_floating(
	GowlCompositor *self,
	GowlClient     *client,
	gboolean        floating
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(client));

	setfloating(self, client, floating);
}

/**
 * gowl_compositor_reparent_client_to_client:
 *
 * Reparents child's scene node into parent's scene tree.
 * After this call, child renders as part of parent and
 * its position is relative to parent's top-left corner.
 */
void
gowl_compositor_reparent_client_to_client(
	GowlCompositor *self,
	GowlClient     *child,
	GowlClient     *parent
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(child));
	g_return_if_fail(GOWL_IS_CLIENT(parent));

	if (child->scene != NULL && parent->scene != NULL)
		wlr_scene_node_reparent(&child->scene->node, parent->scene);
}

/**
 * gowl_compositor_position_embedded:
 *
 * Positions and sizes an embedded client within its parent's
 * scene tree.  No bounds checking — coordinates are parent-relative.
 */
void
gowl_compositor_position_embedded(
	GowlCompositor *self,
	GowlClient     *client,
	gint            x,
	gint            y,
	gint            width,
	gint            height
){
	struct wlr_box clip;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(client));

	/* Defend against "stale client" calls: a client can be
	 * referenced from outside (e.g. an Emacs buffer-local) after
	 * its wlroots scene graph has been torn down by an unmap
	 * dispatch.  The GObject stays alive while the ref exists;
	 * its scene / scene_surface / xdg_toplevel pointers do NOT.
	 * Without these guards callers that try to reposition an
	 * already-unmapped embed NULL-deref inside
	 * wlr_scene_node_set_position(). */
	if (client->scene == NULL || client->scene_surface == NULL
	    || client->xdg_toplevel == NULL)
		return;

	client->geom.x = x;
	client->geom.y = y;
	client->geom.width = width;
	client->geom.height = height;

	/* Move scene node (parent-relative) */
	wlr_scene_node_set_position(&client->scene->node, x, y);
	wlr_scene_node_set_position(&client->scene_surface->node,
	                            (gint)client->bw, (gint)client->bw);
	client_place_popups(client);

	/* Request the client to render at this size */
	client->resize = wlr_xdg_toplevel_set_size(client->xdg_toplevel,
	    width - 2 * (gint)client->bw,
	    height - 2 * (gint)client->bw);

	/* Clip to content area (exclude CSD shadows). xdg_toplevel
	 * may no longer have a valid base surface if the client is
	 * in the middle of unmap; bail if so. */
	if (client->xdg_toplevel->base == NULL)
		return;
	clip.x = client->xdg_toplevel->base->geometry.x;
	clip.y = client->xdg_toplevel->base->geometry.y;
	clip.width  = width - 2 * (gint)client->bw;
	clip.height = height - 2 * (gint)client->bw;
	wlr_scene_subsurface_tree_set_clip(&client->scene_surface->node, &clip);

	/* Embed path bypasses resize_client(), so the decorator hook
	   never ran at the new dimensions.  Refresh it here so any
	   active decoration (e.g. roundcorners) follows the embed
	   geometry instead of staying at the stale tiled size. */
	gowl_compositor_refresh_client_decoration(self, client);
}

void
gowl_compositor_refresh_client_decoration(
	GowlCompositor *self,
	GowlClient     *client
){
	GowlClientDecorator *dec;
	const float         *color;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(client));

	if (self->module_mgr == NULL)
		return;

	/* A compositor with no module manager -- a test fixture, or an
	 * embedder that loads none -- has no decorator, and asking for one
	 * is a critical rather than a NULL. */
	dec = self->module_mgr != NULL
	      ? (GowlClientDecorator *)gowl_module_manager_get_decorator(
	            self->module_mgr)
	      : NULL;
	if (dec == NULL)
		return;

	if (client->bw == 0 || client->geom.width <= 0
	    || client->geom.height <= 0) {
		gowl_client_decorator_destroy_decoration(dec, client);
		return;
	}

	color = (client == gowl_compositor_get_focused_client(self))
	        ? self->focus_color : self->unfocus_color;
	gowl_client_decorator_render_decoration(
		dec, client, client->geom.width, client->geom.height,
		client->bw, color);
}

/**
 * gowl_compositor_focus_client:
 *
 * Focuses client @c.  Updates borders, activates the surface,
 * sends keyboard focus, and manages the focus stack.
 * Ported from dwl's focusclient().
 */
void
gowl_compositor_focus_client(
	GowlCompositor *self,
	GowlClient     *c,
	gboolean        lift
){
	struct wlr_surface *old;
	struct wlr_keyboard *kb;
	GowlFocusDecision decision;

	/* A compositor that has not been started has no seat, so there is
	 * nothing to focus through -- and this used to dereference it. */
	if (self->wlr_seat == NULL)
		return;

	/*
	 * One gate for every guard.  The decision itself is pure logic in
	 * gowl-focus-rules.c so the truth table can be unit-tested; all
	 * this does is gather the inputs.  Guards, in order of authority:
	 * a locked session, an embedded (host-driven) target, a passive
	 * X11 popup (a menu or tooltip that never asked for the keyboard),
	 * a keyboard-interactive layer surface holding the keyboard, and an
	 * X11 override-redirect popup holding an exclusive grab.
	 */
	decision = gowl_focus_decide(
		self->locked,
		c != NULL && gowl_client_get_embedded(c),
		c != NULL && client_is_unmanaged(c) && !client_wants_focus(c),
		layer_grab_active(self),
		self->exclusive_focus != NULL
		&& client_wants_focus(self->exclusive_focus),
		c != NULL && c == self->exclusive_focus);

	if (decision != GOWL_FOCUS_ALLOW) {
		g_debug("focus_client: %s",
		        gowl_focus_decision_to_string(decision));
		return;
	}

	if (c != NULL && c->isoverlay && !c->overlay_visible)
		return;

	/*
	 * Raise client in stacking order if requested.
	 *
	 * Not for a window pushed behind the tiling: the user put it there
	 * ON PURPOSE and then has to focus it to bring it back, so a raise
	 * on focus would undo the feature with the keystroke that is
	 * supposed to precede undoing it.  Two sunk windows keep their
	 * relative order for the same reason -- there is no "top of the
	 * bottom" to raise to.
	 */
	if (c != NULL && lift && !c->isbelow)
		wlr_scene_node_raise_to_top(&c->scene->node);

	old = self->wlr_seat->keyboard_state.focused_surface;

	/* Already focused */
	if (c != NULL && client_surface(c) != NULL &&
	    client_surface(c) == old)
		return;

	/* Put the new client atop the focus stack and select its monitor.
	 * Unmanaged X11 surfaces (override-redirect popups) are not in the
	 * focus stack and have no monitor assignment -- skip the bookkeeping
	 * so we neither corrupt fstack nor clobber selmon with NULL, but
	 * still grant them keyboard focus below. */
	if (c != NULL && !client_is_unmanaged(c)) {
		self->fstack = g_list_remove(self->fstack, c);
		self->fstack = g_list_prepend(self->fstack, c);
		self->selmon = c->mon;
		c->isurgent = FALSE;

		/* Set focused border colour */
		if (self->wlr_seat->drag == NULL)
			client_set_border_color(self, c, self->focus_color);
	}

	/* Deactivate old client */
	if (old != NULL) {
		struct wlr_xdg_toplevel *old_toplevel;
#ifdef GOWL_HAVE_XWAYLAND
		struct wlr_xwayland_surface *old_xsurface;
#endif

		old_toplevel = wlr_xdg_toplevel_try_from_wlr_surface(old);
		if (old_toplevel != NULL) {
			/* Close any popups on the old focused client */
			struct wlr_xdg_popup *popup, *tmp;
			wl_list_for_each_safe(popup, tmp,
			                      &old_toplevel->base->popups, link)
				wlr_xdg_popup_destroy(popup);

			/* Deactivate + unfocus-colour the old client -- but NOT
			 * when the incoming client is a popup that wants focus.
			 * Deactivating the parent of a just-opened menu makes Qt
			 * (Zoom's "Leave meeting" dialog) and wine (winecfg) treat
			 * it as "clicked away" and dismiss their own popup in
			 * ~0.5s.  Ported from dwl's focusclient guard
			 * `(!c || !client_wants_focus(c))`. */
			if ((c == NULL || client_surface(c) != old)
			    && (c == NULL || !client_wants_focus(c))) {
				GowlClient *old_c;

				old_c = (GowlClient *)old_toplevel->base->data;
				if (old_c != NULL) {
					client_set_border_color(self, old_c, self->unfocus_color);
					gowl_foreign_toplevel_client_activated(old_c, FALSE);
				}
				wlr_xdg_toplevel_set_activated(old_toplevel, FALSE);
			}
		}
#ifdef GOWL_HAVE_XWAYLAND
		old_xsurface = wlr_xwayland_surface_try_from_wlr_surface(old);
		/* Same guard as the xdg path: skip deactivation when the new
		 * client wants focus (else Zoom/winecfg dismiss their popup),
		 * and never deactivate an already-unmanaged old surface
		 * (dwl's `!client_is_unmanaged(old_c)`). */
		if (old_xsurface != NULL
		    && !old_xsurface->override_redirect
		    && (c == NULL || client_surface(c) != old)
		    && (c == NULL || !client_wants_focus(c))) {
			GowlClient *old_c;

			old_c = (GowlClient *)old_xsurface->data;
			if (old_c != NULL) {
				client_set_border_color(self, old_c,
				                        self->unfocus_color);
				gowl_foreign_toplevel_client_activated(old_c, FALSE);
			}
			wlr_xwayland_surface_activate(old_xsurface, FALSE);
		}
#endif
	}

	if (c == NULL) {
		/* Nothing has the keyboard now, so nothing holds the pointer. */
		pointer_confine_focus_changed(self, NULL);

		/* No client: clear focus */
		wlr_seat_keyboard_notify_clear_focus(self->wlr_seat);
		gowl_shortcuts_inhibit_sync(self);

		if (self->seat != NULL)
			gowl_seat_set_focused_client(self->seat, NULL);
		g_signal_emit(self, compositor_signals[SIGNAL_FOCUS_CHANGED],
		              0, NULL);
		raise_all_client_popups(self);

		/* Push empty title to IPC subscribers */
		if (self->ipc != NULL) {
			gowl_ipc_push_event(self->ipc, "EVENT title ");
			gowl_ipc_push_event(self->ipc, "EVENT focus 0");
		}
		return;
	}

	/* Move, take or let go of a pointer confinement BEFORE pointer focus
	 * is resolved, so the motionnotify below already sees the new box
	 * rather than pulling the cursor into the old one. */
	pointer_confine_focus_changed(self, c);

	/* Restore pointer focus */
	gowl_compositor_motionnotify(self, 0);

	/* Focus the client's surface */
	kb = wlr_seat_get_keyboard(self->wlr_seat);
	if (kb != NULL)
		wlr_seat_keyboard_notify_enter(self->wlr_seat,
		                               client_surface(c),
		                               kb->keycodes, kb->num_keycodes,
		                               &kb->modifiers);
	else
		wlr_seat_keyboard_notify_enter(self->wlr_seat,
		                               client_surface(c),
		                               NULL, 0, NULL);

	/* Activate the surface */
#ifdef GOWL_HAVE_XWAYLAND
	if (client_is_x11(c))
		wlr_xwayland_surface_activate(c->xwayland_surface, TRUE);
	else
#endif
		wlr_xdg_toplevel_set_activated(c->xdg_toplevel, TRUE);
	gowl_foreign_toplevel_client_activated(c, TRUE);
	gowl_shortcuts_inhibit_sync(self);

	/* Sync GowlSeat focused client (emits seat "focus-changed" signal) */
	if (self->seat != NULL)
		gowl_seat_set_focused_client(self->seat, c);

	/* Let the selected layout reveal an offscreen focused client. */
	gowl_compositor_scroll_to_client(self, c);

	/* Emit compositor-level focus-changed signal */
	g_signal_emit(self, compositor_signals[SIGNAL_FOCUS_CHANGED], 0, c);
	raise_all_client_popups(self);

	/* Push title to IPC subscribers */
	if (self->ipc != NULL) {
		gowl_ipc_push_event(self->ipc, "EVENT title %s",
		                     c->title != NULL ? c->title : "");
		gowl_ipc_push_event(self->ipc, "EVENT focus %u", c->id);
	}
}

/*
 * gowl_compositor_tiling_clients:
 *
 * The visible, tiled, non-fullscreen clients on a monitor, in stack
 * order.  Every layout starts from this list, and a module layout
 * receives it rather than walking the compositor's client list itself
 * (which it cannot see).
 */
void
gowl_compositor_place_client(GowlCompositor *self, GowlClient *client,
                              gint x, gint y, gint width, gint height)
{
	struct wlr_box geo;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(client != NULL);

	geo.x = x;
	geo.y = y;
	geo.width = width;
	geo.height = height;
	resize_client(self, client, geo, FALSE);
}

GList *
gowl_compositor_tiling_clients(GowlCompositor *self, GowlMonitor *m)
{
	GList *out = NULL, *l;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;

		if (VISIBLEON(c, m) && !c->isfloating && !c->isfullscreen)
			out = g_list_prepend(out, c);
	}
	return g_list_reverse(out);
}

/* -----------------------------------------------------------
 * Output (monitor) callbacks
 * ----------------------------------------------------------- */

/**
 * apply_monitor_yaml_config:
 *
 * Looks up the named output in the YAML `monitors:` mapping and
 * applies each set field (mode/refresh/position/scale/enabled/
 * transform) to @m via the corresponding gowl_monitor_set_*
 * setters.  No-op if @self has no config or no entry exists for
 * the output.  Called from both #on_new_output (so YAML applies
 * the moment an output appears) and the reload path (so changes
 * take effect on `M-x cmacs-gowl-reload-config`).
 *
 * Each setter conditionally fires only if the corresponding YAML
 * field was actually set -- the sentinel-driven design lets users
 * cherry-pick (e.g. `transform: 90` alone is valid).
 */
static void
apply_monitor_yaml_config(GowlCompositor *self, GowlMonitor *m)
{
	const GowlMonitorConfig *mc;
	const gchar *name;

	if (self == NULL || self->config == NULL || m == NULL
	    || m->wlr_output == NULL)
		return;

	name = m->wlr_output->name;
	if (name == NULL)
		return;

	mc = gowl_config_lookup_monitor_config(self->config,
	                                       self->active_profile, name,
	                                       m->wlr_output->make,
	                                       m->wlr_output->model,
	                                       m->wlr_output->serial);
	if (mc == NULL)
		return;

	g_debug("apply_monitor_yaml_config: '%s' "
	        "w=%d h=%d refresh=%.1f x=%d y=%d "
	        "scale=%.2f transform=%d enabled=%d",
	        name, mc->width, mc->height, mc->refresh,
	        mc->x, mc->y, mc->scale, mc->transform, mc->enabled);

	/* On first and off last, so the mode, scale and position below
	 * land on a running output in the layout.  Applied after the
	 * enable, the mode is no longer undone by it; and a lid-closed
	 * panel (on is the lid policy's call, not the config's -- see
	 * gowl_compositor_update_lid_outputs()) keeps its mode for when it
	 * comes back, because gowl_monitor_set_mode() stores it on an
	 * output that is off. */
	if (mc->enabled == 1 && !monitor_lid_holds_off(self, m))
		gowl_compositor_set_output_enabled(self, m, TRUE);
	if (mc->width > 0 && mc->height > 0) {
		gint refresh_mhz = (gint)(mc->refresh * 1000.0);
		gowl_monitor_set_mode(m, mc->width, mc->height,
		                       refresh_mhz);
	}
	if (mc->scale > 0.0)
		gowl_monitor_set_scale(m, mc->scale);
	if (mc->transform >= 0 && mc->transform <= 7)
		gowl_monitor_set_transform(m, mc->transform);
	if (mc->x != G_MININT && mc->y != G_MININT)
		gowl_monitor_set_position(m, mc->x, mc->y);
	if (mc->enabled == 0)
		gowl_compositor_set_output_enabled(self, m, FALSE);
	/* HDR before adaptive sync: both end in an output commit, and a
	 * colour-space change is the one that has to be settled before the
	 * first frame is drawn in it. */
	if (mc->hdr == 0 || mc->hdr == 1) {
		if (mc->hdr == 1 && !gowl_monitor_supports_hdr(m))
			g_message("%s: the config asks for HDR, but the output "
			          "advertises no BT.2020 + PQ", name);
		else
			gowl_monitor_set_hdr(m, mc->hdr != 0);
	}

	/* Adaptive sync is applied from the frame handler, which knows
	 * whether a game is up; a plain on/off takes effect on the next
	 * frame.  A change of mode resets what the last commit did. */
	if (mc->vrr != m->vrr_mode) {
		m->vrr_mode = mc->vrr;
		if (mc->vrr < 0 && m->vrr_enabled) {
			struct wlr_output_state state;

			wlr_output_state_init(&state);
			wlr_output_state_set_adaptive_sync_enabled(&state, false);
			wlr_output_commit_state(m->wlr_output, &state);
			wlr_output_state_finish(&state);
			m->vrr_enabled = FALSE;
		}
		if (m->wlr_output != NULL)
			wlr_output_schedule_frame(m->wlr_output);
	}
}

/**
 * read_initial_lid_closed:
 *
 * Determine the laptop lid state at startup by reading the ACPI
 * /proc/acpi/button/lid/<dev>/state file.  libinput delivers no toggle
 * event for a switch that is already at rest, so this is the only
 * ordering-independent way to know the lid is shut when the compositor
 * launches.  Returns %FALSE (assume open) on any machine without an
 * ACPI lid button, which is the safe default.
 */
static gboolean
read_initial_lid_closed(void)
{
	const gchar *base = "/proc/acpi/button/lid";
	GDir        *dir;
	const gchar *name;
	gboolean     closed = FALSE;

	dir = g_dir_open(base, 0, NULL);
	if (dir == NULL)
		return FALSE;

	while ((name = g_dir_read_name(dir)) != NULL) {
		gchar *path;
		gchar *contents = NULL;

		path = g_build_filename(base, name, "state", NULL);
		if (g_file_get_contents(path, &contents, NULL, NULL)) {
			if (gowl_lid_parse_proc_state(contents))
				closed = TRUE;
			g_free(contents);
		}
		g_free(path);
		if (closed)
			break;
	}

	g_dir_close(dir);
	return closed;
}

/*
 * clients_rehome_orphans:
 * @self: the compositor
 *
 * Puts every mapped window that is on no output onto the selected one,
 * keeping its tags: dwl's updatemons() does this whenever the layout
 * changes.  A window loses its output when the last one goes -- a
 * single monitor power-cycled, a dock unplugged, the only screen
 * switched off -- and windows that map while there is no output at
 * all never had one.  Nothing gave them one back, so after a replug
 * every window was gone from the screen for good: on no output, it is
 * never arranged, drawn or focused.
 *
 * Called whenever an output joins the layout.  A no-op while there is
 * still no selected output.
 */
static void
clients_rehome_orphans(GowlCompositor *self)
{
	GList *l, *next;

	if (self->selmon == NULL)
		return;
	for (l = self->clients; l != NULL; l = next) {
		GowlClient *c = (GowlClient *)l->data;

		next = l->next;
		if (c->mon == NULL && c->scene != NULL)
			setmon(self, c, self->selmon, c->tags);
	}
}

/*
 * monitor_pick_other:
 * @self: the compositor
 * @m: an output that is leaving the layout
 *
 * The output to hand @m's windows and the selection to: the first
 * other one that is on and in the layout.  %NULL when there is none.
 */
static GowlMonitor *
monitor_pick_other(
	GowlCompositor *self,
	GowlMonitor    *m
){
	GList *k;

	for (k = self->monitors; k != NULL; k = k->next) {
		GowlMonitor *cand = (GowlMonitor *)k->data;

		/* A blanked output (DPMS) is a home too: its windows stay
		 * with it and it comes straight back.  Skipping it left the
		 * windows of a screen unplugged while the others slept on
		 * no output at all. */
		if (cand != m && gowl_monitor_is_usable(cand))
			return cand;
	}
	return NULL;
}

/*
 * monitor_leave_layout:
 * @self: the compositor
 * @m: an output that has just been switched off (its commit is done)
 *
 * Everything that has to follow an output being switched off, wherever
 * the switch came from -- the lid, an output-management client
 * (`wlr-randr --off', a display settings portal), the IPC: its
 * wallpaper goes, it leaves the output layout (so the cursor and new
 * windows cannot land on it), the selection moves to an output that is
 * still lit, and its windows move there too, keeping their tags.
 *
 * Only the lid did this.  An output switched off any other way kept
 * its windows, stayed the selected output, and took every new window
 * as well, all of it on a screen that showed nothing.
 *
 * The scene output is deliberately kept: the monitor stays in
 * self->monitors so it can come back, its module and bar nodes are
 * torn down asynchronously on the next bar tick, and destroying it
 * here once crashed in wlr_scene_output_commit().  A switched-off
 * output emits no frames, so it simply never commits again.
 */
static void
monitor_leave_layout(
	GowlCompositor *self,
	GowlMonitor    *m
){
	GList *l, *next;
	GowlMonitor *to;

	if (self->module_mgr != NULL)
		gowl_module_manager_dispatch_wallpaper_output_destroy(
			self->module_mgr, m);
	wlr_output_layout_remove(self->output_layout, m->wlr_output);
	m->in_layout = FALSE;

	if (self->selmon == m || self->selmon == NULL)
		self->selmon = monitor_pick_other(self, m);
	to = self->selmon;

	/* With nowhere to go they go nowhere (mon NULL), and are re-homed
	 * by clients_rehome_orphans() when an output comes back. */
	for (l = self->clients; l != NULL; l = next) {
		GowlClient *c = (GowlClient *)l->data;

		next = l->next;
		if (c->mon == m)
			setmon(self, c, to, c->tags);
	}

	/*
	 * And the effects, which otherwise never hear of it: a dark output
	 * emits no frames, and a frame hook is where a tube, a transition
	 * or the overview ends.  Their sheets stayed parked at its old
	 * rectangle, over whatever screen a profile moved there, holding
	 * the windows they hid.  After the windows have moved, so the
	 * re-tile of this output above cannot leave a backdrop entry
	 * behind; per-output state is rebuilt lazily when it comes back.
	 */
	gowl_effects_monitor_removed(self, m);

	/* Re-tile the survivor and re-focus its top client so the moved
	 * surfaces get a fresh configure and a valid output-enter on the
	 * live scene output, and so resume rendering. */
	if (self->selmon != NULL) {
		gowl_compositor_arrange(self, self->selmon);
		gowl_compositor_focus_client(self,
			focustop(self, self->selmon), TRUE);
	}
}

/*
 * monitor_join_layout:
 * @self: the compositor
 * @m: an output that has just been switched on (its commit is done)
 *
 * The other half of monitor_leave_layout(): back into the layout
 * (placed automatically; a caller with a position sets it after),
 * its kept scene output linked to the new layout output, selected if
 * nothing is, and any window left on no output brought onto it.  The
 * layout change this causes re-dispatches wallpaper and bar.  A no-op
 * for an output already in the layout.
 */
static void
monitor_join_layout(
	GowlCompositor *self,
	GowlMonitor    *m
){
	struct wlr_output_layout_output *lo;
	gboolean relink = TRUE;

	if (wlr_output_layout_get(self->output_layout, m->wlr_output) != NULL) {
		/* Already in the layout.  If the compositor did not think
		 * so, something put it there behind its back and its kept
		 * scene output is linked to nothing: link it below.  Either
		 * way the rest still has to happen -- windows with no
		 * output, the arrange -- or an output that was in the
		 * layout too early stays empty. */
		relink = !m->in_layout;
	} else if (m->has_pending_pos) {
		/* Where it was asked to be while it was away. */
		wlr_output_layout_add(self->output_layout, m->wlr_output,
		                      m->pending_x, m->pending_y);
	} else {
		wlr_output_layout_add_auto(self->output_layout, m->wlr_output);
	}
	m->has_pending_pos = FALSE;
	m->in_layout = TRUE;
	/* wlr_output_layout_remove() freed the old layout output and
	 * dropped the scene output's link to it.  add_auto made a fresh
	 * one; re-link the kept scene output so it tracks the layout again
	 * (otherwise it would be stuck at its last position, or at (0,0)
	 * if it never had one). */
	lo = wlr_output_layout_get(self->output_layout, m->wlr_output);
	if (relink && lo != NULL && self->scene_output_layout != NULL
	    && m->scene_output != NULL)
		wlr_scene_output_layout_add_output(self->scene_output_layout,
		                                   lo, m->scene_output);
	if (self->selmon == NULL)
		self->selmon = m;
	clients_rehome_orphans(self);
	gowl_compositor_arrange(self, m);
	gowl_compositor_focus_client(self, focustop(self, self->selmon), TRUE);
}

/**
 * gowl_compositor_set_output_enabled:
 * @self: the compositor
 * @m: an output
 * @enabled: on or off
 *
 * Switches an output on or off and does what has to follow, the way the
 * lid does: off leaves the layout and hands its windows and the
 * selection to an output still lit (monitor_leave_layout()), on joins
 * it again and takes in any window on no output
 * (monitor_join_layout()).  Output management, the IPC and the
 * `monitors:' config go through here; gowl_monitor_set_enabled() alone
 * only commits.
 *
 * Returns: %TRUE when the output took the change
 */
gboolean
gowl_compositor_set_output_enabled(
	GowlCompositor *self,
	GowlMonitor    *m,
	gboolean        enabled
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(GOWL_IS_MONITOR(m), FALSE);

	if (!gowl_monitor_set_enabled(m, enabled))
		return FALSE;
	if (enabled)
		monitor_join_layout(self, m);
	else if (m->in_layout
	         || wlr_output_layout_get(self->output_layout,
	                                  m->wlr_output) != NULL)
		monitor_leave_layout(self, m);
	return TRUE;
}

/*
 * gowl_monitor_is_usable:
 * @m: a monitor
 *
 * Whether windows, focus and the selection may go to @m: it is still
 * plugged in, in the output layout, and either lit or only blanked
 * (DPMS -- it stays in the layout with its windows and comes straight
 * back).  A lid-closed panel or an output switched off is not: it is
 * out of the layout and shows nothing.
 */
gboolean
gowl_monitor_is_usable(GowlMonitor *m)
{
	if (m == NULL || m->wlr_output == NULL || !m->in_layout)
		return FALSE;
	return m->wlr_output->enabled || m->powered_off;
}

/*
 * gowl_compositor_monitor_in_direction:
 * @self: the compositor
 * @from: the output to start from
 * @dir: > 0 for the next output in the list, otherwise the previous
 *
 * The next (or previous) output from @from, wrapping, that windows and
 * focus may go to (gowl_monitor_is_usable()).  The focus-monitor and
 * move-to-monitor actions walked the list raw, so docked with the lid
 * shut Super+. selected the dark panel -- new windows then mapped there
 * unseen -- and Super+Shift+. moved a window onto it, where it
 * vanished.  @from itself when there is no other.
 *
 * Returns: (transfer none): the output, or @from
 */
GowlMonitor *
gowl_compositor_monitor_in_direction(
	GowlCompositor *self,
	GowlMonitor    *from,
	gint            dir
){
	GList *cur, *k;

	cur = g_list_find(self->monitors, from);
	if (cur == NULL)
		return from;
	for (k = cur;;) {
		if (dir > 0)
			k = k->next != NULL ? k->next : self->monitors;
		else
			k = k->prev != NULL ? k->prev
			                    : g_list_last(self->monitors);
		if (k == cur)
			return from;
		if (gowl_monitor_is_usable((GowlMonitor *)k->data))
			return (GowlMonitor *)k->data;
	}
}

/*
 * lid_count_external_outputs:
 *
 * The external outputs the lid policy may count on.  A blanked one
 * (DPMS) counts: it was counted as absent, so an external dropping
 * hot-plug detection in standby -- common -- left "no external" and
 * lit the internal panel under the closed lid for the rest of the
 * night, with the departed screen's windows moved onto it.
 */
static gint
lid_count_external_outputs(GowlCompositor *self)
{
	GList *l;
	gint n = 0;

	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;

		if (m->wlr_output == NULL
		    || gowl_name_is_internal_panel(gowl_monitor_get_name(m)))
			continue;
		if (gowl_monitor_get_enabled(m)
		    || (m->powered_off && m->in_layout))
			n++;
	}
	return n;
}

/*
 * monitor_lid_holds_off:
 *
 * Whether the lid policy wants @m off right now: an internal panel
 * with the lid shut and an external to show things on.  Switching it
 * on anyway (the `monitors:' config saying `enabled: true') lit it
 * under the closed lid until the next lid or hotplug event.
 */
static gboolean
monitor_lid_holds_off(
	GowlCompositor *self,
	GowlMonitor    *m
){
	if (self->config != NULL && !gowl_config_get_manage_lid(self->config))
		return FALSE;
	if (!gowl_name_is_internal_panel(gowl_monitor_get_name(m)))
		return FALSE;
	return !gowl_lid_internal_should_enable(self->lid_closed,
	                                        lid_count_external_outputs(self));
}

/**
 * gowl_compositor_update_lid_outputs:
 *
 * Reconcile every internal laptop panel (eDP/LVDS/DSI) with the current
 * lid state.  An internal panel is powered off while the lid is shut and
 * at least one external display remains lit; otherwise it stays on (the
 * single-display safety net never blacks out the only screen).  Called
 * whenever an output or the lid switch appears, and on every lid toggle.
 *
 * Disabling an internal output removes it from the layout (so the cursor
 * and new windows cannot land on it) and migrates its clients / the
 * selected monitor to an enabled output.  Re-enabling re-adds it; the
 * layout change re-dispatches wallpaper and bar via #on_layout_change.
 */
static void
gowl_compositor_update_lid_outputs(GowlCompositor *self)
{
	GList *l;
	gint   ext_enabled = 0;

	if (self == NULL)
		return;

	/* Feature gate (default on).  A NULL config means built-in
	 * defaults, i.e. enabled. */
	if (self->config != NULL && !gowl_config_get_manage_lid(self->config))
		return;

	/* Count the external (non-internal) outputs that are there,
	 * blanked ones included: see lid_count_external_outputs(). */
	ext_enabled = lid_count_external_outputs(self);

	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;
		gboolean want, have;

		if (!gowl_name_is_internal_panel(gowl_monitor_get_name(m)))
			continue;

		want = gowl_lid_internal_should_enable(self->lid_closed,
		                                       ext_enabled);
		have = gowl_monitor_get_enabled(m);

		if (!want) {
			/* The internal panel must be fully off: powered down,
			 * removed from the output layout, and its scene output
			 * torn down.  Run the teardown even when the panel is
			 * already marked disabled — on a clamshell boot the DRM
			 * driver can leave a shut panel enabled=FALSE yet still
			 * mapped (its enable commit fails), and a plain
			 * `want == have` early-out then skipped removal: the
			 * half-disabled panel lingered in the layout, stealing the
			 * cursor and newly launched windows and keeping client
			 * surfaces throttled on its never-committing scene output
			 * (the external monitor then shows only the wallpaper).
			 * Skip only once it is genuinely gone. */
			if (!have
			    && wlr_output_layout_get(self->output_layout,
			                             m->wlr_output) == NULL)
				continue;
			/* Drop the wallpaper, power off, and leave the layout, then
			 * migrate selmon / clients to a live monitor.
			 *
			 * NB: we deliberately do NOT destroy m->scene_output here.
			 * The GowlMonitor stays in self->monitors (so it can be
			 * re-enabled when the lid reopens) and its module/bar scene
			 * nodes are torn down asynchronously on the next bar tick;
			 * destroying the scene_output out from under that left a
			 * dangling reference and crashed in wlr_scene_output_commit
			 * (use-after-free → heap corruption).  A disabled output
			 * stops emitting frame events, so its scene_output simply
			 * never commits again — which is harmless. */
			gowl_monitor_set_enabled(m, FALSE);
			monitor_leave_layout(self, m);
		} else {
			/* The internal panel must be on and in the layout. */
			if (have
			    && wlr_output_layout_get(self->output_layout,
			                             m->wlr_output) != NULL)
				continue;
			/* Re-enable: power on and re-add to the layout.  The
			 * resulting layout change re-dispatches wallpaper/bar.
			 * The scene_output was never destroyed (see the disable
			 * branch above), so it is reused as-is. */
			gowl_monitor_set_enabled(m, TRUE);
			monitor_join_layout(self, m);
			/* Its `monitors:' entry again: monitor_join_layout()
			 * places an output with no pending position
			 * automatically, so a docked panel reopened on the
			 * wrong side of the external, wherever the config
			 * put it. */
			apply_monitor_yaml_config(self, m);
		}
	}
}

/**
 * on_lid_toggle:
 *
 * wlr_switch toggle handler.  Tracks the lid open/closed state and
 * reconciles the internal panels.
 */
static void
on_lid_toggle(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	GowlSwitchDevice *sd;
	struct wlr_switch_toggle_event *ev;

	sd = wl_container_of(listener, sd, toggle);
	self = sd->compositor;
	ev = (struct wlr_switch_toggle_event *)data;

	/* Every switch device reports here (a tablet-mode switch too);
	 * only the lid's events are the lid. */

	if (ev->switch_type != WLR_SWITCH_TYPE_LID)
		return;

	self->lid_closed = (ev->switch_state == WLR_SWITCH_STATE_ON);
	g_debug("lid %s", self->lid_closed ? "closed" : "opened");
	gowl_compositor_update_lid_outputs(self);
}

/**
 * on_lid_switch_destroy:
 *
 * Drops the tracked lid switch if its input device disappears (e.g. a
 * dock re-enumerates the seat), so the dangling listeners are removed.
 */
static void
on_lid_switch_destroy(struct wl_listener *listener, void *data)
{
	GowlSwitchDevice *sd;

	sd = wl_container_of(listener, sd, destroy);
	(void)data;

	wl_list_remove(&sd->toggle.link);
	wl_list_remove(&sd->destroy.link);
	g_free(sd);
}

/* Parse a "WxH" output-size string (e.g. "1920x1080") into pixels.  Returns
 * TRUE and fills *W and *H on a valid, positive parse; FALSE otherwise.  Used
 * for the GOWL_OUTPUT_SIZE override of the nested/headless default mode. */
static gboolean
gowl_parse_output_size(const char *s, int *w, int *h)
{
	long lw, lh;
	char *end = NULL;

	if (s == NULL || *s == '\0')
		return FALSE;
	lw = strtol(s, &end, 10);
	if (end == s || (*end != 'x' && *end != 'X'))
		return FALSE;
	lh = strtol(end + 1, &end, 10);
	if (*end != '\0' || lw <= 0 || lh <= 0 || lw > 30000 || lh > 30000)
		return FALSE;
	*w = (int)lw;
	*h = (int)lh;
	return TRUE;
}

/**
 * on_new_output:
 *
 * Called when a new output (display/monitor) becomes available.
 * Creates a GowlMonitor, initialises rendering, sets preferred mode,
 * and adds the output to the scene graph and layout.
 * Ported from dwl's createmon().
 */
static void
on_new_output(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_output *wlr_output;
	struct wlr_output_state state;
	GowlMonitor *m;
	gdouble mfact;
	gint nmaster;

	self = wl_container_of(listener, self, new_output);
	wlr_output = (struct wlr_output *)data;

	/* A stage output is gowl-stage.c's and nobody else's: never a
	 * monitor, never in the layout. */
	if (gowl_stage_owns_output(self, wlr_output))
		return;

#ifdef GOWL_HAVE_LIBDECOR
	/* Detect nested Wayland mode from the first Wayland output.
	 * wlr_backend_autocreate() wraps backends in a multi-backend,
	 * so we check the output (not the top-level backend).
	 *
	 * We must NOT do heavy init here (roundtrips, libdecor_new) because
	 * this fires from inside wlr_backend_start() and roundtripping
	 * the parent display would deadlock.  Just save references and
	 * defer setup to after start() returns. */
	if (wlr_output_is_wl(wlr_output)
	    && self->nested_wl_backend == NULL && self->decor == NULL) {
		self->nested_wl_backend = wlr_output->backend;
		self->default_wl_output = wlr_output;
		g_debug("gowl-decor: detected nested Wayland output %s, "
		        "deferring libdecor setup", wlr_output->name);
		return;
	}

#endif

	/* Set title/app_id on nested Wayland outputs.
	 * The decorated output has no xdg_toplevel (libdecor owns it),
	 * so skip — libdecor_frame_set_title() handles it instead. */
	if (wlr_output_is_wl(wlr_output)
#ifdef GOWL_HAVE_LIBDECOR
	    && self->decor == NULL
#endif
	    ) {
		wlr_wl_output_set_title(wlr_output, "CMacs");
		wlr_wl_output_set_app_id(wlr_output, "cmacs");
	}

	/* Initialise rendering on this output */
	if (!wlr_output_init_render(wlr_output, self->allocator,
	                            self->renderer))
		return;

	/* Create a GowlMonitor to wrap this output */
	m = (GowlMonitor *)g_object_new(GOWL_TYPE_MONITOR, NULL);
	m->wlr_output  = wlr_output;
	m->compositor   = self;
	wlr_output->data = m;

	/* Initialise output state */
	wlr_output_state_init(&state);

	/* Set per-monitor defaults from config */
	mfact   = 0.55;
	nmaster = 1;
	if (self->config != NULL) {
		mfact   = gowl_config_get_mfact(self->config);
		nmaster = gowl_config_get_nmaster(self->config);
	}
	m->tagset[0] = m->tagset[1] = 1;
	m->mfact     = mfact;
	m->nmaster   = nmaster;
	m->seltags   = 0;
	m->sellt     = 0;
	g_free(m->layout_symbol);
	m->layout_symbol = g_strdup("[]=");
	g_free(m->layout_name);
	m->layout_name = NULL;      /* NULL == the first registered layout */
	m->scroll_x = 0;

	/* Set preferred mode and scale.
	 * Wayland outputs created from a surface (libdecor) have no mode
	 * list — their size comes from the first configure event. */
	{
		struct wlr_output_mode *pref;
		int env_w = 0, env_h = 0;

		pref = wlr_output_preferred_mode(wlr_output);
		if (pref != NULL)
			/* Real monitor with a mode list: use its native mode. */
			wlr_output_state_set_mode(&state, pref);
		else if (gowl_parse_output_size(getenv("GOWL_OUTPUT_SIZE"),
		                                &env_w, &env_h))
			/* Nested/headless: user-configured size overrides the
			 * default (set GOWL_OUTPUT_SIZE=WxH, e.g. 1920x1080). */
			wlr_output_state_set_custom_mode(&state,
				env_w, env_h, 0);
		else if (wlr_output->width > 0 && wlr_output->height > 0)
			wlr_output_state_set_custom_mode(&state,
				wlr_output->width, wlr_output->height, 0);
		else
			wlr_output_state_set_custom_mode(&state,
				1280, 720, 0);
	}
	wlr_output_state_set_scale(&state, 1);
	wlr_output_state_set_enabled(&state, 1);
	wlr_output_commit_state(wlr_output, &state);
	wlr_output_state_finish(&state);

	/* Set up output-level event listeners */
	LISTEN(&wlr_output->events.frame,
	       &m->frame, on_monitor_frame);
	LISTEN(&wlr_output->events.destroy,
	       &m->destroy, on_monitor_destroy);
	LISTEN(&wlr_output->events.request_state,
	       &m->request_state, on_monitor_request_state);

	/* Add to monitor list */
	self->monitors = g_list_append(self->monitors, m);

	/* Fullscreen background rect (hidden by default) */
	m->fullscreen_bg = wlr_scene_rect_create(
		self->layers[GOWL_SCENE_LAYER_FS],
		0, 0, self->fullscreen_bg_color);
	wlr_scene_node_set_enabled(&m->fullscreen_bg->node, 0);

	/* Create scene output and add to layout */
	m->scene_output = wlr_scene_output_create(self->scene, wlr_output);
	wlr_output_layout_add_auto(self->output_layout, wlr_output);
	m->in_layout = TRUE;

	/* Link the scene_output to its (just-added) layout_output so wlroots
	 * positions it at the layout's coords instead of the (0,0) default.
	 * add_auto returns the layout_output, but re-fetching it here keeps
	 * the re-enable path in update_lid_outputs identical. */
	{
		struct wlr_output_layout_output *lo =
			wlr_output_layout_get(self->output_layout, wlr_output);
		if (lo != NULL && self->scene_output_layout != NULL) {
			wlr_scene_output_layout_add_output(self->scene_output_layout,
			                                   lo, m->scene_output);
		}
	}

	/* Select this monitor if it's the first one */
	if (self->selmon == NULL)
		self->selmon = m;

	/* Windows the last output took with it when it went, and windows
	 * that mapped while there was no output at all, are on none: this
	 * one is theirs now (see clients_rehome_orphans()). */
	clients_rehome_orphans(self);

	/* Apply per-output overrides from YAML `monitors:` section
	 * (transform, scale, mode, position, enabled).  Fires now so a
	 * portrait-default mobile display can boot already-rotated.  If
	 * this output completes a profile, that applies to everything
	 * instead. */
	if (!gowl_compositor_select_output_profile(self))
		apply_monitor_yaml_config(self, m);

	/* Reconcile internal panels against the lid state now that this
	 * output (possibly the external that lets us shut the lid panel)
	 * has appeared. */
	gowl_compositor_update_lid_outputs(self);

	g_debug("New output: %s (%dx%d)",
	        wlr_output->name,
	        wlr_output->width, wlr_output->height);

	/* Last, so a handler sees an output that is configured and in the
	 * layout rather than one half-built. */
	g_signal_emit_by_name(self, "monitor-added", m);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT monitor-added %s",
		                    wlr_output->name != NULL ? wlr_output->name : "");
}

/*
 * How this frame is presented, beyond what is in it: whether it may
 * tear, and whether adaptive sync is on.
 *
 * Both key off the fullscreen window on this output, when there is
 * one.  Tearing needs `allow-tearing' in the config AND the window
 * asking for it through tearing-control-v1 -- a game that knows what
 * it wants -- and is only ever applied to a fullscreen window, since a
 * torn desktop helps nobody.  Adaptive sync in `on-demand' mode
 * follows the window's content-type: on for a game or a video, off
 * otherwise, because VRR on an idle desktop makes the cursor stutter
 * as the refresh rate hunts.  Only a CHANGE touches the output state:
 * an adaptive-sync flip is a modeset on some drivers.
 */
static void
monitor_frame_presentation(
	GowlMonitor            *m,
	struct wlr_output_state *state
){
	GowlCompositor *self = m->compositor;
	GowlClient *fs = NULL;
	GList *l;
	gboolean want_vrr;

	if (self == NULL)
		return;

	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;

		if (c->isfullscreen && c->mon == m && VISIBLEON(c, m)
		    && client_surface(c) != NULL) {
			fs = c;
			break;
		}
	}

	if (fs != NULL && self->tearing_control_mgr != NULL
	    && self->config != NULL
	    && gowl_config_get_allow_tearing(self->config)
	    && wlr_tearing_control_manager_v1_surface_hint_from_surface(
	           self->tearing_control_mgr, client_surface(fs))
	       == WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC)
		state->tearing_page_flip = true;

	if (m->vrr_mode < 0 || !m->wlr_output->adaptive_sync_supported)
		return;
	want_vrr = m->vrr_mode == 1;
	if (m->vrr_mode == 2 && fs != NULL && self->content_type_mgr != NULL) {
		enum wp_content_type_v1_type ct;

		ct = wlr_surface_get_content_type_v1(self->content_type_mgr,
		                                     client_surface(fs));
		want_vrr = ct == WP_CONTENT_TYPE_V1_TYPE_GAME
		           || ct == WP_CONTENT_TYPE_V1_TYPE_VIDEO;
	}
	if (want_vrr != m->vrr_enabled) {
		wlr_output_state_set_adaptive_sync_enabled(state, want_vrr);
		m->vrr_enabled = want_vrr;
	}
}

/**
 * on_monitor_frame:
 *
 * Called at the output's refresh rate.  Commits the scene graph
 * and sends frame-done events to clients.
 * Ported from dwl's rendermon().
 */
/*
 * A client set (or cleared) a gamma ramp.  It cannot be applied here:
 * gamma goes into the same wlr_output_state as the next frame, so this
 * marks the output dirty and asks for a frame.  An output that is
 * otherwise idle would never redraw, and the ramp would sit unapplied
 * until something else happened to damage the screen -- which is
 * exactly the case that matters, because a night-light program sets
 * gamma on a screen nobody is touching.
 */
static void
on_gamma_control_set_gamma(struct wl_listener *listener, void *data)
{
	struct wlr_gamma_control_manager_v1_set_gamma_event *event = data;
	GowlMonitor *m;

	(void)listener;

	if (event == NULL || event->output == NULL)
		return;

	m = (GowlMonitor *)event->output->data;
	if (m == NULL)
		return;

	m->gamma_dirty = TRUE;
	wlr_output_schedule_frame(event->output);
}

/*
 * ── The PQ encode ────────────────────────────────────────────────────
 *
 * An output in HDR is being driven in ST.2084 PQ, where a code value is
 * an ABSOLUTE luminance rather than a fraction of the display's maximum.
 * Committing an image description therefore changes what every number
 * already in the framebuffer means, and something has to restate them.
 *
 * wlroots does that in the renderer and only under Vulkan.  gowl needs
 * GLES2 for every one of its effects, so on this renderer it does the
 * encode itself: the scene renders into one swapchain, a single
 * full-screen pass (fx/gowl-fx-pq.c) states it correctly in PQ into a
 * second, and that is what gets committed.
 *
 * Without it sRGB white reaches the panel as a request for 10,000
 * candelas instead of 203, which is most of what HDR costs in battery
 * and is why the one application that encodes itself correctly looks
 * dark beside everything that does not.
 */

static gboolean
monitor_pq_wanted(GowlMonitor *m)
{
	if (m == NULL || m->compositor == NULL || m->wlr_output == NULL)
		return FALSE;
	if (!m->hdr_enabled)
		return FALSE;
	/* The switch, and it is a diagnostic as much as a preference: with
	 * the encode off an HDR output shows what it showed before the
	 * encode existed, which is the only way to tell a bad encode from a
	 * panel making a mess of a 10-bit link. */
	if (m->compositor->config != NULL
	    && !gowl_config_get_hdr_encode(m->compositor->config))
		return FALSE;
	/* A renderer that converts colour has already done this properly and
	 * per surface, which is better than anything done here. */
	if (gowl_renderer_can_color_manage(m->compositor->renderer))
		return FALSE;
	return gowl_fx_gl_supported(m->compositor->renderer);
}

/*
 * The context and the two swapchains, made on first use.
 *
 * Both chains go through wlr_output_configure_primary_swapchain() rather
 * than being allocated by hand, so they carry whatever format and
 * modifiers this output is actually scanning out -- ten bits per channel
 * while it is in HDR, without this code having to know that.
 */
static gboolean
monitor_pq_prepare(GowlMonitor *m)
{
	GowlCompositor *self = m->compositor;

	if (self->pq_gl == NULL) {
		if (self->pq_gl_tried)
			return FALSE;
		self->pq_gl_tried = TRUE;
		self->pq_gl = gowl_fx_gl_new(self->renderer);
		if (self->pq_gl == NULL) {
			g_warning("%s: no GL context for the PQ encode; HDR will "
			          "show SDR content uncorrected",
			          gowl_monitor_get_name(m));
			return FALSE;
		}
	}

	if (!wlr_output_configure_primary_swapchain(m->wlr_output, NULL,
	                                            &m->pq_scene)
	    || !wlr_output_configure_primary_swapchain(m->wlr_output, NULL,
	                                               &m->pq_out)
	    || m->pq_scene == NULL || m->pq_out == NULL) {
		/* Said once.  Silence here was a hole: the frame path simply
		 * committed the scene unencoded and an HDR output came out
		 * uncorrected with nothing anywhere to say why. */
		if (!m->pq_warned) {
			m->pq_warned = TRUE;
			g_warning("%s: no swapchain for the PQ encode, so HDR is "
			          "showing SDR content uncorrected",
			          gowl_monitor_get_name(m));
		}
		return FALSE;
	}
	/* Said once, on the way in: an HDR output that looks wrong is the
	 * one case where knowing the encode RAN is the whole diagnosis. */
	if (!m->pq_logged) {
		m->pq_logged = TRUE;
		g_message("%s: encoding the desktop for PQ (white at %.0f "
		          "cd/m2, panel peak %.0f)",
		          gowl_monitor_get_name(m),
		          gowl_config_get_hdr_sdr_white(self->config),
		          gowl_monitor_get_edid_hdr(m) != NULL
		          ? gowl_monitor_get_edid_hdr(m)->max_luminance : 0.0);
	}
	return TRUE;
}

/*
 * Encode what the scene just drew, and commit that instead.
 *
 * The whole buffer is rewritten, so the damage goes with it: a partial
 * damage region against a buffer from a rotating swapchain would leave
 * whatever that buffer held two frames ago showing through everywhere
 * the region did not cover.
 */
static void
monitor_pq_encode(GowlMonitor *m, struct wlr_output_state *state)
{
	GowlCompositor      *self = m->compositor;
	struct wlr_buffer   *dst;
	struct wlr_texture  *tex;
	GowlFxTexture        scene;
	GowlFxPass          *pass;
	pixman_region32_t    full;
	const GowlEdidHdr   *edid;
	gdouble              peak;
	gboolean             ok;

	if ((state->committed & WLR_OUTPUT_STATE_BUFFER) == 0
	    || state->buffer == NULL)
		return;

	dst = wlr_swapchain_acquire(m->pq_out);
	if (dst == NULL)
		return;

	tex = wlr_texture_from_buffer(self->renderer, state->buffer);
	if (tex == NULL) {
		wlr_buffer_unlock(dst);
		return;
	}
	memset(&scene, 0, sizeof(scene));
	ok = gowl_fx_texture_store(self->pq_gl, &scene, tex,
	                           state->buffer->width, state->buffer->height);
	wlr_texture_destroy(tex);
	if (!ok) {
		wlr_buffer_unlock(dst);
		return;
	}

	/* The panel's own peak, so the encode stops where the display does
	 * rather than handing it a number it will clip -- clipping in the
	 * PANEL is what pins the backlight. */
	edid = gowl_monitor_get_edid_hdr(m);
	peak = (edid != NULL && edid->max_luminance > 0.0)
		? edid->max_luminance : 0.0;

	pass = gowl_fx_pass_begin(self->pq_gl, dst);
	if (pass != NULL) {
		ok = gowl_fx_pass_pq(pass, &scene,
		                     gowl_config_get_hdr_sdr_white(self->config),
		                     peak);
		gowl_fx_pass_end(pass);
	} else {
		ok = FALSE;
	}
	gowl_fx_texture_drop(self->pq_gl, &scene);

	if (!ok) {
		/* Said once: an output that cannot encode draws every frame
		 * uncorrected, and one line per frame helps nobody. */
		if (!m->pq_warned) {
			m->pq_warned = TRUE;
			g_warning("%s: the PQ encode would not run, so HDR is "
			          "showing SDR content uncorrected",
			          gowl_monitor_get_name(m));
		}
		wlr_buffer_unlock(dst);
		return;
	}

	pixman_region32_init_rect(&full, 0, 0,
	                          (unsigned)dst->width, (unsigned)dst->height);
	wlr_output_state_set_buffer(state, dst);
	wlr_output_state_set_damage(state, &full);
	pixman_region32_fini(&full);
	wlr_buffer_unlock(dst);
}

void
gowl_compositor_drop_pq_encode(GowlCompositor *self)
{
	GList *l;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;

		g_clear_pointer(&m->pq_scene, wlr_swapchain_destroy);
		g_clear_pointer(&m->pq_out, wlr_swapchain_destroy);
		m->pq_warned = FALSE;
		m->pq_logged = FALSE;
	}
	g_clear_pointer(&self->pq_gl, gowl_fx_gl_free);
	self->pq_gl_tried = FALSE;
}

/* Refused commits in a row before frames go on a timer rather than on
 * the idle loop. */
#define GOWL_FRAME_FAILURES_BEFORE_BACKOFF (3)
/* How often an output that is backing off asks again, in milliseconds. */
#define GOWL_FRAME_BACKOFF_MS              (50)

static gint monitor_frame_retry(gpointer data);

/*
 * One frame did not reach the screen.
 *
 * COUNTED rather than merely logged, because the count is what stops the
 * output being asked for its next frame on the idle loop -- and logged at
 * all, which it was not: the return of wlr_output_commit_state() was
 * thrown away here, so an output that had stopped accepting frames
 * re-rendered the entire scene once per event-loop iteration, forever,
 * without a word anywhere.  That is minutes of battery an hour and it
 * looks exactly like nothing.
 */
static void
monitor_frame_failed(GowlMonitor *m, const gchar *why)
{
	m->commit_failures++;
	/* The first one, and then rarely: a spinning output produces one of
	 * these per iteration and a log full of them helps nobody. */
	if (m->commit_failures == 1 || m->commit_failures % 600 == 0) {
		g_warning("%s: %s (%u in a row)", gowl_monitor_get_name(m), why,
		          m->commit_failures);
	}
}

/*
 * Ask for the next frame on a timer instead of immediately.
 *
 * Armed at most once -- frame_retry_armed is the guard -- and dropped by
 * on_monitor_destroy().  The timer is on the compositor's own event
 * loop, so it fires on the dispatch thread, under cmacs's gowl lock;
 * see the comment on GowlMonitor.frame_retry.
 */
static void
monitor_frame_retry_later(GowlMonitor *m)
{
	if (m->frame_retry_armed)
		return;
	if (m->frame_retry == NULL) {
		if (m->compositor == NULL || m->compositor->event_loop == NULL)
			return;
		m->frame_retry = wl_event_loop_add_timer(
			m->compositor->event_loop, monitor_frame_retry, m);
		if (m->frame_retry == NULL)
			return;
	}
	wl_event_source_timer_update(m->frame_retry, GOWL_FRAME_BACKOFF_MS);
	m->frame_retry_armed = TRUE;
}

static gint
monitor_frame_retry(gpointer data)
{
	GowlMonitor *m = (GowlMonitor *)data;

	m->frame_retry_armed = FALSE;
	if (m->wlr_output != NULL)
		wlr_output_schedule_frame(m->wlr_output);
	return 0;
}

gint64
gowl_compositor_frame_slack_us(GowlMonitor *monitor)
{
	gint32 refresh_mhz;

	refresh_mhz = (monitor != NULL && monitor->wlr_output != NULL)
		? monitor->wlr_output->refresh : 0;
	if (refresh_mhz <= 0)
		refresh_mhz = 60000;
	/* period_us = 1e9 / mHz; half of it. */
	return (gint64)(500000000LL / refresh_mhz);
}

void
gowl_compositor_monitor_wake_at(GowlCompositor *self, GowlMonitor *monitor,
                                gint64 at_us)
{
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (monitor == NULL || at_us <= 0)
		return;
	if (monitor->effect_wake_us == 0 || at_us < monitor->effect_wake_us)
		monitor->effect_wake_us = at_us;
}

static gint
monitor_effect_wake(gpointer data)
{
	GowlMonitor *m = (GowlMonitor *)data;

	if (m->wlr_output != NULL && m->scene_output != NULL)
		wlr_output_schedule_frame(m->wlr_output);
	return 0;
}

/*
 * Arm the effect wake for the deadline the effects named this tick.
 *
 * Half a refresh period early, rounded UP to the timer's millisecond:
 * the frame then lands on the first vblank at or after that instant,
 * which a throttle using gowl_compositor_frame_slack_us() treats as
 * due -- so the wake never produces a frame the effect then declines.
 */
static void
monitor_effect_wake_arm(GowlMonitor *m, gint64 now_us)
{
	gint64 fire_us;
	gint   delay_ms;

	if (m->compositor == NULL || m->compositor->event_loop == NULL)
		return;
	if (m->effect_wake == NULL) {
		m->effect_wake = wl_event_loop_add_timer(
			m->compositor->event_loop, monitor_effect_wake, m);
		if (m->effect_wake == NULL)
			return;
	}
	fire_us = m->effect_wake_us - gowl_compositor_frame_slack_us(m);
	delay_ms = fire_us > now_us
		? (gint)((fire_us - now_us + 999) / 1000) : 1;
	/* 0 would disarm the timer rather than fire it now. */
	if (delay_ms < 1)
		delay_ms = 1;
	wl_event_source_timer_update(m->effect_wake, delay_ms);
}

/*
 * Commit a finished frame, dropping the tearing request if the backend
 * will not have it.
 *
 * Tearing is a wish: drivers refuse an async page flip for reasons that
 * come and go with the frame -- the format, a cursor or overlay plane, a
 * gamma change or an adaptive-sync flip in the same commit -- and some
 * never do it.  wlroots passes the refusal on as a failed commit, so a
 * fullscreen game that asked for tearing on such an output got no frames
 * at all.  Asked first with a test, and tried again without it if the
 * commit itself still failed.
 */
gboolean
gowl_monitor_commit_frame(GowlMonitor *m, struct wlr_output_state *state)
{
	if (state->tearing_page_flip
	    && !wlr_output_test_state(m->wlr_output, state))
		state->tearing_page_flip = false;
	if (wlr_output_commit_state(m->wlr_output, state))
		return TRUE;
	if (!state->tearing_page_flip)
		return FALSE;
	state->tearing_page_flip = false;
	return wlr_output_commit_state(m->wlr_output, state);
}

static void
on_monitor_frame(struct wl_listener *listener, void *data)
{
	GowlMonitor *m;
	struct timespec now;
	gboolean skipped;

	m = wl_container_of(listener, m, frame);
	(void)data;

	/* A lid-disabled panel keeps its GowlMonitor but no scene output;
	 * ignore any late frame event so we never commit a NULL output. */
	if (m->scene_output == NULL)
		return;

	/* An interactive resize waiting on this output's frame: send the
	 * newest size now, before the scene is built, so this frame shows
	 * the frame at it. */
	if (m->compositor->cursor_mode == GOWL_CURSOR_MODE_RESIZE
	    && m->compositor->grabbed_client != NULL
	    && m->compositor->grabbed_client->mon == m)
		resize_flush(m->compositor, FALSE);

	/*
	 * Advance animations BEFORE the scene is built, so the positions
	 * this tick computes are the ones this frame draws.
	 *
	 * Doing it after the commit --- which is where it was --- costs a
	 * frame at each end: the first frame of a move still showed the
	 * window at its old position, and the last computed position
	 * needed one more frame to appear.  At 180 ms and 60 Hz that is
	 * two frames of an eleven-frame animation spent on nothing.
	 */
	m->effect_wake_us = 0;
	m->effect_live = gowl_effects_frame(m->compositor, m,
	                                   g_get_monotonic_time());

	/* Commit the scene graph to this output -- when there is anything
	 * to commit.
	 *
	 * Built into an explicit wlr_output_state rather than the one-shot
	 * wlr_scene_output_commit(), because a gamma ramp cannot be applied
	 * on its own: it has to ride the same commit as the frame.  But the
	 * one-shot call also returned when nothing on the output had
	 * changed, and wlr_scene_output_build_state() does not: it renders
	 * and attaches a buffer every time.  On DRM every committed buffer
	 * is a page flip that ends in another frame event, so committing
	 * here unconditionally redrew an idle output at full refresh,
	 * forever.  Asked after the effects above, which may just have moved
	 * something; a waiting gamma ramp needs a frame of its own.
	 * Everything else that wants a frame -- damage, a frame callback, a
	 * screencopy, a software cursor -- sets needs_frame, and the scene
	 * turns that into a scheduled frame. */
	skipped = !wlr_scene_output_needs_frame(m->scene_output)
	          && !m->gamma_dirty;
	if (!skipped) {
		struct wlr_output_state state;
		struct wlr_scene_output_state_options opts;
		struct wlr_scene_output_state_options *optp = NULL;

		wlr_output_state_init(&state);

		/* On an HDR output this renderer cannot colour-manage, the
		 * scene goes into a buffer of ours so the encode below has
		 * something to read. */
		if (monitor_pq_wanted(m) && monitor_pq_prepare(m)) {
			memset(&opts, 0, sizeof(opts));
			opts.swapchain = m->pq_scene;
			optp = &opts;
		}

		if (!wlr_scene_output_build_state(m->scene_output, &state,
		                                   optp)) {
			wlr_output_state_finish(&state);
			/* Nothing was rendered, so `frame-rendered' must not
			 * fire: the recording module re-arms a frame from that
			 * signal, which together with the re-arm below is half
			 * of what made a failing output spin. */
			skipped = TRUE;
			monitor_frame_failed(m,
				"the scene would not build a frame");
			goto frame_done;
		}
		if (optp != NULL)
			monitor_pq_encode(m, &state);

		monitor_frame_presentation(m, &state);

		if (m->gamma_dirty && m->compositor != NULL
		    && m->compositor->gamma_control_mgr != NULL) {
			struct wlr_gamma_control_v1 *control;

			control = wlr_gamma_control_manager_v1_get_control(
				m->compositor->gamma_control_mgr, m->wlr_output);
			/* A NULL control means the client dropped its ramp
			 * between the request and this frame, which is normal
			 * on exit; apply() handles NULL by resetting gamma. */
			if (!wlr_gamma_control_v1_apply(control, &state)) {
				/* The ramp did not fit the hardware.  Tell the
				 * client rather than leaving it believing the
				 * screen is warm when it is not. */
				wlr_gamma_control_v1_send_failed_and_destroy(
					control);
			}
			m->gamma_dirty = FALSE;
		}

		if (!gowl_monitor_commit_frame(m, &state))
			monitor_frame_failed(m, "the output refused the frame");
		else
			m->commit_failures = 0;
		wlr_output_state_finish(&state);
	}

frame_done:

	/* Keep asking for frames while something on THIS output is still
	 * moving: an idle output stops redrawing, which would freeze an
	 * animation halfway.  Per-output, so a window animating on one
	 * monitor no longer holds every other monitor at full refresh. */
	if (m->effect_live) {
		/* On a timer once the output has refused a few in a row.  A
		 * failed commit leaves no page flip in flight, and
		 * wlr_output_schedule_frame() then arms an idle source rather
		 * than waiting for a vblank -- so asking again straight away
		 * is a busy loop that renders the scene every time round. */
		if (m->commit_failures < GOWL_FRAME_FAILURES_BEFORE_BACKOFF)
			wlr_output_schedule_frame(m->wlr_output);
		else
			monitor_frame_retry_later(m);
	}
	/* Nothing needs the very next vblank, but a throttled effect named
	 * the frame it does need: ask for that one, and leave the output
	 * idle until then. */
	else if (m->effect_wake_us != 0
	         && m->commit_failures < GOWL_FRAME_FAILURES_BEFORE_BACKOFF) {
		monitor_effect_wake_arm(m, g_get_monotonic_time());
	}

	/* Notify clients that a frame has been rendered -- or would have
	 * been: a client waiting on a frame callback gets it either way. */
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(m->scene_output, &now);
	gowl_effects_frame_done(m->compositor, m, &now);

	/* Emit frame-rendered on the compositor so modules (e.g. recording)
	 * can safely capture from the dispatch thread.  EGL is idle at
	 * this point.  Not for a frame with nothing to draw: nothing was
	 * rendered, and a module that wants frames from an unchanging
	 * screen asks for each next one itself. */
	if (!skipped && m->compositor != NULL) {
		g_signal_emit(m->compositor,
		              compositor_signals[SIGNAL_FRAME_RENDERED],
		              0, m);
	}
}

/**
 * on_monitor_destroy:
 *
 * Called when an output is disconnected.  Cleans up the monitor,
 * moves clients to the next available monitor.
 * Ported from dwl's cleanupmon()/closemon().
 */
static void
on_monitor_destroy(struct wl_listener *listener, void *data)
{
	GowlMonitor *m;
	GowlCompositor *self;

	m = wl_container_of(listener, m, destroy);
	self = m->compositor;
	(void)data;

	g_debug("Output destroyed: %s", m->wlr_output->name);

	/* Snapshots of windows that closed on this output would otherwise
	 * outlive the monitor they point at. */
	if (self != NULL)
		gowl_effects_monitor_removed(self, m);

	/* Remove event listeners */
	wl_list_remove(&m->frame.link);
	wl_list_remove(&m->destroy.link);
	wl_list_remove(&m->request_state.link);

	/* And the backoff timer, which holds a pointer to this monitor. */
	if (m->frame_retry != NULL) {
		wl_event_source_remove(m->frame_retry);
		m->frame_retry = NULL;
	}
	if (m->effect_wake != NULL) {
		wl_event_source_remove(m->effect_wake);
		m->effect_wake = NULL;
	}
	m->frame_retry_armed = FALSE;

	/* And the encode's buffers, before the renderer that made them. */
	g_clear_pointer(&m->pq_scene, wlr_swapchain_destroy);
	g_clear_pointer(&m->pq_out, wlr_swapchain_destroy);

	/* Remove from compositor's monitor list */
	self->monitors = g_list_remove(self->monitors, m);

	/* The profile that needed this output no longer matches. */
	if (self->config != NULL)
		gowl_compositor_select_output_profile(self);

	/* Clear wlr_output back-pointer */
	m->wlr_output->data = NULL;

	/* Notify wallpaper providers before tearing down the scene output,
	 * and a lock module, whose prompt on this output would otherwise
	 * stay where the screen was. */
	if (self->module_mgr != NULL) {
		gowl_module_manager_dispatch_wallpaper_output_destroy(
			self->module_mgr, m);
		gowl_module_manager_dispatch_lock_output_destroy(
			self->module_mgr, m);
	}

	/* Drop any external raw frames keyed to this monitor. */
	gowl_compositor_clear_wallpaper_frame(self, gowl_monitor_get_name(m));
	gowl_compositor_clear_lock_frame(self, gowl_monitor_get_name(m));

	/* Remove from output layout */
	wlr_output_layout_remove(self->output_layout, m->wlr_output);
	m->in_layout = FALSE;
	/* May already be NULL if this panel was lid-disabled first. */
	if (m->scene_output != NULL) {
		wlr_scene_output_destroy(m->scene_output);
		m->scene_output = NULL;
	}

	/* Select a new monitor if this was the selected one: one that is
	 * on and in the layout.  The first in the list used to be taken,
	 * which with a laptop docked is often the lid-closed panel -- dark,
	 * out of the layout -- and every window of the unplugged screen
	 * went onto it.  With none lit, none: the windows go on no output
	 * and are re-homed when one comes (clients_rehome_orphans()). */
	if (m == self->selmon)
		self->selmon = monitor_pick_other(self, m);

	/* Move clients from destroyed monitor to selmon */
	{
		GList *l, *next;
		for (l = self->clients; l != NULL; l = next) {
			GowlClient *c = (GowlClient *)l->data;
			next = l->next;
			if (c->mon == m)
				setmon(self, c, self->selmon, c->tags);
		}
	}

	/* Once more for the effects: setmon() re-tiled this output while
	 * its windows still named it, and every backdrop that tile reached
	 * (blur, glass, water, rain, the backdrop host) made a fresh entry
	 * for a monitor about to be freed.  Idempotent for the rest. */
	gowl_effects_monitor_removed(self, m);

	/* Destroy fullscreen bg */
	if (m->fullscreen_bg != NULL)
		wlr_scene_node_destroy(&m->fullscreen_bg->node);

	/*
	 * Close every layer surface that was on this output, as dwl's
	 * cleanupmon() does.  wlroots does NOT destroy them when their
	 * output goes: the client keeps the surface and goes on committing
	 * to it, and each commit used to arrange the monitor ls->mon still
	 * pointed at -- this one, freed a few lines down.  Unplugging a
	 * screen with a bar or a notification on it was a use-after-free
	 * on the next frame that bar drew.
	 *
	 * ls->mon is cleared first, so nothing the destroy runs (unmap,
	 * then destroy, both synchronous) reaches back into this monitor;
	 * every layer handler takes a NULL monitor as "on no output".  The
	 * list is ours to free, since on_layer_destroy() no longer finds
	 * it through ls->mon.  The client is told `closed' and makes a new
	 * surface on an output that exists, which is what bars do.
	 */
	{
		GList *layers = m->layer_surfaces;
		GList *l;

		m->layer_surfaces = NULL;
		for (l = layers; l != NULL; l = l->next)
			((GowlLayerSurface *)l->data)->mon = NULL;
		for (l = layers; l != NULL; l = l->next) {
			GowlLayerSurface *ls = (GowlLayerSurface *)l->data;

			if (ls->wlr_layer_surface != NULL)
				wlr_layer_surface_v1_destroy(
					ls->wlr_layer_surface);
		}
		g_list_free(layers);
	}

	/* Kept past the output, for handlers that run after it is freed
	 * (below).  Set before the emit so the name is the same either way. */
	g_free(m->gone_name);
	m->gone_name = g_strdup(m->wlr_output->name);

	/* While it is still alive: a handler that keyed anything on this
	 * output has this one chance to read its name. */
	g_signal_emit_by_name(self, "monitor-removed", m);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT monitor-removed %s",
		                    gowl_monitor_get_name(m) != NULL
		                    ? gowl_monitor_get_name(m) : "");

	/*
	 * wlroots frees the wlr_output as soon as this listener returns,
	 * but the monitor can outlive it: a handler may hold a ref, and
	 * under cmacs EVERY Lisp handler does -- emitted here on the
	 * dispatch thread, it is copied (ref and all) and run later on
	 * Emacs's thread, where `gowl-monitor-info' walked the freed modes
	 * list (a crash on every unplug).  Clear the pointer so each
	 * gowl_monitor_*() accessor sees a gone monitor and answers
	 * "nothing", and gowl_monitor_get_name() answers from `gone_name'.
	 */
	m->wlr_output = NULL;

	g_object_unref(m);

	/* If unplugging this output left only a closed-lid internal panel,
	 * bring that panel back so the machine is not left blank. */
	gowl_compositor_update_lid_outputs(self);
}

/**
 * gowl_compositor_notify_output_resized:
 *
 * Re-read @output's committed size into its monitor and, when it
 * changed, resize the root background, re-dispatch wallpaper/bar and
 * re-arrange layer-shell surfaces so external clients (gowlbar) are
 * reconfigured to the new width.  See the header for details.
 */
void
gowl_compositor_notify_output_resized(GowlCompositor    *self,
                                      struct wlr_output *output)
{
	GowlMonitor *m;
	struct wlr_box new_box;

	if (self == NULL || output == NULL)
		return;

	m = (GowlMonitor *)output->data;
	if (m == NULL)
		return;

	/* The layout's box is authoritative: it is in LOGICAL coordinates,
	 * with the output's scale and transform already applied.  The raw
	 * output->width/height are device pixels in the mode's own
	 * orientation, so using those on a scaled or rotated output wrote a
	 * geometry the rest of the compositor does not use -- and the
	 * wallpaper, sized from it, came out at the wrong resolution.  The
	 * raw size is the fallback for an output that is not in the layout
	 * (nothing else describes it then). */
	wlr_output_layout_get_box(self->output_layout, output, &new_box);
	if (wlr_box_empty(&new_box)) {
		new_box.x      = m->m.x;
		new_box.y      = m->m.y;
		new_box.width  = output->width;
		new_box.height = output->height;
	} else {
		m->in_layout = TRUE;
	}

	/* Heavy work (geometry, root bg, wallpaper rescale, bar render) only
	 * when the size actually changed. */
	if (!wlr_box_equal(&new_box, &m->m)) {
		g_debug("output %s resized to %dx%d; re-arranging layers/bar",
		        output->name, new_box.width, new_box.height);

		/* Not m->w: arrangelayers below re-tiles only when the
		 * usable area it computes differs from m->w, so setting the
		 * two equal here first left the windows in the old shape's
		 * layout whenever nothing reserved space. */
		m->m = new_box;

		backdrops_sync(self);
		recording_indicator_sync(self);
		/* A reshaped output's background was captured at the old
		 * shape. */
		gowl_compositor_backdrop_changed(self, m);

		if (self->module_mgr != NULL) {
			gowl_module_manager_dispatch_wallpaper_output(
				self->module_mgr, self, m);
			gowl_module_manager_dispatch_bar_render(
				self->module_mgr, self, m);
		}
	}

	/* Always re-arrange so layer-shell clients (gowlbar) are reconfigured
	 * to the current width, even if m->m was already updated by the
	 * output-layout change listener. */
	gowl_compositor_arrangelayers(self, m);
}

/**
 * on_monitor_request_state:
 *
 * Handles output state change requests (e.g. mode change, DPMS).
 */
static void
on_monitor_request_state(struct wl_listener *listener, void *data)
{
	GowlMonitor *m;
	GowlCompositor *self;
	struct wlr_output_event_request_state *ev;

	m = wl_container_of(listener, m, request_state);
	self = m->compositor;
	ev = (struct wlr_output_event_request_state *)data;
	wlr_output_commit_state(ev->output, ev->state);

	/* After committing a state change (e.g. nested window resize),
	 * propagate the new size to the monitor, layers, wallpaper and bar.
	 * The output-layout's own change listener may not have fired yet. */
	gowl_compositor_notify_output_resized(self, ev->output);
}

/**
 * gowl_compositor_publish_output_config:
 *
 * Build a wlr_output_configuration_v1 from the current monitor state
 * and hand it to the output manager.  This is what lets
 * xdg-desktop-portal-wlr (and wlr-randr) enumerate outputs -- without
 * it the ScreenCast "select what to share" picker has no outputs to
 * list and never appears (the #1 "screen share never pops a picker"
 * symptom under gowl).
 *
 * Call on startup and whenever the layout changes (add/remove/move/
 * mode/scale/transform); on_layout_change covers all of those since
 * the output layout auto-tracks output state and emits its change
 * event.  set_configuration takes ownership of @config.
 */
static void
gowl_compositor_publish_output_config(GowlCompositor *self)
{
	struct wlr_output_configuration_v1 *config;
	GList *l;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	if (self->output_mgr == NULL)
		return;

	config = wlr_output_configuration_v1_create();
	if (config == NULL)
		return;

	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;
		struct wlr_output_configuration_head_v1 *head;

		if (m->wlr_output == NULL)
			continue;

		head = wlr_output_configuration_head_v1_create(
			config, m->wlr_output);
		if (head == NULL)
			continue;

		/* The head state is pre-filled from the output; fix up the
		 * layout position from our monitor geometry (create leaves
		 * x/y at 0 since the output itself does not store them). */
		head->state.x = m->m.x;
		head->state.y = m->m.y;
	}

	wlr_output_manager_v1_set_configuration(self->output_mgr, config);
}

/*
 * on_output_mgr_apply:
 *
 * A client (wlr-randr, portal display config) asked us to apply an
 * output configuration.  Translate each head into the matching
 * GowlMonitor and drive it through the existing gowl_monitor_set_*
 * mutators (which commit and re-arrange), then report success/failure
 * and destroy the request config.  Finally re-publish so all
 * output-management clients see the new state.
 */
static void
on_output_mgr_apply(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_output_configuration_v1 *config;
	struct wlr_output_configuration_head_v1 *head;
	gboolean ok = TRUE;

	self = wl_container_of(listener, self, output_mgr_apply);
	config = (struct wlr_output_configuration_v1 *)data;

	/* Tested as a whole first, and refused as a whole: applied head by
	 * head and property by property, an impossible mode used to fail
	 * half way, with the heads and properties before it already
	 * changed and no way back. */
	if (!output_mgr_config_ok(self, config)) {
		wlr_output_configuration_v1_send_failed(config);
		wlr_output_configuration_v1_destroy(config);
		gowl_compositor_publish_output_config(self);
		return;
	}

	wl_list_for_each(head, &config->heads, link) {
		GList *l;
		GowlMonitor *m = NULL;

		for (l = self->monitors; l != NULL; l = l->next) {
			GowlMonitor *mm = (GowlMonitor *)l->data;
			if (mm->wlr_output == head->state.output) {
				m = mm;
				break;
			}
		}
		if (m == NULL) {
			ok = FALSE;
			continue;
		}

		/* Off and on go through the same layout bookkeeping as the
		 * lid (monitor_leave_layout()/monitor_join_layout()): an
		 * output `wlr-randr --off' switched off used to keep its
		 * windows, the selection, and every window that mapped
		 * after. */
		if (!head->state.enabled) {
			if (!gowl_compositor_set_output_enabled(self, m, FALSE))
				ok = FALSE;
			continue;
		}

		/* The mode before the switch-on: on an output that is off,
		 * gowl_monitor_set_mode() keeps it and the enable comes up
		 * in it -- one modeset, not the old mode and then this one. */
		if (head->state.mode != NULL) {
			if (!gowl_monitor_set_mode(m,
			        head->state.mode->width,
			        head->state.mode->height,
			        head->state.mode->refresh))
				ok = FALSE;
		} else if (head->state.custom_mode.width > 0
		           || head->state.custom_mode.height > 0) {
			if (!gowl_monitor_set_mode(m,
			        head->state.custom_mode.width,
			        head->state.custom_mode.height,
			        head->state.custom_mode.refresh))
				ok = FALSE;
		}

		if (!gowl_monitor_get_enabled(m)
		    && !gowl_compositor_set_output_enabled(self, m, TRUE))
			ok = FALSE;
		if (!gowl_monitor_set_transform(m,
		        (gint)head->state.transform))
			ok = FALSE;
		if (!gowl_monitor_set_scale(m, (gdouble)head->state.scale))
			ok = FALSE;
		if (!gowl_monitor_set_position(m,
		        head->state.x, head->state.y))
			ok = FALSE;
	}

	if (ok)
		wlr_output_configuration_v1_send_succeeded(config);
	else
		wlr_output_configuration_v1_send_failed(config);
	wlr_output_configuration_v1_destroy(config);

	gowl_compositor_publish_output_config(self);
}

/*
 * output_mgr_config_ok:
 * @self: the compositor
 * @config: a requested output configuration
 *
 * Whether @config could be applied: every head names an output gowl
 * knows, every enabled head's scale is one gowl_monitor_set_scale()
 * takes, and the backend accepts the whole configuration together
 * (wlr_backend_test(): modes, transforms, the lot, as one).
 *
 * This used to check only that the outputs were known, so `test'
 * said yes to a mode the output cannot do.  kanshi and wdisplays use
 * test to pick a configuration that works; they picked that one, and
 * apply then failed half way through.
 */
static gboolean
output_mgr_config_ok(
	GowlCompositor                     *self,
	struct wlr_output_configuration_v1 *config
){
	struct wlr_output_configuration_head_v1 *head;
	struct wlr_backend_output_state *states;
	size_t n = 0, i;
	gboolean ok = TRUE;

	wl_list_for_each(head, &config->heads, link) {
		GList *l;
		gboolean found = FALSE;

		for (l = self->monitors; l != NULL; l = l->next) {
			GowlMonitor *m = (GowlMonitor *)l->data;
			if (m->wlr_output == head->state.output) {
				found = TRUE;
				break;
			}
		}
		if (!found)
			return FALSE;
		if (head->state.enabled
		    && !(head->state.scale >= GOWL_MONITOR_SCALE_MIN
		         && head->state.scale <= GOWL_MONITOR_SCALE_MAX))
			return FALSE;
	}

	states = wlr_output_configuration_v1_build_state(config, &n);
	if (states == NULL)
		return FALSE;
	if (n > 0)
		ok = wlr_backend_test(self->backend, states, n);
	for (i = 0; i < n; i++)
		wlr_output_state_finish(&states[i].base);
	free(states);
	return ok;
}

/*
 * on_output_mgr_test:
 *
 * A client asked us to validate a configuration without applying it:
 * see output_mgr_config_ok().  Always reply so the client never hangs
 * waiting for feedback.
 */
static void
on_output_mgr_test(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_output_configuration_v1 *config;

	self = wl_container_of(listener, self, output_mgr_test);
	config = (struct wlr_output_configuration_v1 *)data;

	if (output_mgr_config_ok(self, config))
		wlr_output_configuration_v1_send_succeeded(config);
	else
		wlr_output_configuration_v1_send_failed(config);
	wlr_output_configuration_v1_destroy(config);
}

/*
 * on_xdg_activation_request:
 *
 * A client requested activation/focus for a surface (e.g. a transient
 * dialog or modal popup that wants keyboard focus).  Resolve the
 * owning toplevel (walking up through popup parents if the request
 * came from a popup) and, if it is a non-embedded client on the
 * selected monitor, focus it.  Otherwise mark it urgent so the bar
 * can hint it.  Embedded clients are skipped (Emacs manages them).
 */
static void
on_xdg_activation_request(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_xdg_activation_v1_request_activate_event *event;
	GowlClient *c = NULL;
	struct wlr_surface *s;

	self = wl_container_of(listener, self, xdg_activation_request);
	event = (struct wlr_xdg_activation_v1_request_activate_event *)data;

	if (event->surface == NULL)
		return;

	/* Walk up through popup parents to the owning toplevel, whose
	 * base->data is the GowlClient (set in on_new_xdg_toplevel). */
	for (s = event->surface; s != NULL; ) {
		struct wlr_xdg_surface *xdg;
		struct wlr_xdg_popup *p;

		xdg = wlr_xdg_surface_try_from_wlr_surface(s);
		if (xdg == NULL)
			break;

		if (xdg->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
			c = (GowlClient *)xdg->data;
			break;
		}

		p = wlr_xdg_popup_try_from_wlr_surface(s);
		if (p != NULL)
			s = p->parent;
		else
			break;
	}

	if (c == NULL || gowl_client_get_embedded(c))
		return;

	/*
	 * A token proves user intent only when it names a seat: the
	 * client created it with the serial of an input event it was
	 * given, and wlroots checked that serial (and, with a surface,
	 * that the surface had the keyboard) when it was committed.  An
	 * unseated token is free for any client to make at any moment, so
	 * honouring it let any window on screen take the keyboard from the
	 * one being typed into -- a password field included -- whenever it
	 * liked.  It is marked urgent instead, as sway does.
	 */
	activate_client_as(self, c,
		event->token != NULL
		&& (event->token->seat != NULL
		    || event->token->data == GOWL_ACTIVATION_TOKEN_OURS));
}

/**
 * gowl_compositor_launch_environ:
 * @self: a #GowlCompositor
 * @envp: (transfer full) (array zero-terminated=1): the environment
 *   the program will be started with
 *
 * Adds a fresh xdg-activation token to @envp, as XDG_ACTIVATION_TOKEN
 * and DESKTOP_STARTUP_ID, for a program gowl is starting on the
 * person's behalf (a spawn bind, the menu, the IPC `spawn' method, an
 * embedder's launcher).  Must run on the compositor's thread, or with
 * the embedder's lock held.
 *
 * Why: an unseated activation token -- one any client can make at any
 * moment -- only marks a window urgent, because honouring it let any
 * program take the keyboard from the window being typed into.  But
 * starting a single-instance program that is already running (a
 * browser, an Emacs client frame, most GTK applications) is exactly
 * that case: the new process hands its activation request to the
 * running one, which asks with whatever token it got, and without one
 * from gowl that is an unseated token of its own.  A token gowl minted
 * is proof the launch was the person's, and on_xdg_activation_request()
 * honours it like a seated one (sway does the same for its `exec').
 * It expires with wlroots' token timeout like any other.
 *
 * With no activation global any inherited token is removed instead: a
 * stale one from gowl's own parent must not be passed on.
 *
 * Returns: (transfer full) (array zero-terminated=1): the environment
 */
gchar **
gowl_compositor_launch_environ(
	GowlCompositor *self,
	gchar         **envp
){
	struct wlr_xdg_activation_token_v1 *tok;
	const gchar *name;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), envp);

	envp = g_environ_unsetenv(envp, "XDG_ACTIVATION_TOKEN");
	envp = g_environ_unsetenv(envp, "DESKTOP_STARTUP_ID");
	if (self->xdg_activation == NULL)
		return envp;
	tok = wlr_xdg_activation_token_v1_create(self->xdg_activation);
	if (tok == NULL)
		return envp;
	/* The mark that it is ours; client-made tokens leave data NULL. */
	tok->data = GOWL_ACTIVATION_TOKEN_OURS;
	name = wlr_xdg_activation_token_v1_get_name(tok);
	if (name == NULL)
		return envp;
	envp = g_environ_setenv(envp, "XDG_ACTIVATION_TOKEN", name, TRUE);
	envp = g_environ_setenv(envp, "DESKTOP_STARTUP_ID", name, TRUE);
	return envp;
}

/**
 * gowl_compositor_spawn_command_line:
 * @self: a #GowlCompositor
 * @command: a command line, split as by the shell (g_shell_parse_argv)
 * @error: (nullable): return location for a #GError
 *
 * Starts @command in the background with an activation token from
 * gowl_compositor_launch_environ(), searching PATH -- what
 * g_spawn_command_line_async() does, plus the token.  The spawn bind
 * and the menu's launch rows go through it.
 *
 * Returns: %TRUE if the program was started
 */
gboolean
gowl_compositor_spawn_command_line(
	GowlCompositor *self,
	const gchar    *command,
	GError        **error
){
	g_auto(GStrv) argv = NULL;
	g_auto(GStrv) envp = NULL;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(command != NULL, FALSE);

	if (!g_shell_parse_argv(command, NULL, &argv, error))
		return FALSE;
	envp = gowl_compositor_launch_environ(self, g_get_environ());
	return g_spawn_async(NULL, argv, envp, G_SPAWN_SEARCH_PATH,
	                     NULL, NULL, NULL, error);
}

/**
 * gowl_compositor_activate_client:
 * @self: the compositor
 * @c: the client that asked, or was asked for, activation
 *
 * The `focus-on-activate' policy, shared by xdg-activation, an X11
 * client's _NET_ACTIVE_WINDOW and a taskbar's foreign-toplevel
 * request:
 *
 *   smart   focus it if it is visible on the selected monitor, mark
 *           it urgent otherwise (the border colour, the bar)
 *   urgent  only ever mark it
 *   focus   view its tags on its monitor and focus it
 *   none    do nothing
 *
 * "smart" is the default and what gowl always did.  "urgent" is for
 * whoever has been pulled out of a terminal by a browser one time too
 * many; "focus" is for a taskbar-driven workflow where a click means
 * "take me there".
 */
void
gowl_compositor_activate_client(
	GowlCompositor *self,
	GowlClient     *c
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(GOWL_IS_CLIENT(c));

	activate_client_as(self, c, TRUE);
}

/*
 * activate_client_as:
 * @may_focus: FALSE when the request carries no proof that the user
 *   asked for it (an unseated xdg-activation token): the window is
 *   then only ever marked urgent, whatever the policy says.
 *
 * The body of gowl_compositor_activate_client().
 */
static void
activate_client_as(
	GowlCompositor *self,
	GowlClient     *c,
	gboolean        may_focus
){
	const gchar *policy = "smart";
	gboolean visible;

	if (c->isembedded || c->mon == NULL)
		return;
	if (self->config != NULL)
		policy = gowl_config_get_focus_on_activate(self->config);

	if (g_strcmp0(policy, "none") == 0)
		return;

	if (!may_focus)
		policy = "urgent";

	/* Pinned by a pointer confinement: another program asking to be
	 * activated is a focus steal, and a steal is what switches a game
	 * stream to the desktop.  It is marked urgent instead, so it is not
	 * lost -- the same thing "urgent" does. */
	if (pointer_confine_pin_blocks_client(self, c))
		policy = "urgent";

	visible = c->mon == self->selmon && VISIBLEON(c, c->mon);
	if (g_strcmp0(policy, "urgent") == 0
	    || (g_strcmp0(policy, "focus") != 0 && !visible)) {
		if (focustop(self, self->selmon) != c) {
			c->isurgent = TRUE;
			client_set_border_color(self, c, self->urgent_color);
			gowl_client_set_urgent(c, TRUE);
		}
		return;
	}

	if (!visible) {
		/* "focus": go to it.  A hidden overlay cannot be viewed by
		 * tag; its module shows it. */
		if (c->isoverlay)
			return;
		if (c->tags != 0
		    && (c->tags & c->mon->tagset[c->mon->seltags]) == 0)
			gowl_monitor_set_tags(c->mon, c->tags);
		self->selmon = c->mon;
	}
	gowl_compositor_focus_client(self, c, TRUE);
}

/**
 * on_layout_change:
 *
 * Called when the output layout changes (output added/removed/moved).
 * Updates monitor geometry.
 */
static void
on_layout_change(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	GList *l;

	self = wl_container_of(listener, self, layout_change);
	(void)data;

	/* Update each monitor's area from the layout.
	 * Use wlr_output_layout_get_box() which accounts for scale
	 * and transform, giving the correct logical dimensions. */
	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;
		struct wlr_box box;

		wlr_output_layout_get_box(self->output_layout,
		                          m->wlr_output, &box);
		/* Out of the layout: lid-disabled, or on its way out.  Its m->m
		 * still describes where it used to be, which is why nothing
		 * below is told to draw on it -- see the dispatch loop. */
		m->in_layout = !wlr_box_empty(&box);
		if (!m->in_layout)
			continue;

		m->m = box;

		/* Keep the previous usable area until arrangelayers compares it
		 * with the new one.  Resetting it here skips arrangement on
		 * resize/rotation when no bar or layer reserves space. */
	}

	/* Resize the desktop background and the lock backdrop to cover
	 * every output ... */
	backdrops_sync(self);

	/* ... and the recording frame with it, so plugging a monitor in
	 * mid-recording does not leave part of the screen unmarked. */
	recording_indicator_sync(self);

	/* Notify wallpaper and bar providers so they can resize.
	 *
	 * Monitors that are not in the layout are skipped: their m->m is the
	 * geometry they had before they left it, and handing that to a
	 * provider makes it draw a screen-sized picture at coordinates that
	 * describe nothing.  They are told again, with a real box, when they
	 * come back. */
	if (self->module_mgr != NULL) {
		for (l = self->monitors; l != NULL; l = l->next) {
			GowlMonitor *m = (GowlMonitor *)l->data;

			if (!m->in_layout)
				continue;
			gowl_module_manager_dispatch_wallpaper_output(
				self->module_mgr, self, m);
			gowl_module_manager_dispatch_bar_render(
				self->module_mgr, self, m);
		}
	}

	/* Recalculate usable area (m->w) from the new monitor geometry
	 * (m->m), subtracting bar height and layer-shell exclusive zones.
	 * arrangelayers calls arrange() internally if m->w changed. */
	for (l = self->monitors; l != NULL; l = l->next)
		gowl_compositor_arrangelayers(self, (GowlMonitor *)l->data);

	/* A lock client's surfaces move with the outputs they are on. */
	gowl_compositor_arrange_lock_surfaces(self);

	/* And so does the built-in lock's prompt, which has no client to
	 * tell: every output, so one that left the layout loses its prompt
	 * (the handler drops it) and one that joined -- plugged in while
	 * locked -- gets one.  These two dispatches had no caller at all,
	 * so a prompt sat at an unplugged screen's old coordinates over a
	 * live one, and a new screen had none.  A no-op unless a lock
	 * module holds the lock. */
	if (self->module_mgr != NULL && self->locked) {
		for (l = self->monitors; l != NULL; l = l->next)
			gowl_module_manager_dispatch_lock_output(
				self->module_mgr, self, l->data);
	}

	/* Re-publish the output-management configuration so portal
	 * backends (xdg-desktop-portal-wlr) and wlr-randr see the new
	 * output layout -- without this the ScreenCast picker has no
	 * outputs to enumerate. */
	gowl_compositor_publish_output_config(self);

	/* And the InputCapture zones, which the portal turns into the
	 * libei regions a KVM (deskflow) takes the screen's shape from:
	 * a rotation or a hotplug that it never hears about leaves the
	 * remote pointer moving over the old rectangle. */
	gowl_input_capture_protocol_layout_changed(
		self->input_capture_protocol);
}

/*
 * gpu_reset_swap:
 * @data: the compositor
 *
 * Replaces a lost renderer, from an idle callback -- see on_gpu_reset()
 * for why not sooner.  In order:
 *
 *   1. make the new renderer and allocator first, so that failing leaves
 *      things as they were: a compositor that cannot draw but is alive,
 *      rather than dwl's exit, which here would take Emacs with it;
 *   2. let effect providers drop the GL objects and buffers they hold on
 *      the old pair while its EGL context still exists -- they build
 *      again, lazily, on the new one;
 *   3. move the lost listener onto the new renderer, since wlroots
 *      asserts that a destroyed renderer has no listeners left;
 *   4. point surface uploads at the new pair, and every output the scene
 *      renders to: the monitors, and the private output a window capture
 *      renders through, which was handed the old pair when the capture
 *      began and, like any wlr_output, never notices its renderer go --
 *      left alone, its next frame would render with a freed one;
 *   5. only then destroy the old pair.  wlroots drops every texture made
 *      with it -- scene buffers, client buffers and cursors listen for
 *      that -- and what remains is putting pixels back:
 *   6. the lock screen: an animated backdrop's frames were textures too,
 *      so the solid backdrop covers the screen again until every monitor
 *      has a new frame, and a reset while locked never shows what the
 *      lock is hiding;
 *   7. the cursor, whose image wlr_cursor only re-applies when it
 *      changes: cleared and set to the default, then the pointer is sent
 *      back into whatever is under it, so a client with a cursor of its
 *      own sets it again;
 *   8. ::renderer-replaced, for the modules that draw into scene buffers
 *      of their own -- wallpaper, bar, borders, the lock prompt.
 *
 * A client window that has not drawn since the reset reappears on its
 * next commit.
 *
 * Modelled on sway's handle_renderer_lost(); the effect release, waiting
 * for the loop, the capture outputs and steps 6 to 8 are what gowl adds.
 */
static void
gpu_reset_swap(void *data)
{
	GowlCompositor          *self;
	struct wlr_renderer     *renderer;
	struct wlr_renderer     *old_renderer;
	struct wlr_allocator    *allocator;
	struct wlr_allocator    *old_allocator;
	struct wlr_scene_output *scene_output;
	GList                   *l;

	self = (GowlCompositor *)data;
	self->gpu_reset_idle = NULL;

	/* 1. The new pair, before anything is let go of. */
	renderer = wlr_renderer_autocreate(self->backend);
	if (renderer == NULL) {
		g_critical("gowl: GPU reset: no new renderer could be made; "
		           "nothing will draw until the compositor restarts");
		return;
	}
	allocator = wlr_allocator_autocreate(self->backend, renderer);
	if (allocator == NULL) {
		g_critical("gowl: GPU reset: no allocator for the new renderer; "
		           "nothing will draw until the compositor restarts");
		wlr_renderer_destroy(renderer);
		return;
	}

	/* 2. Effects let go of what they hold on the old pair, and so does
	 *    the PQ encode -- its swapchains came from the old allocator. */
	gowl_effects_release(self);
	gowl_compositor_drop_pq_encode(self);

	/* 3. The swap, and the lost signal follows the renderer. */
	old_renderer = self->renderer;
	old_allocator = self->allocator;
	self->renderer = renderer;
	self->allocator = allocator;
	wl_list_remove(&self->gpu_reset.link);
	wl_signal_add(&self->renderer->events.lost, &self->gpu_reset);

	/* 4. Surface uploads, the monitors, then every other output the
	 * scene renders to -- the ones window captures run on. */
	wlr_compositor_set_renderer(self->wlr_compositor, self->renderer);
	for (l = self->monitors; l != NULL; l = l->next) {
		GowlMonitor *m = (GowlMonitor *)l->data;

		if (m->wlr_output == NULL)
			continue;
		if (wlr_output_init_render(m->wlr_output, self->allocator,
		                           self->renderer))
			wlr_output_schedule_frame(m->wlr_output);
		else
			g_critical("gowl: GPU reset: output %s would not take "
			           "the new renderer", m->wlr_output->name);
	}
	wl_list_for_each(scene_output, &self->scene->outputs, link) {
		if (scene_output->output->renderer != old_renderer)
			continue;
		if (!wlr_output_init_render(scene_output->output,
		                            self->allocator, self->renderer))
			g_critical("gowl: GPU reset: output %s would not take "
			           "the new renderer", scene_output->output->name);
	}

	/* 5. Only now the old pair. */
	wlr_allocator_destroy(old_allocator);
	wlr_renderer_destroy(old_renderer);

	/* 6. The lock screen covers what it covered. */
	if (self->lock_sink != NULL) {
		gowl_frame_sink_mark_blank(self->lock_sink);
		if (self->locked && self->locked_bg != NULL)
			wlr_scene_node_set_enabled(&self->locked_bg->node, TRUE);
	}

	/* 7. The cursor. */
	wlr_cursor_unset_image(self->wlr_cursor);
	wlr_cursor_set_xcursor(self->wlr_cursor, self->xcursor_mgr, "default");
	wlr_seat_pointer_notify_clear_focus(self->wlr_seat);
	gowl_compositor_motionnotify(self, 0);

	/* 8. Modules redraw what they drew. */
	g_signal_emit(self, compositor_signals[SIGNAL_RENDERER_REPLACED], 0);
	g_message("gowl: GPU reset: drawing with a new renderer");
}

/*
 * on_gpu_reset:
 *
 * The renderer was lost -- a GPU reset, or its device going away -- and
 * wlroots' contract (wlr_renderer.events.lost) is to destroy it and make
 * another.  This used to make one and drop it on the floor, leaving every
 * output on the dead renderer: a desktop that no longer drew, which under
 * cmacs --gowl is the whole session.
 *
 * The swap waits for the event loop.  wlroots can emit lost from inside a
 * render pass, and wl_signal_emit_mutable() keeps two marker listeners on
 * the signal while it runs: destroying the renderer here would fail
 * wlroots' no-listeners-left assert and write into freed memory on the
 * way out.  A second lost before the swap runs changes nothing.
 */
static void
on_gpu_reset(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;

	self = wl_container_of(listener, self, gpu_reset);
	(void)data;

	if (self->gpu_reset_idle != NULL)
		return;
	g_warning("gowl: GPU reset: the renderer was lost; swapping in a "
	          "new one");
	self->gpu_reset_idle = wl_event_loop_add_idle(self->event_loop,
	                                              gpu_reset_swap, self);
}

/* -----------------------------------------------------------
 * Input callbacks
 * ----------------------------------------------------------- */

/**
 * on_new_input:
 *
 * Called when a new input device (keyboard, pointer, etc.) is
 * detected.  Routes keyboards to the keyboard group and pointers
 * to the cursor.  Ported from dwl's inputdevice().
 */
static void
on_new_input(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_input_device *device;

	self = wl_container_of(listener, self, new_input);
	device = (struct wlr_input_device *)data;

	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		create_keyboard(self,
		                wlr_keyboard_from_input_device(device));
		break;
	case WLR_INPUT_DEVICE_POINTER:
		create_pointer(self,
		               wlr_pointer_from_input_device(device));
		break;
	case WLR_INPUT_DEVICE_SWITCH: {
		/* Listen to every switch so the internal panel can be
		 * powered off/on as the lid is shut and opened.  Not only the
		 * first: on a convertible the tablet-mode switch can come
		 * first, and the lid's events were then never heard.  The
		 * toggle handler keeps the lid's own. */
		struct wlr_switch *sw = wlr_switch_from_input_device(device);
		GowlSwitchDevice *sd = g_new0(GowlSwitchDevice, 1);

		sd->compositor = self;
		LISTEN(&sw->events.toggle, &sd->toggle, on_lid_toggle);
		LISTEN(&device->events.destroy, &sd->destroy,
		       on_lid_switch_destroy);
		gowl_compositor_update_lid_outputs(self);
		break;
	}
	default:
		/* Tablets and tablet pads.  Everything else is genuinely
		 * unhandled and falls through silently, as before. */
		gowl_tablet_new_device(self, device);
		break;
	}

	/* A device arrived: what the seat advertises may have changed. */
	gowl_compositor_update_seat_capabilities(self);
}

/*
 * GOWL_SEAT_KEYBOARD in the environment: "always" (or 1/on/true/yes)
 * forces the keyboard capability, "auto" (or 0/off/false/no) makes it
 * automatic, and both override the config.  The hook a test rig or a
 * session launcher uses, where there is no config file to edit.
 * Returns -1 when the variable is unset, empty or says nothing known.
 */
static gint
seat_keyboard_from_environment(void)
{
	static gboolean warned = FALSE;
	const gchar *value;

	value = g_getenv("GOWL_SEAT_KEYBOARD");
	if (value == NULL || *value == '\0')
		return -1;
	if (g_ascii_strcasecmp(value, "always") == 0
	    || g_ascii_strcasecmp(value, "on") == 0
	    || g_ascii_strcasecmp(value, "true") == 0
	    || g_ascii_strcasecmp(value, "yes") == 0
	    || g_strcmp0(value, "1") == 0)
		return 1;
	if (g_ascii_strcasecmp(value, "auto") == 0
	    || g_ascii_strcasecmp(value, "off") == 0
	    || g_ascii_strcasecmp(value, "false") == 0
	    || g_ascii_strcasecmp(value, "no") == 0
	    || g_strcmp0(value, "0") == 0)
		return 0;
	/* Once: this is asked every time the capabilities are decided. */
	if (!warned) {
		warned = TRUE;
		g_warning("GOWL_SEAT_KEYBOARD='%s' is neither `always' nor "
		          "`auto'; ignored", value);
	}
	return -1;
}

gboolean
gowl_compositor_get_force_seat_keyboard(GowlCompositor *self)
{
	gint env;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	env = seat_keyboard_from_environment();
	if (env >= 0)
		return env > 0;
	return self->config != NULL
	       && gowl_config_get_force_seat_keyboard(self->config);
}

/*
 * Whether the seat has a keyboard to advertise.
 *
 * It used to be "a physical keyboard is plugged in", which left a
 * machine with none -- a tablet, a headset, a headless session --
 * without wl_keyboard for ever: keys injected through a virtual
 * keyboard (an on-screen keyboard, wtype) reached no client, because no
 * client had a wl_keyboard to receive them on, and a toolkit, which
 * learns that its window is focused from wl_keyboard.enter, never
 * enabled its text input.
 *
 * A keyboard is any of:
 *
 *   - a device in the keyboard group (hardware, the ordinary case);
 *   - a device an input remapper claimed, which is outside the group
 *     but still a keyboard: with only a pedal plugged in, its remapped
 *     keys still need a wl_keyboard to arrive on;
 *   - a virtual keyboard a client created.  Virtual keyboards are still
 *     kept out of the group (gowl-text-input.c says why); they count
 *     here because their keys are delivered to the same seat;
 *   - nothing at all, when the capability is forced on.
 */
gboolean
gowl_compositor_seat_has_keyboard(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	if (self->wlr_kb_group != NULL
	    && !wl_list_empty(&self->wlr_kb_group->devices))
		return TRUE;
	if (gowl_input_remap_core_has_claimed_keyboard(self))
		return TRUE;
	if (gowl_text_input_has_virtual_keyboard(self))
		return TRUE;
	return gowl_compositor_get_force_seat_keyboard(self);
}

/**
 * gowl_compositor_update_seat_capabilities:
 * @self: a #GowlCompositor
 *
 * Decides what the seat advertises and tells the clients when that
 * changed.  The pointer is always there (the cursor exists without a
 * mouse, and motion can be injected); the keyboard as
 * gowl_compositor_seat_has_keyboard() says.
 *
 * Every place that used to compute this for itself calls here, so the
 * rule cannot come to differ between them: one that forgot the virtual
 * keyboards would take the capability away from under an on-screen
 * keyboard the next time a mouse was plugged in.
 */
void
gowl_compositor_update_seat_capabilities(GowlCompositor *self)
{
	guint32 caps;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_seat == NULL)
		return;

	caps = WL_SEAT_CAPABILITY_POINTER;
	if (gowl_compositor_seat_has_keyboard(self))
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;

	/* Unchanged: say nothing.  wlroots sends wl_seat.capabilities to
	 * every client on each call, and a client is entitled to rebind
	 * its devices whenever it hears one. */
	if (caps == self->wlr_seat->capabilities)
		return;
	wlr_seat_set_capabilities(self->wlr_seat, caps);
}

void
gowl_compositor_set_force_seat_keyboard(
	GowlCompositor *self,
	gboolean        on
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->config != NULL)
		gowl_config_set_force_seat_keyboard(self->config, on);
	gowl_compositor_update_seat_capabilities(self);
}

/**
 * create_keyboard:
 *
 * Configures a new keyboard device and adds it to the keyboard group.
 */
static void
create_keyboard(
	GowlCompositor      *self,
	struct wlr_keyboard  *keyboard
){
	struct xkb_keymap  *keymap;

	/* The configured keymap, the same one the group carries */
	keymap = build_keymap(self);
	if (keymap != NULL) {
		wlr_keyboard_set_keymap(keyboard, keymap);
		xkb_keymap_unref(keymap);
	}

	/* Add to the keyboard group (shared XKB state) -- unless an input
	 * remapper claims this device, which then keeps it apart so its
	 * keys reach nothing before the remapper decides what they are
	 * (gowl-input-remap-core.c; FALSE at once with no remapper). */
	if (!gowl_input_remap_core_try_claim(self, &keyboard->base))
		wlr_keyboard_group_add_keyboard(self->wlr_kb_group, keyboard);
	gowl_input_config_track_device(self, &keyboard->base);
}

/*
 * The keymap the config asks for: a keymap file if it names one, else
 * rules/model/layout/variant/options, each of which falls back to the
 * XKB_DEFAULT_* environment and then to xkb's own defaults when unset
 * -- which is what an empty struct did before these keys existed.
 */
static struct xkb_keymap *
build_keymap(GowlCompositor *self)
{
	struct xkb_context *ctx;
	struct xkb_keymap  *keymap = NULL;
	struct xkb_rule_names rules = { 0 };
	const gchar *file = NULL;

	ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (ctx == NULL)
		return NULL;

	if (self->config != NULL) {
		rules.rules   = gowl_config_get_xkb_rules(self->config);
		rules.model   = gowl_config_get_xkb_model(self->config);
		rules.layout  = gowl_config_get_xkb_layout(self->config);
		rules.variant = gowl_config_get_xkb_variant(self->config);
		rules.options = gowl_config_get_xkb_options(self->config);
		file          = gowl_config_get_xkb_file(self->config);
	}

	if (file != NULL && *file != '\0') {
		FILE *fp = fopen(file, "r");

		if (fp != NULL) {
			keymap = xkb_keymap_new_from_file(ctx, fp,
				XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
			fclose(fp);
		}
		if (keymap == NULL)
			g_warning("xkb-file '%s' could not be loaded; using "
			          "the rules set instead", file);
	}
	if (keymap == NULL)
		keymap = xkb_keymap_new_from_names(ctx, &rules,
		                                   XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (keymap == NULL && rules.layout != NULL) {
		struct xkb_rule_names fallback = { 0 };

		g_warning("XKB layout '%s' (variant '%s', options '%s') does "
		          "not compile; using the default keymap",
		          rules.layout, rules.variant != NULL ? rules.variant : "",
		          rules.options != NULL ? rules.options : "");
		keymap = xkb_keymap_new_from_names(ctx, &fallback,
		                                   XKB_KEYMAP_COMPILE_NO_FLAGS);
	}
	xkb_context_unref(ctx);
	return keymap;
}

static void
apply_keymap_to(struct wlr_keyboard *kb, gpointer user_data)
{
	wlr_keyboard_set_keymap(kb, (struct xkb_keymap *)user_data);
}

/**
 * gowl_compositor_apply_keymap:
 * @self: a #GowlCompositor
 *
 * Rebuilds the keymap from the config's xkb-* keys and applies it to
 * the keyboard group and every keyboard in it.  What a config reload
 * calls.
 */
void
gowl_compositor_apply_keymap(GowlCompositor *self)
{
	struct xkb_keymap *keymap;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_kb_group == NULL)
		return;
	keymap = build_keymap(self);
	if (keymap == NULL)
		return;
	/* A repeat armed against the old keymap ends here.  It was armed
	 * with keysyms read out of that keymap, and the press that armed
	 * it may be the reload bind itself (Super+Shift+r held). */
	self->keymap_serial++;
	self->kb_nsyms = 0;
	if (self->key_repeat_source != NULL)
		wl_event_source_timer_update(self->key_repeat_source, 0);
	wlr_keyboard_set_keymap(&self->wlr_kb_group->keyboard, keymap);
	gowl_input_config_foreach_keyboard(self, apply_keymap_to, keymap);
	xkb_keymap_unref(keymap);
	announce_keyboard_layout(self, TRUE);
}

/* Emits keyboard-layout-changed if the group changed, or when @force. */
static void
announce_keyboard_layout(GowlCompositor *self, gboolean force)
{
	struct wlr_keyboard *kb;
	const gchar *name;
	guint group;

	if (self->wlr_kb_group == NULL)
		return;
	kb = &self->wlr_kb_group->keyboard;
	if (kb->keymap == NULL)
		return;
	group = kb->modifiers.group;
	if (!force && group == self->last_kb_group)
		return;
	self->last_kb_group = group;
	name = xkb_keymap_layout_get_name(kb->keymap, group);
	if (name == NULL)
		name = "";
	g_signal_emit_by_name(self, "keyboard-layout-changed", name, group);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT keymap %u %s", group, name);
}

/**
 * gowl_compositor_switch_keyboard_layout:
 * @self: a #GowlCompositor
 * @which: "next", "prev", or a layout index from 0
 *
 * Switches the active XKB layout group of every keyboard: the
 * `switch-layout' action.  With a single layout configured this does
 * nothing.
 *
 * Returns: %TRUE if the layout changed
 */
gboolean
gowl_compositor_switch_keyboard_layout(
	GowlCompositor *self,
	const gchar    *which
){
	struct wlr_keyboard *kb;
	xkb_layout_index_t n, cur, next;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	if (self->wlr_kb_group == NULL)
		return FALSE;
	kb = &self->wlr_kb_group->keyboard;
	if (kb->keymap == NULL)
		return FALSE;
	n = xkb_keymap_num_layouts(kb->keymap);
	if (n < 2)
		return FALSE;
	cur = kb->modifiers.group;
	if (which == NULL || g_ascii_strcasecmp(which, "next") == 0)
		next = (cur + 1) % n;
	else if (g_ascii_strcasecmp(which, "prev") == 0
	         || g_ascii_strcasecmp(which, "previous") == 0)
		next = (cur + n - 1) % n;
	else
		next = (xkb_layout_index_t)CLAMP(atoi(which), 0, (gint)n - 1);
	if (next == cur)
		return FALSE;
	wlr_keyboard_notify_modifiers(kb, kb->modifiers.depressed,
	                              kb->modifiers.latched,
	                              kb->modifiers.locked, next);
	announce_keyboard_layout(self, FALSE);
	return TRUE;
}

/**
 * gowl_compositor_get_keyboard_layout:
 * @self: a #GowlCompositor
 * @index: (out) (optional): the active layout's index
 *
 * Returns: (transfer none) (nullable): the active layout's name as the
 *   keymap gives it ("English (US)"), or %NULL before start
 */
const gchar *
gowl_compositor_get_keyboard_layout(
	GowlCompositor *self,
	guint          *index
){
	struct wlr_keyboard *kb;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	if (self->wlr_kb_group == NULL)
		return NULL;
	kb = &self->wlr_kb_group->keyboard;
	if (kb->keymap == NULL)
		return NULL;
	if (index != NULL)
		*index = kb->modifiers.group;
	return xkb_keymap_layout_get_name(kb->keymap, kb->modifiers.group);
}

/**
 * gowl_compositor_set_key_mode:
 * @self: a #GowlCompositor
 * @mode: (nullable): the mode to enter; %NULL, "" or "default" for
 *   the default mode
 *
 * The `mode' action.  Emits #GowlCompositor::mode-changed when the
 * mode actually changes.
 */
void
gowl_compositor_set_key_mode(
	GowlCompositor *self,
	const gchar    *mode
){
	gchar *next;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	next = (mode != NULL && *mode != '\0' && g_strcmp0(mode, "default") != 0)
	       ? g_strdup(mode) : NULL;
	if (g_strcmp0(next, self->key_mode) == 0) {
		g_free(next);
		return;
	}
	g_free(self->key_mode);
	self->key_mode = next;
	/* A mode change ends any repeat: the held key means something
	 * else now, or nothing. */
	self->kb_nsyms = 0;
	if (self->key_repeat_source != NULL)
		wl_event_source_timer_update(self->key_repeat_source, 0);
	g_signal_emit_by_name(self, "mode-changed",
	                      self->key_mode != NULL ? self->key_mode : "default");
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT mode %s",
		                     self->key_mode != NULL ? self->key_mode : "default");
}

/**
 * gowl_compositor_get_key_mode:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none): the key mode in force, "default" when none
 */
const gchar *
gowl_compositor_get_key_mode(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), "default");

	return self->key_mode != NULL ? self->key_mode : "default";
}

/**
 * gowl_compositor_declare_key_modes:
 * @self: a #GowlCompositor
 * @owner: who declares them (a module's name); its earlier
 *   declaration is replaced
 * @modes: (array zero-terminated=1) (nullable): the mode names, or
 *   %NULL to withdraw everything @owner declared
 *
 * Declares key modes that no configured keybind names.  A key mode is
 * the compositor's, shared by keybinds (`mode:') and by the hotkey
 * module (`hotkey: modes:'), so it can be entered from either; but the
 * IPC refuses to enter a mode nothing declares (a typo used to disable
 * every default-mode bind), and it only knew the keybinds' -- so a mode
 * only the hotkey module had was refused over the socket.  A module
 * that has modes of its own declares them here, again whenever they
 * change, and withdraws them when it goes.
 */
void
gowl_compositor_declare_key_modes(
	GowlCompositor      *self,
	const gchar         *owner,
	const gchar * const *modes
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(owner != NULL);

	if (modes == NULL || modes[0] == NULL) {
		if (self->declared_modes != NULL)
			g_hash_table_remove(self->declared_modes, owner);
		return;
	}
	if (self->declared_modes == NULL)
		self->declared_modes = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free,
			(GDestroyNotify)g_strfreev);
	g_hash_table_insert(self->declared_modes, g_strdup(owner),
	                    g_strdupv((gchar **)modes));
}

/**
 * gowl_compositor_key_mode_is_declared:
 * @self: a #GowlCompositor
 * @mode: a key mode name
 *
 * Whether entering @mode leaves something bound: it is `default' (or
 * empty), a configured keybind's `mode:', or declared by a module
 * (gowl_compositor_declare_key_modes()).
 *
 * Returns: %TRUE when @mode is known
 */
gboolean
gowl_compositor_key_mode_is_declared(
	GowlCompositor *self,
	const gchar    *mode
){
	GHashTableIter it;
	gpointer v;
	GArray *kbs;
	guint i;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	if (mode == NULL || *mode == '\0' || g_strcmp0(mode, "default") == 0)
		return TRUE;
	kbs = self->config != NULL ? gowl_config_get_keybinds(self->config)
	                           : NULL;
	for (i = 0; kbs != NULL && i < kbs->len; i++)
		if (g_strcmp0(g_array_index(kbs, GowlKeybindEntry, i).mode,
		              mode) == 0)
			return TRUE;
	if (self->declared_modes == NULL)
		return FALSE;
	g_hash_table_iter_init(&it, self->declared_modes);
	while (g_hash_table_iter_next(&it, NULL, &v))
		if (g_strv_contains((const gchar * const *)v, mode))
			return TRUE;
	return FALSE;
}

/**
 * create_pointer:
 *
 * Attaches a new pointer device to the cursor.
 */
static void
create_pointer(
	GowlCompositor     *self,
	struct wlr_pointer  *pointer
){
	struct wlr_input_device *dev = &pointer->base;

	/* GNOME-like touchpad defaults; see gowl-input-config.c. */
	if (wlr_input_device_is_libinput(dev))
		gowl_input_config_touchpad_defaults(
			wlr_libinput_get_device_handle(dev));

	wlr_cursor_attach_input_device(self->wlr_cursor,
	                               &pointer->base);
	/* The `input:' section, on top of the defaults above; and the
	 * device is remembered for a reload. */
	gowl_input_config_track_device(self, &pointer->base);
	/* A claimed pointer stays attached: only its buttons and wheel are
	 * offered to the remapper (on_cursor_button, on_cursor_axis). */
	gowl_input_remap_core_try_claim(self, &pointer->base);
}

/* -----------------------------------------------------------
 * Touchpad gesture relays
 *
 * wlr_cursor aggregates libinput swipe/pinch/hold gesture events from
 * every attached pointer; forward them to the focused client through
 * the pointer-gestures protocol (zwp_pointer_gestures_v1).
 *
 * Touchpad gestures are offered to modules before the focused client.
 *
 * A claimed gesture is one the application will NEVER see, which is right
 * -- a three-finger swipe that turns the desktop and also scrolls the
 * browser underneath it is nobody's intent -- but it means the claimant
 * has to be remembered for the whole gesture rather than re-asked on
 * every update: a handler that stopped claiming halfway would drop the
 * gesture into the client mid-swipe.
 * ----------------------------------------------------------- */
static void
on_cursor_swipe_begin(struct wl_listener *listener, void *data)
{
	GowlCompositor *self =
		wl_container_of(listener, self, cursor_swipe_begin);
	struct wlr_pointer_swipe_begin_event *ev = data;

	/* A gesture is the user at the machine (idle, dpms, auto-lock). */
	gowl_compositor_note_input_activity(self);

	self->gesture_claimant = NULL;
	/* A configured gesture comes before the modules: the user bound
	 * it, the cube merely offers.  Summed here, decided at the end. */
	self->gesture_bound = gesture_bound_for(self, GOWL_GESTURE_SWIPE,
	                                        ev->fingers);
	if (self->gesture_bound) {
		self->gesture_fingers = ev->fingers;
		self->gesture_dx = 0;
		self->gesture_dy = 0;
		return;
	}
	if (self->module_mgr != NULL) {
		GPtrArray *handlers =
			gowl_module_manager_gesture_handlers(self->module_mgr);
		guint i;

		for (i = 0; handlers != NULL && i < handlers->len; i++) {
			GowlGestureHandler *h = g_ptr_array_index(handlers, i);

			if (gowl_gesture_handler_swipe_begin(h, self, ev->fingers)) {
				self->gesture_claimant = h;
				break;
			}
		}
		g_clear_pointer(&handlers, g_ptr_array_unref);
	}
	if (self->gesture_claimant != NULL)
		return;

	wlr_pointer_gestures_v1_send_swipe_begin(self->pointer_gestures,
		self->wlr_seat, ev->time_msec, ev->fingers);
}

static void
on_cursor_swipe_update(struct wl_listener *listener, void *data)
{
	GowlCompositor *self =
		wl_container_of(listener, self, cursor_swipe_update);
	struct wlr_pointer_swipe_update_event *ev = data;

	gowl_compositor_note_input_activity(self);

	if (self->gesture_bound) {
		self->gesture_dx += ev->dx;
		self->gesture_dy += ev->dy;
		return;
	}
	if (self->gesture_claimant != NULL) {
		gowl_gesture_handler_swipe_update(self->gesture_claimant, self,
		                                  ev->dx, ev->dy);
		return;
	}
	wlr_pointer_gestures_v1_send_swipe_update(self->pointer_gestures,
		self->wlr_seat, ev->time_msec, ev->dx, ev->dy);
}

static void
on_cursor_swipe_end(struct wl_listener *listener, void *data)
{
	GowlCompositor *self =
		wl_container_of(listener, self, cursor_swipe_end);
	struct wlr_pointer_swipe_end_event *ev = data;

	gowl_compositor_note_input_activity(self);

	if (self->gesture_bound) {
		self->gesture_bound = FALSE;
		if (!ev->cancelled) {
			GowlGestureDirection dir = gowl_gesture_classify_swipe(
				self->gesture_dx, self->gesture_dy,
				GOWL_GESTURE_SWIPE_THRESHOLD);

			if (dir != GOWL_GESTURE_NONE)
				dispatch_gesture(self, GOWL_GESTURE_SWIPE, dir,
				                 self->gesture_fingers);
		}
		return;
	}
	if (self->gesture_claimant != NULL) {
		GowlGestureHandler *h = self->gesture_claimant;

		/* Cleared FIRST: the handler may start an animation that runs a
		 * frame during this call, and a stale claimant would then eat a
		 * gesture that has already ended. */
		self->gesture_claimant = NULL;
		gowl_gesture_handler_swipe_end(h, self, ev->cancelled);
		return;
	}
	wlr_pointer_gestures_v1_send_swipe_end(self->pointer_gestures,
		self->wlr_seat, ev->time_msec, ev->cancelled);
}

static void
on_cursor_pinch_begin(struct wl_listener *listener, void *data)
{
	GowlCompositor *self =
		wl_container_of(listener, self, cursor_pinch_begin);
	struct wlr_pointer_pinch_begin_event *ev = data;

	gowl_compositor_note_input_activity(self);

	self->pinch_claimant = NULL;
	self->pinch_bound = gesture_bound_for(self, GOWL_GESTURE_PINCH,
	                                      ev->fingers);
	if (self->pinch_bound) {
		self->pinch_fingers = ev->fingers;
		self->pinch_scale = 1.0;
		return;
	}
	if (self->module_mgr != NULL) {
		GPtrArray *handlers =
			gowl_module_manager_gesture_handlers(self->module_mgr);
		guint i;

		for (i = 0; handlers != NULL && i < handlers->len; i++) {
			GowlGestureHandler *h = g_ptr_array_index(handlers, i);

			if (gowl_gesture_handler_pinch_begin(h, self, ev->fingers)) {
				self->pinch_claimant = h;
				break;
			}
		}
		g_clear_pointer(&handlers, g_ptr_array_unref);
	}
	if (self->pinch_claimant != NULL)
		return;

	wlr_pointer_gestures_v1_send_pinch_begin(self->pointer_gestures,
		self->wlr_seat, ev->time_msec, ev->fingers);
}

static void
on_cursor_pinch_update(struct wl_listener *listener, void *data)
{
	GowlCompositor *self =
		wl_container_of(listener, self, cursor_pinch_update);
	struct wlr_pointer_pinch_update_event *ev = data;

	gowl_compositor_note_input_activity(self);

	if (self->pinch_bound) {
		/* libinput's scale is absolute since the pinch began. */
		self->pinch_scale = ev->scale;
		return;
	}
	if (self->pinch_claimant != NULL) {
		gowl_gesture_handler_pinch_update(self->pinch_claimant, self,
		                                  ev->dx, ev->dy, ev->scale,
		                                  ev->rotation);
		return;
	}
	wlr_pointer_gestures_v1_send_pinch_update(self->pointer_gestures,
		self->wlr_seat, ev->time_msec, ev->dx, ev->dy,
		ev->scale, ev->rotation);
}

static void
on_cursor_pinch_end(struct wl_listener *listener, void *data)
{
	GowlCompositor *self =
		wl_container_of(listener, self, cursor_pinch_end);
	struct wlr_pointer_pinch_end_event *ev = data;

	gowl_compositor_note_input_activity(self);

	if (self->pinch_bound) {
		self->pinch_bound = FALSE;
		if (!ev->cancelled) {
			GowlGestureDirection dir =
				gowl_gesture_classify_pinch(self->pinch_scale);

			if (dir != GOWL_GESTURE_NONE)
				dispatch_gesture(self, GOWL_GESTURE_PINCH, dir,
				                 self->pinch_fingers);
		}
		return;
	}
	if (self->pinch_claimant != NULL) {
		GowlGestureHandler *h = self->pinch_claimant;

		self->pinch_claimant = NULL;
		gowl_gesture_handler_pinch_end(h, self, ev->cancelled);
		return;
	}
	wlr_pointer_gestures_v1_send_pinch_end(self->pointer_gestures,
		self->wlr_seat, ev->time_msec, ev->cancelled);
}

static void
on_cursor_hold_begin(struct wl_listener *listener, void *data)
{
	GowlCompositor *self =
		wl_container_of(listener, self, cursor_hold_begin);
	struct wlr_pointer_hold_begin_event *ev = data;

	gowl_compositor_note_input_activity(self);
	wlr_pointer_gestures_v1_send_hold_begin(self->pointer_gestures,
		self->wlr_seat, ev->time_msec, ev->fingers);
}

static void
on_cursor_hold_end(struct wl_listener *listener, void *data)
{
	GowlCompositor *self =
		wl_container_of(listener, self, cursor_hold_end);
	struct wlr_pointer_hold_end_event *ev = data;

	gowl_compositor_note_input_activity(self);
	wlr_pointer_gestures_v1_send_hold_end(self->pointer_gestures,
		self->wlr_seat, ev->time_msec, ev->cancelled);
}

/* -----------------------------------------------------------
 * Keyboard callbacks
 * ----------------------------------------------------------- */

/* -----------------------------------------------------------
 * Focus by direction, by urgency, by history
 *
 * The choice of window is pure geometry and list order, in functions
 * of their own so a test can ask without a seat; the actions focus
 * what they return, viewing the window's tags first when it is on
 * another.
 * ----------------------------------------------------------- */

/*
 * A keybind argument that names a direction for a two-state action.
 *
 * "on"/"below" and "off"/"above" set it outright; nothing, an empty
 * string and "toggle" mean @fallback, which is whatever the caller
 * worked out the toggle should do.  Anything else is a config mistake
 * and is refused with a warning rather than guessed at -- guessing
 * would make a misspelled bind look like a broken key.
 */
static gboolean
keybind_arg_wanted(const gchar *arg, gboolean fallback, gboolean *out)
{
	if (arg == NULL || *arg == '\0'
	    || g_ascii_strcasecmp(arg, "toggle") == 0) {
		*out = fallback;
		return TRUE;
	}
	if (g_ascii_strcasecmp(arg, "on") == 0
	    || g_ascii_strcasecmp(arg, "below") == 0) {
		*out = TRUE;
		return TRUE;
	}
	if (g_ascii_strcasecmp(arg, "off") == 0
	    || g_ascii_strcasecmp(arg, "above") == 0) {
		*out = FALSE;
		return TRUE;
	}
	g_warning("keybind: unknown argument '%s'; expected on, off, "
	          "below, above, toggle or nothing", arg);
	return FALSE;
}

static gboolean
direction_from_string(const gchar *arg, GowlDirection *out)
{
	if (arg == NULL)
		return FALSE;
	if (g_ascii_strcasecmp(arg, "left") == 0)
		*out = GOWL_DIRECTION_LEFT;
	else if (g_ascii_strcasecmp(arg, "right") == 0)
		*out = GOWL_DIRECTION_RIGHT;
	else if (g_ascii_strcasecmp(arg, "up") == 0)
		*out = GOWL_DIRECTION_UP;
	else if (g_ascii_strcasecmp(arg, "down") == 0)
		*out = GOWL_DIRECTION_DOWN;
	else
		return FALSE;
	return TRUE;
}

/* Whether the ranges [a0,a1) and [b0,b1) share any length. */
static gboolean
ranges_overlap(gint a0, gint a1, gint b0, gint b1)
{
	return MAX(a0, b0) < MIN(a1, b1);
}

/**
 * gowl_compositor_direction_neighbour:
 * @self: a #GowlCompositor
 * @from: the window to step from
 * @direction: which way
 *
 * The visible window on @from's monitor nearest in a direction: its
 * centre must lie that way, windows that overlap @from across the
 * other axis come first (the one straight across beats one diagonal),
 * then the closest.  Pure: nothing is focused.
 *
 * Returns: (transfer none) (nullable): the neighbour, or %NULL when
 *   nothing lies that way on this monitor
 */
GowlClient *
gowl_compositor_direction_neighbour(
	GowlCompositor *self,
	GowlClient     *from,
	GowlDirection   direction
){
	GowlClient *best = NULL;
	gdouble best_score = 0;
	gint fx, fy;
	GList *l;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(GOWL_IS_CLIENT(from), NULL);

	if (from->mon == NULL)
		return NULL;
	fx = from->geom.x + from->geom.width / 2;
	fy = from->geom.y + from->geom.height / 2;

	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;
		gint cx, cy, primary, secondary;
		gboolean across;
		gdouble score;

		if (c == from || c->isembedded || !VISIBLEON(c, from->mon))
			continue;
		cx = c->geom.x + c->geom.width / 2;
		cy = c->geom.y + c->geom.height / 2;

		switch (direction) {
		case GOWL_DIRECTION_LEFT:
			if (cx >= fx)
				continue;
			primary = fx - cx;
			secondary = ABS(cy - fy);
			across = ranges_overlap(c->geom.y, c->geom.y + c->geom.height,
			                        from->geom.y, from->geom.y + from->geom.height);
			break;
		case GOWL_DIRECTION_RIGHT:
			if (cx <= fx)
				continue;
			primary = cx - fx;
			secondary = ABS(cy - fy);
			across = ranges_overlap(c->geom.y, c->geom.y + c->geom.height,
			                        from->geom.y, from->geom.y + from->geom.height);
			break;
		case GOWL_DIRECTION_UP:
			if (cy >= fy)
				continue;
			primary = fy - cy;
			secondary = ABS(cx - fx);
			across = ranges_overlap(c->geom.x, c->geom.x + c->geom.width,
			                        from->geom.x, from->geom.x + from->geom.width);
			break;
		case GOWL_DIRECTION_DOWN:
		default:
			if (cy <= fy)
				continue;
			primary = cy - fy;
			secondary = ABS(cx - fx);
			across = ranges_overlap(c->geom.x, c->geom.x + c->geom.width,
			                        from->geom.x, from->geom.x + from->geom.width);
			break;
		}
		/* Straight across first, then near; the secondary distance
		 * only breaks ties among windows equally far along. */
		score = (across ? 0.0 : 1e6) + primary * 4.0 + secondary;
		if (best == NULL || score < best_score) {
			best = c;
			best_score = score;
		}
	}
	return best;
}

/* The monitor next to @m in a direction, by output layout. */
static GowlMonitor *
monitor_in_direction(GowlCompositor *self, GowlMonitor *m, GowlDirection direction)
{
	struct wlr_output *out;
	enum wlr_direction wd;
	GList *l;

	if (self->output_layout == NULL || m == NULL || m->wlr_output == NULL)
		return NULL;
	switch (direction) {
	case GOWL_DIRECTION_LEFT:  wd = WLR_DIRECTION_LEFT;  break;
	case GOWL_DIRECTION_RIGHT: wd = WLR_DIRECTION_RIGHT; break;
	case GOWL_DIRECTION_UP:    wd = WLR_DIRECTION_UP;    break;
	default:                   wd = WLR_DIRECTION_DOWN;  break;
	}
	out = wlr_output_layout_adjacent_output(self->output_layout, wd,
		m->wlr_output, m->m.x + m->m.width / 2.0, m->m.y + m->m.height / 2.0);
	if (out == NULL)
		return NULL;
	for (l = self->monitors; l != NULL; l = l->next)
		if (((GowlMonitor *)l->data)->wlr_output == out)
			return (GowlMonitor *)l->data;
	return NULL;
}

/* Focus @c, viewing its tags first if it is on another, and tell the
 * effects when the keyboard actually moved. */
static void
focus_and_view(GowlCompositor *self, GowlClient *c)
{
	if (c == NULL || c->mon == NULL)
		return;
	if (!c->isoverlay && !VISIBLEON(c, c->mon) && c->tags != 0)
		gowl_monitor_set_tags(c->mon, c->tags);
	self->selmon = c->mon;
	gowl_compositor_focus_client(self, c, TRUE);
	gowl_compositor_arrange(self, c->mon);
	if (client_surface(c) != NULL && self->wlr_seat != NULL
	    && self->wlr_seat->keyboard_state.focused_surface == client_surface(c))
		gowl_effects_client_event(self, c,
			GOWL_SCENE_EFFECT_KEYBOARD_FOCUS, NULL, FALSE);
}

/**
 * gowl_compositor_focus_direction:
 * @self: a #GowlCompositor
 * @direction: which way
 *
 * The `focus-dir' action: focuses the nearest window that way on the
 * focused monitor, or the top window of the next monitor that way
 * when there is none.
 *
 * Returns: %TRUE if focus moved
 */
gboolean
gowl_compositor_focus_direction(
	GowlCompositor *self,
	GowlDirection   direction
){
	GowlClient *sel, *to;
	GowlMonitor *m;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	sel = focustop(self, self->selmon);
	to = sel != NULL
	     ? gowl_compositor_direction_neighbour(self, sel, direction) : NULL;
	if (to != NULL) {
		focus_and_view(self, to);
		return TRUE;
	}
	m = monitor_in_direction(self, self->selmon, direction);
	if (m == NULL || m == self->selmon)
		return FALSE;
	self->selmon = m;
	to = focustop(self, m);
	gowl_compositor_focus_client(self, to, TRUE);
	return TRUE;
}

/**
 * gowl_compositor_urgent_client:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the most recently mapped window
 *   that is marked urgent, on any monitor or tag, or %NULL
 */
GowlClient *
gowl_compositor_urgent_client(GowlCompositor *self)
{
	GList *l;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;

		if (c->isurgent && !c->isembedded)
			return c;
	}
	return NULL;
}

/**
 * gowl_compositor_focus_urgent:
 * @self: a #GowlCompositor
 *
 * The `focus-urgent' action.
 *
 * Returns: %TRUE if there was an urgent window and it was focused
 */
gboolean
gowl_compositor_focus_urgent(GowlCompositor *self)
{
	GowlClient *c;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	c = gowl_compositor_urgent_client(self);
	if (c == NULL)
		return FALSE;
	focus_and_view(self, c);
	return TRUE;
}

/**
 * gowl_compositor_last_focused:
 * @self: a #GowlCompositor
 *
 * Returns: (transfer none) (nullable): the window that had the keyboard
 *   before the current one, on any tag, or %NULL
 */
GowlClient *
gowl_compositor_last_focused(GowlCompositor *self)
{
	GList *l;
	gboolean skipped_current = FALSE;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	for (l = self->fstack; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;

		if (c->isembedded || (c->isoverlay && !c->overlay_visible))
			continue;
		if (!skipped_current) {
			skipped_current = TRUE;
			continue;
		}
		return c;
	}
	return NULL;
}

/**
 * gowl_compositor_focus_last:
 * @self: a #GowlCompositor
 *
 * The `focus-last' action: back to the previous window, wherever it is.
 *
 * Returns: %TRUE if there was one and it was focused
 */
gboolean
gowl_compositor_focus_last(GowlCompositor *self)
{
	GowlClient *c;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	c = gowl_compositor_last_focused(self);
	if (c == NULL)
		return FALSE;
	focus_and_view(self, c);
	return TRUE;
}

/*
 * Which corner a resize grab takes: the one nearest the pointer, so
 * the corner follows the hand (dwl behaviour) instead of always the
 * bottom-right.
 */
static guint32
resize_edges_at_cursor(GowlCompositor *self, GowlClient *c)
{
	guint32 edges = 0;
	gint midx = c->geom.x + c->geom.width / 2;
	gint midy = c->geom.y + c->geom.height / 2;

	edges |= (self->wlr_cursor->x < midx) ? WLR_EDGE_LEFT : WLR_EDGE_RIGHT;
	edges |= (self->wlr_cursor->y < midy) ? WLR_EDGE_TOP : WLR_EDGE_BOTTOM;
	return edges;
}

/*
 * The pointer bind for a button (or wheel step) under the modifiers
 * held, run as a keybind entry.  Returns TRUE when one matched: the
 * button is then the compositor's and never reaches a client.
 */
static gboolean
dispatch_mousebind(
	GowlCompositor *self,
	guint           mods,
	guint           button
){
	GArray *binds;
	guint clean_mods;
	guint i;

	if (self->config == NULL || self->locked)
		return FALSE;
	binds = gowl_config_get_mousebinds(self->config);
	if (binds == NULL)
		return FALSE;

	clean_mods = GOWL_CLEANMASK(mods);
	for (i = 0; i < binds->len; i++) {
		GowlMousebindEntry *mb = &g_array_index(binds, GowlMousebindEntry, i);
		GowlKeybindEntry as_key;

		if (GOWL_CLEANMASK(mb->modifiers) != clean_mods
		    || mb->button != button)
			continue;
		memset(&as_key, 0, sizeof as_key);
		as_key.modifiers = mb->modifiers;
		as_key.action = mb->action;
		as_key.arg = mb->arg;
		as_key.desc = mb->desc;
		return run_keybind_entry(self, &as_key);
	}
	return FALSE;
}

/*
 * The gesture bind for a finished gesture, run as a keybind entry.
 */
static gboolean
dispatch_gesture(
	GowlCompositor       *self,
	GowlGestureKind       kind,
	GowlGestureDirection  direction,
	guint                 fingers
){
	GArray *binds;
	guint i;

	if (self->config == NULL || self->locked)
		return FALSE;
	binds = gowl_config_get_gestures(self->config);
	if (binds == NULL)
		return FALSE;

	for (i = 0; i < binds->len; i++) {
		GowlGestureEntry *ge = &g_array_index(binds, GowlGestureEntry, i);
		GowlKeybindEntry as_key;

		if (ge->kind != (gint)kind || ge->direction != (gint)direction
		    || ge->fingers != fingers)
			continue;
		memset(&as_key, 0, sizeof as_key);
		as_key.action = ge->action;
		as_key.arg = ge->arg;
		as_key.desc = ge->desc;
		return run_keybind_entry(self, &as_key);
	}
	return FALSE;
}

/* Whether any gesture of this kind is bound for this finger count:
 * if so the whole gesture is the compositor's. */
static gboolean
gesture_bound_for(GowlCompositor *self, GowlGestureKind kind, guint fingers)
{
	GArray *binds;
	guint i;

	if (self->config == NULL || self->locked)
		return FALSE;
	binds = gowl_config_get_gestures(self->config);
	for (i = 0; binds != NULL && i < binds->len; i++) {
		GowlGestureEntry *ge = &g_array_index(binds, GowlGestureEntry, i);

		if (ge->kind == (gint)kind && ge->fingers == fingers)
			return TRUE;
	}
	return FALSE;
}

/*
 * The action of one bind, whatever bound it: a key, a pointer button,
 * a gesture, or a caller with an entry of its own.  Returns TRUE when
 * the bind was consumed, which is always for a known action: a bind
 * whose action has nothing to do still swallows the key.
 */
static gboolean
run_keybind_entry(
	GowlCompositor         *self,
	const GowlKeybindEntry *kb
){
	switch (kb->action) {
	case GOWL_ACTION_QUIT:
		gowl_compositor_quit(self);
		return TRUE;
	case GOWL_ACTION_SPAWN:
		if (kb->arg != NULL) {
			GError *err = NULL;
			/* With an activation token: re-launching a
			 * program that is already running brings its
			 * window up (gowl_compositor_launch_environ). */
			if (!gowl_compositor_spawn_command_line(self,
			                                        kb->arg,
			                                        &err)) {
				g_warning("spawn '%s': %s",
				          kb->arg, err->message);
				g_error_free(err);
			}
		}
		return TRUE;
	case GOWL_ACTION_KILL_CLIENT: {
		GowlClient *sel = focustop(self, self->selmon);
		/* Must go through gowl_client_close(): the
		 * focused window may be an X11 client, whose
		 * xdg_toplevel is NULL.  Sending the XDG
		 * close directly here used to SIGSEGV the
		 * compositor -- and the whole session under
		 * `emacs --gowl'. */
		if (sel != NULL)
			gowl_client_close(sel);
		return TRUE;
	}
	case GOWL_ACTION_MOVE_STACK:
		gowl_compositor_move_stack(self, kb->arg != NULL ? atoi(kb->arg) : 1);
		return TRUE;
	case GOWL_ACTION_FOCUS_STACK: {
		GowlClient *sel, *found;

		sel = focustop(self, self->selmon);
		if (sel == NULL)
			return TRUE;

		/* Which neighbour is gowl_compositor_stack_neighbour()'s
		 * call: it keeps a shown scratchpad's windows cycling
		 * among themselves instead of stepping down onto the
		 * tiles beneath it, which would roll it away. */
		found = gowl_compositor_stack_neighbour(self, sel,
			(kb->arg != NULL) ? atoi(kb->arg) : 1);
		if (found == NULL)
			return TRUE;
		gowl_compositor_focus_client(self, found, TRUE);
		/* Notify effects only after focus actually changes. Focus
		 * guards and cycling a single window must stay quiet. */
		if (found != sel && client_surface(found) != NULL
		    && self->wlr_seat->keyboard_state.focused_surface == client_surface(found))
			gowl_effects_client_event(self, found,
				GOWL_SCENE_EFFECT_KEYBOARD_FOCUS, NULL, FALSE);
		return TRUE;
	}
	case GOWL_ACTION_SET_MFACT: {
		GowlClient *sel;
		gdouble f;
		if (self->selmon == NULL || kb->arg == NULL)
			return TRUE;

		/* A shown panel has no master area -- the tiles it
		 * would resize are hidden behind it -- so Super+h /
		 * Super+l step left and right across its columns. */
		sel = focustop(self, self->selmon);
		if (sel != NULL && sel->isoverlay
		    && sel->overlay_group != 0) {
			GowlClient *to;

			f = g_ascii_strtod(kb->arg, NULL);
			to = panel_step(self, sel, f < 0 ? -1 : 1, FALSE);
			if (to != sel) {
				gowl_compositor_focus_client(self, to, TRUE);
				if (client_surface(to) != NULL
				    && self->wlr_seat->keyboard_state.focused_surface
				       == client_surface(to))
					gowl_effects_client_event(self, to,
						GOWL_SCENE_EFFECT_KEYBOARD_FOCUS,
						NULL, FALSE);
			}
			return TRUE;
		}
		f = g_ascii_strtod(kb->arg, NULL) + self->selmon->mfact;
		if (f < 0.1 || f > 0.9)
			return TRUE;
		self->selmon->mfact = f;
		gowl_compositor_arrange(self, self->selmon);
		return TRUE;
	}
	case GOWL_ACTION_INC_NMASTER: {
		gint delta;
		if (self->selmon == NULL || kb->arg == NULL)
			return TRUE;
		delta = atoi(kb->arg);
		if (self->selmon->nmaster + delta >= 0)
			self->selmon->nmaster += delta;
		gowl_compositor_arrange(self, self->selmon);
		return TRUE;
	}
	case GOWL_ACTION_TOGGLE_FLOAT: {
		GowlClient *sel = focustop(self, self->selmon);
		if (sel != NULL && !sel->isfullscreen)
			setfloating(self, sel, !sel->isfloating);
		return TRUE;
	}
	case GOWL_ACTION_TOGGLE_FULLSCREEN: {
		GowlClient *sel = focustop(self, self->selmon);

		if (sel != NULL) {
			gboolean want = !sel->isfullscreen;

			/*
			 * Taking a window out of fullscreen by hand also says
			 * "and stay out": a game that re-asks every frame would
			 * otherwise undo this before the key is released.  Asking
			 * for fullscreen lifts the ban again, so the pair is a
			 * plain toggle from the user's side.
			 */
			sel->fullscreen_denied = want ? FALSE : TRUE;
			setfullscreen(self, sel, want);
		}
		return TRUE;
	}
	case GOWL_ACTION_TAG_VIEW: {
		guint32 newtags;
		guint32 occupied;
		GList *cl;
		if (self->selmon == NULL || kb->arg == NULL)
			return TRUE;
		newtags = (guint32)atoi(kb->arg) & gowl_compositor_get_tag_mask(self);
		if (newtags == 0)
			return TRUE;
		self->selmon->tagset[self->selmon->seltags] = newtags;
		gowl_compositor_focus_client(self, focustop(self, self->selmon), TRUE);
		gowl_compositor_arrange(self, self->selmon);

		/* Push tag state to IPC subscribers */
		if (self->ipc != NULL) {
			occupied = 0;
			for (cl = self->clients; cl != NULL; cl = cl->next) {
				GowlClient *tc = (GowlClient *)cl->data;
				if (tc->mon == self->selmon)
					occupied |= tc->tags;
			}
			gowl_ipc_push_event(self->ipc,
				"EVENT tags %s %u %u 0 %u",
				self->selmon->wlr_output->name,
				newtags, occupied, newtags);
		}
		return TRUE;
	}
	case GOWL_ACTION_TAG_SET: {
		GowlClient *sel;
		guint32 newtags;
		guint32 occupied;
		guint32 active;
		GList *cl;
		if (self->selmon == NULL || kb->arg == NULL)
			return TRUE;
		sel = focustop(self, self->selmon);
		if (sel == NULL)
			return TRUE;
		newtags = (guint32)atoi(kb->arg) & gowl_compositor_get_tag_mask(self);
		if (newtags == 0)
			return TRUE;
		sel->tags = newtags;
		gowl_compositor_focus_client(self, focustop(self, self->selmon), TRUE);
		gowl_compositor_arrange(self, self->selmon);

		/* Push tag state to IPC subscribers */
		if (self->ipc != NULL) {
			active = self->selmon->tagset[self->selmon->seltags];
			occupied = 0;
			for (cl = self->clients; cl != NULL; cl = cl->next) {
				GowlClient *tc = (GowlClient *)cl->data;
				if (tc->mon == self->selmon)
					occupied |= tc->tags;
			}
			gowl_ipc_push_event(self->ipc,
				"EVENT tags %s %u %u 0 %u",
				self->selmon->wlr_output->name,
				active, occupied, active);
		}
		return TRUE;
	}
	case GOWL_ACTION_SET_LAYOUT: {
		if (self->selmon == NULL)
			return TRUE;
		/* By name, through the registry.  This used to
		 * be "monocle or else tile", which is why
		 * selecting `float' silently gave tile. */
		gowl_layout_set(self, self->selmon, kb->arg);

		if (self->ipc != NULL) {
			gowl_ipc_push_event(self->ipc,
				"EVENT layout %s %s",
				self->selmon->wlr_output->name,
				self->selmon->layout_symbol != NULL
					? self->selmon->layout_symbol
					: "tile");
		}
		return TRUE;
	}
	case GOWL_ACTION_SET_SPLIT: {
		if (self->selmon == NULL)
			return TRUE;
		/* arg "vsplit" -> master row on top; anything else
		 * (e.g. "normal") -> left/right split. */
		self->selmon->vsplit =
			(kb->arg != NULL &&
			 g_strcmp0(kb->arg, "vsplit") == 0);
		gowl_compositor_arrange(self, self->selmon);
		return TRUE;
	}
	case GOWL_ACTION_ZOOM: {
		gowl_compositor_zoom_client(self, NULL);
		return TRUE;
	}
	case GOWL_ACTION_FOCUS_MONITOR: {
		/*
		 * Move keyboard focus to the next/previous monitor.
		 * arg "+1" = next, "-1" = previous.
		 * Ported from dwl's focusmon().
		 */
		GowlMonitor *target;
		gint dir;

		if (self->selmon == NULL || kb->arg == NULL)
			return TRUE;

		dir = atoi(kb->arg);
		/* Outputs that are off or out of the layout are passed
		 * over: see gowl_compositor_monitor_in_direction(). */
		target = gowl_compositor_monitor_in_direction(self,
			self->selmon, dir);
		if (target != self->selmon) {
			self->selmon = target;
			gowl_compositor_focus_client(self,
				focustop(self, target), TRUE);
		}
		return TRUE;
	}
	case GOWL_ACTION_MOVE_TO_MONITOR: {
		/*
		 * Move the focused client to the next/previous
		 * monitor.  arg "+1" = next, "-1" = previous.
		 * Ported from dwl's tagmon().
		 */
		GowlClient *sel;
		GowlMonitor *target;
		gint dir;

		sel = focustop(self, self->selmon);
		if (sel == NULL || sel->isoverlay || self->selmon == NULL || kb->arg == NULL)
			return TRUE;

		dir = atoi(kb->arg);
		target = gowl_compositor_monitor_in_direction(self,
			self->selmon, dir);
		if (target != self->selmon)
			setmon(self, sel, target, 0);
		return TRUE;
	}
	case GOWL_ACTION_TAG_TOGGLE_VIEW: {
		/*
		 * Toggle the visibility of a specific tag on the
		 * current monitor.  arg is the tag bitmask.
		 * Ported from dwl's toggleview().
		 */
		guint32 newtags;
		guint32 occupied;
		GList *cl;

		if (self->selmon == NULL || kb->arg == NULL)
			return TRUE;

		newtags = self->selmon->tagset[self->selmon->seltags] ^
		          ((guint32)atoi(kb->arg) & gowl_compositor_get_tag_mask(self));

		/* Must have at least one tag visible */
		if (newtags == 0)
			return TRUE;

		self->selmon->tagset[self->selmon->seltags] = newtags;
		gowl_compositor_focus_client(self,
			focustop(self, self->selmon), TRUE);
		gowl_compositor_arrange(self, self->selmon);

		/* Push tag state to IPC subscribers */
		if (self->ipc != NULL) {
			occupied = 0;
			for (cl = self->clients; cl != NULL; cl = cl->next) {
				GowlClient *tc = (GowlClient *)cl->data;
				if (tc->mon == self->selmon)
					occupied |= tc->tags;
			}
			gowl_ipc_push_event(self->ipc,
				"EVENT tags %s %u %u 0 %u",
				self->selmon->wlr_output->name,
				newtags, occupied, newtags);
		}
		return TRUE;
	}
	case GOWL_ACTION_TAG_TOGGLE: {
		/*
		 * Toggle a specific tag on the focused client.
		 * arg is the tag bitmask.
		 * Ported from dwl's toggletag().
		 */
		GowlClient *sel;
		guint32 newtags;
		guint32 occupied;
		guint32 active;
		GList *cl;

		if (self->selmon == NULL || kb->arg == NULL)
			return TRUE;

		sel = focustop(self, self->selmon);
		if (sel == NULL)
			return TRUE;

		newtags = sel->tags ^ ((guint32)atoi(kb->arg) & gowl_compositor_get_tag_mask(self));

		/* Client must have at least one tag */
		if (newtags == 0)
			return TRUE;

		sel->tags = newtags;
		gowl_compositor_focus_client(self,
			focustop(self, self->selmon), TRUE);
		gowl_compositor_arrange(self, self->selmon);

		/* Push tag state to IPC subscribers */
		if (self->ipc != NULL) {
			active = self->selmon->tagset[self->selmon->seltags];
			occupied = 0;
			for (cl = self->clients; cl != NULL; cl = cl->next) {
				GowlClient *tc = (GowlClient *)cl->data;
				if (tc->mon == self->selmon)
					occupied |= tc->tags;
			}
			gowl_ipc_push_event(self->ipc,
				"EVENT tags %s %u %u 0 %u",
				self->selmon->wlr_output->name,
				active, occupied, active);
		}
		return TRUE;
	}
	case GOWL_ACTION_CYCLE_LAYOUT: {
		/*
		 * Cycle through every registered layout, not
		 * just the two the old `sellt' index could
		 * hold.  An arg of "-1" goes backwards.
		 */
		if (self->selmon == NULL)
			return TRUE;

		gowl_layout_cycle(self, self->selmon,
		                  (kb->arg != NULL
		                   && g_strcmp0(kb->arg, "-1") == 0)
		                  ? -1 : 1);

		/* Push layout to IPC subscribers */
		if (self->ipc != NULL) {
			gowl_ipc_push_event(self->ipc,
				"EVENT layout %s %s",
				self->selmon->wlr_output->name,
				self->selmon->layout_symbol != NULL
					? self->selmon->layout_symbol
					: "tile");
		}
		return TRUE;
	}
	case GOWL_ACTION_RELOAD_CONFIG: {
		/*
		 * Reload the YAML configuration from disk into a
		 * fresh config, so that a setting the file no longer
		 * names goes back to its default.  Keybinds and
		 * appearance settings take effect immediately; a file
		 * that does not parse leaves the running config alone.
		 *
		 * The compositor owns only the configs it makes here.
		 * The one it was given belongs to whoever gave it --
		 * main(), or an embedder such as cmacs -- which
		 * releases it after the compositor.  Releasing that
		 * one here freed it under its owner: set_config()
		 * then disconnected a handler from the freed memory,
		 * and the owner released it again later.  So the
		 * config being replaced goes only if the compositor
		 * made it, and only once set_config() has moved off
		 * it; finalize releases the last one.
		 */
		GowlConfig *new_config;
		GowlConfig *replaced;
		GError *err = NULL;

		new_config = gowl_config_new();
		if (!gowl_config_load_yaml_from_search_path(new_config,
		                                            &err)) {
			g_warning("reload_config: %s", err->message);
			g_error_free(err);
			g_object_unref(new_config);
			return TRUE;
		}

		replaced = (GowlConfig *)g_steal_pointer(
			&self->owned_config);
		gowl_compositor_set_config(self, new_config);
		self->owned_config = new_config;
		g_clear_object(&replaced);
		if (gowl_config_get_problem_count(new_config) > 0)
			g_warning("Configuration reloaded with %u problem(s); "
			          "see the warnings above",
			          gowl_config_get_problem_count(new_config));
		else
			g_info("Configuration reloaded");

		if (self->idle_mgr != NULL) {
			gowl_idle_manager_set_timeout(self->idle_mgr,
				gowl_config_get_idle_timeout(new_config));
			gowl_idle_manager_set_dpms_timeout(self->idle_mgr,
				gowl_config_get_dpms_timeout(new_config));
		}
		gowl_compositor_apply_keymap(self);
		gowl_input_config_apply_all(self);
		/* The new config's `input-remap:' rules: the remapper reads
		 * them off the config it is handed, so re-decide the claims
		 * (returns at once with no remapper loaded). */
		gowl_compositor_input_remap_reevaluate(self);

		/* Re-apply per-output YAML overrides first, then
		 * re-arrange so any transform/scale/position
		 * changes feed into the new layout. */
		gowl_compositor_apply_monitor_configs(self);
		{
			GList *ml;
			for (ml = self->monitors; ml != NULL; ml = ml->next) {
				GowlMonitor *m = (GowlMonitor *)ml->data;
				gowl_compositor_arrange(self, m);
			}
		}
		return TRUE;
	}
	case GOWL_ACTION_IPC_COMMAND: {
		/*
		 * Run a command string.
		 *
		 * Modules get it first, which is what makes
		 * `ipc_command' the config-driven way to reach
		 * a plugin: a bind of
		 *   { action: ipc_command, arg: "expo" }
		 * opens the overview without gowl knowing that
		 * the overview exists.  The event still goes to
		 * the IPC socket either way, because a listener
		 * there wants to see what happened.
		 */
		/* The reply is for a caller that asked.  A key has
		 * nobody to hand it to, and dropping it on the floor
		 * leaked it on every press. */
		if (kb->arg != NULL)
			g_free(gowl_compositor_run_command(self, kb->arg));
		return TRUE;
	}
	case GOWL_ACTION_LOCK:
		/* Whichever route is configured: the separate lock program,
		 * else a lock-handler module. */
		gowl_compositor_lock_session(self);
		return TRUE;
	case GOWL_ACTION_MODE:
		/* The same refusal as the `mode' command and keymode.set:
		 * a mode nothing declares leaves no key bound, not even one
		 * to leave it by.  Here, because `action mode X' and
		 * action.run reach this without either of those checks. */
		if (!gowl_compositor_key_mode_is_declared(self, kb->arg)) {
			g_message("mode: no keybind is in mode '%s'; staying in "
			          "'%s'", kb->arg,
			          gowl_compositor_get_key_mode(self));
			return FALSE;
		}
		gowl_compositor_set_key_mode(self, kb->arg);
		return TRUE;
	case GOWL_ACTION_SWITCH_LAYOUT:
		gowl_compositor_switch_keyboard_layout(self,
			kb->arg != NULL ? kb->arg : "next");
		return TRUE;
	case GOWL_ACTION_MOVE_WINDOW:
	case GOWL_ACTION_RESIZE_WINDOW: {
		/* From a pointer bind, the window under the pointer; from a
		 * key, the focused one -- the grab follows the pointer either
		 * way. */
		GowlClient *c = NULL;
		guint32 edges = 0;

		if (self->wlr_cursor != NULL)
			xytonode(self, self->wlr_cursor->x, self->wlr_cursor->y,
			         NULL, &c, NULL, NULL);
		if (c == NULL)
			c = focustop(self, self->selmon);
		if (c == NULL || gowl_client_get_embedded(c))
			return TRUE;
		if (kb->action == GOWL_ACTION_RESIZE_WINDOW)
			edges = resize_edges_at_cursor(self, c);
		begin_interactive(self, c,
			kb->action == GOWL_ACTION_MOVE_WINDOW
			? GOWL_CURSOR_MODE_MOVE : GOWL_CURSOR_MODE_RESIZE,
			edges);
		return TRUE;
	}
	/*
	 * Behind the tiling, one window or all of them.
	 *
	 * The argument is optional and the common case is not passing one:
	 * "on"/"below" and "off"/"above" exist so a config can bind a
	 * direction to a key rather than a toggle, which is what somebody
	 * driving this from a script wants.
	 */
	case GOWL_ACTION_TOGGLE_BELOW: {
		GowlClient *sel = focustop(self, self->selmon);
		gboolean    want;

		if (sel == NULL)
			return TRUE;
		if (!keybind_arg_wanted(kb->arg, !sel->isbelow, &want))
			return TRUE;
		gowl_compositor_set_client_below(self, sel, want);
		return TRUE;
	}
	case GOWL_ACTION_TOGGLE_BELOW_ALL: {
		gboolean want;

		if (kb->arg == NULL || *kb->arg == '\0'
		    || g_ascii_strcasecmp(kb->arg, "toggle") == 0) {
			gowl_compositor_toggle_below_all(self, self->selmon);
			return TRUE;
		}
		if (!keybind_arg_wanted(kb->arg, FALSE, &want))
			return TRUE;
		gowl_compositor_set_all_below(self, self->selmon, want);
		return TRUE;
	}
	case GOWL_ACTION_TOGGLE_STICKY: {
		GowlClient *sel = focustop(self, self->selmon);

		if (sel != NULL && !sel->isoverlay && !sel->isembedded)
			gowl_client_set_sticky(sel, !sel->issticky);
		return TRUE;
	}
	case GOWL_ACTION_FOCUS_DIR: {
		GowlDirection dir;

		if (!direction_from_string(kb->arg, &dir))
			return TRUE;
		gowl_compositor_focus_direction(self, dir);
		return TRUE;
	}
	case GOWL_ACTION_FOCUS_URGENT:
		gowl_compositor_focus_urgent(self);
		return TRUE;
	case GOWL_ACTION_FOCUS_LAST:
		gowl_compositor_focus_last(self);
		return TRUE;
	case GOWL_ACTION_CYCLE_TAG_TRANSITION:
		/*
		 * No argument steps forward round the loaded transitions, with
		 * "random" as the last stop; "prev" steps back; anything else
		 * is a name to select outright, so a config can bind one key
		 * per transition.
		 */
		if (kb->arg == NULL || *kb->arg == '\0')
			gowl_compositor_cycle_tag_transition(self, 1);
		else if (!gowl_compositor_set_tag_transition(self, kb->arg))
			g_warning("cycle_tag_transition: no transition '%s' is "
			          "loaded; expected one of the transition modules' "
			          "names, random, none, next or prev", kb->arg);
		return TRUE;
	case GOWL_ACTION_CYCLE_BACKDROP: {
		/*
		 * No argument cycles.  An argument that names a style sets it
		 * outright, so a config can bind one key per look rather than
		 * pressing the same key until the right one comes round; "prev"
		 * cycles the other way.
		 */
		GowlBackdropStyle style;

		if (kb->arg == NULL || *kb->arg == '\0'
		    || g_ascii_strcasecmp(kb->arg, "next") == 0) {
			gowl_compositor_cycle_backdrop_style(self, 1);
		} else if (g_ascii_strcasecmp(kb->arg, "prev") == 0) {
			gowl_compositor_cycle_backdrop_style(self, -1);
		} else if (gowl_config_backdrop_style_from_name(kb->arg, &style)) {
			gowl_compositor_set_backdrop_style(self, style);
		} else {
			g_warning("cycle_backdrop: unknown style '%s'; expected "
			          "none, blur, glass, water, rain, snow, leaves, "
			          "fizz, next or prev", kb->arg);
		}
		return TRUE;
	}
	case GOWL_ACTION_TOGGLE_CRT: {
		/* "on", "off", or toggle -- which is what no argument and any
		 * other argument mean. */
		gboolean on;

		if (kb->arg != NULL && g_ascii_strcasecmp(kb->arg, "on") == 0)
			on = TRUE;
		else if (kb->arg != NULL && g_ascii_strcasecmp(kb->arg, "off") == 0)
			on = FALSE;
		else
			on = !gowl_compositor_get_crt(self);
		gowl_compositor_set_crt(self, on);
		return TRUE;
	}
	case GOWL_ACTION_TOGGLE_POINTER_CONFINE: {
		/* "on" confines to the focused window, "off" lets go, and
		 * nothing or "toggle" does whichever it is not.  "on" while
		 * already confined to another window moves the confinement
		 * to the focused one. */
		gboolean want;

		if (!keybind_arg_wanted(kb->arg,
		                        self->confine_client == NULL, &want))
			return TRUE;
		if (want)
			gowl_compositor_confine_pointer(self, NULL);
		else
			pointer_confine_release_by_user(self, "manual");
		return TRUE;
	}
	case GOWL_ACTION_TOGGLE_HDR: {
		/* "on", "off" or toggle (the default), on the output named
		 * by the argument or the selected one. */
		GowlMonitor *m = NULL;
		gboolean on;

		if (kb->arg != NULL && *kb->arg != '\0'
		    && g_ascii_strcasecmp(kb->arg, "on") != 0
		    && g_ascii_strcasecmp(kb->arg, "off") != 0
		    && g_ascii_strcasecmp(kb->arg, "toggle") != 0) {
			GList *l;

			for (l = self->monitors; l != NULL; l = l->next) {
				GowlMonitor *cand = (GowlMonitor *)l->data;

				if (g_strcmp0(gowl_monitor_get_name(cand),
				              kb->arg) == 0) {
					m = cand;
					break;
				}
			}
		}
		if (m == NULL)
			m = self->selmon;
		if (m == NULL)
			return TRUE;
		if (kb->arg != NULL && g_ascii_strcasecmp(kb->arg, "on") == 0)
			on = TRUE;
		else if (kb->arg != NULL && g_ascii_strcasecmp(kb->arg, "off") == 0)
			on = FALSE;
		else
			on = !gowl_monitor_get_hdr(m);
		gowl_monitor_set_hdr(m, on);
		return TRUE;
	}
	case GOWL_ACTION_OUTPUT_POWER: {
		/* "on", "off" or "toggle" (the default), every
		 * output at once. */
		gboolean on;

		if (kb->arg != NULL && g_ascii_strcasecmp(kb->arg, "on") == 0)
			on = TRUE;
		else if (kb->arg != NULL && g_ascii_strcasecmp(kb->arg, "off") == 0)
			on = FALSE;
		else
			on = gowl_compositor_any_output_powered_off(self);
		gowl_compositor_set_outputs_powered(self, on);
		return TRUE;
	}
	case GOWL_ACTION_FOCUS_CLIENT: {
		/* "app-id:GLOB", "title:GLOB" or a bare app-id GLOB: jump to
		 * the first matching window wherever it lives -- its tags
		 * viewed, its monitor selected, focus given.  Built for a
		 * foot pedal that says "take me to the game" without the
		 * bind having to know which tag the game is on. */
		const gchar *pattern;
		GowlClient  *target;

		if (kb->arg == NULL || *kb->arg == '\0')
			return TRUE;
		if (g_str_has_prefix(kb->arg, "id:")) {
			/* One window by its id: the menu's window list (it
			 * used `focus ID', which is xdg-activation's policy and
			 * under the default `smart' only marked a window on
			 * another tag urgent).  Refused, as window.focus refuses
			 * them, for windows nobody may be taken to: a staged
			 * (agent) or embedded one, whose place is its owner's,
			 * a hidden overlay, which its module shows, and a
			 * swallowed terminal, a shell hidden behind the program
			 * it started (showing it is the program's exit). */
			guint64 want;
			gchar  *end = NULL;
			GList  *l;

			pattern = kb->arg + strlen("id:");
			want = g_ascii_strtoull(pattern, &end, 10);
			target = NULL;
			if (end != pattern && end != NULL && *end == '\0') {
				for (l = self->clients; l != NULL; l = l->next) {
					GowlClient *c = l->data;

					if ((guint64)c->id == want) {
						target = c;
						break;
					}
				}
			}
			if (target == NULL || target->isstaged
			    || target->isembedded || target->isswallowed
			    || (target->isoverlay && !target->overlay_visible))
				return FALSE;
			gowl_compositor_show_client(self, target);
			return TRUE;
		}
		if (g_str_has_prefix(kb->arg, "title:")) {
			pattern = kb->arg + strlen("title:");
			target = gowl_compositor_find_client_by_title(self, pattern);
		} else {
			pattern = g_str_has_prefix(kb->arg, "app-id:")
			          ? kb->arg + strlen("app-id:") : kb->arg;
			target = gowl_compositor_find_client_by_app_id(self, pattern);
		}
		if (target != NULL)
			gowl_compositor_show_client(self, target);
		else
			g_debug("focus-client: nothing matches '%s'", kb->arg);
		return TRUE;
	}
	case GOWL_ACTION_CUSTOM:
		/* Hand the bind's arg to the embedder.  The
		 * key is consumed either way: it matched a
		 * configured bind, so forwarding it to the
		 * focused client would be surprising. */
		if (self->custom_action_func != NULL)
			self->custom_action_func(
				self, kb->arg,
				self->custom_action_data);
		else
			g_debug("custom keybind fired with no "
			        "handler installed (arg '%s')",
			        kb->arg ? kb->arg : "");
		return TRUE;
	case GOWL_ACTION_NONE:
	default:
		g_debug("Unhandled action %d for keybind",
		        kb->action);
		return TRUE;
	}
	return TRUE;
}

gboolean
gowl_compositor_run_keybind_entry(
	GowlCompositor         *self,
	const GowlKeybindEntry *kb
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);
	g_return_val_if_fail(kb != NULL, FALSE);

	return run_keybind_entry(self, kb);
}

GowlClient *
focustop_public(GowlCompositor *self, GowlMonitor *m)
{
	return focustop(self, m);
}

/*
 * Every bind the key mode, the lock and the press/release side allow.
 * Returns TRUE when one matched and ran.
 */
static gboolean
dispatch_key(
	GowlCompositor *self,
	guint           mods,
	guint           keysym,
	gboolean        pressed,
	gboolean        while_locked
){
	xkb_keysym_t sym = (xkb_keysym_t)keysym;
	GArray *keybinds;
	guint i;
	guint clean_mods;

	if (self->config == NULL)
		return FALSE;
	keybinds = gowl_config_get_keybinds(self->config);
	if (keybinds == NULL)
		return FALSE;

	clean_mods = GOWL_CLEANMASK(mods);
	for (i = 0; i < keybinds->len; i++) {
		GowlKeybindEntry *kb = &g_array_index(keybinds, GowlKeybindEntry, i);

		if (GOWL_CLEANMASK(kb->modifiers) != clean_mods
		    || kb->keysym != (guint)sym)
			continue;
		if (g_strcmp0(kb->mode, self->key_mode) != 0)
			continue;
		if (while_locked && !(kb->flags & GOWL_KEYBIND_FLAG_LOCKED))
			continue;
		if (pressed == ((kb->flags & GOWL_KEYBIND_FLAG_RELEASE) != 0))
			continue;
		self->kb_repeat_ok = !pressed ? FALSE
			: (kb->flags & GOWL_KEYBIND_FLAG_NO_REPEAT) == 0;
		return run_keybind_entry(self, kb);
	}
	return FALSE;
}

/**
 * gowl_compositor_dispatch_key:
 * @self: a #GowlCompositor
 * @mods: modifier bitmask (#GowlKeyMod flags); NumLock and CapsLock
 *   are ignored
 * @keysym: XKB keysym value
 * @pressed: %TRUE for a press, %FALSE for a release
 * @while_locked: %TRUE if the session is locked, in which case only
 *   binds with the `locked' flag are considered
 *
 * gowl_compositor_dispatch_keybind() with the press/release side and
 * the lock state spelled out.  Only binds in the current key mode
 * (gowl_compositor_get_key_mode()) are consulted.
 *
 * Returns: %TRUE if a bind matched and its action ran.
 */
gboolean
gowl_compositor_dispatch_key(
	GowlCompositor *self,
	guint           mods,
	guint           keysym,
	gboolean        pressed,
	gboolean        while_locked
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	return dispatch_key(self, mods, keysym, pressed, while_locked);
}

/**
 * gowl_compositor_dispatch_keybind:
 * @self: a #GowlCompositor
 * @mods: modifier bitmask (#GowlKeyMod flags); cleaned internally, so
 *   NumLock and CapsLock state does not matter
 * @keysym: XKB keysym value
 *
 * Runs the action bound to @mods + @keysym, if any.  This is the same
 * path a real key press takes, so a `custom' bind reaches the
 * embedder's handler and a `spawn' bind launches its command.
 *
 * Public rather than internal so that a bind can be invoked without
 * synthesising input -- a menu entry, a cheatsheet that offers to run
 * what it lists, or a test.  Nothing that injects keys through the
 * seat reaches here: those go straight to the focused client, which is
 * the point of them.
 *
 * Returns: %TRUE if a bind matched and its action ran.
 */
gboolean
gowl_compositor_dispatch_keybind(
	GowlCompositor *self,
	guint           mods,
	guint           keysym
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	return dispatch_key(self, mods, keysym, TRUE, FALSE);
}

/*
 * Fills a #GowlInputObserverKey for the input-observer hooks.  Only
 * called once gowl_module_manager_has_input_observers() said yes, so a
 * session without an observer never pays for the level-0 lookup.
 */
static void
observer_key_fill(
	GowlCompositor       *self,
	GowlInputObserverKey *okey,
	struct wlr_keyboard  *kb,
	xkb_keycode_t         keycode,
	guint32               raw_keycode,
	const xkb_keysym_t   *syms,
	gint                  nsyms,
	guint32               mods,
	guint32               state,
	gboolean              synthetic,
	guint32               time_msec
){
	const xkb_keysym_t *raw_syms;
	xkb_layout_index_t layout;
	gint n_raw;

	memset(okey, 0, sizeof *okey);
	okey->focused     = gowl_compositor_get_focused_client(self);
	okey->keycode     = raw_keycode;
	okey->keysym      = nsyms > 0 ? (guint32)syms[0] : 0;
	layout = xkb_state_key_get_layout(kb->xkb_state, keycode);
	n_raw = xkb_keymap_key_get_syms_by_level(kb->keymap, keycode, layout,
	                                         0, &raw_syms);
	okey->base_keysym = n_raw > 0 ? (guint32)raw_syms[0] : okey->keysym;
	okey->modifiers   = GOWL_CLEANMASK(mods);
	okey->pressed     = state == WL_KEYBOARD_KEY_STATE_PRESSED;
	okey->synthetic   = synthetic;
	okey->time_msec   = time_msec;
}

/*
 * The whole keyboard decision, shared by the real keyboard and by
 * injected input.
 *
 * @synthetic marks a key that did not come from a physical keyboard --
 * a software KVM driving this machine through the RemoteDesktop portal,
 * or gowl_compositor_inject_key().  It reaches every decision a real key
 * does, because a remote keyboard that cannot use the compositor's own
 * keybinds is not a keyboard, it is a typewriter pointed at whatever
 * happens to be focused.  Three things are deliberately skipped for it,
 * and they are the only differences:
 *
 *   - the recorder tap, so gowl never records its own injections;
 *   - the InputCapture diversion, which would send a key we were just
 *     handed straight back out to whoever sent it;
 *   - key repeat, because the sender repeats for itself.
 */
/*
 * @kb is the keyboard the key is read in and forwarded with: the
 * group's for real keys and gowl_compositor_inject_key(), a virtual
 * keyboard's own for its keys (gowl_compositor_handle_virtual_key()),
 * whose keycodes mean something only in the keymap it uploaded.
 */
static void
compositor_handle_key(
	GowlCompositor      *self,
	struct wlr_keyboard *kb,
	guint32              raw_keycode,
	guint32              state,
	guint32              time_msec,
	gboolean             synthetic
){
	const xkb_keysym_t *xkb_syms;
	xkb_keysym_t syms[GOWL_KB_REPEAT_MAX_SYMS];
	guint32 mods;
	gint nsyms, i;
	gboolean handled;
	gboolean inhibited;
	xkb_keycode_t keycode;
	guint keymap_serial;

	if (kb == NULL || kb->xkb_state == NULL || kb->keymap == NULL)
		return;
	keycode = raw_keycode + 8;

	/* Translate keycode to keysyms using XKB state
	 * (includes Shift / layout transforms).
	 *
	 * Copied, not kept: xkb's array lives in the keymap, and a bind
	 * that runs below may replace the keymap (reload_config does),
	 * after which everything further down -- the module binds, the
	 * observers, the repeat timer -- would be reading freed memory.
	 */
	nsyms = xkb_state_key_get_syms(kb->xkb_state, keycode, &xkb_syms);
	if (nsyms > GOWL_KB_REPEAT_MAX_SYMS)
		nsyms = GOWL_KB_REPEAT_MAX_SYMS;
	for (i = 0; i < nsyms; i++)
		syms[i] = xkb_syms[i];
	mods = wlr_keyboard_get_modifiers(kb);
	keymap_serial = self->keymap_serial;

	/* Whether this key may repeat is decided by the bind THIS press
	 * runs, if any (dispatch_key sets it).  Left over from the last
	 * bind, it let a key taken by something else -- the InputCapture
	 * diversion to another machine, a module, the embedder -- arm a
	 * repeat that ran local binds for a key that was never one. */
	self->kb_repeat_ok = FALSE;

	/* Record before anything can consume the key.  A demonstration
	 * includes the compositor keybinds the person used, and a tap
	 * placed after the keybind checks would drop exactly those.  It is
	 * the suppression policy in recording_note(), not the position of
	 * this call, that keeps lock-screen keystrokes out -- and it
	 * counts what it withheld, so the trace says so. */
	if (self->input_recorder != NULL && !synthetic) {
		GowlRecordedEvent rec;

		memset(&rec, 0, sizeof rec);
		rec.type    = GOWL_RECORDED_EVENT_KEY;
		rec.keycode = raw_keycode;
		rec.keysym  = nsyms > 0 ? (guint32)syms[0] : 0;
		rec.state   = (state == WL_KEYBOARD_KEY_STATE_PRESSED)
		              ? 1 : 0;
		rec.mods    = mods;
		recording_note(self, &rec);
	}

	/* The key itself is never logged, at any level: this runs before
	 * the lock branch, so a log of keys is a log of the lock screen's
	 * password -- and unlocked it is still every password typed into a
	 * window.  The input recorder above is the way to see keys, and it
	 * withholds those.  tests/test-key-log-guard.sh refuses a log here. */

	/* Notify idle system of activity -- not for a key a program
	 * injected (gowl_compositor_note_input_activity() says why). */
	if (self->idle_mgr != NULL && self->inject_depth == 0)
		gowl_idle_manager_note_activity(self->idle_mgr);

	/* VT switching (Ctrl+Alt+Fn, which xkb turns into
	 * XF86Switch_VT_n).  The kernel does not switch on its own while
	 * the compositor holds the VT in graphics mode, so on a seat
	 * session this is the only keyboard way to a text console -- and
	 * the documented way out of a wedged lock, which is why it comes
	 * ahead of the lock branch, every bind, every module filter and
	 * keyboard-shortcuts-inhibit.  Real keys only: a software KVM or
	 * an injected key does not get to switch this seat's VT.  Without
	 * a session (nested, headless) the keysym is an ordinary key. */
	if (!synthetic && self->session != NULL
	    && state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		for (i = 0; i < nsyms; i++) {
			if (syms[i] >= XKB_KEY_XF86Switch_VT_1
			    && syms[i] <= XKB_KEY_XF86Switch_VT_12) {
				wl_event_source_timer_update(
					self->key_repeat_source, 0);
				wlr_session_change_vt(self->session,
					(unsigned int)(syms[i]
					- XKB_KEY_XF86Switch_VT_1 + 1));
				return;
			}
		}
	}

	/* When the session is locked, nothing that could reach a desktop
	 * window may run: no compositor keybinds beyond the ones marked
	 * `locked', no module binds, no embedder intercept.
	 *
	 * Where the key goes instead depends on WHO holds the lock.  A
	 * lock CLIENT -- gowl-lock, swaylock, anything speaking
	 * ext-session-lock-v1 -- owns a real surface with real keyboard
	 * focus, and the key must be forwarded to it through the seat like
	 * any other key.  Swallowing it here (which is what used to happen,
	 * because the built-in module was the only lock there was) left an
	 * external lock screen that could not be typed into at all: the
	 * password field never saw a character and the only way out was a
	 * VT switch.
	 *
	 * A built-in lock MODULE has no surface, so its keys are handed to
	 * it directly and consumed.
	 */
	if (self->locked) {
		/* A bind marked `locked' -- a media key, brightness -- runs
		 * with the screen locked.  Nothing else does. */
		for (i = 0; i < nsyms; i++) {
			if (dispatch_key(self, mods, (guint)syms[i],
			                 state == WL_KEYBOARD_KEY_STATE_PRESSED,
			                 TRUE)) {
				wl_event_source_timer_update(self->key_repeat_source, 0);
				return;
			}
		}
		if (self->cur_lock != NULL) {
			/* A lock client is up: the seat is focused on its
			 * surface, so this is the whole path. */
			wlr_seat_set_keyboard(self->wlr_seat, kb);
			wlr_seat_keyboard_notify_key(self->wlr_seat, time_msec,
			                             raw_keycode, state);
			wl_event_source_timer_update(self->key_repeat_source, 0);
			return;
		}
		if (state == WL_KEYBOARD_KEY_STATE_PRESSED &&
		    self->module_mgr != NULL) {
			guint32 codepoint;

			codepoint = xkb_state_key_get_utf32(
				kb->xkb_state, keycode);
			for (i = 0; i < nsyms; i++) {
				gowl_module_manager_dispatch_lock_key(
					self->module_mgr,
					(guint)syms[i], codepoint, TRUE);
			}
		}
		/* Cancel key repeat during lock */
		wl_event_source_timer_update(self->key_repeat_source, 0);
		return;
	}

	/* Notify lock handlers of activity for idle timer reset; an
	 * injected key is not the person at the machine. */
	if (self->module_mgr != NULL && self->inject_depth == 0)
		gowl_module_manager_notify_lock_activity(self->module_mgr);

	/*
	 * The pointer-confinement escape.  Ahead of everything that could
	 * claim the key -- the KVM diversion, configured binds, a key mode,
	 * module binds, a client inhibiting shortcuts (a game in fullscreen
	 * often does) -- because a confinement the user cannot get out of
	 * is a trap.  Only while one is active, so the same chord is free
	 * for an ordinary bind the rest of the time: gowl's shipped config
	 * opens the menu at System with it.
	 */
	if (self->confine_client != NULL
	    && state == WL_KEYBOARD_KEY_STATE_PRESSED
	    && pointer_confine_escape_pressed(self, mods, syms, nsyms,
	                                      kb, keycode)) {
		pointer_confine_release_by_user(self, "escape");
		wl_event_source_timer_update(self->key_repeat_source, 0);
		return;
	}

	/*
	 * Input observers (the broadcast module) are offered the key here:
	 * after the lock screen and the confinement escape, ahead of the
	 * KVM diversion, every bind and keyboard-shortcuts-inhibit.  A game
	 * in fullscreen usually inhibits shortcuts, and an observer's
	 * toggle that stopped working exactly when the game has focus would
	 * be useless.  Nothing at all happens without an active observer.
	 */
	if (self->module_mgr != NULL
	    && gowl_module_manager_has_input_observers(self->module_mgr)) {
		GowlInputObserverKey okey;

		observer_key_fill(self, &okey, kb, keycode, raw_keycode, syms,
		                  nsyms, mods, state, synthetic, time_msec);
		if (gowl_module_manager_filter_key(self->module_mgr, &okey)) {
			wl_event_source_timer_update(self->key_repeat_source, 0);
			return;
		}
	}

	handled = FALSE;

	/* keyboard-shortcuts-inhibit: the focused surface asked for every
	 * key.  No configured bind or module bind runs; the embedder's
	 * intercept and the escape hatches further down still do (see
	 * gowl-shortcuts-inhibit.c). */
	inhibited = gowl_shortcuts_inhibited(self);

	/*
	 * Who does this key belong to?
	 *
	 * BEFORE the binds, not after.  The diversion used to sit at the
	 * bottom behind `!handled', so a key that matched a local bind was
	 * claimed locally and never sent at all: with the pointer on the
	 * remote screen, Super+2 switched to tag 2 HERE and the remote host
	 * never saw it.  Between two machines running the same compositor,
	 * which share every shortcut, that is all of them.
	 *
	 * The decision is gowl_key_route() rather than the order of the
	 * statements below it, because the order WAS the bug and a rule
	 * expressed as a value can be read, and tested, on its own.
	 */
	{
		gboolean escape = FALSE;

		for (i = 0; i < nsyms; i++) {
			if (syms[i] == XKB_KEY_Escape) {
				escape = TRUE;
				break;
			}
		}

		switch (gowl_key_route(
				self->input_capture != NULL
				&& gowl_input_capture_is_active(self->input_capture),
				synthetic,
				state == WL_KEYBOARD_KEY_STATE_PRESSED,
				(mods & WLR_MODIFIER_LOGO) != 0,
				escape)) {
		case GOWL_KEY_ROUTE_BREAK_CAPTURE:
			/* The one key a capture never gets: without it a
			 * wedged KVM client owns this keyboard for good. */
			gowl_input_capture_deactivate(self->input_capture);
			handled = TRUE;
			break;
		case GOWL_KEY_ROUTE_CAPTURE: {
			GowlInputEvent ev;

			memset(&ev, 0, sizeof ev);
			ev.type = GOWL_INPUT_EVENT_KEY;
			ev.time_msec = time_msec;
			ev.keycode = raw_keycode;
			ev.state = (state == WL_KEYBOARD_KEY_STATE_PRESSED)
			           ? 1 : 0;
			gowl_input_capture_emit(self->input_capture, &ev);
			handled = TRUE;
			break;
		}
		case GOWL_KEY_ROUTE_LOCAL:
			break;
		}
	}

	/* Configured binds: on press, and -- for a bind marked
	 * `release' -- on release.  `!handled' because the capture
	 * diversion above already claimed the key for the other machine;
	 * the module block and the embedder intercept below have always
	 * tested it and this one never needed to until now. */
	if (!handled && !inhibited) {
		gboolean pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;

		/* First try the state-resolved keysyms (handles things
		 * like XKB_KEY_Return that don't change with Shift).
		 */
		for (i = 0; i < nsyms; i++) {
			if (dispatch_key(self, mods, (guint)syms[i], pressed,
			                 FALSE)) {
				handled = TRUE;
				break;
			}
		}

		/* If not handled, try the base (level-0) keysym.
		 * This is needed because the config parser stores
		 * lowercase keysyms (e.g. XKB_KEY_c = 0x63), but when
		 * Shift is held xkb_state_key_get_syms returns the
		 * shifted keysym (e.g. XKB_KEY_C = 0x43).  By also
		 * checking the raw keysym from layout level 0, we match
		 * "Super+Shift+c" correctly.
		 */
		if (!handled) {
			const xkb_keysym_t *raw_syms;
			xkb_layout_index_t layout;
			gint n_raw;

			layout = xkb_state_key_get_layout(kb->xkb_state,
			                                  keycode);
			n_raw = xkb_keymap_key_get_syms_by_level(
				kb->keymap, keycode, layout, 0, &raw_syms);

			for (i = 0; i < n_raw; i++) {
				if (dispatch_key(self, mods, (guint)raw_syms[i],
				                 pressed, FALSE)) {
					handled = TRUE;
					break;
				}
			}
		}
	}

	/* Module keybind dispatch: give every loaded module that
	 * implements GowlKeybindHandler a chance to consume the key.
	 * Runs after config-level keybinds (which are empty in cmacs
	 * --gowl mode) and before the cmacs key-intercept hook so
	 * module keybinds — e.g. windowrules Super+Space, dropdown
	 * Super+grave — fire even though the Emacs intercept would
	 * otherwise swallow them.
	 *
	 * Modules are given the *cleaned* modifier mask (NumLock and
	 * CapsLock stripped) so that keybinds work regardless of
	 * those lock states, matching the behavior of the config
	 * keybind check above. */
	/*
	 * Modules see RELEASES as well as presses.
	 *
	 * The interface has always carried a `pressed' flag, and it has to
	 * mean something: an alt-tab switcher is held open by a modifier and
	 * commits when it is let go, which cannot be built out of presses
	 * alone.  Every in-tree handler checks the flag; a handler that does
	 * not will fire twice per key, which is why it is the first thing to
	 * look at when a module's keybind starts double-firing.
	 *
	 * Configured keybinds are still consulted first and still only on
	 * press, so this cannot shadow anything the user has bound.
	 */
	if (!handled && !inhibited && self->module_mgr != NULL) {
		guint clean_mods;
		gboolean down =
			state == WL_KEYBOARD_KEY_STATE_PRESSED;

		clean_mods = GOWL_CLEANMASK(mods);
		for (i = 0; i < nsyms; i++) {
			if (gowl_module_manager_dispatch_key(
				    self->module_mgr, clean_mods,
				    (guint)syms[i], down)) {
				handled = TRUE;
				break;
			}
		}
		/* Level-0 fallback for Shift-modified keys. */
		if (!handled) {
			const xkb_keysym_t *raw_syms;
			xkb_layout_index_t layout;
			gint n_raw;

			layout = xkb_state_key_get_layout(kb->xkb_state,
			                                   keycode);
			n_raw = xkb_keymap_key_get_syms_by_level(
				kb->keymap, keycode, layout, 0, &raw_syms);
			for (i = 0; i < n_raw; i++) {
				if (gowl_module_manager_dispatch_key(
					    self->module_mgr, clean_mods,
					    (guint)raw_syms[i], down)) {
					handled = TRUE;
					break;
				}
			}
		}
	}

	/*
	 * The embedder's intercept runs whether or not the focused surface
	 * inhibits shortcuts.  Under cmacs it is the prefix-key policy and
	 * sticky ESC -- the keyboard's way back to Emacs from an embedded
	 * application -- which gowl-shortcuts-inhibit.c promises stays
	 * outside the inhibitor.  It was gated on !inhibited like the
	 * binds, so an embedded VM console, RDP or VNC viewer, or a
	 * browser using the Keyboard Lock API took every prefix key and
	 * ESC, and only a mouse click got the person back.
	 */
	if (!handled && self->key_intercept_func != NULL) {
		for (i = 0; i < nsyms; i++) {
			if (self->key_intercept_func(
				    self, mods, (guint)syms[i],
				    raw_keycode,
				    state == WL_KEYBOARD_KEY_STATE_PRESSED,
				    self->key_intercept_data)) {
				handled = TRUE;
				break;
			}
		}
	}

	/* Recording escape hatch: Super+Shift+Escape stops any running
	 * recording, without its token.  Somebody who did not start the
	 * recording has no handle on it, and "ask the agent to stop" is not
	 * a way out of being recorded.  Checked here, on the same footing
	 * as the InputCapture hatch below, and consumed. */
	if (self->input_recorder != NULL
	    && state == WL_KEYBOARD_KEY_STATE_PRESSED
	    && (mods & WLR_MODIFIER_LOGO) && (mods & WLR_MODIFIER_SHIFT)
	    && gowl_input_recorder_is_active(self->input_recorder)) {
		for (i = 0; i < nsyms; i++) {
			if (syms[i] != XKB_KEY_Escape)
				continue;
			gowl_input_recorder_force_stop(
				self->input_recorder,
				"stopped from the keyboard "
				"(Super+Shift+Escape)");
			handled = TRUE;
			break;
		}
	}

	if (!handled
	    && !gowl_text_input_grab_key(self, kb, time_msec, raw_keycode,
	                                 state)) {
		/* Forward to the focused client */
		wlr_seat_set_keyboard(self->wlr_seat, kb);
		wlr_seat_keyboard_notify_key(self->wlr_seat,
		                             time_msec,
		                             raw_keycode,
		                             state);

		/* ...and tell the input observers it got there.  After
		 * the forward, so what they see is what the focused window
		 * received -- never a key a bind or a module claimed. */
		if (self->module_mgr != NULL
		    && gowl_module_manager_has_input_observers(
			       self->module_mgr)) {
			GowlInputObserverKey okey;

			observer_key_fill(self, &okey, kb, keycode,
			                  raw_keycode, syms, nsyms, mods,
			                  state, synthetic, time_msec);
			gowl_module_manager_key_forwarded(self->module_mgr,
			                                  &okey);
		}
	}

	/* Set up key repeat state.  Not for injected keys: the sender is
	 * already repeating, and adding ours on top double-fires the
	 * keybind for as long as the remote holds the key down. */
	/* Nor when the bind replaced the keymap: the held key may not even
	 * be the same key any more, and apply_keymap has just cancelled
	 * the repeat for that reason. */
	if (!synthetic && !self->remap_feeding
	    && state == WL_KEYBOARD_KEY_STATE_PRESSED && handled
	    && self->kb_repeat_ok
	    && keymap_serial == self->keymap_serial) {
		self->kb_nsyms   = nsyms;
		for (i = 0; i < nsyms; i++)
			self->kb_keysyms[i] = syms[i];
		self->kb_mods    = mods;
		if (kb->repeat_info.rate > 0 && kb->repeat_info.delay > 0)
			wl_event_source_timer_update(
				self->key_repeat_source,
				kb->repeat_info.delay);
	} else {
		self->kb_nsyms = 0;
		wl_event_source_timer_update(self->key_repeat_source, 0);
	}
}

/**
 * gowl_compositor_get_current_keycode:
 * @self: a #GowlCompositor
 * @keycode: (out) (optional): the evdev keycode (not offset by 8)
 *
 * The physical key the compositor is deciding right now -- valid inside
 * a module's key handler, which is given only the keysym.
 *
 * Returns: %TRUE inside a key's decision, %FALSE otherwise (a bind run
 *   by gowl_compositor_dispatch_keybind(), a test calling a handler)
 */
gboolean
gowl_compositor_get_current_keycode(
	GowlCompositor *self,
	guint          *keycode
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	if (self->current_keycode == 0)
		return FALSE;
	if (keycode != NULL)
		*keycode = self->current_keycode - 1;
	return TRUE;
}
/* The keyboard group's wlr_keyboard, which real and injected keys are
   read in; NULL before there is a group. */
static struct wlr_keyboard *
group_keyboard(GowlCompositor *self)
{
	return self->wlr_kb_group != NULL ? &self->wlr_kb_group->keyboard
	                                  : NULL;
}

/*
 * A key from a virtual keyboard that is not the input method's own
 * (gowl-text-input.c): synthetic, and read in @kb, the virtual
 * keyboard, whose keymap and modifiers are its client's.
 */
void
gowl_compositor_handle_virtual_key(
	GowlCompositor      *self,
	struct wlr_keyboard *kb,
	guint32              keycode,
	guint32              state,
	guint32              time_msec
){
	guint32 prev_code;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_seat == NULL)
		return;
	prev_code = current_keycode_enter(self, keycode);
	compositor_handle_key(self, kb, keycode, state, time_msec, TRUE);
	self->current_keycode = prev_code;
}

/**
 * on_kb_key:
 *
 * Called when a key is pressed or released on a real keyboard.  The
 * decision itself lives in compositor_handle_key(), which injected
 * input goes through too.
 * Ported from dwl's keypress().
 */
static void
on_kb_key(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_keyboard_key_event *event;
	guint32 prev_code;

	self = wl_container_of(listener, self, kb_key);
	event = (struct wlr_keyboard_key_event *)data;

	prev_code = current_keycode_enter(self, event->keycode);
	compositor_handle_key(self, group_keyboard(self), event->keycode,
	                      event->state, event->time_msec, FALSE);
	self->current_keycode = prev_code;
}

/*
 * The key decision for a per-device remap (gowl-input-remap-core.c):
 * real input -- recorded, capturable -- that never arms key repeat, so
 * one press of a remapped key is one press and nothing more.
 */
void
gowl_compositor_remap_handle_key(
	GowlCompositor *self,
	guint32         keycode,
	guint32         state,
	guint32         time_msec
){
	guint32 prev_code;

	self->remap_feeding = TRUE;
	prev_code = current_keycode_enter(self, keycode);
	compositor_handle_key(self, group_keyboard(self), keycode, state, time_msec, FALSE);
	self->current_keycode = prev_code;
	self->remap_feeding = FALSE;
}

/*
 * The button decision for a per-device remap, framed as a real click is
 * (a remapped button has no wlr_cursor frame of its own to close it).
 */
void
gowl_compositor_remap_handle_button(
	GowlCompositor *self,
	guint32         button,
	guint32         state,
	guint32         time_msec
){
	compositor_handle_button(self, button, state, time_msec, FALSE);
	gowl_compositor_inject_frame(self);
}

/**
 * on_kb_modifiers:
 *
 * Called when modifier keys change.  Forwards to the seat so
 * clients see the updated modifier state.
 * Ported from dwl's keypressmod().
 */
static void
on_kb_modifiers(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;

	self = wl_container_of(listener, self, kb_modifiers);
	(void)data;

	if (self->input_recorder != NULL) {
		struct wlr_keyboard_modifiers *rm;
		GowlRecordedEvent              rec;

		rm = &self->wlr_kb_group->keyboard.modifiers;
		memset(&rec, 0, sizeof rec);
		rec.type           = GOWL_RECORDED_EVENT_MODIFIERS;
		rec.mods_depressed = rm->depressed;
		rec.mods_latched   = rm->latched;
		rec.mods_locked    = rm->locked;
		rec.mods_group     = rm->group;
		recording_note(self, &rec);
	}

	/* InputCapture: while active, divert modifier state to the sink and
	 * do not forward it to a client (the remote tracks modifiers via the
	 * captured key + modifier stream). */
	if (self->input_capture != NULL
	    && gowl_input_capture_is_active(self->input_capture)) {
		struct wlr_keyboard_modifiers *m =
			&self->wlr_kb_group->keyboard.modifiers;
		GowlInputEvent ev;

		memset(&ev, 0, sizeof ev);
		ev.type = GOWL_INPUT_EVENT_MODIFIERS;
		ev.mods_depressed = m->depressed;
		ev.mods_latched = m->latched;
		ev.mods_locked = m->locked;
		ev.mods_group = m->group;
		gowl_input_capture_emit(self->input_capture, &ev);
		return;
	}

	wlr_seat_set_keyboard(self->wlr_seat,
	                      &self->wlr_kb_group->keyboard);
	wlr_seat_keyboard_notify_modifiers(self->wlr_seat,
	                                   &self->wlr_kb_group->keyboard.modifiers);
	/* An input method holding the keyboard grab sees the modifiers
	 * too, or it cannot tell Shift+a from a. */
	gowl_text_input_grab_modifiers(self, &self->wlr_kb_group->keyboard);
	/* A layout switched by an xkb option lands here. */
	announce_keyboard_layout(self, FALSE);
}

/**
 * on_key_repeat:
 *
 * Timer callback for key repeat.  Re-dispatches the last pressed
 * keybind at the configured repeat rate.
 */
static int
on_key_repeat(void *data)
{
	GowlCompositor *self;
	gint i;

	self = (GowlCompositor *)data;

	/* Suppress key repeat while session is locked */
	if (self->locked)
		return 0;

	if (self->kb_nsyms > 0 &&
	    self->wlr_kb_group->keyboard.repeat_info.rate > 0) {
		/* Re-fire the keybind */
		for (i = 0; i < self->kb_nsyms; i++)
			gowl_compositor_dispatch_keybind(
				self, self->kb_mods,
				(guint)self->kb_keysyms[i]);

		/* Schedule next repeat */
		wl_event_source_timer_update(
			self->key_repeat_source,
			1000 / self->wlr_kb_group->keyboard.repeat_info.rate);
	}

	return 0;
}

/* -----------------------------------------------------------
 * Cursor callbacks
 * ----------------------------------------------------------- */

/*
 * pointer_implicit_grab:
 * @self: the compositor
 * @surface: (out): the surface holding the grab
 * @sx: (out): the cursor in that surface's coordinates
 * @sy: (out): the cursor in that surface's coordinates
 *
 * The implicit grab: a button that pressed into a surface keeps the
 * pointer there until the last button comes up.  Every X server and
 * every other compositor does this, and dwl has it (CurPressed); gowl
 * set PRESSED and then never read it.  So a drag that crossed a window
 * edge -- a text selection, a scrollbar, a slider, a paint stroke --
 * moved the pointer focus, and with sloppy focus the keyboard too, to
 * whatever was underneath, and the window the drag began in never saw
 * its release.
 *
 * Only while the seat holds a press a client was given: a click the
 * bar or a pointer bind took never reached a surface and has nothing to
 * keep.  Not during a drag-and-drop, which moves the pointer between
 * surfaces on purpose, and not while locked, when nothing but the lock
 * surface may have the pointer at all.
 *
 * The coordinates come from where the surface was when it was pressed
 * (press_origin_x/y, noted by pointer_note_press_origin()), so they
 * keep counting past the surface's edge, which is what the client is
 * waiting to see.
 *
 * Returns: %TRUE when the grab holds and the outputs are filled in.
 */
static gboolean
pointer_implicit_grab(
	GowlCompositor      *self,
	struct wlr_surface **surface,
	gdouble             *sx,
	gdouble             *sy
){
	struct wlr_surface *held;

	if (self->cursor_mode != GOWL_CURSOR_MODE_PRESSED || self->locked)
		return FALSE;
	if (self->wlr_seat->drag != NULL
	    || self->wlr_seat->pointer_state.button_count == 0)
		return FALSE;
	/* Nor while a client's popup holds the seat's pointer grab (an
	 * xdg_popup.grab: a menu opened on the press).  wlroots' popup
	 * grab already keeps the pointer inside the grabbing client, and
	 * within it the pointer has to follow the hit test: press on a
	 * menu button, drag into the menu that opened, let go on an item
	 * -- pinned to the parent, the menu saw no hover and the release
	 * landed on the parent at parent coordinates.  The release reaches
	 * the popup through seat_send_unheld_release(). */
	if (self->wlr_seat->pointer_state.grab
	    != self->wlr_seat->pointer_state.default_grab)
		return FALSE;
	held = self->wlr_seat->pointer_state.focused_surface;
	if (held == NULL)
		return FALSE;

	*surface = held;
	*sx = self->wlr_cursor->x - self->press_origin_x;
	*sy = self->wlr_cursor->y - self->press_origin_y;
	return TRUE;
}

/**
 * gowl_compositor_motionnotify:
 * @self: the #GowlCompositor
 * @time_msec: event timestamp in milliseconds (0 for synthetic)
 *
 * Common cursor motion handler.  Handles interactive move/resize,
 * sloppy focus, and pointer focus updates.
 * Ported from dwl's motionnotify().
 */
void
gowl_compositor_motionnotify(GowlCompositor *self, guint32 time_msec)
{
	gdouble sx, sy;
	GowlClient *c;
	struct wlr_surface *surface;
	gboolean grabbed;

	sx = sy = 0;
	c = NULL;
	surface = NULL;

	/* A gowl_cursor_set_mode(NORMAL) from another thread ends the drag
	 * here, before this motion could carry the window further. */
	gowl_compositor_service_cursor_request(self);

	/* GowlCursor::motion -- every move of the cursor ends here, a
	 * mouse's or a pen's.  Only when it actually moved; never while
	 * locked (a handler has no business following the pointer over
	 * the lock screen -- the recorder withholds the same) and never
	 * for motion a program injected, which a handler could not tell
	 * apart from the person's. */
	if (self->cursor_obj != NULL && !self->locked
	    && self->inject_depth == 0)
		gowl_cursor_emit_motion(self->cursor_obj, self->wlr_cursor->x,
		                        self->wlr_cursor->y);

	/* Update drag icon position */
	if (self->drag_icon != NULL)
		wlr_scene_node_set_position(&self->drag_icon->node,
		                            (gint)round(self->wlr_cursor->x),
		                            (gint)round(self->wlr_cursor->y));

	/* A confined pointer goes back inside its window if the window
	 * moved, resized or changed output under it.  Every geometry change
	 * ends here (arrange and the commit paths run motionnotify), so this
	 * is the one place that keeps the box and the cursor together. */
	pointer_confine_enforce(self);

	/*
	 * Modules get the motion before focus is resolved, so one that is
	 * running an interactive gesture -- a screenshot rubber band, a
	 * window pick -- can own the pointer while it lasts.
	 *
	 * Until this call existed GowlMouseHandler::handle_motion had NO
	 * callers anywhere in the tree: every module implementing it was
	 * writing a function nothing would ever run.  That is why the
	 * screenshot module's selection never appeared -- it was waiting
	 * for motion and button events that could not reach it.
	 */
	/* Not while locked: a module that owned the pointer when the lock
	 * came up would keep it, and the pointer focus below -- which is
	 * what takes it off the windows behind the lock -- would never
	 * run. */
	if (self->module_mgr != NULL && !self->locked
	    && gowl_module_manager_dispatch_motion(self->module_mgr,
	                                           self->wlr_cursor->x,
	                                           self->wlr_cursor->y))
		return;

	/* Handle interactive move */
	if (self->cursor_mode == GOWL_CURSOR_MODE_MOVE) {
		struct wlr_box geo;

		geo.x = (gint)round(self->wlr_cursor->x) - (gint)self->grab_x;
		geo.y = (gint)round(self->wlr_cursor->y) - (gint)self->grab_y;
		geo.width = self->grabbed_client->geom.width;
		geo.height = self->grabbed_client->geom.height;
		resize_client(self, self->grabbed_client, geo, TRUE);
		return;
	}

	/* Handle interactive resize.  Edge-aware: only the edges captured
	 * in resize_edges move; the opposite edges stay anchored at their
	 * grab_geobox positions.  This makes dragging any edge or corner
	 * work (not just the bottom-right).  A minimum size keeps the
	 * window from collapsing or inverting. */
	if (self->cursor_mode == GOWL_CURSOR_MODE_RESIZE) {
		struct wlr_box geo = self->grab_geobox;
		gint cx, cy;
		gint left, top, right, bottom;
		const gint min_w = 48, min_h = 32;

		cx = (gint)round(self->wlr_cursor->x - self->grab_x);
		cy = (gint)round(self->wlr_cursor->y - self->grab_y);

		left   = geo.x;
		top    = geo.y;
		right  = geo.x + geo.width;
		bottom = geo.y + geo.height;

		if (self->resize_edges & WLR_EDGE_LEFT)
			left = (cx > right - min_w) ? right - min_w : cx;
		else if (self->resize_edges & WLR_EDGE_RIGHT)
			right = (cx < left + min_w) ? left + min_w : cx;

		if (self->resize_edges & WLR_EDGE_TOP)
			top = (cy > bottom - min_h) ? bottom - min_h : cy;
		else if (self->resize_edges & WLR_EDGE_BOTTOM)
			bottom = (cy < top + min_h) ? top + min_h : cy;

		geo.x = left;
		geo.y = top;
		geo.width  = right - left;
		geo.height = bottom - top;
		/* Not sent from here: queued, and paced by resize_flush().
		 * This also runs for every motionnotify(0) an arrange or a
		 * commit makes, and those ask for the size already sent. */
		if (!self->resize_has_pending
		    && wlr_box_equal(&geo, &self->grabbed_client->geom))
			return;
		self->resize_pending = geo;
		self->resize_has_pending = TRUE;
		resize_flush(self, FALSE);
		return;
	}

	/* InputCapture: test the motion segment against installed barriers
	 * and, while active, freeze the local cursor at the activation point
	 * so all motion streams to the capture sink instead of moving the
	 * local pointer.  Guarded so a session that is not active leaves the
	 * normal path below byte-for-byte unchanged. */
	if (self->input_capture != NULL) {
		/* Test prev -> (prev + raw delta), NOT prev -> clamped cursor.
		 * wlr_cursor_move clamps to the layout, so at a screen-edge
		 * barrier the cursor pins AT the edge and prev->cursor never
		 * straddles the barrier line.  The desired (unclamped) target
		 * prev + delta does straddle it, so the push past the edge
		 * registers as a crossing and capture activates. */
		/*
		 * Not while a client holds the pointer.  A LOCKED pointer
		 * does not move, so the raw delta below is the only thing
		 * that could still reach a barrier -- and it does: a
		 * mouselook flick towards the screen edge, with the cursor
		 * frozen a few pixels from it, crossed the barrier and
		 * handed the keyboard and mouse to the other machine in the
		 * middle of a game.  A CONFINED pointer cannot reach the
		 * edge either, by the client's own request.  The device path
		 * and the KVM egress are one path here: the same constraint
		 * that keeps the cursor in keeps the machine.
		 */
		/* The same goes for a compositor confinement: the raw
		 * delta of a mouselook flick reaches a barrier the clamped
		 * cursor never could. */
		if (self->active_constraint == NULL
		    && self->confine_client == NULL
		    && gowl_input_capture_check_crossing(
				self->input_capture,
				self->prev_cursor_x,
				self->prev_cursor_y,
				self->prev_cursor_x + self->cap_motion_dx,
				self->prev_cursor_y + self->cap_motion_dy))
			/* Keys now go to the other machine, releases too:
			 * a key held across the crossing leaves a record
			 * of a press sent to a client that nothing clears. */
			gowl_text_input_forget_presses(self);
		if (gowl_input_capture_is_active(self->input_capture)) {
			/* Re-warp the cursor back to the frozen point; the
			 * relative delta has already been pushed to the sink by
			 * the motion handler.  Do not forward to any client. */
			wlr_cursor_warp_closest(self->wlr_cursor, NULL,
			                        self->prev_cursor_x,
			                        self->prev_cursor_y);
			return;
		}
	}

	/* A press a window took keeps the pointer in that window until it
	 * is let go: ahead of the bar, so a selection dragged up past the
	 * top of a window is still the window's, and in place of the hit
	 * test, so nothing underneath is entered or focused on the way. */
	grabbed = pointer_implicit_grab(self, &surface, &sx, &sy);

	/* CMACS: offer the motion to the bar before anything under the
	 * cursor sees it.  The bar draws its widgets and dropdowns into
	 * scene buffers, not client surfaces, so xytonode below cannot
	 * find them -- without this hook a bar dropdown would be visible
	 * but unhoverable, and the pointer would keep driving whatever
	 * window is behind it. */
	if (!grabbed && self->module_mgr != NULL && !self->locked) {
		GowlMonitor *bm;

		bm = xytomon(self, self->wlr_cursor->x, self->wlr_cursor->y);
		if (bm != NULL) {
			gint gx, gy, gw, gh;

			gowl_monitor_get_geometry(bm, &gx, &gy, &gw, &gh);
			if (gowl_module_manager_bar_motion(self->module_mgr, bm,
				    (gint)(self->wlr_cursor->x - gx),
				    (gint)(self->wlr_cursor->y - gy))) {
				if (time_msec)
					self->selmon = bm;
				wlr_cursor_set_xcursor(self->wlr_cursor,
				                       self->xcursor_mgr,
				                       "default");
				/* Drop the client's pointer focus so it does
				 * not sit believing the pointer is still
				 * inside it while the user works a panel. */
				pointerfocus(self, NULL, NULL, 0, 0, time_msec);
				self->prev_cursor_x = self->wlr_cursor->x;
				self->prev_cursor_y = self->wlr_cursor->y;
				self->cap_motion_dx = 0.0;
				self->cap_motion_dy = 0.0;
				return;
			}
		}
	}

	/* Find surface under cursor */
	if (!grabbed)
		xytonode(self, self->wlr_cursor->x, self->wlr_cursor->y,
		         &surface, &c, &sx, &sy);

	/* Update selmon based on cursor position */
	if (time_msec) {
		GowlMonitor *m = xytomon(self, self->wlr_cursor->x,
		                         self->wlr_cursor->y);
		if (m != NULL)
			self->selmon = m;
	}

	/* If no surface under cursor, set default cursor image */
	if (surface == NULL && self->wlr_seat->drag == NULL)
		wlr_cursor_set_xcursor(self->wlr_cursor,
		                       self->xcursor_mgr, "default");

	/* Activate the constraint belonging to whatever is under the cursor
	 * now, and deactivate any other.  Before pointerfocus, so a client
	 * that locks the pointer on entry is told before it is entered. */
	if (constraint_check_surface(self, surface)) {
		/* A lock that ended put the cursor back where its client
		 * said it was, so what is under it is a different question
		 * than it was a moment ago.  Focusing on the stale answer
		 * enters the wrong surface at the wrong coordinates. */
		if (!grabbed
		    || !pointer_implicit_grab(self, &surface, &sx, &sy))
			xytonode(self, self->wlr_cursor->x,
			         self->wlr_cursor->y, &surface, &c, &sx, &sy);
	}

	pointerfocus(self, c, surface, sx, sy, time_msec);

	/* Remember the cursor position for the next barrier-crossing test. */
	self->prev_cursor_x = self->wlr_cursor->x;
	self->prev_cursor_y = self->wlr_cursor->y;

	/* Consume the raw delta: only the real motion handlers set it (right
	 * before calling here).  Other motionnotify callers (inject, resize,
	 * warp) must not reuse a stale delta for crossing detection. */
	self->cap_motion_dx = 0.0;
	self->cap_motion_dy = 0.0;
}

/* ── Pointer constraints and relative motion ─────────────────────────
 *
 * pointer-constraints-v1 lets a client ask for the pointer to be LOCKED
 * (frozen, no absolute position -- what an FPS or a VM console wants) or
 * CONFINED to a region.  relative-pointer-v1 is what such a client reads
 * instead: raw deltas, unaffected by the screen edge.  They are one
 * feature in practice, because locking without a relative stream leaves
 * a client with no motion input at all.
 */

/* Deactivate whatever constraint is active, if any.  Safe to call when
 * none is: the seat may have moved off the surface, the surface may have
 * gone, or the client may have destroyed the constraint. */
/* The client owning @surface, or NULL.  Only the toplevel surfaces are
 * searched, which is what a pointer constraint is created on. */
static GowlClient *
client_for_surface(GowlCompositor *self, struct wlr_surface *surface)
{
	GList *l;

	if (surface == NULL)
		return NULL;
	for (l = self->clients; l != NULL; l = l->next) {
		GowlClient *c = (GowlClient *)l->data;

		if (client_surface(c) == surface)
			return c;
	}
	return NULL;
}

/*
 * Put the cursor back where the client says it is.
 *
 * A locked pointer does not move, so when the lock ends the cursor is
 * wherever it froze -- while the CLIENT has spent the lock drawing its
 * own cursor somewhere else entirely and telling us where with
 * set_cursor_position_hint.  The protocol says to move the cursor
 * there on deactivation, and gowl never read the hint at all.
 *
 * For a game this is every mouselook: press to look, release, and the
 * pointer is back at wherever the look began instead of where the
 * crosshair is.  Do that a few times a second -- which is what playing
 * is -- and the cursor is somewhere different after every click.
 *
 * Returns: %TRUE if the cursor was moved, so the caller can resolve
 *   what is under it again rather than act on where it used to be.
 */
static gboolean
constraint_apply_cursor_hint(GowlCompositor *self,
                             struct wlr_pointer_constraint_v1 *c)
{
	GowlClient *client;
	gint sx, sy;

	/*
	 * `enabled', not the `committed' bitmask.  committed records which
	 * fields a PARTICULAR commit carried, so it is clear again after
	 * the next commit that does not repeat the hint -- and a client
	 * sets the hint once and commits many times.
	 */
	if (c->type != WLR_POINTER_CONSTRAINT_V1_LOCKED
	    || !c->current.cursor_hint.enabled)
		return FALSE;

	client = client_for_surface(self, c->surface);
	if (client == NULL || client->scene_surface == NULL)
		return FALSE;

	/* The hint is surface-local; the cursor lives in the layout.  The
	 * scene node is the only thing that knows where the surface
	 * actually ended up. */
	if (!wlr_scene_node_coords(&client->scene_surface->node, &sx, &sy))
		return FALSE;

	wlr_cursor_warp_closest(self->wlr_cursor, NULL,
	                        (gdouble)sx + c->current.cursor_hint.x,
	                        (gdouble)sy + c->current.cursor_hint.y);
	self->prev_cursor_x = self->wlr_cursor->x;
	self->prev_cursor_y = self->wlr_cursor->y;
	return TRUE;
}

static gboolean
constraint_deactivate(GowlCompositor *self)
{
	gboolean warped = FALSE;

	if (self->active_constraint == NULL)
		return FALSE;

	wl_list_remove(&self->active_constraint_destroy.link);
	/* send_deactivated may destroy the constraint (for a ONESHOT
	 * lifetime), so drop our pointer first. */
	{
		struct wlr_pointer_constraint_v1 *c = self->active_constraint;

		self->active_constraint = NULL;
		warped = constraint_apply_cursor_hint(self, c);
		wlr_pointer_constraint_v1_send_deactivated(c);
	}
	return warped;
}

/* Resolve pointer focus after a cursor-hint warp, once wlroots has
 * finished destroying the constraint that caused it. */
static void
constraint_resync_idle(void *data)
{
	GowlCompositor *self = data;

	self->constraint_resync_idle = NULL;
	gowl_compositor_motionnotify(self, inject_now_msec());
}

static void
on_active_constraint_destroy(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_pointer_constraint_v1 *c = data;

	self = wl_container_of(listener, self, active_constraint_destroy);

	/* The constraint went away underneath us.  Forget it rather than
	 * deactivating it: sending deactivated to a destroyed constraint
	 * is a use-after-free. */
	wl_list_remove(&self->active_constraint_destroy.link);
	self->active_constraint = NULL;

	/*
	 * The hint still applies, and THIS is the path that carries it.
	 * Destroying the locked_pointer object is how a client ends a lock
	 * -- a game does it the moment mouselook stops -- so the
	 * deactivate path below runs only when the pointer wanders off the
	 * surface instead, which for a locked pointer it cannot do.  The
	 * hint was therefore read in the one place it never happened.
	 */
	/*
	 * The warp happens now; resolving what is under the cursor does
	 * NOT.  This runs inside wlroots' destroy emission for @c, and
	 * motionnotify would reach constraint_check_surface, which
	 * attaches this very listener to whatever it finds -- including
	 * the constraint being destroyed, which then aborts on
	 * `wl_list_empty(&constraint->events.destroy.listener_list)'.
	 *
	 * An idle source is the first moment the emission is over.
	 */
	if (c != NULL && constraint_apply_cursor_hint(self, c)
	    && self->event_loop != NULL && self->constraint_resync_idle == NULL)
		self->constraint_resync_idle = wl_event_loop_add_idle(
			self->event_loop, constraint_resync_idle, self);
}

/*
 * Called from motionnotify with whatever surface is now under the
 * cursor.  Activates that surface's constraint and deactivates any
 * other, so exactly one is live at a time.
 */
static gboolean
constraint_check_surface(GowlCompositor *self, struct wlr_surface *surface)
{
	struct wlr_pointer_constraint_v1 *want = NULL;
	gboolean warped;

	if (self->pointer_constraints == NULL)
		return FALSE;

	if (surface != NULL)
		want = wlr_pointer_constraints_v1_constraint_for_surface(
			self->pointer_constraints, surface, self->wlr_seat);

	if (want == self->active_constraint)
		return FALSE;

	warped = constraint_deactivate(self);

	if (want != NULL) {
		self->active_constraint = want;
		self->active_constraint_destroy.notify =
			on_active_constraint_destroy;
		wl_signal_add(&want->events.destroy,
		              &self->active_constraint_destroy);
		wlr_pointer_constraint_v1_send_activated(want);
	}
	return warped;
}

static void
on_new_pointer_constraint(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_pointer_constraint_v1 *constraint;
	struct wlr_surface *focused;

	self = wl_container_of(listener, self, new_pointer_constraint);
	constraint = (struct wlr_pointer_constraint_v1 *)data;

	/* A client normally asks for the constraint while it already has
	 * pointer focus -- a game locking on its own click -- so activate
	 * immediately rather than waiting for the next motion event, which
	 * a locked pointer will never produce. */
	focused = self->wlr_seat->pointer_state.focused_surface;
	if (focused != NULL && focused == constraint->surface)
		constraint_check_surface(self, focused);
}

/*
 * TRUE when the cursor must not move in absolute terms.  A LOCKED
 * constraint means exactly that: the client is reading relative deltas
 * and drawing its own crosshair, and moving the real cursor would drag
 * focus out from under it at the screen edge.
 */
static gboolean
constraint_locks_cursor(GowlCompositor *self)
{
	return (self->active_constraint != NULL
	        && self->active_constraint->type
	           == WLR_POINTER_CONSTRAINT_V1_LOCKED);
}

/*
 * Clamp a proposed cursor position to a CONFINED constraint's region,
 * expressed in surface-local coordinates.  Returns TRUE when the
 * position was accepted (possibly unchanged), FALSE when the motion
 * would leave the region and should be dropped.
 */
static gboolean
constraint_allows_position(GowlCompositor *self, gdouble x, gdouble y)
{
	struct wlr_pointer_constraint_v1 *c = self->active_constraint;
	GowlClient *client = NULL;
	struct wlr_surface *surface = NULL;
	gdouble sx, sy;

	if (c == NULL || c->type != WLR_POINTER_CONSTRAINT_V1_CONFINED)
		return TRUE;

	xytonode(self, x, y, &surface, &client, &sx, &sy);
	if (surface != c->surface)
		return FALSE;

	return pixman_region32_contains_point(&c->region,
	                                      (int)floor(sx), (int)floor(sy),
	                                      NULL);
}

/*
 * Where a motion may actually put the cursor, given the active
 * constraint.  @x/@y come in as the position the event asked for and
 * go out as the position to take; FALSE means the cursor stays put.
 *
 * With no client constraint, a compositor confinement (the user's, see
 * "Compositor pointer confinement") clamps the target into the confined
 * window instead -- this is the one gate every motion path goes
 * through, so that is where it is enforced too.
 *
 * A LOCKED pointer never moves.  A CONFINED one is clamped to its
 * region rather than stopped by it: the request used to be dropped
 * whole whenever any part of it left the region, so a pointer pushed
 * diagonally into a corner stuck there instead of sliding along the
 * edge the way X11 and every other compositor let it.  The target is
 * first clamped into the region's bounding box; for a region that is
 * not a rectangle, each axis is then tried on its own.
 */
static gboolean
constraint_resolve_target(GowlCompositor *self, gdouble *x, gdouble *y)
{
	struct wlr_pointer_constraint_v1 *c = self->active_constraint;
	struct wlr_surface *surface = NULL;
	GowlClient *client = NULL;
	gdouble cx, cy, sx = 0, sy = 0;
	gdouble tx = *x, ty = *y;

	if (c == NULL) {
		/* The client's constraint outranks ours; with none, ours. */
		pointer_confine_resolve(self, x, y);
		return TRUE;
	}
	if (c->type == WLR_POINTER_CONSTRAINT_V1_LOCKED)
		return FALSE;
	if (constraint_allows_position(self, tx, ty))
		return TRUE;

	cx = self->wlr_cursor->x;
	cy = self->wlr_cursor->y;

	/* The region is surface-local.  The cursor is inside the confined
	 * surface for as long as the constraint is active, so its own
	 * surface coordinates locate the region in the layout. */
	xytonode(self, cx, cy, &surface, &client, &sx, &sy);
	if (surface == c->surface) {
		const pixman_box32_t *ext = pixman_region32_extents(&c->region);
		gdouble ox = cx - sx;
		gdouble oy = cy - sy;

		tx = CLAMP(tx, ox + ext->x1, ox + ext->x2 - 1);
		ty = CLAMP(ty, oy + ext->y1, oy + ext->y2 - 1);
		if (constraint_allows_position(self, tx, ty)) {
			*x = tx;
			*y = ty;
			return TRUE;
		}
	}
	if (constraint_allows_position(self, tx, cy)) {
		*x = tx;
		*y = cy;
		return TRUE;
	}
	if (constraint_allows_position(self, cx, ty)) {
		*x = cx;
		*y = ty;
		return TRUE;
	}
	return FALSE;
}

/*
 * The delta an absolute event is asking for.
 *
 * Measured from the LAST POSITION ASKED FOR, not from the cursor.  The
 * two are the same while the cursor follows the device, and they part
 * company exactly when a lock holds the cursor still: measured against
 * a cursor that is not moving, three positions five pixels apart report
 * five, ten and fifteen -- the accumulated distance from the lock point
 * -- and a mouselook driven from a tablet, a VM or a software KVM
 * accelerates until the device's own position reaches its screen edge.
 * A physical mouse arrives as deltas and never takes this path, which
 * is why that fault showed from the networked pointer only.
 *
 * The baseline resets to the cursor whenever anything else has moved
 * it since the last absolute position -- a relative motion, a warp, a
 * lock ending on its cursor hint -- because the device's last position
 * then says nothing about where the pointer is now.
 */
static void
absolute_motion_delta(GowlCompositor *self,
                      gdouble         tx,
                      gdouble         ty,
                      gdouble        *dx,
                      gdouble        *dy)
{
	gdouble from_x = self->wlr_cursor->x;
	gdouble from_y = self->wlr_cursor->y;

	if (self->abs_track_valid
	    && self->abs_track_cursor_x == self->wlr_cursor->x
	    && self->abs_track_cursor_y == self->wlr_cursor->y) {
		from_x = self->abs_track_x;
		from_y = self->abs_track_y;
	}
	*dx = tx - from_x;
	*dy = ty - from_y;
}

/* Record an absolute position once it has been acted on, so the next
 * one is measured from it.  Called AFTER motionnotify, so a cursor that
 * the capture freeze or a constraint's cursor hint moved is recorded
 * where it ended up rather than where the warp left it. */
static void
absolute_motion_note(GowlCompositor *self, gdouble tx, gdouble ty)
{
	self->abs_track_valid = TRUE;
	self->abs_track_x = tx;
	self->abs_track_y = ty;
	self->abs_track_cursor_x = self->wlr_cursor->x;
	self->abs_track_cursor_y = self->wlr_cursor->y;
}

/*
 * One absolute pointer position, from any source.  The normalised and
 * the layout inject requests and the absolute device handler all end
 * here, so a lock, a confinement and the relative stream are honoured
 * the same way whichever protocol carried the position -- the layout
 * request had its own copy of this logic with both halves missing.
 *
 * @device is the physical absolute pointer, so the warp respects its
 * output mapping, or %NULL for injected input.  @dx_out/@dy_out receive
 * the delta the position asked for.  The caller runs motionnotify and
 * then absolute_motion_note().
 */
static void
compositor_handle_motion_absolute(GowlCompositor          *self,
                                  struct wlr_input_device *device,
                                  gdouble                  tx,
                                  gdouble                  ty,
                                  guint32                  time_msec,
                                  gdouble                 *dx_out,
                                  gdouble                 *dy_out)
{
	gdouble dx, dy;
	gdouble wx = tx;
	gdouble wy = ty;

	gowl_compositor_note_input_activity(self);
	absolute_motion_delta(self, tx, ty, &dx, &dy);

	/* The relative stream first and unconditionally: a locked client
	 * reads this and nothing else.  There is no unaccelerated variant
	 * to report, so the same values go in both slots. */
	relative_pointer_send(self, time_msec, dx, dy, dx, dy);

	if (constraint_resolve_target(self, &wx, &wy))
		wlr_cursor_warp_closest(self->wlr_cursor, device, wx, wy);

	if (dx_out != NULL)
		*dx_out = dx;
	if (dy_out != NULL)
		*dy_out = dy;
}

/**
 * gowl_compositor_client_at:
 * @self: a #GowlCompositor
 * @lx: layout X
 * @ly: layout Y
 *
 * The client under a layout position, resolved through the scene graph
 * exactly as pointer focus is --- so it is the window you would click,
 * not merely one whose geometry contains the point.
 *
 * Returns: (transfer none) (nullable): the client there, or %NULL
 */
GowlClient *
gowl_compositor_client_at(
	GowlCompositor *self,
	gdouble         lx,
	gdouble         ly
){
	struct wlr_surface *surface = NULL;
	GowlClient         *c = NULL;
	gdouble             sx = 0, sy = 0;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	xytonode(self, lx, ly, &surface, &c, &sx, &sy);
	return c;
}

gboolean
gowl_compositor_surface_at(GowlCompositor      *self,
                            gdouble              lx,
                            gdouble              ly,
                            struct wlr_surface **surface,
                            gdouble             *sx,
                            gdouble             *sy)
{
	GowlClient *c = NULL;
	struct wlr_surface *found = NULL;
	gdouble nx = 0, ny = 0;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	xytonode(self, lx, ly, &found, &c, &nx, &ny);

	if (surface != NULL) *surface = found;
	if (sx != NULL) *sx = nx;
	if (sy != NULL) *sy = ny;

	return found != NULL;
}

gboolean
gowl_compositor_pointer_is_locked(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	return constraint_locks_cursor(self);
}

struct wlr_pointer_constraint_v1 *
gowl_compositor_get_active_pointer_constraint(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->active_constraint;
}

/* ── Compositor pointer confinement ──────────────────────────────────
 *
 * The pointer kept inside the focused window because the USER said so
 * -- a key, a `confine-pointer' window rule, IPC -- rather than because
 * the client asked through pointer-constraints-v1.
 *
 * It exists for one failure: a game streamed by Steam to a headset.
 * Steam's capture follows keyboard focus, and with sloppy focus the
 * mouse drifting off the game's window moves focus, and the stream
 * switches to the whole desktop.  The game (WoW under Proton, an X11
 * client) never asks for a constraint, so gowl's protocol support
 * never engaged.
 *
 * How it fits with the protocol:
 *
 *   - constraint_resolve_target() is the one place every motion path
 *     asks where the cursor may go: relative and absolute devices,
 *     injected input, the KVM portal, the tablet.  A client's own
 *     constraint is consulted there first and alone; only with none
 *     active does this box apply.  So a game that locks the pointer
 *     for mouselook gets exactly its lock, and the moment it lets go
 *     the confinement is back without anything having to resume it.
 *
 *   - The relative stream is untouched -- every handler sends it before
 *     asking where the cursor may go -- so a client reading raw deltas
 *     still gets them when the cursor is pinned against the box edge.
 *
 *   - The box is recomputed from the window on every use, never cached:
 *     moving, resizing, going fullscreen, changing output or scale are
 *     all just "the window is somewhere else now".  motionnotify pulls
 *     the cursor back in when the window moved out from under it.
 *
 * What holding focus means (`pointer-confine-focus-pin', on by
 * default): sloppy focus, a newly mapped window and an activation
 * request from another program cannot take the keyboard.  That focus
 * change is what actually switches the stream, so it matters more than
 * the cursor.  A focus change the user ASKS for -- a key, a click, IPC
 * -- is never refused; it releases instead.
 *
 * And it can never trap anyone: the escape key (Super+Ctrl+Escape by
 * default) is checked before every bind, key mode and
 * keyboard-shortcuts-inhibit, and unmapping, locking, a workspace
 * change and the menu all let go on their own.
 */

/* The client behind whatever surface has the keyboard -- managed or an
 * X11 override-redirect one, which the client list does not hold. */
static GowlClient *
keyboard_focused_client(GowlCompositor *self)
{
	struct wlr_surface *surface;
	GowlClient *c;

	if (self->wlr_seat == NULL)
		return NULL;
	surface = self->wlr_seat->keyboard_state.focused_surface;
	if (surface == NULL)
		return NULL;
	c = client_for_surface(self, surface);
#ifdef GOWL_HAVE_XWAYLAND
	if (c == NULL) {
		struct wlr_xwayland_surface *xs;

		xs = wlr_xwayland_surface_try_from_wlr_surface(surface);
		if (xs != NULL)
			c = (GowlClient *)xs->data;
	}
#endif
	return c;
}

/* The output a confined window is on: its own, or -- for an X11
 * override-redirect window, which has none -- the one under its middle. */
static GowlMonitor *
pointer_confine_monitor(GowlCompositor *self, GowlClient *c)
{
	if (c->mon != NULL)
		return c->mon;
	return xytomon(self, c->geom.x + c->geom.width / 2.0,
	               c->geom.y + c->geom.height / 2.0);
}

/*
 * The box @c holds the pointer in, and the scale of its output.  The
 * arithmetic is gowl_pointer_confine_compute_box(); this only gathers
 * the window's geometry, its drawn frame and its output.  FALSE for a
 * window with no scene (unmapping) or no area.
 */
static gboolean
pointer_confine_box_of(
	GowlCompositor *self,
	GowlClient     *c,
	struct wlr_box *box,
	gdouble        *scale
){
	GowlMonitor   *m;
	struct wlr_box output;

	if (c == NULL || c->scene == NULL)
		return FALSE;

	memset(&output, 0, sizeof output);
	m = pointer_confine_monitor(self, c);
	if (scale != NULL)
		*scale = 1.0;
	if (m != NULL && m->wlr_output != NULL) {
		output = m->m;
		if (scale != NULL && m->wlr_output->scale > 0.0f)
			*scale = (gdouble)m->wlr_output->scale;
	}
	return gowl_pointer_confine_compute_box(&c->geom, c->bw, &c->frame,
	                                        &output, box);
}

/*
 * The confinement's say in where a motion may put the cursor, for
 * constraint_resolve_target() when no client constraint is active.
 * Clamps @x/@y into the box.  Not during an interactive move or resize:
 * dragging the confined window's own edge starts on its border, outside
 * the box, and must be allowed to go where the hand goes.
 */
static void
pointer_confine_resolve(GowlCompositor *self, gdouble *x, gdouble *y)
{
	struct wlr_box box;
	gdouble scale;

	if (self->confine_client == NULL
	    || self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	    || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE)
		return;
	if (!pointer_confine_box_of(self, self->confine_client, &box, &scale))
		return;
	gowl_pointer_confine_clamp(&box, scale, x, y);
}

/*
 * Pull the cursor back inside the box when something other than motion
 * left it outside: the window moved, resized, went fullscreen or
 * changed output, a warp put it elsewhere, or the confinement just
 * began with the cursor somewhere else.  Called at the top of
 * motionnotify, which every one of those paths ends in.
 *
 * Releases instead when the confined window has lost its scene -- a
 * window caught between unmap and the release that unmap does first
 * is read nowhere.
 */
static void
pointer_confine_enforce(GowlCompositor *self)
{
	struct wlr_box box;
	gdouble scale, x, y;

	if (self->confine_client == NULL || self->wlr_cursor == NULL)
		return;
	if (self->confine_client->scene == NULL) {
		gowl_compositor_release_pointer_confine(self, "unmap");
		return;
	}
	/* The client's own constraint is in charge while it holds one. */
	if (self->active_constraint != NULL)
		return;
	/* A move or resize only.  Testing for "not NORMAL" also let go of
	 * the pointer for every held button (PRESSED), so a confined game
	 * leaked the cursor out of its window while the trigger was down. */
	if (self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	    || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE)
		return;
	if (self->input_capture != NULL
	    && gowl_input_capture_is_active(self->input_capture))
		return;
	if (!pointer_confine_box_of(self, self->confine_client, &box, &scale))
		return;

	x = self->wlr_cursor->x;
	y = self->wlr_cursor->y;
	if (!gowl_pointer_confine_clamp(&box, scale, &x, &y))
		return;
	wlr_cursor_warp_closest(self->wlr_cursor, NULL, x, y);
	self->prev_cursor_x = self->wlr_cursor->x;
	self->prev_cursor_y = self->wlr_cursor->y;
}

/* The escape key's text, for the toast that says how to get out. */
static const gchar *
pointer_confine_escape_text(GowlCompositor *self)
{
	return self->config != NULL
	       ? gowl_config_get_pointer_confine_escape(self->config)
	       : GOWL_POINTER_CONFINE_DEFAULT_ESCAPE;
}

/*
 * Announce a confinement starting or ending on every channel at once:
 * the log, the GObject signal (cmacs and modules), the IPC event
 * stream (gowl-msg -s, bar scripts) and a toast on the screen.
 *
 * No toast for a window that went away -- there is nothing to tell the
 * user that the window vanishing did not already -- and none during
 * teardown, when the monitors the toast would be drawn on are going.
 */
static void
pointer_confine_announce(
	GowlCompositor *self,
	gboolean        on,
	const gchar    *reason
){
	GowlClient *c = on ? self->confine_client : NULL;

	if (reason == NULL)
		reason = "manual";

	if (on)
		g_info("pointer-confine: on, client %u (%s), %s%s",
		       c->id, c->app_id != NULL ? c->app_id : "?", reason,
		       self->confine_pin ? ", focus pinned" : "");
	else
		g_info("pointer-confine: off, %s", reason);

	g_signal_emit(self,
	              compositor_signals[SIGNAL_POINTER_CONFINE_CHANGED], 0,
	              on, c, reason);

	if (self->ipc != NULL) {
		if (on)
			gowl_ipc_push_event(self->ipc,
			                    "EVENT pointer-confine on %u %s",
			                    c->id, reason);
		else
			gowl_ipc_push_event(self->ipc,
			                    "EVENT pointer-confine off %s", reason);
	}

	if (g_strcmp0(reason, "unmap") != 0
	    && g_strcmp0(reason, "destroy") != 0
	    && self->running && self->selmon != NULL) {
		g_autofree gchar *text = NULL;

		text = on ? g_strdup_printf("Pointer confined — %s releases",
		                            pointer_confine_escape_text(self))
		          : g_strdup("Pointer released");
		g_signal_emit_by_name(self, "toast-requested", self->selmon, text);
	}
}

/*
 * Begin (or move) a confinement to @c.  The internal half of
 * gowl_compositor_confine_pointer(), also used by the focus hook for a
 * ruled window -- which is why it does not run motionnotify itself:
 * focus_client runs it straight after.
 */
static gboolean
pointer_confine_start(
	GowlCompositor *self,
	GowlClient     *c,
	gboolean        by_rule,
	const gchar    *reason
){
	GowlMonitor *m;

	/* A mapped window, not necessarily a placed one: a ruled window is
	 * focused during its own map, sometimes before it has a size.  The
	 * clamp takes hold as soon as there is a box to clamp to. */
	if (self->locked || c == NULL || c->isembedded || c->scene == NULL)
		return FALSE;

	if (self->confine_client == c) {
		/* Already here: a rule arriving later does not turn a
		 * confinement the user asked for into a ruled one. */
		return TRUE;
	}

	self->confine_client = c;
	self->confine_by_rule = by_rule;
	self->confine_pin = self->config != NULL
		? gowl_config_get_pointer_confine_focus_pin(self->config)
		: TRUE;
	if (self->confine_suppressed_id == c->id)
		self->confine_suppressed_id = 0;

	/* What its output shows now; arrange() compares against it. */
	m = c->mon;
	self->confine_mon = m;
	self->confine_tagset = (m != NULL) ? m->tagset[m->seltags] : 0;

	pointer_confine_announce(self, TRUE, reason);
	pointer_confine_enforce(self);
	return TRUE;
}

/*
 * Let go because the USER said so -- the escape key, the action's "off",
 * a toggle.  A ruled window is remembered, so its rule does not take
 * the pointer straight back on the next focus event; it may again once
 * focus has been somewhere else.
 */
static void
pointer_confine_release_by_user(GowlCompositor *self, const gchar *reason)
{
	GowlClient *c = self->confine_client;

	if (c == NULL)
		return;
	if ((c->rule_flags & GOWL_CLIENT_RULE_CONFINE_POINTER) != 0)
		self->confine_suppressed_id = c->id;
	gowl_compositor_release_pointer_confine(self, reason);
	gowl_compositor_motionnotify(self, 0);
}

/*
 * Keyboard focus moved to @c (%NULL: cleared).  Called from
 * gowl_compositor_focus_client() once the change is certain and before
 * it resolves pointer focus.  The decision is
 * gowl_pointer_confine_focus_step(); this gathers its inputs.
 */
static void
pointer_confine_focus_changed(GowlCompositor *self, GowlClient *c)
{
	gboolean unmanaged = c != NULL && client_is_unmanaged(c);
	gboolean ruled = c != NULL
		&& (c->rule_flags & GOWL_CLIENT_RULE_CONFINE_POINTER) != 0;
	gboolean suppressed = c != NULL && c->id == self->confine_suppressed_id;

	/* Focus that has been elsewhere ends the suppression.  A popup
	 * taking the keyboard is not elsewhere. */
	if (!unmanaged && !suppressed)
		self->confine_suppressed_id = 0;

	switch (gowl_pointer_confine_focus_step(self->confine_client != NULL,
	                                        c == NULL,
	                                        c == self->confine_client,
	                                        unmanaged, ruled, suppressed)) {
	case GOWL_CONFINE_FOCUS_CONFINE:
		pointer_confine_start(self, c, TRUE, "rule");
		break;
	case GOWL_CONFINE_FOCUS_RELEASE:
		gowl_compositor_release_pointer_confine(self, "focus");
		break;
	case GOWL_CONFINE_FOCUS_KEEP:
		break;
	}
}

/*
 * Would focus pinning refuse to give @c the keyboard automatically?
 * See gowl_pointer_confine_pin_blocks() for the rule.  The confined
 * program's own windows are let through, matched by process.
 */
static gboolean
pointer_confine_pin_blocks_client(GowlCompositor *self, GowlClient *c)
{
	GowlClient *k = self->confine_client;
	pid_t pid;

	if (k == NULL || !self->confine_pin || c == NULL)
		return FALSE;
	pid = gowl_client_get_pid(c);
	return gowl_pointer_confine_pin_blocks(
		TRUE, c == k, pid > 0 && pid == gowl_client_get_pid(k));
}

/*
 * After an arrange: did the confined window's output change workspace,
 * or the window drop out of view?  Either releases.  A window that
 * moved to another output is followed, not released -- the output it
 * is measured against moves with it.
 */
static void
pointer_confine_check_view(GowlCompositor *self)
{
	GowlClient *c = self->confine_client;
	guint32 now;

	if (c == NULL)
		return;
	if (c->scene == NULL) {
		gowl_compositor_release_pointer_confine(self, "unmap");
		return;
	}
	/* An overlay -- the scratchpad, a dropdown -- is shown and hidden by
	 * its module rather than by the view, and a hidden one must not go
	 * on holding the pointer in a window nobody can see. */
	if (c->isoverlay) {
		if (!c->overlay_visible)
			gowl_compositor_release_pointer_confine(self, "workspace");
		return;
	}
	/* An override-redirect window has no tags. */
	if (client_is_unmanaged(c) || c->mon == NULL)
		return;

	now = c->mon->tagset[c->mon->seltags];
	if (c->mon != self->confine_mon) {
		self->confine_mon = c->mon;
		self->confine_tagset = now;
	}
	if (gowl_pointer_confine_view_lost(self->confine_tagset, now,
	                                   VISIBLEON(c, c->mon)))
		gowl_compositor_release_pointer_confine(self, "workspace");
}

/*
 * The escape key, pressed while confined?  Matched against both the
 * keysyms the key produces now and its level-0 keysyms, exactly as a
 * configured bind is, so a Shift in the escape chord still matches.
 */
static gboolean
pointer_confine_escape_pressed(
	GowlCompositor     *self,
	guint32             mods,
	const xkb_keysym_t *syms,
	gint                nsyms,
	struct wlr_keyboard *kb,
	xkb_keycode_t       keycode
){
	guint want_mods = 0, want_sym = 0;
	const xkb_keysym_t *raw_syms;
	gint n_raw, i;
	guint clean;

	if (!gowl_keybind_parse(pointer_confine_escape_text(self),
	                        &want_mods, &want_sym)
	    && !gowl_keybind_parse(GOWL_POINTER_CONFINE_DEFAULT_ESCAPE,
	                           &want_mods, &want_sym))
		return FALSE;

	clean = GOWL_CLEANMASK(mods);
	want_mods = GOWL_CLEANMASK(want_mods);
	for (i = 0; i < nsyms; i++)
		if (gowl_pointer_confine_escape_matches(want_mods, want_sym,
		                                        clean, (guint)syms[i]))
			return TRUE;

	n_raw = xkb_keymap_key_get_syms_by_level(kb->keymap, keycode,
		xkb_state_key_get_layout(kb->xkb_state, keycode), 0, &raw_syms);
	for (i = 0; i < n_raw; i++)
		if (gowl_pointer_confine_escape_matches(want_mods, want_sym,
		                                        clean, (guint)raw_syms[i]))
			return TRUE;
	return FALSE;
}

gboolean
gowl_compositor_confine_pointer(
	GowlCompositor *self,
	GowlClient     *client
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	if (client == NULL)
		client = keyboard_focused_client(self);
	if (client == NULL)
		return FALSE;

	/* Asking by hand overrides having let go of it by hand. */
	if (self->confine_suppressed_id == client->id)
		self->confine_suppressed_id = 0;
	if (!pointer_confine_start(self, client, FALSE, "manual"))
		return FALSE;
	gowl_compositor_motionnotify(self, 0);
	return TRUE;
}

void
gowl_compositor_release_pointer_confine(
	GowlCompositor *self,
	const gchar    *reason
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->confine_client == NULL)
		return;
	self->confine_client = NULL;
	self->confine_by_rule = FALSE;
	self->confine_pin = FALSE;
	self->confine_mon = NULL;
	self->confine_tagset = 0;
	pointer_confine_announce(self, FALSE, reason);
}

gboolean
gowl_compositor_toggle_pointer_confine(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	if (self->confine_client != NULL) {
		pointer_confine_release_by_user(self, "manual");
		return FALSE;
	}
	return gowl_compositor_confine_pointer(self, NULL);
}

GowlClient *
gowl_compositor_get_pointer_confine_client(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);

	return self->confine_client;
}

gboolean
gowl_compositor_pointer_confine_is_active(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	return self->confine_client != NULL;
}

gboolean
gowl_compositor_pointer_confine_pins_focus(GowlCompositor *self)
{
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	return self->confine_client != NULL && self->confine_pin;
}

gboolean
gowl_compositor_get_pointer_confine_box(
	GowlCompositor *self,
	gint           *x,
	gint           *y,
	gint           *width,
	gint           *height
){
	struct wlr_box box;

	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), FALSE);

	if (!pointer_confine_box_of(self, self->confine_client, &box, NULL))
		return FALSE;
	if (x != NULL)      *x = box.x;
	if (y != NULL)      *y = box.y;
	if (width != NULL)  *width = box.width;
	if (height != NULL) *height = box.height;
	return TRUE;
}

/*
 * A `confine-pointer' rule matched a window late (gowl-client.c, on a
 * title change).  If that window already has the keyboard, it gets the
 * confinement now rather than on a focus change that is not coming.
 */
void
gowl_compositor_pointer_confine_reevaluate(GowlCompositor *self)
{
	GowlClient *c;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	c = keyboard_focused_client(self);
	if (c == NULL || c == self->confine_client
	    || (c->rule_flags & GOWL_CLIENT_RULE_CONFINE_POINTER) == 0
	    || c->id == self->confine_suppressed_id)
		return;
	if (pointer_confine_start(self, c, TRUE, "rule"))
		gowl_compositor_motionnotify(self, 0);
}

/*
 * The tablet's absolute warp, through the same gate as every other
 * pointer motion.  @nx/@ny are the device's normalised position and
 * may be NAN for "this axis did not change", which is how wlr_cursor
 * spells it -- the matching layout coordinate is then the cursor's own.
 */
void
gowl_compositor_warp_absolute_constrained(
	GowlCompositor          *self,
	struct wlr_input_device *device,
	gdouble                  nx,
	gdouble                  ny
){
	gdouble lx, ly;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_cursor == NULL)
		return;
	wlr_cursor_absolute_to_layout_coords(self->wlr_cursor, device,
		isnan(nx) ? 0.0 : nx, isnan(ny) ? 0.0 : ny, &lx, &ly);
	if (isnan(nx))
		lx = self->wlr_cursor->x;
	if (isnan(ny))
		ly = self->wlr_cursor->y;
	if (constraint_resolve_target(self, &lx, &ly))
		wlr_cursor_warp_closest(self->wlr_cursor, device, lx, ly);
}

/* Send a relative-motion event to whichever client is listening.  A
 * no-op when no client has asked for one, so this is safe in the hot
 * motion path.  Time is microseconds here, milliseconds everywhere
 * else in this file -- that asymmetry is the protocol's, not ours. */
static void
relative_pointer_send(GowlCompositor *self, guint32 time_msec,
                       gdouble dx, gdouble dy,
                       gdouble dx_unaccel, gdouble dy_unaccel)
{
	if (self->relative_pointer_mgr == NULL)
		return;

	wlr_relative_pointer_manager_v1_send_relative_motion(
		self->relative_pointer_mgr, self->wlr_seat,
		(guint64)time_msec * 1000, dx, dy, dx_unaccel, dy_unaccel);
}

/* Push a relative pointer-motion event to the InputCapture sink.  A no-op
 * unless a capture session is attached and active (the machine drops the
 * event itself), so this is safe to call from the hot motion path. */
static void
input_capture_emit_motion(GowlCompositor *self, guint32 time_msec,
                          gdouble dx, gdouble dy)
{
	GowlInputEvent ev;

	if (self->input_capture == NULL)
		return;

	memset(&ev, 0, sizeof ev);
	ev.type = GOWL_INPUT_EVENT_REL_MOTION;
	ev.time_msec = time_msec;
	ev.dx = dx;
	ev.dy = dy;
	gowl_input_capture_emit(self->input_capture, &ev);
}

static void compositor_handle_motion_relative(GowlCompositor          *self,
                                              struct wlr_input_device *device,
                                              gdouble                  dx,
                                              gdouble                  dy,
                                              gdouble                  udx,
                                              gdouble                  udy,
                                              guint32                  time_msec);

static void
on_cursor_motion(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_pointer_motion_event *event;

	self = wl_container_of(listener, self, cursor_motion);
	event = (struct wlr_pointer_motion_event *)data;

	/* Motion on a claimed pointer whose rule drives a virtual stick
	 * with it (FALSE at once when nothing is claimed). */
	if (gowl_input_remap_core_motion(self, &event->pointer->base,
	                                 event->delta_x, event->delta_y,
	                                 event->time_msec))
		return;

	compositor_handle_motion_relative(self, &event->pointer->base,
	                                  event->delta_x, event->delta_y,
	                                  event->unaccel_dx, event->unaccel_dy,
	                                  event->time_msec);
}

/*
 * The relative-motion decision: InputCapture barriers, the relative
 * stream, pointer constraints, focus.  Real motion and a stick remapped
 * to `pointer:' (gowl_compositor_remap_handle_motion) both end here.
 * @device is the physical pointer, or %NULL for remapped motion.
 */
static void
compositor_handle_motion_relative(
	GowlCompositor          *self,
	struct wlr_input_device *device,
	gdouble                  dx,
	gdouble                  dy,
	gdouble                  udx,
	gdouble                  udy,
	guint32                  time_msec
){
	gboolean was_active;

	gowl_compositor_note_input_activity(self);

	/* Record the RAW delta before wlr_cursor_move clamps the cursor to
	 * the layout; motionnotify tests prev + this delta against barriers so
	 * a push past a screen edge still registers as a crossing. */
	self->cap_motion_dx = dx;
	self->cap_motion_dy = dy;

	/* Was capture already active BEFORE this motion?  The motion that
	 * crosses the barrier activates capture *inside* motionnotify; that
	 * activating delta must not be streamed (see below). */
	was_active = (self->input_capture != NULL
	              && gowl_input_capture_is_active(self->input_capture));

	/* Relative motion goes out first and unconditionally: a locked
	 * client reads only this, so gating it on the cursor actually
	 * moving would leave it with no input at all. */
	relative_pointer_send(self, time_msec,
	                      dx, dy,
	                      udx, udy);

	/* A locked pointer does not move.  A confined one moves as far as
	 * the region allows, sliding along its edge.  Everything else moves
	 * normally. */
	{
		gdouble tx = self->wlr_cursor->x + dx;
		gdouble ty = self->wlr_cursor->y + dy;

		if (constraint_resolve_target(self, &tx, &ty))
			wlr_cursor_move(self->wlr_cursor, device,
			                tx - self->wlr_cursor->x,
			                ty - self->wlr_cursor->y);
	}
	gowl_compositor_motionnotify(self, time_msec);
	recording_note_motion(self, dx, dy);
	/* Stream the relative delta to deskflow's ei egress ONLY if capture
	 * was already active before this motion.  Never forward the motion
	 * that *activated* capture: deskflow handles the D-Bus Activated
	 * asynchronously -- it queues a primary-screen switch (leave()) and
	 * only then stops treating the pointer as on its own screen.  A
	 * captured motion that arrives before that switch is processed makes
	 * deskflow believe the pointer is still on-screen and immediately
	 * Release the capture, producing an infinite activate/release loop
	 * that never crosses.  Dropping the activating delta (as Mutter does)
	 * lets the switch settle, after which the frozen local cursor keeps
	 * re-crossings from happening and the next physical motion streams
	 * cleanly. */
	if (was_active)
		input_capture_emit_motion(self, time_msec,
		                          dx, dy);
}

static void
on_cursor_motion_abs(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_pointer_motion_absolute_event *event;
	gdouble lx, ly, rel_dx, rel_dy;
	gboolean was_active;

	self = wl_container_of(listener, self, cursor_motion_absolute);
	event = (struct wlr_pointer_motion_absolute_event *)data;

	/* Capture already active before this motion?  The activating motion
	 * must not be streamed (same async-switch race as on_cursor_motion). */
	was_active = (self->input_capture != NULL
	              && gowl_input_capture_is_active(self->input_capture));

	/*
	 * Where this event WANTS the cursor, in layout coordinates.  The
	 * shared handler sends the relative delta first, measured from the
	 * device's previous position rather than from a cursor a lock may
	 * be holding still, and then moves the cursor only where the
	 * active constraint allows -- a tablet or a VM's absolute mouse must
	 * not teleport the cursor out from under a client holding a lock.
	 */
	wlr_cursor_absolute_to_layout_coords(self->wlr_cursor,
		&event->pointer->base, event->x, event->y, &lx, &ly);
	compositor_handle_motion_absolute(self, &event->pointer->base, lx, ly,
	                                  event->time_msec, &rel_dx, &rel_dy);

	/* The raw delta for the barrier test, as on_cursor_motion records
	 * it: the motion the device asked for, which straddles an edge
	 * barrier where the clamped cursor cannot.  It is also what the
	 * capture egress and the recorder want -- how far the device moved,
	 * not how far a held cursor was let go. */
	self->cap_motion_dx = rel_dx;
	self->cap_motion_dy = rel_dy;
	if (was_active)
		input_capture_emit_motion(self, event->time_msec, rel_dx, rel_dy);
	gowl_compositor_motionnotify(self, event->time_msec);
	absolute_motion_note(self, lx, ly);
	recording_note_motion(self, rel_dx, rel_dy);
}

/*
 * seat_release_held_button:
 * @self: the compositor
 * @button: the button being released
 * @time_msec: the release's timestamp
 *
 * Hands a client the release of a press it was given, when the
 * compositor is about to consume that release itself.
 *
 * A window that starts its own move -- a GTK header bar, a Steam or
 * Electron title bar, anything calling xdg_toplevel.move or
 * _NET_WM_MOVERESIZE -- gets the PRESS first; the grab only begins
 * when the client asks for it.  Ending the grab then returned before
 * the release was forwarded (a dwl inheritance), so the seat went on
 * counting the button as held.  wlroots forwards only the first press
 * and the last release of a button, so every later click on that
 * window was dropped as a repeat of one already down, and an X11
 * client kept the implicit grab of a press that never ended.  The
 * window looked moved and answered no clicks there.
 *
 * Only a button the seat actually holds is released: a Super+drag's
 * press never reached a client, and a release it never saw pressed
 * would be noise.
 */
static void
seat_release_held_button(
	GowlCompositor *self,
	guint32         button,
	guint32         time_msec
){
	gsize i;

	for (i = 0; i < self->wlr_seat->pointer_state.button_count; i++) {
		if (self->wlr_seat->pointer_state.buttons[i].button != button)
			continue;
		wlr_seat_pointer_notify_button(self->wlr_seat, time_msec,
		                               button,
		                               WL_POINTER_BUTTON_STATE_RELEASED);
		return;
	}
}

/*
 * seat_send_unheld_release:
 * @self: the compositor
 * @button: a button the compositor saw pressed and now released
 * @time_msec: the release's timestamp
 *
 * Forwards a release the ordinary way, unless the seat has forgotten
 * the press.  wlroots keeps the set of buttons a press went to per
 * focused surface: when the pointer focus enters a different surface
 * the set is emptied, and a later release of a button not in it is
 * dropped without reaching anyone.  That is right for a pointer that
 * wandered to another window, but under a client's popup grab it is
 * how a menu works: press on the menu button, the menu opens, drag
 * onto an item, let go -- the release belongs to the item under the
 * pointer, as it does on X11 and in mutter.  So while a grab other than
 * the default one holds the seat (an xdg_popup grab), the release is
 * sent to the focused surface directly.  Without a grab it is left to
 * wlroots, which drops it as before.
 */
static void
seat_send_unheld_release(
	GowlCompositor *self,
	guint32         button,
	guint32         time_msec
){
	struct wlr_seat_pointer_state *ps = &self->wlr_seat->pointer_state;
	gsize i;

	for (i = 0; i < ps->button_count; i++)
		if (ps->buttons[i].button == button)
			break;
	if (i < ps->button_count || ps->grab == ps->default_grab
	    || ps->focused_surface == NULL || self->wlr_seat->drag != NULL) {
		wlr_seat_pointer_notify_button(self->wlr_seat, time_msec,
		                               button,
		                               WL_POINTER_BUTTON_STATE_RELEASED);
		return;
	}
	wlr_seat_pointer_send_button(self->wlr_seat, time_msec, button,
	                             WL_POINTER_BUTTON_STATE_RELEASED);
	wlr_seat_pointer_send_frame(self->wlr_seat);
}

/*
 * seat_release_all_held_buttons:
 * @self: the compositor
 * @time_msec: the timestamp to release them with (0 for now)
 *
 * Hands the focused client the release of every press the seat still
 * holds for it.  The end of a grab, where every button is up: the
 * release that ends a move need not be the button that started it --
 * press left on a title bar, press right, let go of left, then right --
 * and the window holding left's press must still see left come up.
 * Bounded, because a button two devices pressed comes up twice.
 */
static void
seat_release_all_held_buttons(
	GowlCompositor *self,
	guint32         time_msec
){
	gint guard;

	if (time_msec == 0) {
		struct timespec now;

		clock_gettime(CLOCK_MONOTONIC, &now);
		time_msec = (guint32)(now.tv_sec * 1000
		                      + now.tv_nsec / 1000000);
	}
	for (guard = 0;
	     guard < 32 && self->wlr_seat->pointer_state.button_count > 0;
	     guard++)
		wlr_seat_pointer_notify_button(
			self->wlr_seat, time_msec,
			self->wlr_seat->pointer_state.buttons[0].button,
			WL_POINTER_BUTTON_STATE_RELEASED);
}

/*
 * held_button_add / held_button_remove:
 *
 * The compositor's own record of which buttons are down (see
 * held_buttons in gowl-core-private.h).  A release of a button never
 * seen pressed -- its press went to another machine through
 * InputCapture -- is not in the list and changes nothing.
 */
static void
held_button_add(
	GowlCompositor *self,
	guint32         button
){
	guint i;

	for (i = 0; i < self->held_count; i++)
		if (self->held_buttons[i] == button)
			return;
	if (self->held_count < G_N_ELEMENTS(self->held_buttons))
		self->held_buttons[self->held_count++] = button;
}

static gboolean
held_button_remove(
	GowlCompositor *self,
	guint32         button
){
	guint i;

	for (i = 0; i < self->held_count; i++) {
		if (self->held_buttons[i] != button)
			continue;
		self->held_buttons[i] =
			self->held_buttons[--self->held_count];
		return TRUE;
	}
	return FALSE;
}

/*
 * pointer_note_press_origin:
 * @self: the compositor
 *
 * Where the surface that is about to take the first press is, in layout
 * coordinates, for pointer_implicit_grab().  Measured from the hit test
 * when it agrees with the seat (it does, unless something under the
 * cursor changed since the last motion), else from the seat's own idea
 * of where in the surface the pointer is.
 */
static void
pointer_note_press_origin(GowlCompositor *self)
{
	struct wlr_surface *surface = NULL;
	gdouble nx = 0, ny = 0;

	xytonode(self, self->wlr_cursor->x, self->wlr_cursor->y,
	         &surface, NULL, &nx, &ny);
	if (surface == NULL
	    || surface != self->wlr_seat->pointer_state.focused_surface) {
		nx = self->wlr_seat->pointer_state.sx;
		ny = self->wlr_seat->pointer_state.sy;
	}
	self->press_origin_x = self->wlr_cursor->x - nx;
	self->press_origin_y = self->wlr_cursor->y - ny;
}

/*
 * end_interactive:
 * @self: the compositor
 * @time_msec: the release's timestamp (0 for now)
 *
 * Ends a move or resize grab: the last size goes out whatever the
 * pacing held back, the window lands on the monitor under the cursor,
 * the client is handed back the release of any press it was given (see
 * seat_release_held_button()), and whatever is under the cursor now is
 * entered.  Called by the last button coming up, and by the lock, which
 * must not leave a window following the pointer behind it.  A no-op
 * when no grab is running.
 */
static void
end_interactive(
	GowlCompositor *self,
	guint32         time_msec
){
	gboolean    was_resize;
	gint        mode;
	GowlClient *ended = NULL;

	if (self->cursor_mode != GOWL_CURSOR_MODE_MOVE
	    && self->cursor_mode != GOWL_CURSOR_MODE_RESIZE)
		return;
	mode = self->cursor_mode;
	was_resize = self->cursor_mode == GOWL_CURSOR_MODE_RESIZE;
	self->grab_tool = NULL;

	/* Where the pointer let go is where the window ends,
	 * whatever the pacing was still holding back. */
	if (was_resize)
		resize_flush(self, TRUE);
	self->resize_has_pending = FALSE;

	wlr_cursor_set_xcursor(self->wlr_cursor,
	                       self->xcursor_mgr, "default");
	self->cursor_mode = GOWL_CURSOR_MODE_NORMAL;

	/* Drop the window on its new monitor */
	if (self->grabbed_client != NULL) {
		GowlMonitor *m;
		GowlClient  *gc = self->grabbed_client;

		m = xytomon(self, self->wlr_cursor->x,
		            self->wlr_cursor->y);
		self->selmon = m;
		setmon(self, gc, m, 0);
		gowl_effects_client_event(self, gc, GOWL_SCENE_EFFECT_RELEASE,
		                       &self->grab_geobox, FALSE);
		self->grabbed_client = NULL;
		/* While the resize ran, every frame was reported
		 * unsettled, so decorations stretched what they had
		 * rather than redrawing at each motion event (a
		 * window-sized redraw per event is a laggy resize).
		 * Now that it has ended, draw the frame once more,
		 * settled, at the size it came to. */
		if (was_resize && gc->scene != NULL
		    && gc->frame.width > 0 && gc->frame.height > 0)
			gowl_compositor_apply_frame_geometry(self, gc,
				gc->frame.width, gc->frame.height);
		ended = gc;
	}
	/* Said once the window is where it landed, and before anything
	 * else under the cursor is entered: a module deciding what the
	 * drop means (floatdesk's edge snap) sees the drop, not what
	 * followed it. */
	if (ended != NULL)
		g_object_ref(ended);
	g_signal_emit_by_name(self, "interactive-ended", ended, mode,
	                      self->wlr_cursor->x, self->wlr_cursor->y,
	                      FALSE);
	if (ended != NULL)
		g_object_unref(ended);
	/* The press of a move the window started itself was
	 * the window's; so is its release.  Then re-enter
	 * whatever is under the cursor now: the grab sent no
	 * motion, so the window still holds the pointer at
	 * the place the drag began, not the one it ended. */
	seat_release_all_held_buttons(self, time_msec);
	gowl_compositor_motionnotify(self, 0);
}

/**
 * gowl_compositor_end_tool_grab:
 * @self: the compositor
 * @tool: a pen (#GowlTabletTool) whose stroke is over
 * @time_msec: when (0 for now)
 *
 * Ends the move or resize @tool's stroke started, the way the last
 * mouse button ends one: called by the tip coming up, the pen leaving
 * proximity mid-stroke, and the tool going away.  A no-op for any
 * other grab, or none.
 */
void
gowl_compositor_end_tool_grab(
	GowlCompositor *self,
	gpointer        tool,
	guint32         time_msec
){
	if (self == NULL || tool == NULL || self->grab_tool != tool)
		return;
	if (self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	    || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE)
		end_interactive(self, time_msec);
	self->grab_tool = NULL;
}

/*
 * Act on a gowl_cursor_set_mode(NORMAL) made from any thread (it only
 * sets cursor_abandon_request): end a move or resize where the window
 * is.  Runs at the head of every pointer motion and button, on the
 * compositor's thread, so the drag never advances past the request.
 */
void
gowl_compositor_service_cursor_request(GowlCompositor *self)
{
	if (!g_atomic_int_compare_and_exchange(&self->cursor_abandon_request,
	                                       1, 0))
		return;
	if (self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	    || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE)
		gowl_compositor_abandon_interactive(self, self->grabbed_client);
}

/**
 * gowl_compositor_abandon_interactive:
 * @self: the compositor
 * @c: a window that is going out of reach mid-drag
 *
 * Drops a move or resize of @c without ending it -- no placement, no
 * release effect, no final size -- for a window that is unmapping,
 * being destroyed, minimized, staged or adopted as an overlay, where
 * end_interactive() would put the window on a monitor it is leaving.
 * The mode goes back to NORMAL and the cursor to the default; the
 * buttons still down come up through the ordinary path, to whatever is
 * under the pointer then.  ::interactive-ended is emitted with
 * @cancelled %TRUE while @c is still alive, so a module that tracks the
 * drag lets go of it.  A no-op when @c is not the grabbed window.
 */
void
gowl_compositor_abandon_interactive(
	GowlCompositor *self,
	GowlClient     *c
){
	gint mode;

	if (self == NULL || c == NULL || c != self->grabbed_client)
		return;
	mode = self->cursor_mode;
	self->grabbed_client = NULL;
	self->grab_tool = NULL;
	self->resize_has_pending = FALSE;
	if (mode != GOWL_CURSOR_MODE_MOVE && mode != GOWL_CURSOR_MODE_RESIZE)
		return;
	self->cursor_mode = GOWL_CURSOR_MODE_NORMAL;
	if (self->wlr_cursor != NULL && self->xcursor_mgr != NULL)
		wlr_cursor_set_xcursor(self->wlr_cursor, self->xcursor_mgr,
		                       "default");
	g_object_ref(c);
	g_signal_emit_by_name(self, "interactive-ended", c, mode,
	                      self->wlr_cursor != NULL ? self->wlr_cursor->x : 0.0,
	                      self->wlr_cursor != NULL ? self->wlr_cursor->y : 0.0,
	                      TRUE);
	g_object_unref(c);
}

/*
 * The whole pointer-button decision, shared by the real pointer and by
 * injected input.
 *
 * @synthetic marks a click that did not come from a physical pointer --
 * a software KVM driving this machine, or
 * gowl_compositor_inject_button().  It reaches every decision a real
 * click does, because a remote mouse that cannot press the bar is not a
 * mouse, it is a pointer that only applications can see.  Two things are
 * skipped for it:
 *
 *   - the recorder tap, so gowl never records its own injections;
 *   - the InputCapture diversion, which would send a click we were just
 *     handed straight back out to whoever sent it.
 *
 * The cursor position needs no special handling: injected motion goes
 * through gowl_compositor_motionnotify() and moves the real cursor, so
 * by the time a button arrives the hit tests below are already looking
 * in the right place.
 */
static void
compositor_handle_button(
	GowlCompositor *self,
	guint32         button,
	guint32         state,
	guint32         time_msec,
	gboolean        synthetic
){
	GowlClient *c;
	gboolean    grab_ended;
	gboolean    was_held;

	gowl_compositor_service_cursor_request(self);
	gowl_compositor_note_input_activity(self);
	/* ::button: a physical button, outside the lock screen only (see
	 * ::motion in motionnotify). */
	if (self->cursor_obj != NULL && !self->locked && !synthetic)
		gowl_cursor_emit_button(self->cursor_obj, button, state);

	if (self->input_recorder != NULL && !synthetic) {
		GowlRecordedEvent    rec;
		struct wlr_keyboard *rkbd;

		memset(&rec, 0, sizeof rec);
		rec.type   = GOWL_RECORDED_EVENT_POINTER_BUTTON;
		rec.button = button;
		rec.state  = (state == WL_POINTER_BUTTON_STATE_PRESSED)
		             ? 1 : 0;
		if (self->wlr_cursor != NULL) {
			rec.x = self->wlr_cursor->x;
			rec.y = self->wlr_cursor->y;
		}
		rkbd = wlr_seat_get_keyboard(self->wlr_seat);
		rec.mods = rkbd != NULL ? wlr_keyboard_get_modifiers(rkbd) : 0;
		recording_note(self, &rec);
	}

	/* A button that comes up is not down any more, wherever the
	 * release goes.  Ahead of the diversion below: a press made here
	 * whose release went to the other machine would otherwise stay on
	 * the list for good, and the next move or resize -- which ends
	 * only when the list is empty -- would never end. */
	was_held = state == WL_POINTER_BUTTON_STATE_RELEASED
	           && held_button_remove(self, button);

	/* InputCapture: while active, divert the button to the sink and do
	 * not forward it to any client (and skip the focus/grab logic).
	 * Never for an injected click: that would hand a click we were just
	 * given straight back to whoever sent it. */
	if (!synthetic && self->input_capture != NULL
	    && gowl_input_capture_is_active(self->input_capture)) {
		GowlInputEvent ev;

		memset(&ev, 0, sizeof ev);
		ev.type = GOWL_INPUT_EVENT_BUTTON;
		ev.time_msec = time_msec;
		ev.button = button;
		ev.state = (state == WL_POINTER_BUTTON_STATE_PRESSED)
		           ? 1 : 0;
		gowl_input_capture_emit(self->input_capture, &ev);
		return;
	}

	/* Which buttons are down, for the grabs below: they end with the
	 * last one, not with whichever comes up first.  (A release was
	 * already taken off the list above, before the InputCapture
	 * diversion.) */
	if (state == WL_POINTER_BUTTON_STATE_PRESSED)
		held_button_add(self, button);

	/*
	 * A move or resize owns the pointer until every button is up.  A
	 * second button pressed in the middle used to set PRESSED over the
	 * top of it, which abandoned the grab without ending it: no monitor
	 * for the window, no release effect, no last size, the grabbing
	 * cursor left up and grabbed_client left pointing at the window.
	 * Now the extra press is the grab's and goes nowhere, and the grab
	 * ends -- all of it -- when the last button comes up.  Ahead of the
	 * modules and the bar, which used to be able to take the release
	 * that should have ended it (a window dragged onto the bar and let
	 * go there stayed grabbed).
	 */
	if (self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	    || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE) {
		/* The modules still hear every button of the drag, the
		 * last release included, while the mode is still MOVE or
		 * RESIZE -- a hotkey or an observer counting buttons would
		 * otherwise miss them, and so did floatdesk's drop, which
		 * ran from the release.  Only as a courtesy: what they
		 * answer does not change the grab, which is the
		 * compositor's.  A module that needs to know how the drag
		 * ended listens to ::interactive-ended. */
		if (self->module_mgr != NULL && !self->locked) {
			struct wlr_keyboard *gkbd;

			gkbd = wlr_seat_get_keyboard(self->wlr_seat);
			(void)gowl_module_manager_dispatch_button(
				self->module_mgr, button,
				state == WL_POINTER_BUTTON_STATE_PRESSED ? 1 : 0,
				gkbd != NULL ? wlr_keyboard_get_modifiers(gkbd)
				             : 0);
		}
		if (state == WL_POINTER_BUTTON_STATE_RELEASED
		    && self->held_count == 0)
			end_interactive(self, time_msec);
		return;
	}

	/* The implicit grab ends with the last button too. */
	grab_ended = state == WL_POINTER_BUTTON_STATE_RELEASED
	             && self->held_count == 0
	             && self->cursor_mode == GOWL_CURSOR_MODE_PRESSED;
	if (grab_ended)
		self->cursor_mode = GOWL_CURSOR_MODE_NORMAL;

	/*
	 * Modules first, for the same reason as motion above: a module
	 * running an interactive gesture must see the click that ends it
	 * before the bar or a client does.  gowl_module_manager_dispatch_button
	 * existed with no callers, which is half of why the screenshot
	 * selection could never be completed.
	 */
	if (self->module_mgr != NULL && !self->locked) {
		struct wlr_keyboard *mkbd;
		guint                mmods;

		mkbd = wlr_seat_get_keyboard(self->wlr_seat);
		mmods = mkbd != NULL ? wlr_keyboard_get_modifiers(mkbd) : 0;
		if (gowl_module_manager_dispatch_button(self->module_mgr,
		                                        button, state == WL_POINTER_BUTTON_STATE_PRESSED ? 1 : 0,
		                                        mmods)) {
			/* A release the module took -- the menu closing
			 * on a click, a screenshot selection ending -- may
			 * still end a press a window was given; the seat
			 * would otherwise hold that button for good, and
			 * drop every later click on it as a repeat. */
			if (state == WL_POINTER_BUTTON_STATE_RELEASED)
				seat_release_held_button(self, button,
				                         time_msec);
			return;
		}
	}

	switch (state) {
	case WL_POINTER_BUTTON_STATE_PRESSED: {
		struct wlr_keyboard *kbd;
		uint32_t             kmods;

		self->cursor_mode = GOWL_CURSOR_MODE_PRESSED;

		if (self->locked)
			break;

		/* Bar clicks.  The bar owns two kinds of pixel: tag boxes,
		 * which the compositor acts on directly, and everything a
		 * bar provider draws itself -- widgets and dropdowns --
		 * which only the provider can hit-test.  Both are consumed
		 * here so neither reaches a client. */
		{
			GowlMonitor *bm;

			bm = xytomon(self, self->wlr_cursor->x,
			             self->wlr_cursor->y);
			if (bm != NULL && self->module_mgr != NULL) {
				gint lx, ly, gx, gy, gw, gh;
				struct wlr_keyboard *bkbd;
				guint bmods;

				gowl_monitor_get_geometry(bm, &gx, &gy,
				                          &gw, &gh);
				lx = (gint)(self->wlr_cursor->x - gx);
				ly = (gint)(self->wlr_cursor->y - gy);
				bkbd = wlr_seat_get_keyboard(self->wlr_seat);
				bmods = bkbd != NULL
					? wlr_keyboard_get_modifiers(bkbd) : 0;

				if (gowl_module_manager_bar_button(
					    self->module_mgr, bm, lx, ly,
					    button, TRUE, bmods)) {
					self->selmon = bm;
					return;
				}
			}
		}

		/* Tag-bar clicks: a left/right click on a bar tag box
		 * views (left) or toggles (right) that tag on the monitor
		 * under the cursor, then focuses that monitor.  Consumed
		 * here so it is not treated as a client interaction. */
		if (button == BTN_LEFT || button == BTN_RIGHT) {
			GowlMonitor *bm;

			bm = xytomon(self, self->wlr_cursor->x,
			             self->wlr_cursor->y);
			if (bm != NULL && self->module_mgr != NULL) {
				gint lx, ly, gx, gy, gw, gh, tag;

				gowl_monitor_get_geometry(bm, &gx, &gy,
				                          &gw, &gh);
				lx = (gint)(self->wlr_cursor->x - gx);
				ly = (gint)(self->wlr_cursor->y - gy);
				tag = gowl_module_manager_bar_tag_at(
					self->module_mgr, bm, lx, ly);
				if (tag >= 0) {
					guint32 mask = (guint32)1u << tag;

					self->selmon = bm;
					if (button == BTN_RIGHT)
						gowl_monitor_toggle_tag(bm, mask);
					else
						gowl_monitor_set_tags(bm, mask);
					gowl_compositor_focus_client(self,
						focustop(self, bm), TRUE);
					gowl_compositor_arrange(self, bm);
					return;
				}
			}
		}

		/* Focus client under cursor on click.
		 * Embedded clients receive pointer events but do not
		 * steal keyboard focus — Emacs keybinds take priority.
		 */
		{
			struct wlr_surface *under = NULL;

			xytonode(self, self->wlr_cursor->x,
			         self->wlr_cursor->y, &under, &c, NULL, NULL);
			if (c != NULL && !gowl_client_get_embedded(c))
				gowl_compositor_focus_client(self, c, TRUE);
			else if (c == NULL && under != NULL)
				layer_focus_on_click(self, under);
		}

		/* Pointer binds (the `mousebinds:' section).  The shipped
		 * two are Super+Button1 move-window and Super+Button3
		 * resize-window, the grabs that used to be wired here; any
		 * action can be bound.  An embedded client is the
		 * embedder's to move. */
		if (c != NULL && gowl_client_get_embedded(c))
			break;
		kbd = wlr_seat_get_keyboard(self->wlr_seat);
		kmods = kbd != NULL ? wlr_keyboard_get_modifiers(kbd) : 0;
		if (dispatch_mousebind(self, kmods, button))
			return;
		break;
	}

	case WL_POINTER_BUTTON_STATE_RELEASED:
		/* CMACS: the bar sees the release too.  A slider drag
		 * inside a bar panel is started on the press and has to be
		 * ended somewhere, and the release is the only event that
		 * says so. */
		if (!self->locked && self->module_mgr != NULL) {
			GowlMonitor *bm;

			bm = xytomon(self, self->wlr_cursor->x,
			             self->wlr_cursor->y);
			if (bm != NULL) {
				gint gx, gy, gw, gh;

				gowl_monitor_get_geometry(bm, &gx, &gy,
				                          &gw, &gh);
				if (gowl_module_manager_bar_button(
					    self->module_mgr, bm,
					    (gint)(self->wlr_cursor->x - gx),
					    (gint)(self->wlr_cursor->y - gy),
					    button, FALSE, 0)) {
					/* A press a window took and
					 * the bar's release must still
					 * end in that window. */
					seat_release_held_button(self,
						button, time_msec);
					return;
				}
			}
		}
		break;
	}

	/* The first press into a surface is the one the implicit grab
	 * holds it by. */
	if (state == WL_POINTER_BUTTON_STATE_PRESSED
	    && self->wlr_seat->pointer_state.button_count == 0)
		pointer_note_press_origin(self);

	/* Forward button event to the focused client */
	if (state == WL_POINTER_BUTTON_STATE_RELEASED && was_held)
		seat_send_unheld_release(self, button, time_msec);
	else
		wlr_seat_pointer_notify_button(self->wlr_seat,
		                               time_msec,
		                               button,
		                               state);

	/* Input observers hear clicks that reached a window's main
	 * surface.  A popup or subsurface is not reported: its
	 * coordinates mean nothing in another window, and a menu in one
	 * window has no counterpart to click in the others. */
	if (self->module_mgr != NULL
	    && gowl_module_manager_has_input_observers(self->module_mgr)) {
		struct wlr_surface *focused;
		struct wlr_keyboard *okbd;
		GowlClient *oc = NULL;

		focused = self->wlr_seat->pointer_state.focused_surface;
		xytonode(self, self->wlr_cursor->x, self->wlr_cursor->y,
		         NULL, &oc, NULL, NULL);
		if (oc != NULL && focused != NULL
		    && focused == gowl_client_get_wlr_surface(oc)) {
			GowlInputObserverButton ob;

			memset(&ob, 0, sizeof ob);
			okbd = wlr_seat_get_keyboard(self->wlr_seat);
			ob.client    = oc;
			ob.button    = button;
			ob.pressed   = state == WL_POINTER_BUTTON_STATE_PRESSED;
			ob.sx        = self->wlr_seat->pointer_state.sx;
			ob.sy        = self->wlr_seat->pointer_state.sy;
			ob.width     = focused->current.width;
			ob.height    = focused->current.height;
			ob.modifiers = okbd != NULL
				? GOWL_CLEANMASK(wlr_keyboard_get_modifiers(okbd))
				: 0;
			ob.synthetic = synthetic;
			ob.time_msec = time_msec;
			gowl_module_manager_button_forwarded(self->module_mgr,
			                                     &ob);
		}
	}

	/* A drag that ended over another window: the grab kept the
	 * pointer in the window the press went to, so enter the one under
	 * the cursor now rather than waiting for the next motion. */
	if (grab_ended) {
		struct wlr_surface *under = NULL;

		xytonode(self, self->wlr_cursor->x, self->wlr_cursor->y,
		         &under, NULL, NULL, NULL);
		if (under != self->wlr_seat->pointer_state.focused_surface)
			gowl_compositor_motionnotify(self, 0);
	}
}
/* See gowl-core-private.h. */
void
gowl_compositor_handle_pointer_button(
	GowlCompositor *self,
	guint32         button,
	guint32         state,
	guint32         time_msec
){
	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	if (self->wlr_seat == NULL)
		return;
	compositor_handle_button(self, button, state, time_msec, FALSE);
}

/**
 * on_cursor_button:
 *
 * Called on a real pointer button.  The decision itself lives in
 * compositor_handle_button(), which injected input goes through too.
 * Ported from dwl's buttonpress().
 */
static void
on_cursor_button(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_pointer_button_event *event;

	self = wl_container_of(listener, self, cursor_button);
	event = (struct wlr_pointer_button_event *)data;

	/* A button on a pointer an input remapper claimed is the
	 * remapper's to decide (FALSE at once when nothing is claimed). */
	if (gowl_input_remap_core_button(self, &event->pointer->base,
	                                 event->button, event->state,
	                                 event->time_msec))
		return;

	/* Which device holds what, for the release an unplugged mouse
	 * never sends (gowl-input-config.c). */
	gowl_input_config_note_button(self, &event->pointer->base,
	                              event->button,
	                              event->state
	                              == WL_POINTER_BUTTON_STATE_PRESSED);
	compositor_handle_button(self, event->button, event->state,
	                         event->time_msec, FALSE);
}

static void compositor_handle_axis(GowlCompositor                *self,
                                   struct wlr_pointer_axis_event *event);

static void
on_cursor_axis(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_pointer_axis_event *event;

	self = wl_container_of(listener, self, cursor_axis);
	event = (struct wlr_pointer_axis_event *)data;

	/* A wheel notch on a claimed pointer, remapped (FALSE at once when
	 * nothing is claimed). */
	if (gowl_input_remap_core_axis(self, event))
		return;

	compositor_handle_axis(self, event);
}

/*
 * The scroll decision: recorder, InputCapture, mousebinds, the bar,
 * module handlers, then the focused client.  A real wheel and a stick
 * remapped to scroll (gowl_compositor_remap_handle_axis) both end here;
 * nothing below reads event->pointer.
 */
static void
compositor_handle_axis(
	GowlCompositor                *self,
	struct wlr_pointer_axis_event *event
){
	gowl_compositor_note_input_activity(self);
	/* ::axis: injected scroll never comes this way; not while locked. */
	if (self->cursor_obj != NULL && !self->locked)
		gowl_cursor_emit_axis(self->cursor_obj,
		                      (guint)event->orientation, event->delta);

	if (self->input_recorder != NULL) {
		GowlRecordedEvent rec;

		memset(&rec, 0, sizeof rec);
		rec.type     = GOWL_RECORDED_EVENT_POINTER_AXIS;
		rec.axis     = (event->orientation
		                == WL_POINTER_AXIS_HORIZONTAL_SCROLL) ? 1 : 0;
		rec.value    = event->delta;
		rec.discrete = event->delta_discrete;
		if (self->wlr_cursor != NULL) {
			rec.x = self->wlr_cursor->x;
			rec.y = self->wlr_cursor->y;
		}
		recording_note(self, &rec);
	}

	/* InputCapture: while active, divert scroll to the sink instead of
	 * forwarding it to a client.  axis 0 == vertical, 1 == horizontal. */
	if (self->input_capture != NULL
	    && gowl_input_capture_is_active(self->input_capture)) {
		GowlInputEvent ev;

		memset(&ev, 0, sizeof ev);
		ev.type = GOWL_INPUT_EVENT_AXIS;
		ev.time_msec = event->time_msec;
		ev.axis = (event->orientation
		           == WL_POINTER_AXIS_HORIZONTAL_SCROLL) ? 1 : 0;
		ev.value = event->delta;
		ev.discrete = event->delta_discrete;
		gowl_input_capture_emit(self->input_capture, &ev);
		return;
	}

	/*
	 * Modules see the scroll before the client does, which is how a
	 * magnifier binds Super+wheel without the application also scrolling.
	 * A claimed scroll is one the client never receives, so a handler
	 * that claims without a modifier held would break the wheel
	 * everywhere -- see GowlMouseHandlerInterface.
	 */
	{
		struct wlr_keyboard *kbd = wlr_seat_get_keyboard(self->wlr_seat);
		guint32 kmods = kbd != NULL ? wlr_keyboard_get_modifiers(kbd) : 0;

		/* A wheel step bound in `mousebinds:' (Super+WheelUp, say)
		 * is the compositor's; the client never sees it. */
		if (event->delta != 0 || event->delta_discrete != 0) {
			guint wheel;

			if (event->orientation == WL_POINTER_AXIS_HORIZONTAL_SCROLL)
				wheel = (event->delta < 0 || event->delta_discrete < 0)
				        ? GOWL_BUTTON_WHEEL_LEFT : GOWL_BUTTON_WHEEL_RIGHT;
			else
				wheel = (event->delta < 0 || event->delta_discrete < 0)
				        ? GOWL_BUTTON_WHEEL_UP : GOWL_BUTTON_WHEEL_DOWN;
			if (dispatch_mousebind(self, kmods, wheel))
				return;
		}

		/* CMACS: a scroll over the bar or an open bar dropdown is
		 * the bar's -- that is how the volume widget takes the
		 * wheel, and how a long panel scrolls.  Position-gated, so
		 * it cannot claim the wheel anywhere else. */
		if (self->module_mgr != NULL && !self->locked) {
			GowlMonitor *bm;

			bm = xytomon(self, self->wlr_cursor->x,
			             self->wlr_cursor->y);
			if (bm != NULL) {
				gint gx, gy, gw, gh;

				gowl_monitor_get_geometry(bm, &gx, &gy,
				                          &gw, &gh);
				if (gowl_module_manager_bar_axis(
					    self->module_mgr, bm,
					    (gint)(self->wlr_cursor->x - gx),
					    (gint)(self->wlr_cursor->y - gy),
					    event->delta,
					    event->delta_discrete, kmods))
					return;
			}
		}

		/* Not while locked, like the button and the bar above: a
		 * wheel hotkey (the hotkey module binds the wheel) is a
		 * desktop action, and the lock is in front of the desktop. */
		if (self->module_mgr != NULL && !self->locked
		    && gowl_module_manager_dispatch_axis(
				self->module_mgr,
				event->orientation
					== WL_POINTER_AXIS_HORIZONTAL_SCROLL ? 1 : 0,
				event->delta, event->delta_discrete, kmods))
			return;
	}

	/* Forward scroll event to the focused client */
	wlr_seat_pointer_notify_axis(self->wlr_seat,
	                             event->time_msec,
	                             event->orientation,
	                             event->delta,
	                             event->delta_discrete,
	                             event->source,
	                             event->relative_direction);
}

/*
 * The motion decision for a per-device remap (a stick mapped to
 * `pointer:', or the part of a claimed mouse's motion no rule took):
 * real motion -- constraints, the relative stream, InputCapture -- with
 * no device to map it through, then framed, since it has no wlr_cursor
 * frame of its own.
 */
void
gowl_compositor_remap_handle_motion(
	GowlCompositor *self,
	gdouble         dx,
	gdouble         dy,
	guint32         time_msec
){
	if (self->wlr_cursor == NULL)
		return;
	compositor_handle_motion_relative(self, NULL, dx, dy, dx, dy, time_msec);
	gowl_compositor_inject_frame(self);
}

/*
 * The scroll decision for a per-device remap (a stick mapped to
 * `scroll:'): one wheel notch as a real wheel sends it, value120 and
 * all, through compositor_handle_axis(), then framed -- it has no
 * wlr_cursor frame of its own.
 */
void
gowl_compositor_remap_handle_axis(
	GowlCompositor *self,
	gboolean        horizontal,
	gdouble         delta,
	gint32          value120,
	guint32         time_msec
){
	struct wlr_pointer_axis_event ev;

	if (self->wlr_seat == NULL)
		return;
	memset(&ev, 0, sizeof ev);
	ev.time_msec = time_msec;
	ev.source = WL_POINTER_AXIS_SOURCE_WHEEL;
	ev.orientation = horizontal ? WL_POINTER_AXIS_HORIZONTAL_SCROLL
	                            : WL_POINTER_AXIS_VERTICAL_SCROLL;
	ev.relative_direction = WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL;
	ev.delta = delta;
	ev.delta_discrete = value120;
	compositor_handle_axis(self, &ev);
	gowl_compositor_inject_frame(self);
}

static void
on_cursor_frame(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;

	self = wl_container_of(listener, self, cursor_frame);
	(void)data;

	wlr_seat_pointer_notify_frame(self->wlr_seat);
}

/* -----------------------------------------------------------
 * Seat callbacks
 * ----------------------------------------------------------- */

static void
on_request_cursor(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_seat_pointer_request_set_cursor_event *event;

	self = wl_container_of(listener, self, request_cursor);
	event = (struct wlr_seat_pointer_request_set_cursor_event *)data;

	/* A move or resize owns the cursor image: the window that started
	 * a client-side drag keeps pointer focus through it (the grab sends
	 * no motion), and its own cursor updates replaced `grabbing' or
	 * `se-resize' mid-drag.  dwl refuses them outside its normal and
	 * pressed modes for the same reason. */
	if (self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	    || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE)
		return;

	/* Only honour cursor changes from the focused client */
	if (self->wlr_seat->pointer_state.focused_client == event->seat_client)
		wlr_cursor_set_surface(self->wlr_cursor,
		                       event->surface,
		                       event->hotspot_x,
		                       event->hotspot_y);
}

/*
 * cursor-shape-v1: a client naming a cursor instead of drawing one.
 *
 * gowl created the manager -- advertising the protocol -- and then
 * listened to nothing, so every request was dropped on the floor.  The
 * cursor simply kept whatever it had, which for a client that had
 * previously hidden it meant it stayed hidden.  Only newer toolkits use
 * this path (GTK4, Firefox); GTK3 and Chromium still attach a cursor
 * surface and went through on_request_cursor, which is why the cursor
 * misbehaved in one application and nowhere else.
 */
static void
on_request_set_shape(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *event;
	const char *name;

	self = wl_container_of(listener, self, request_set_shape);
	event = (struct wlr_cursor_shape_manager_v1_request_set_shape_event *)
		data;

	/* A move or resize owns the cursor image (see on_request_cursor). */
	if (self->cursor_mode == GOWL_CURSOR_MODE_MOVE
	    || self->cursor_mode == GOWL_CURSOR_MODE_RESIZE)
		return;

	if (event->device_type
	    == WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_TABLET_TOOL) {
		/* A pen's shape: honoured from the client the pen is over.
		 * These used to be dropped, so a pen over a GTK4 canvas
		 * showed whatever the mouse had last left. */
		if (event->seat_client == NULL
		    || !gowl_tablet_tool_owns_cursor(event->tablet_tool,
		                                     event->seat_client->client))
			return;
	} else if (self->wlr_seat->pointer_state.focused_client
	           != event->seat_client) {
		/* Same rule as wl_pointer.set_cursor: only the client the
		 * pointer is actually over may change it. */
		return;
	}

	name = wlr_cursor_shape_v1_name(event->shape);
	if (name != NULL)
		wlr_cursor_set_xcursor(self->wlr_cursor, self->xcursor_mgr,
		                       name);
}

static void
on_request_set_sel(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_seat_request_set_selection_event *event;

	self = wl_container_of(listener, self, request_set_sel);
	event = (struct wlr_seat_request_set_selection_event *)data;

	wlr_seat_set_selection(self->wlr_seat,
	                       event->source, event->serial);

	/* Notify GObject layer that clipboard changed.  A request to
	   clear it is announced by on_seat_set_sel(), which sees every
	   clear, so it is not said twice. */
	if (self->seat != NULL && event->source != NULL)
		gowl_seat_emit_clipboard_changed(self->seat);
}

static void
on_request_set_psel(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_seat_request_set_primary_selection_event *event;

	self = wl_container_of(listener, self, request_set_psel);
	event = (struct wlr_seat_request_set_primary_selection_event *)data;

	wlr_seat_set_primary_selection(self->wlr_seat,
	                               event->source, event->serial);

	/* Notify GObject layer that primary selection changed; a clear
	   is announced by on_seat_set_psel() */
	if (self->seat != NULL && event->source != NULL)
		gowl_seat_emit_primary_selection_changed(self->seat);
}

/*
 * The seat's selection changed, by whatever path.  Only a CLEAR is
 * announced here: a set is announced where it is made (the request
 * handler above, gowl_seat_set_clipboard() and friends), synchronously
 * so a caller can bracket its own write.  A clear had no announcement
 * at all when the owner went away -- wlroots drops the selection when
 * its source is destroyed, through this event and no request -- so
 * the clipboard history, the bar and cmacs's kill-ring sync went on
 * describing a clipboard that no longer existed.
 */
static void
on_seat_set_sel(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;

	(void)data;
	self = wl_container_of(listener, self, seat_set_sel);
	if (self->seat != NULL && self->wlr_seat != NULL
	    && self->wlr_seat->selection_source == NULL)
		gowl_seat_emit_clipboard_changed(self->seat);
}

/* on_seat_set_sel() for the primary selection. */
static void
on_seat_set_psel(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;

	(void)data;
	self = wl_container_of(listener, self, seat_set_psel);
	if (self->seat != NULL && self->wlr_seat != NULL
	    && self->wlr_seat->primary_selection_source == NULL)
		gowl_seat_emit_primary_selection_changed(self->seat);
}

static void
on_request_start_drag(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_seat_request_start_drag_event *event;

	self = wl_container_of(listener, self, request_start_drag);
	event = (struct wlr_seat_request_start_drag_event *)data;

	/* Accept drags from the focused client */
	if (wlr_seat_validate_pointer_grab_serial(
		    self->wlr_seat, event->origin, event->serial))
		wlr_seat_start_pointer_drag(self->wlr_seat,
		                            event->drag, event->serial);
	else
		wlr_data_source_destroy(event->drag->source);
}

/*
 * on_drag_destroy:
 *
 * A drag-and-drop ended (dropped or cancelled).  wlroots sends no
 * enter while a drag runs, so the pointer focus is still the drag's
 * source -- and a drop onto another window left it there until the
 * pointer next moved: the window under the cursor did not know the
 * pointer was in it, and a click straight after the drop went to the
 * window the drag came from.  dwl re-runs motionnotify here; so does
 * this.  wlroots ends the drag's grab before it emits destroy, so the
 * enter goes through the seat's own grab.
 */
static void
on_drag_destroy(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;

	(void)data;
	self = wl_container_of(listener, self, drag_destroy);
	listener_remove(&self->drag_destroy);
	gowl_compositor_motionnotify(self, 0);
}

static void
on_start_drag(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_drag *drag;

	self = wl_container_of(listener, self, start_drag);
	drag = (struct wlr_drag *)data;

	/* If the drag has an icon, place it in the drag_icon layer */
	if (drag->icon != NULL)
		wlr_scene_drag_icon_create(self->drag_icon, drag->icon);

	/* One drag at a time per seat; a listener still linked would be
	 * on a drag that is already gone. */
	listener_remove(&self->drag_destroy);
	LISTEN(&drag->events.destroy, &self->drag_destroy, on_drag_destroy);
}

/* -----------------------------------------------------------
 * XDG shell callbacks - client lifecycle
 * ----------------------------------------------------------- */

/**
 * begin_interactive:
 *
 * Start an interactive move or edge-resize grab on @c.  Captures the
 * client's current geometry in grab_geobox and the cursor offset, so
 * the motion handler can compute the new geometry from the live cursor
 * position.  For a resize, @edges is the WLR_EDGE_* bitmask of which
 * edge(s) the cursor is dragging.  Tiled clients are promoted to
 * floating first so the drag does not fight the tile layout.  Embedded
 * clients are never grabbed (Emacs manages them).
 * Ported from dwl's begin_interactive().
 */
static void
begin_interactive(GowlCompositor *self, GowlClient *c, gint mode,
                  guint32 edges)
{
	if (c == NULL || gowl_client_get_embedded(c) || c->isfullscreen || c->isoverlay)
		return;
	/* Never behind the lock: whatever asked, a window placed by a
	 * drag nobody can see, and re-homed by end_interactive() at the
	 * release, is not the lock screen's business. */
	if (self->locked)
		return;
	/* Never an X11 override-redirect window (a menu, a tooltip, a
	 * drag image): it is not managed, so nothing places it, no tiling
	 * gives it back, and its unmap takes the unmanaged path -- which
	 * left grabbed_client pointing at it.  _NET_WM_MOVERESIZE from one
	 * was enough to start the grab.  Nor a window with no scene (not
	 * mapped), a staged one (its drag would grab the person's real
	 * pointer) or a minimized one (on no tag, off screen). */
	if (client_is_unmanaged(c) || c->scene == NULL || c->isstaged
	    || c->isminimized)
		return;
	/* Only one grab at a time. */
	if (self->cursor_mode != GOWL_CURSOR_MODE_NORMAL
	    && self->cursor_mode != GOWL_CURSOR_MODE_PRESSED)
		return;

	if (!c->isfloating)
		setfloating(self, c, TRUE);

	self->grabbed_client = c;
	self->cursor_mode    = mode;
	self->grab_geobox    = c->geom;
	self->resize_has_pending = FALSE;
	self->resize_sent_us = 0;

	if (mode == GOWL_CURSOR_MODE_MOVE) {
		self->grab_x = self->wlr_cursor->x - (gdouble)c->geom.x;
		self->grab_y = self->wlr_cursor->y - (gdouble)c->geom.y;
		wlr_cursor_set_xcursor(self->wlr_cursor, self->xcursor_mgr,
		                       "grabbing");
	} else {
		const char *shape;

		self->resize_edges = edges;
		/* Anchor the cursor offset to the dragged corner/edge so the
		 * motion math tracks the pointer exactly.  grab_x/grab_y hold
		 * the offset from the moving edges. */
		self->grab_x = self->wlr_cursor->x
			- (gdouble)((edges & WLR_EDGE_RIGHT)
			            ? c->geom.x + c->geom.width : c->geom.x);
		self->grab_y = self->wlr_cursor->y
			- (gdouble)((edges & WLR_EDGE_BOTTOM)
			            ? c->geom.y + c->geom.height : c->geom.y);

		/* Pick an xcursor matching the dragged edges. */
		if (edges == (WLR_EDGE_TOP | WLR_EDGE_LEFT))      shape = "nw-resize";
		else if (edges == (WLR_EDGE_TOP | WLR_EDGE_RIGHT)) shape = "ne-resize";
		else if (edges == (WLR_EDGE_BOTTOM | WLR_EDGE_LEFT)) shape = "sw-resize";
		else if (edges == (WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT)) shape = "se-resize";
		else if (edges & WLR_EDGE_TOP)    shape = "n-resize";
		else if (edges & WLR_EDGE_BOTTOM) shape = "s-resize";
		else if (edges & WLR_EDGE_LEFT)   shape = "w-resize";
		else if (edges & WLR_EDGE_RIGHT)  shape = "e-resize";
		else                              shape = "se-resize";
		wlr_cursor_set_xcursor(self->wlr_cursor, self->xcursor_mgr,
		                       shape);
	}
}

/*
 * GOWL_RESIZE_ACK_TIMEOUT_US:
 *
 * How long an interactive resize waits for a client to commit the last
 * size it was sent before sending the next one anyway.  A client that
 * is busy, or never acks at all, would otherwise freeze the frame in
 * place until the button came up.
 */
#define GOWL_RESIZE_ACK_TIMEOUT_US (200 * 1000)

/*
 * resize_flush:
 * @self: the compositor
 * @force: send the pending size whatever the pacing says (the grab is
 *   ending)
 *
 * Sends the size an interactive resize is waiting to send, if the
 * window is ready for it: one configure in flight at a time (an
 * xdg_toplevel's @resize serial is cleared when it commits the size it
 * was sent) and at most one per frame of its output.  Otherwise asks
 * that output for a frame, whose handler calls this again; the commit
 * handler does too, the moment the client catches up.
 *
 * The frame -- borders, decoration, title bar -- moves with the size
 * that is sent, so it always matches what the client drew within a
 * frame or so, rather than racing ahead of content that cannot keep up.
 */
static void
resize_flush(
	GowlCompositor *self,
	gboolean        force
){
	GowlClient *c = self->grabbed_client;
	gint64      now, since, interval = 16667;
	gboolean    waiting;

	if (c == NULL || !self->resize_has_pending
	    || self->cursor_mode != GOWL_CURSOR_MODE_RESIZE)
		return;

	now = g_get_monotonic_time();
	since = now - self->resize_sent_us;
	/* One output frame, from its refresh (mHz); three quarters of it,
	 * so frame-to-frame jitter cannot make every other frame look too
	 * early and halve the rate. */
	if (c->mon != NULL && c->mon->wlr_output != NULL
	    && c->mon->wlr_output->refresh > 0)
		interval = (gint64)1000000000 / c->mon->wlr_output->refresh;
	interval = interval * 3 / 4;
	/* X11 windows clear @resize at once: only the frame limit holds. */
	waiting = c->resize != 0 && since < GOWL_RESIZE_ACK_TIMEOUT_US;

	if (!force && (waiting || since < interval)) {
		if (c->mon != NULL && c->mon->wlr_output != NULL)
			wlr_output_schedule_frame(c->mon->wlr_output);
		return;
	}

	self->resize_has_pending = FALSE;
	self->resize_sent_us = now;
	resize_client(self, c, self->resize_pending, TRUE);
}

/*
 * client_may_start_grab:
 * @self: the compositor
 * @c: the window asking to be moved or resized
 * @serial: the serial of the press the request names, or 0 with
 *   @check_serial %FALSE (X11, whose _NET_WM_MOVERESIZE carries none
 *   wlroots passes on)
 * @check_serial: whether @serial means anything
 *
 * Whether a window's own move/resize request is answering a press that
 * is still down.  Every toolkit asks on the press of its title bar or
 * edge; honouring a request that comes after the button is already up
 * -- a fast click, a stale serial, or a client that simply asks --
 * started a grab nothing would ever end, and the window stuck to the
 * pointer until the next click.  So the seat must hold a button given
 * to this window (pointer focus on its surface tree), for xdg-shell the
 * press the serial names (wlr_seat_validate_pointer_grab_serial()), and
 * never while the session is locked.
 *
 * A staged window never: its drag would grab the person's real pointer.
 * Nor an X11 override-redirect window, which is not managed and cannot
 * be placed (see begin_interactive()).
 */
static gboolean
client_may_start_grab(
	GowlCompositor *self,
	GowlClient     *c,
	guint32         serial,
	gboolean        check_serial
){
	struct wlr_surface *focused;

	if (self == NULL || c == NULL || c->isstaged
	    || client_is_unmanaged(c))
		return FALSE;
	if (self->locked)
		return FALSE;
	if (self->wlr_seat->pointer_state.button_count == 0)
		return FALSE;
	/* X11 has no serial to check, but the press must still be this
	 * window's: a held button on ANOTHER window (or on the lock screen)
	 * used to be enough for any X11 client's _NET_WM_MOVERESIZE, and
	 * the window jumped under the pointer and followed it. */
	if (check_serial
	    && !wlr_seat_validate_pointer_grab_serial(self->wlr_seat, NULL,
	                                              serial))
		return FALSE;
	focused = self->wlr_seat->pointer_state.focused_surface;
	return focused != NULL
	       && wlr_surface_get_root_surface(focused) == client_surface(c);
}

/*
 * begin_tool_interactive:
 * @self: the compositor
 * @c: the window asking
 * @serial: the serial its request names
 * @mode: MOVE or RESIZE
 * @edges: the edges, for a resize
 *
 * The pen's half of client_may_start_grab(): a window that asks to be
 * moved or resized with the serial of a pen stroke that is still down
 * on it (gowl_tablet_tool_for_grab()) gets the grab, held by that pen
 * -- its motion drives it and its tip coming up ends it.
 */
static void
begin_tool_interactive(
	GowlCompositor *self,
	GowlClient     *c,
	guint32         serial,
	gint            mode,
	guint32         edges
){
	gpointer tool;

	if (self == NULL || c == NULL || c->isstaged)
		return;
	tool = gowl_tablet_tool_for_grab(self, client_surface(c), serial);
	if (tool == NULL)
		return;
	begin_interactive(self, c, mode, edges);
	if (self->grabbed_client == c && self->cursor_mode == mode)
		self->grab_tool = tool;
}

/*
 * on_client_request_move:
 *
 * A client asked to be moved (a drag on its CSD title bar / a
 * client-initiated _NET_WM_MOVERESIZE).  Honour it as an interactive
 * move grab.
 */
static void
on_client_request_move(struct wl_listener *listener, void *data)
{
	GowlClient *c;
	struct wlr_xdg_toplevel_move_event *event;

	c = wl_container_of(listener, c, request_move);
	event = (struct wlr_xdg_toplevel_move_event *)data;

	if (client_may_start_grab(c->compositor, c, event->serial, TRUE))
		begin_interactive(c->compositor, c, GOWL_CURSOR_MODE_MOVE, 0);
	else
		begin_tool_interactive(c->compositor, c, event->serial,
		                       GOWL_CURSOR_MODE_MOVE, 0);
}

/*
 * on_client_request_resize:
 *
 * A client asked to be resized -- this fires when the user drags a
 * window edge and the toolkit (GTK/Qt/Electron) sends
 * xdg_toplevel.resize with the edge bitmask.  Previously gowl ignored
 * it, so the resize cursor showed but dragging did nothing; now we
 * start an edge-aware interactive resize grab.
 */
static void
on_client_request_resize(struct wl_listener *listener, void *data)
{
	GowlClient *c;
	struct wlr_xdg_toplevel_resize_event *event;

	c = wl_container_of(listener, c, request_resize);
	event = (struct wlr_xdg_toplevel_resize_event *)data;

	if (client_may_start_grab(c->compositor, c, event->serial, TRUE))
		begin_interactive(c->compositor, c,
		                  GOWL_CURSOR_MODE_RESIZE, event->edges);
	else
		begin_tool_interactive(c->compositor, c, event->serial,
		                       GOWL_CURSOR_MODE_RESIZE, event->edges);
}

/**
 * on_new_xdg_toplevel:
 *
 * Called when a new XDG toplevel surface is created.
 * Allocates a GowlClient, registers surface listeners.
 * Ported from dwl's createnotify().
 */
static void
on_new_xdg_toplevel(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_xdg_toplevel *toplevel;
	GowlClient *c;
	gint border_width;

	self = wl_container_of(listener, self, new_xdg_toplevel);
	toplevel = (struct wlr_xdg_toplevel *)data;

	/* Create a GowlClient for this surface */
	c = (GowlClient *)g_object_new(GOWL_TYPE_CLIENT, NULL);
	c->xdg_toplevel = toplevel;
	c->compositor   = self;
	c->decoration   = NULL;
	toplevel->base->data = c;

	/* Set border width from config */
	border_width = 1;
	if (self->config != NULL)
		g_object_get(self->config, "border-width", &border_width, NULL);
	c->bw = (guint)border_width;

	/* Register surface event listeners */
	LISTEN(&toplevel->base->surface->events.commit,  &c->commit,   on_client_commit);
	LISTEN(&toplevel->base->surface->events.map,     &c->map,      on_client_map);
	LISTEN(&toplevel->base->surface->events.unmap,   &c->unmap,    on_client_unmap);
	LISTEN(&toplevel->events.destroy,                &c->destroy_surface, on_client_destroy);
	LISTEN(&toplevel->events.request_fullscreen,     &c->fullscreen, on_client_fullscreen);
	LISTEN(&toplevel->events.request_maximize,       &c->maximize,  on_client_maximize);
	LISTEN(&toplevel->events.request_move,           &c->request_move,   on_client_request_move);
	LISTEN(&toplevel->events.request_resize,         &c->request_resize, on_client_request_resize);
	LISTEN(&toplevel->events.set_title,              &c->set_title, on_client_set_title);

	g_debug("New XDG toplevel surface created");
}

/**
 * on_client_commit:
 *
 * Called on every surface commit.  On initial commit, sets WM
 * capabilities and configures size.  On subsequent commits,
 * handles resize completion.
 * Ported from dwl's commitnotify().
 */
static void
on_client_commit(struct wl_listener *listener, void *data)
{
	GowlClient *c;
	GowlCompositor *self;

	c = wl_container_of(listener, c, commit);
	self = c->compositor;

	/* X11 clients do not use the XDG commit flow; their geometry is
	 * driven by the configure handler.  on_client_commit is never
	 * registered for them, but guard defensively. */
	if (client_is_x11(c))
		return;

	if (c->xdg_toplevel->base->initial_commit) {
		/* Initial commit: set WM capabilities, apply decoration, configure */
		wlr_xdg_toplevel_set_wm_capabilities(c->xdg_toplevel,
			WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
		if (c->decoration != NULL)
			on_request_decoration_mode(
				&c->set_decoration_mode, c->decoration);
		wlr_xdg_toplevel_set_size(c->xdg_toplevel, 0, 0);
		return;
	}

	/* Scene not yet created (between initial commit and map) */
	if (c->scene == NULL)
		return;

	/* Subsequent commits: only re-configure if the layout geometry
	 * differs from the client's current geometry.  resize_client()
	 * schedules an xdg_toplevel.configure unconditionally (it calls
	 * wlr_xdg_toplevel_set_size), so calling it on every commit would
	 * re-send an identical configure on each ack/commit and ping-pong
	 * with the client at full CPU -- the loop Electron/Chromium apps
	 * fall into under gowl but not under Mutter (which only
	 * configures on a real size/state change).  Borders and clip were
	 * already applied at arrange time, so skipping here when the
	 * geometry is unchanged leaves the scene correct; genuine layout
	 * changes and client-initiated floating resizes still configure
	 * because c->geom then differs from the client's current size. */
	/*
	 * Not while the pointer is resizing it, though.  Mid-drag the
	 * client's committed size ALWAYS trails c->geom, so this re-sent the
	 * newest size on every commit -- a second configure per frame on top
	 * of the pointer's, and since it also replaced c->resize before the
	 * line below could clear it, the resize never once looked answered.
	 * resize_flush() paces that case; see below.
	 */
	if (!c->isoverlay && !gowl_compositor_client_is_resizing(self, c)
	    && (c->geom.width  - 2 * (gint)c->bw
	        != (gint)c->xdg_toplevel->current.width ||
	    c->geom.height - 2 * (gint)c->bw - GOWL_CLIENT_INSET_TOP(c)
	        != (gint)c->xdg_toplevel->current.height))
		resize_client(self, c, c->geom,
		              c->isfloating && !c->isfullscreen);

	/* Mark pending resize as completed */
	if (c->resize != 0 &&
	    c->resize <= c->xdg_toplevel->base->current.configure_serial)
		c->resize = 0;

	/* The client has caught up with an interactive resize: send it the
	 * newest size the pointer asked for, if there is one. */
	if (gowl_compositor_client_is_resizing(self, c))
		resize_flush(self, FALSE);

	/* Re-apply client opacity.  wlr_scene_surface's commit handler
	 * resets the scene buffer opacity to 1.0 on every commit, so
	 * we must re-apply our custom alpha after each frame.
	 * Skip embedded clients — they render on top of their parent
	 * and should stay fully opaque (alpha 1.0). */
	if ((c->alpha < 1.0f || c->effect_alpha < 1.0f) && !c->isembedded)
		gowl_client_set_alpha(c, c->alpha);
}

/* -----------------------------------------------------------
 * Swallowing
 *
 * A GUI program started from a terminal takes the terminal's place --
 * same output, tags, place in the tiling order, floating state and
 * floating box, and the keyboard -- and the terminal comes back where
 * the program was when it goes (dwl's swallow patch).  The decision is a
 * module's (the first ACTIVE #GowlSwallowHandler: the swallow module's
 * terminal list and process ancestry), so the feature is off unless a
 * config enables that module; the hiding and the restoring are the
 * compositor's, here, because a module cannot move windows between tags
 * and tiling slots.
 *
 * The terminal stays a client the whole time: in the client list (so
 * its slot in the tiling order is kept), with its foreign-toplevel
 * handle, but on no tag (isswallowed, like a minimized window), so no
 * view shows it and no layout counts it.  The two point at each other
 * weakly (swallowed_by / swallowing), so either may die first.
 * ----------------------------------------------------------- */

/* Whether @c may take part in a swallow at all, either side. */
static gboolean
swallow_eligible(GowlClient *c)
{
	return c != NULL && c->mon != NULL && c->scene != NULL
	       && !c->isembedded && !c->isstaged && !c->isoverlay
	       && !c->isminimized && !c->isswallowed && !c->destroyed
	       && !client_is_unmanaged(c)
	       && (c->rule_flags & GOWL_CLIENT_RULE_NO_SWALLOW) == 0;
}

/* Moves @c to sit just before @before in @list (the tiling order). */
static GList *
list_move_before(GList *list, gpointer c, gpointer before)
{
	GList *at;

	list = g_list_remove(list, c);
	at = g_list_find(list, before);
	return g_list_insert_before(list, at, c);
}

/*
 * swallow_on_map:
 * @self: the compositor
 * @c: a window that has just been placed by on_client_map()
 * @parent: its transient parent, if any (a dialog swallows nothing)
 *
 * Asks the swallow handler, terminal by terminal (most recently focused
 * first), whether @c swallows one; the first yes is carried out.
 * Never: an embedded, staged, overlay, minimized or rule-excluded
 * window on either side, a fullscreen terminal (skipped rather than
 * taken out of fullscreen: that is the user's), a terminal that is not
 * visible, or one that is itself in a swallow.
 */
static void
swallow_on_map(
	GowlCompositor *self,
	GowlClient     *c,
	GowlClient     *parent
){
	GowlSwallowHandler *handler;
	GowlClient *t = NULL;
	GowlClient *busy;
	gboolean t_had_focus;
	GList *l;

	if (self->module_mgr == NULL || parent != NULL || !swallow_eligible(c))
		return;
	handler = gowl_module_manager_get_swallow_handler(self->module_mgr);
	if (handler == NULL)
		return;

	for (l = self->fstack; l != NULL; l = l->next) {
		GowlClient *cand = l->data;

		if (cand == c || !swallow_eligible(cand) || cand->isfullscreen
		    || !VISIBLEON(cand, cand->mon))
			continue;
		busy = g_weak_ref_get(&cand->swallowing);
		if (busy != NULL) {
			g_object_unref(busy);
			continue;
		}
		if (gowl_swallow_handler_should_swallow(handler, cand, c)) {
			t = cand;
			break;
		}
	}
	if (t == NULL)
		return;

	t_had_focus = gowl_compositor_get_focused_client(self) == t
	              || self->fstack == NULL || self->fstack->data == c;

	/* The window takes the terminal's output and tags ... */
	if (c->mon != t->mon)
		setmon(self, c, t->mon, t->tags);
	else
		c->tags = t->tags;
	/* ... its floating state and, floating, its box ... */
	if (c->isfloating != t->isfloating)
		setfloating(self, c, t->isfloating);
	if (t->isfloating)
		resize_client(self, c, t->geom, FALSE);
	/* ... and its slot in the tiling order. */
	self->clients = list_move_before(self->clients, c, t);

	/* The terminal goes to no tag, as a minimized window does. */
	t->swallow_tags = t->tags;
	t->tags = 0;
	t->isswallowed = TRUE;
	g_weak_ref_set(&t->swallowed_by, c);
	g_weak_ref_set(&c->swallowing, t);

	gowl_swallow_handler_swallow(handler, t, c);
	gowl_compositor_arrange(self, c->mon);
	if (t_had_focus)
		gowl_compositor_focus_client(self, c, TRUE);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT swallow %u %u", t->id, c->id);
}

/*
 * swallow_restore:
 * @self: the compositor
 * @c: a window that may be in a terminal's place, and is going (unmap,
 *   destroy) -- or is being let go of while it stays (release_all)
 * @in_place: put the terminal in @c's place (output, tags, tiling slot,
 *   floating state and box); otherwise back on the tags it had
 *
 * Brings back the terminal @c swallowed.  It takes @c's place, so a
 * program that was moved to another tag or output brings its terminal
 * there.  The focus follows if @c had it.  A no-op when @c swallowed
 * nothing, or the terminal is gone.
 */
static void
swallow_restore(
	GowlCompositor *self,
	GowlClient     *c,
	gboolean        in_place
){
	GowlClient *t;
	GowlSwallowHandler *handler;
	gboolean c_had_focus;

	t = g_weak_ref_get(&c->swallowing);
	g_weak_ref_set(&c->swallowing, NULL);
	if (t == NULL)
		return;
	g_weak_ref_set(&t->swallowed_by, NULL);
	if (!t->isswallowed || t->destroyed
	    || g_list_find(self->clients, t) == NULL) {
		t->isswallowed = FALSE;
		g_object_unref(t);
		return;
	}

	c_had_focus = gowl_compositor_get_focused_client(self) == c;
	t->isswallowed = FALSE;
	if (in_place && c->mon != NULL && c->tags != 0) {
		if (t->mon != c->mon)
			setmon(self, t, c->mon, c->tags);
		t->tags = c->tags;
		if (t->isfloating != c->isfloating)
			setfloating(self, t, c->isfloating);
		/* A fullscreen program's geom is the output it covers; the
		 * box it would come back to is prev, and that is the place
		 * the terminal takes (not a floating window the size of the
		 * whole output). */
		if (c->isfloating)
			resize_client(self, t,
			              c->isfullscreen && !wlr_box_empty(&c->prev)
			              ? c->prev : c->geom, FALSE);
		self->clients = list_move_before(self->clients, t, c);
	} else {
		t->tags = t->swallow_tags != 0 ? t->swallow_tags
		          : (t->mon != NULL ? t->mon->tagset[t->mon->seltags]
		                            : 0);
	}
	t->swallow_tags = 0;
	if (c_had_focus) {
		/* Next in the focus stack after @c, so the refocus that
		 * follows the unmap lands on the terminal. */
		self->fstack = g_list_remove(self->fstack, t);
		self->fstack = g_list_prepend(self->fstack, t);
		self->fstack = g_list_remove(self->fstack, c);
		self->fstack = g_list_prepend(self->fstack, c);
	}

	handler = self->module_mgr != NULL
		? gowl_module_manager_get_swallow_handler(self->module_mgr)
		: NULL;
	if (handler != NULL)
		gowl_swallow_handler_unswallow(handler, t);
	if (t->mon != NULL)
		gowl_compositor_arrange(self, t->mon);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT unswallow %u", t->id);
	g_object_unref(t);
}

/*
 * swallow_forget_terminal:
 *
 * A swallowed terminal is going (it exited while hidden).  The window
 * in its place stays as it is and no longer points at it.
 */
static void
swallow_forget_terminal(GowlClient *t)
{
	GowlClient *c = g_weak_ref_get(&t->swallowed_by);

	g_weak_ref_set(&t->swallowed_by, NULL);
	t->isswallowed = FALSE;
	t->swallow_tags = 0;
	if (c != NULL) {
		g_weak_ref_set(&c->swallowing, NULL);
		g_object_unref(c);
	}
}

/**
 * gowl_compositor_release_swallowed:
 * @self: a #GowlCompositor
 *
 * Brings back every swallowed terminal, beside the window that
 * swallowed it (which stays): what switching the swallow module off
 * does, so no terminal is left on no tag with nothing to bring it back.
 */
void
gowl_compositor_release_swallowed(GowlCompositor *self)
{
	GList *l, *snapshot;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));

	snapshot = g_list_copy(self->clients);
	for (l = snapshot; l != NULL; l = l->next) {
		GowlClient *c = l->data;
		GowlClient *t = g_weak_ref_get(&c->swallowing);

		if (t == NULL)
			continue;
		g_object_unref(t);
		swallow_restore(self, c, TRUE);
	}
	g_list_free(snapshot);
}

/**
 * gowl_compositor_get_swallowed_by:
 * @self: a #GowlCompositor
 * @terminal: a window
 *
 * Returns: (transfer full) (nullable): the window in @terminal's
 *   place while it is swallowed, or %NULL
 */
GowlClient *
gowl_compositor_get_swallowed_by(
	GowlCompositor *self,
	GowlClient     *terminal
){
	g_return_val_if_fail(GOWL_IS_COMPOSITOR(self), NULL);
	g_return_val_if_fail(GOWL_IS_CLIENT(terminal), NULL);

	return terminal->isswallowed ? g_weak_ref_get(&terminal->swallowed_by)
	                             : NULL;
}

/**
 * on_client_map:
 *
 * Called when a client surface is ready to be displayed.
 * Creates the scene tree, borders, applies rules, and focuses.
 * Ported from dwl's mapnotify().
 */
static void
on_client_map(struct wl_listener *listener, void *data)
{
	GowlClient *c;
	GowlClient *parent = NULL;
	GowlCompositor *self;
	gint i;

	GowlPrefloatHintEntry mapped_hint = { 0 };
	gboolean has_hint = FALSE;

	c = wl_container_of(listener, c, map);
	self = c->compositor;
	(void)data;

	/* Settle managed versus unmanaged for the whole time this window
	 * is mapped.  c->scene is still NULL, so this reads the live
	 * override_redirect bit; once the scene exists client_is_unmanaged
	 * answers from the flag instead, whatever the X client does to the
	 * bit before it unmaps. */
	c->isunmanaged = client_is_unmanaged(c);

	/* Create scene tree in the tiling layer */
	c->scene = wlr_scene_tree_create(self->layers[GOWL_SCENE_LAYER_TILE]);
	client_surface(c)->data = c->scene;
	/* Disabled until arrange() turns it on */
	wlr_scene_node_set_enabled(&c->scene->node, FALSE);

	/* Create the surface scene tree within the client container.
	 * For XDG, wlr_scene_xdg_surface_create adds an internal commit
	 * listener that resets scene buffer opacity to 1.0 on every frame,
	 * so we re-register our commit listener AFTER this so gowl's
	 * handler fires last and can re-apply per-client alpha.  X11
	 * surfaces have no XDG surface; use a plain subsurface tree and do
	 * not touch the commit listener (X11 clients have none). */
#ifdef GOWL_HAVE_XWAYLAND
	if (client_is_x11(c)) {
		c->scene_surface = wlr_scene_subsurface_tree_create(
			c->scene, client_surface(c));
	} else
#endif
	{
		c->scene_surface = wlr_scene_xdg_surface_create(
			c->scene, c->xdg_toplevel->base);
		/* Its popups' tree: a sibling, so the content's clip does
		 * not cut them, kept at the content's position
		 * (client_place_popups) and raised as popups arrive. */
		c->popups = wlr_scene_tree_create(c->scene);
		wl_list_remove(&c->commit.link);
		wl_signal_add(&c->xdg_toplevel->base->surface->events.commit,
		              &c->commit);
	}
	c->scene->node.data = c;
	c->scene_surface->node.data = c;

	memcpy(c->border_color, self->unfocus_color, sizeof(c->border_color));

	/* Get initial geometry from the surface */
#ifdef GOWL_HAVE_XWAYLAND
	if (client_is_x11(c)) {
		c->geom.x = 0;
		c->geom.y = 0;
		c->geom.width  = c->xwayland_surface->width;
		c->geom.height = c->xwayland_surface->height;
	} else
#endif
		c->geom = c->xdg_toplevel->base->geometry;

#ifdef GOWL_HAVE_XWAYLAND
	/* X11 override-redirect surfaces (popup menus, tooltips, combo
	 * dropdowns, DND icons) position themselves and must never be
	 * tiled, bordered, or reparented into the managed hierarchy.
	 * Handle them like dwl's unmanaged path: honour their own
	 * geometry, float them in the FLOAT layer, focus them if they
	 * want a keyboard grab, and return before any managed setup.
	 *
	 * This is what makes the Zoom "End meeting for all / Leave"
	 * confirmation (a Qt X11 popup) stay on screen: previously it was
	 * pushed through the managed path, the compositor immediately
	 * refocused the main window, the popup lost its grab and
	 * self-dismissed in ~0.5s.  Setting exclusive_focus stops the
	 * compositor from stealing focus back. */
	if (client_is_unmanaged(c)) {
		c->geom.x = c->xwayland_surface->x;
		c->geom.y = c->xwayland_surface->y;

		/* Into the UNMANAGED layer (the scene tree was created in
		 * the TILE layer above) and enable it -- unmanaged clients
		 * never go through arrange(), which is what enables managed
		 * client scene nodes.  That layer sits ABOVE FS: a fullscreen
		 * program's own menus and tooltips are override-redirect
		 * windows too, and in FLOAT -- under the fullscreen window
		 * and under the fullscreen backdrop rect -- every one of
		 * them was drawn where it could not be seen or clicked. */
		wlr_scene_node_reparent(&c->scene->node,
			self->layers[GOWL_SCENE_LAYER_UNMANAGED]);
		wlr_scene_node_set_position(&c->scene->node,
			c->geom.x, c->geom.y);
		wlr_scene_node_set_enabled(&c->scene->node, TRUE);
		wlr_scene_node_raise_to_top(&c->scene->node);

		/* Not another program's popup while focus is pinned to a
		 * confined window; the confined program's own still is. */
		if (client_wants_focus(c)
		    && !pointer_confine_pin_blocks_client(self, c)) {
			/* Set exclusive_focus BEFORE focusing: gowl's
			 * focus_client calls motionnotify -> pointerfocus
			 * internally, which could otherwise steal focus back
			 * mid-call.  With it set, the focus_client guard
			 * blocks that re-entrant steal. */
			self->exclusive_focus = c;
			gowl_compositor_focus_client(self, c, TRUE);
		}

		if (g_getenv("GOWL_DEBUG_XWAYLAND") != NULL)
			g_message("Mapped UNMANAGED X11 at %d,%d (%dx%d) "
			          "wants_focus=%d class=%s title=%s",
			          c->geom.x, c->geom.y,
			          c->geom.width, c->geom.height,
			          client_wants_focus(c),
			          c->app_id != NULL ? c->app_id : "?",
			          c->title != NULL ? c->title : "?");
		else
			g_debug("Mapped unmanaged X11 surface at %d,%d (%dx%d)",
			        c->geom.x, c->geom.y,
			        c->geom.width, c->geom.height);
		return;
	}
#endif

	/* Create border rects */
	for (i = 0; i < 4; i++) {
		c->border[i] = wlr_scene_rect_create(c->scene, 0, 0,
		                                      self->unfocus_color);
		c->border[i]->node.data = c;
	}

	/* Tell the surface it's tiled on all edges (XDG-only protocol) */
	if (!client_is_x11(c))
		wlr_xdg_toplevel_set_tiled(c->xdg_toplevel,
			WLR_EDGE_TOP | WLR_EDGE_BOTTOM |
			WLR_EDGE_LEFT | WLR_EDGE_RIGHT);

	/* Account for borders in geometry */
	c->geom.width  += 2 * (gint)c->bw;
	c->geom.height += 2 * (gint)c->bw;

	/* Copy app_id/title onto the client for handler visibility.
	 * These fields are normally populated by on_client_set_title /
	 * the initial xdg configure, but we refresh them here so that
	 * client-pre-map handlers see a consistent view.  X11 surfaces
	 * expose `class` (as app_id) and `title`. */
#ifdef GOWL_HAVE_XWAYLAND
	if (client_is_x11(c)) {
		if (c->xwayland_surface->class != NULL && c->app_id == NULL)
			c->app_id = g_strdup(c->xwayland_surface->class);
		if (c->xwayland_surface->title != NULL && c->title == NULL)
			c->title = g_strdup(c->xwayland_surface->title);
	} else
#endif
	{
		if (c->xdg_toplevel->app_id != NULL && c->app_id == NULL)
			c->app_id = g_strdup(c->xdg_toplevel->app_id);
		if (c->xdg_toplevel->title != NULL && c->title == NULL)
			c->title = g_strdup(c->xdg_toplevel->title);
	}

	/*
	 * Windows that asked for no effects, before any module sees them.
	 *
	 * Done here rather than in the windowrules module because it is
	 * not a rule: the answer comes from the PROCESS -- its environment
	 * and its ancestry -- which a config file cannot express and which
	 * is the whole point of GOWL_NO_FX being inherited.  The flags it
	 * sets are the same three a rule sets, so a window covered by both
	 * is covered once; windowrules ORs onto whatever is already here.
	 */
	gowl_compositor_apply_fx_optout(self, c);

	/*
	 * A dialog floats over the window it belongs to, on that window's
	 * tags and monitor.  WM_TRANSIENT_FOR on an X11 window, set_parent
	 * on an xdg-toplevel: Steam's "Add a Non-Steam Game", a wine file
	 * chooser, Zoom's settings.  Tiling one squeezes the window it was
	 * opened from, and putting it on the selected tag instead of the
	 * parent's loses it when the view has moved on.  Set before the
	 * rules run so a rule can still say otherwise.  Ported from dwl's
	 * mapnotify().
	 */
	parent = client_get_parent(c);
	if (parent != NULL)
		c->isfloating = TRUE;

	/* Insert into client lists */
	self->clients = g_list_prepend(self->clients, c);
	self->fstack  = g_list_prepend(self->fstack, c);
	/* Until it is listed below, the map path decides its lists. */
	self->mapping_client = c;

	/* Emit client-pre-map so modules (windowrules) can mutate
	 * isfloating/tags/monitor/geom before initial placement.
	 * Handlers stash tag/monitor overrides in the client's
	 * pending_rule_* fields; we consume them here. */
	g_signal_emit(self, compositor_signals[SIGNAL_CLIENT_PRE_MAP],
	              0, c);

	/* A rule that says no-focus: the window goes to the bottom of the
	 * focus stack before placement, so the focustop() setmon() runs
	 * lands on whatever had the keyboard. */
	/* So does a pointer confinement that pins focus, for a window that
	 * is not the confined program's own: it maps, but the keyboard
	 * stays where the user left it. */
	if ((c->rule_flags & GOWL_CLIENT_RULE_NO_FOCUS)
	    || pointer_confine_pin_blocks_client(self, c)) {
		self->fstack = g_list_remove(self->fstack, c);
		self->fstack = g_list_append(self->fstack, c);
	}

	/* A rule that says focus: view the tags it is about to land on, so
	 * a window placed on another tag is one the keyboard reaches.
	 * Without this the rule would only mean "focus it if it happens to
	 * be visible", which is what mapping does anyway. */
	if ((c->rule_flags & GOWL_CLIENT_RULE_FOCUS) != 0
	    && c->pending_rule_tags != 0) {
		GowlMonitor *fm = c->mon != NULL ? c->mon : self->selmon;

		if (fm != NULL && (fm->tagset[fm->seltags] & c->pending_rule_tags) == 0) {
			fm->seltags ^= 1;
			fm->tagset[fm->seltags] = c->pending_rule_tags;
			gowl_compositor_arrange(self, fm);
		}
	}

	/* Staged windows are claimed before setmon too, so they get no tag
	 * and never the focus (gowl-stage.c). */
	gowl_stage_claim_on_map(self, c, parent);

	/* Resolve placement hints BEFORE setmon can run a layout. An overlay
	 * must never spend even one configure as a tile and squeeze neighbours. */
	if (self->prefloat_hints != NULL) {
		guint hi;
		pid_t pid = gowl_client_get_pid(c);
		for (hi = 0; hi < self->prefloat_hints->len; hi++) {
			GowlPrefloatHintEntry *hint = &g_array_index(self->prefloat_hints,
				GowlPrefloatHintEntry, hi);
			if (hint->pid != pid)
				continue;
			mapped_hint = *hint;
			has_hint = TRUE;
			g_array_remove_index_fast(self->prefloat_hints, hi);
			c->isfloating = TRUE;
			c->isfullscreen = FALSE;
			c->geom = mapped_hint.geom;
			c->pending_rule_geom_set = TRUE;
			if (mapped_hint.layer == GOWL_SCENE_LAYER_OVERLAY) {
				c->isoverlay = TRUE;
				c->overlay_visible = FALSE; /* owner reveals after capture */
				wlr_scene_node_set_enabled(&c->scene->node, FALSE);
			}
			if (mapped_hint.layer >= 0 && mapped_hint.layer < GOWL_SCENE_LAYER_COUNT)
				wlr_scene_node_reparent(&c->scene->node, self->layers[mapped_hint.layer]);
			break;
		}
	}

	{
		GowlMonitor *target_mon;
		guint32      target_tags;

		target_mon = self->selmon;
		target_tags = self->selmon
			? self->selmon->tagset[self->selmon->seltags]
			: 1;

		/* A dialog goes where its parent is; a rule outranks that. */
		if (parent != NULL) {
			target_mon  = parent->mon;
			target_tags = parent->tags;
		}

		/* An index naming an output that is off or out of the
		 * layout (a lid-closed panel is often number 0 while
		 * docked) is ignored: the window would map on a screen
		 * that shows nothing. */
		if (c->pending_rule_monitor >= 0) {
			GList *ml = g_list_nth(self->monitors,
			                        (guint)c->pending_rule_monitor);
			if (ml != NULL
			    && gowl_monitor_is_usable((GowlMonitor *)ml->data))
				target_mon = (GowlMonitor *)ml->data;
		}
		if (c->pending_rule_tags != 0)
			target_tags = c->pending_rule_tags;

		/* Per-launch tag override: a pid registered via
		 * gowl_compositor_pretag_pid() places its client on a
		 * specific tag set ("launch into tag N"), and optionally
		 * on a specific monitor (so tag N lands on the monitor
		 * showing it).  Highest precedence; consumed on first
		 * match. */
		if (self->pretag_pids != NULL && self->pretag_pids->len > 0) {
			pid_t cpid;
			guint ti;

			cpid = gowl_client_get_pid(c);
			for (ti = 0; ti < self->pretag_pids->len; ti++) {
				GowlPretagEntry *pe;

				pe = &g_array_index(self->pretag_pids,
				                    GowlPretagEntry, ti);
				if (pe->pid == cpid) {
					target_tags = pe->tags;
					if (pe->monitor >= 0) {
						GList *ml = g_list_nth(
							self->monitors,
							(guint)pe->monitor);
						if (ml != NULL
						    && gowl_monitor_is_usable(
							(GowlMonitor *)ml->data))
							target_mon =
								(GowlMonitor *)ml->data;
					}
					g_array_remove_index_fast(
						self->pretag_pids, ti);
					break;
				}
			}
		}

		/* Consume the overrides; never read again. */
		c->pending_rule_monitor = -1;
		c->pending_rule_tags    = 0;

		setmon(self, c, target_mon, target_tags);
	}

	/* Center floating clients within usable area if they have
	 * no explicit position (default 0,0 from XDG).  A handler
	 * that set c->pending_rule_geom_set = TRUE opts out of the
	 * centering path and owns the geometry itself. */
	if (c->isfloating && !c->isfullscreen && c->mon != NULL &&
	    !c->pending_rule_geom_set) {
		if (c->geom.x == 0 && c->geom.y == 0) {
			c->geom.x = c->mon->w.x +
				(c->mon->w.width - c->geom.width) / 2;
			c->geom.y = c->mon->w.y +
				(c->mon->w.height - c->geom.height) / 2;
			resize_client(self, c, c->geom, TRUE);
		}
	}
	if (c->pending_rule_geom_set) {
		resize_client(self, c, c->geom, !c->isoverlay);
		c->pending_rule_geom_set = FALSE;
	}

	/* Check if this PID was registered for embedding.
	 * Mark it embedded+floating, reparent to OVERLAY (above FS),
	 * hide it, and re-arrange so tiling reclaims the space.
	 * The embedded flag prevents arrange() from touching this
	 * client's layer or visibility in the future. */
	if (self->prefloat_pids != NULL && self->prefloat_pids->len > 0) {
		pid_t cpid;
		guint pi;

		cpid = gowl_client_get_pid(c);
		for (pi = 0; pi < self->prefloat_pids->len; pi++) {
			if (g_array_index(self->prefloat_pids, pid_t, pi) == cpid) {
				g_array_remove_index_fast(self->prefloat_pids, pi);
				c->isfloating = TRUE;
				c->isembedded = TRUE;
				wlr_scene_node_reparent(&c->scene->node,
					self->layers[GOWL_SCENE_LAYER_OVERLAY]);
				wlr_scene_node_set_enabled(&c->scene->node, FALSE);
				/* Re-arrange: the embedded flag means arrange()
				   skips this client, so tiling reclaims all
				   space and our OVERLAY reparent is preserved. */
				gowl_compositor_arrange(self, c->mon);
				break;
			}
		}
	}

	/* A claimed staged window gets its output now that setmon is done. */
	gowl_stage_place_claimed(self, c);

	/* Classification and placement happened before the first arrange. */
	if (has_hint && mapped_hint.on_mapped != NULL)
		mapped_hint.on_mapped(self, c, mapped_hint.user_data);

	/* Notify embedder callback (if registered). */
	if (self->client_map_func != NULL)
		self->client_map_func(self, c, self->client_map_data);

	/* After the embedder, which may have made it a window that takes
	 * part in nothing. */
	swallow_on_map(self, c, parent);

	g_signal_emit(self, compositor_signals[SIGNAL_CLIENT_ADDED], 0, c);

	/* List it for taskbars.  After the rules, the hints and the
	 * embedder: each of those can make it a window no taskbar should
	 * show (gowl-foreign-toplevel.c). */
	self->mapping_client = NULL;
	gowl_foreign_toplevel_client_map(self, c);

	if (self->ipc != NULL && !c->isembedded)
		gowl_ipc_push_event(self->ipc, "EVENT client-added %u %s",
		                     c->id, c->app_id != NULL ? c->app_id : "");

	/* Register as a screencast-capturable window (no-op on monitor-only
	 * wlroots).  Embedded clients are Emacs-managed and not shareable as
	 * standalone windows; unmanaged override-redirect popups already
	 * returned early above and never reach here. */
	if (self->capture_provider != NULL && !c->isembedded)
		gowl_capture_provider_add_window(
			(GowlCaptureProvider *)self->capture_provider, c);

	/* A window that was to be staged and could not maps minimized;
	 * say so only now, after client-added and the taskbar listing, so
	 * no listener hears of an id it has never seen. */
	gowl_stage_announce_refused(self, c);

	g_debug("Client mapped: %s (%s)",
	        c->title  != NULL ? c->title  : "(untitled)",
	        c->app_id != NULL ? c->app_id : "(no app_id)");
}

/*
 * client_drop_scene:
 * @c: a window whose scene tree is going
 *
 * Destroys the window's scene tree and, with it, the surface's link to
 * it.  on_client_map() stores the tree in the surface's data, because
 * on_popup_commit() reads a popup's parent tree from there; an unmap
 * that destroyed the tree and left the pointer made the next popup of
 * that toplevel -- a client may create one on an unmapped window --
 * be built into freed memory inside wlroots: silent heap corruption.
 * With data NULL, the popup takes on_popup_commit()'s "no parent tree"
 * exit and is simply not shown.
 */
static void
client_drop_scene(GowlClient *c)
{
	struct wlr_surface *surface;

	if (c->scene == NULL)
		return;
	surface = client_surface(c);
	if (surface != NULL && surface->data == (void *)c->scene)
		surface->data = NULL;
	wlr_scene_node_destroy(&c->scene->node);
	c->scene = NULL;
	c->scene_surface = NULL;
	c->popups = NULL;
}

/*
 * client_forget:
 * @self: the compositor
 * @c: a window that is unmapping or being destroyed
 * @why: "unmap" or "destroy", for the confinement's log line
 *
 * Takes @c out of every compositor field that holds a #GowlClient
 * without a reference, before the window can go.  Called by both
 * unmap branches (managed and X11 override-redirect) and again by
 * on_client_destroy() for a destroy that came with no unmap; every
 * step is a no-op the second time.
 *
 *  - grabbed_client: a move or resize of this window.  The grab is
 *    abandoned, not ended: end_interactive() drops the window on a
 *    monitor and plays the release effect, which is the wrong thing to
 *    do to a window that is leaving, and it is exactly what reads the
 *    pointer about to dangle.  The mode goes back to NORMAL and the
 *    cursor to the default; the buttons still down come up through the
 *    ordinary path, to whatever is under the pointer then.  An X11
 *    override-redirect window could get here: _NET_WM_MOVERESIZE from
 *    a menu started a grab no unmap ever cleared, and the next motion
 *    moved freed memory.
 *  - exclusive_focus: an override-redirect menu holding the keyboard.
 *  - confine_client: the compositor's own pointer confinement.
 *
 * The #GowlSeat's focused client is on_client_destroy()'s: an unmap is
 * followed by a refocus that replaces it, and clearing it here first
 * would announce a moment of no focus that never happened.
 *
 * batch_x_origin is not here: it lives only for the length of one
 * delivery batch, inside a call stack no unmap can interrupt.
 */
static void
client_forget(
	GowlCompositor *self,
	GowlClient     *c,
	const gchar    *why
){
	if (self == NULL || c == NULL)
		return;

	if (c == self->confine_client)
		gowl_compositor_release_pointer_confine(self, why);

	gowl_compositor_abandon_interactive(self, c);

	if (c == self->exclusive_focus)
		self->exclusive_focus = NULL;
}

/**
 * on_client_unmap:
 *
 * Called when a client surface is unmapped (hidden).
 * Removes from lists, destroys scene node.
 * Ported from dwl's unmapnotify().
 */
static void
on_client_unmap(struct wl_listener *listener, void *data)
{
	GowlClient *c;
	GowlCompositor *self;

	c = wl_container_of(listener, c, unmap);
	self = c->compositor;
	(void)data;

	/* First, before any of the window is torn down: a confinement must
	 * never outlive the surface it measures, nor a grab or a keyboard
	 * hold the window it names.  Every unmap path -- managed, X11
	 * override-redirect, a window that maps again later -- passes
	 * through here. */
	client_forget(self, c, "unmap");

	/* Let effects release surface resources before unmapping. */
	gowl_effects_client_event(self, c, GOWL_SCENE_EFFECT_UNMAP, NULL, FALSE);

	/* A staged window takes its stage with it. */
	gowl_stage_client_unmapped(self, c);

	g_signal_emit(self, compositor_signals[SIGNAL_CLIENT_REMOVED], 0, c);
	if (self->ipc != NULL && !c->isembedded)
		gowl_ipc_push_event(self->ipc, "EVENT client-removed %u", c->id);

#ifdef GOWL_HAVE_XWAYLAND
	/* Unmanaged X11 surfaces (override-redirect popups) never entered
	 * the managed lists, got no decoration, and were not arranged.
	 * Tear down only what on_client_map's unmanaged path created:
	 * release the exclusive grab, restore focus to the top managed
	 * client if this popup held keyboard focus, then destroy the scene
	 * tree.  Mirrors dwl's unmapnotify() unmanaged branch. */
	if (client_is_unmanaged(c)) {
		gboolean had_kbd;

		had_kbd = client_surface(c) != NULL
		    && client_surface(c)
		       == self->wlr_seat->keyboard_state.focused_surface;

		/* "Got no decoration" is the rule, but the decorator is a
		 * module and its frame would be a child of c->scene: drop
		 * anything it holds before the tree goes, exactly as the
		 * managed path does below.  A no-op when nothing was drawn. */
		client_drop_decoration(self, c);

		client_drop_scene(c);
		c->isunmanaged = FALSE;

		if (had_kbd)
			gowl_compositor_focus_client(self,
				focustop(self, self->selmon), TRUE);

		g_debug("Unmanaged X11 surface unmapped");
		return;
	}
#endif

	/* Drop the screencast capture handle for this window (no-op on
	 * monitor-only wlroots or if it was never registered). */
	if (self->capture_provider != NULL)
		gowl_capture_provider_remove_window(
			(GowlCaptureProvider *)self->capture_provider, c);
	gowl_foreign_toplevel_client_unmap(c);

	/* A terminal hidden under this window comes back in its place,
	 * before the window leaves the lists whose order it inherits; a
	 * hidden terminal that is itself going just lets go. */
	swallow_restore(self, c, TRUE);
	if (c->isswallowed)
		swallow_forget_terminal(c);

	/* Remove from compositor lists */
	self->clients = g_list_remove(self->clients, c);
	setmon(self, c, NULL, 0);
	self->fstack = g_list_remove(self->fstack, c);

	/* Tear down any decorator-module state (e.g. roundcorners'
	 * wlr_scene_buffer frame) BEFORE destroying the scene tree.
	 * The decorator's frame buffer is a child of c->scene; if the
	 * tree is destroyed first, the decorator's cached pointer goes
	 * dangling and the next render (on re-map) dereferences freed
	 * memory -- the SIGSEGV in roundcorners.c wlr_scene_buffer_set_buffer
	 * seen when Zoom's transient "Leave meeting" panel unmaps then
	 * re-maps on Share Screen.  Mirrors the embed path's bw==0 call. */
	client_drop_decoration(self, c);

	/* Destroy the scene tree (including borders) */
	client_drop_scene(c);
	memset(c->border, 0, sizeof(c->border));
	c->isunmanaged = FALSE;

	/* Minimized is a state of a mapped window.  It used to survive the
	 * unmap: the window mapped again visible and focused but still
	 * flagged minimized, on no tag the next time anything set its
	 * tags from minimized_tags, and minimize refused it as already
	 * minimized.  A window that maps again is an ordinary new window;
	 * its foreign-toplevel handle went with the unmap above and the
	 * map makes a fresh one, unminimized. */
	if (c->isminimized) {
		c->isminimized = FALSE;
		c->minimized_tags = 0;
	}

	/* An adopted overlay goes back to being an ordinary window when it
	 * unmaps.  Its owner let go of it on client-removed, and a toplevel
	 * can map again without being destroyed: it must come back as a
	 * window, not as a hidden overlay that nothing will ever show.  With
	 * the scene gone and the client out of the list, this only clears
	 * the overlay state. */
	if (c->isoverlay && c->overlay_group != 0)
		gowl_compositor_release_overlay(self, c, NULL);

	/* Restore focus */
	gowl_compositor_motionnotify(self, 0);

	g_debug("Client unmapped");
}

/**
 * on_client_destroy:
 *
 * Called when the XDG toplevel is destroyed.
 * Removes listeners and frees the GowlClient.
 * Ported from dwl's destroynotify().
 */
static void
on_client_destroy(struct wl_listener *listener, void *data)
{
	GowlClient *c;

	c = wl_container_of(listener, c, destroy_surface);
	(void)data;

	/* Safety belt for a destroy without an unmap: the confinement, a
	 * grab and an override-redirect keyboard hold all name this client
	 * without a reference (see client_forget()), and so may the seat
	 * object's focus. */
	if (c->compositor != NULL) {
		client_forget(c->compositor, c, "destroy");
		if (c->compositor->seat != NULL
		    && gowl_seat_get_focused_client(c->compositor->seat)
		       == (gpointer)c)
			gowl_seat_set_focused_client(c->compositor->seat,
			                             NULL);
	}

	/* Modules must release captured client pointers before the object dies. */
	g_signal_emit_by_name(c, "destroy");

	gowl_effects_client_event(c->compositor, c, GOWL_SCENE_EFFECT_DESTROY, NULL, FALSE);

	/* Remove all listeners.  The registered set differs between XDG
	 * and X11 clients (see on_new_xdg_toplevel / on_new_xwayland_surface),
	 * so only remove what was actually added for this surface type. */
#ifdef GOWL_HAVE_XWAYLAND
	if (client_is_x11(c)) {
		wl_list_remove(&c->destroy_surface.link);
		wl_list_remove(&c->set_title.link);
		wl_list_remove(&c->fullscreen.link);
		wl_list_remove(&c->associate.link);
		wl_list_remove(&c->dissociate.link);
		wl_list_remove(&c->activate.link);
		wl_list_remove(&c->configure.link);
		wl_list_remove(&c->request_move.link);
		wl_list_remove(&c->request_resize.link);
		wl_list_remove(&c->set_geometry.link);
		wl_list_remove(&c->set_hints.link);
		/* map/unmap are added in associate and removed in
		 * dissociate, which wlroots emits before destroy. */
	} else
#endif
	{
		wl_list_remove(&c->destroy_surface.link);
		wl_list_remove(&c->set_title.link);
		wl_list_remove(&c->fullscreen.link);
		wl_list_remove(&c->maximize.link);
		wl_list_remove(&c->request_move.link);
		wl_list_remove(&c->request_resize.link);
		wl_list_remove(&c->commit.link);
		wl_list_remove(&c->map.link);
		wl_list_remove(&c->unmap.link);

		/*
		 * The xdg-decoration object outlives the toplevel on every
		 * client disconnect: the client's resources go in id order,
		 * the toplevel before its decoration, and our destroy
		 * listener runs before wlroots' own orphan handling.  Its
		 * destroy then reached on_destroy_decoration(), which wrote
		 * through this GowlClient after the unref below had freed it.
		 * Taken off here, while @c is still alive.
		 */
		if (c->decoration != NULL) {
			wl_list_remove(&c->set_decoration_mode.link);
			wl_list_remove(&c->destroy_decoration.link);
			c->decoration = NULL;
		}
	}

	/* Drop any decorator-module state for this client (e.g. the
	 * roundcorners frame buffer and the extra client reference it
	 * holds) before releasing our ownership ref.  Idempotent with the
	 * on_client_unmap dispatch: if the client unmapped first the hash
	 * entry is already gone and this is a no-op.  This covers the
	 * destroy-without-unmap path so the decorator's extra ref can't
	 * pin the GowlClient and leak. */
	if (c->compositor != NULL)
		client_drop_decoration(c->compositor, c);

	/*
	 * The wlroots objects behind this window are freed when this
	 * returns, but the #GowlClient is not if anyone else holds a
	 * reference -- a module, the effect layer's switcher or hints, an
	 * embedder's Lisp wrapper.  Two things must not survive into that:
	 *
	 *  - a mirror's commit listener on the surface.  They used to come
	 *    off only in dispose, which runs at the LAST unref; with a ref
	 *    held elsewhere the surface went first with a listener still on
	 *    its commit signal, and wlroots asserts on that: an abort.
	 *  - the pointers to the toplevel and the X11 surface.  Cleared, so
	 *    a ref-holder that asks after the window (its surface, its pid,
	 *    to close it) gets the "not mapped" answer every getter already
	 *    has for a NULL, rather than reading freed memory.
	 */
	/* A destroy with no unmap: the swallow links still go (the
	 * terminal back on its own tags, this window's place being gone). */
	if (c->compositor != NULL) {
		swallow_restore(c->compositor, c, FALSE);
		if (c->isswallowed)
			swallow_forget_terminal(c);
	}

	gowl_client_detach_mirrors(c);
	c->destroyed = TRUE;
	c->xdg_toplevel = NULL;
#ifdef GOWL_HAVE_XWAYLAND
	c->xwayland_surface = NULL;
#endif

	g_debug("Client destroyed");
	g_object_unref(c);
}

/**
 * on_client_fullscreen:
 *
 * Called when a client requests fullscreen toggle.
 */
static void
on_client_fullscreen(struct wl_listener *listener, void *data)
{
	GowlClient *c;
	gboolean want;

	c = wl_container_of(listener, c, fullscreen);
	(void)data;

	if (c->compositor == NULL)
		return;

	/*
	 * What the client actually asked for, not the opposite of where it
	 * is now.  This used to toggle, which is wrong in both directions:
	 * a client re-asserting fullscreen while already fullscreen got
	 * un-fullscreened, and one asking to leave while windowed was
	 * thrown into it.
	 */
#ifdef GOWL_HAVE_XWAYLAND
	if (client_is_x11(c))
		want = c->xwayland_surface != NULL
		       && c->xwayland_surface->fullscreen;
	else
#endif
		want = c->xdg_toplevel != NULL
		       && c->xdg_toplevel->requested.fullscreen;

	/*
	 * The user's decision outranks the client's.  A game told to go
	 * back to tiled asks for fullscreen again immediately -- every
	 * frame, in some engines -- so without this the window fights the
	 * keybind and wins.  Refusing means re-sending the windowed
	 * configure, or the client keeps drawing at fullscreen size.
	 */
	/* A staged window has no screen to fill, and an embedded one's
	 * place is Emacs's (setfullscreen() refuses it): say no, at its
	 * size. */
	if (want && c->isembedded) {
#ifdef GOWL_HAVE_XWAYLAND
		if (client_is_x11(c))
			wlr_xwayland_surface_set_fullscreen(c->xwayland_surface,
			                                    false);
		else
#endif
			wlr_xdg_toplevel_set_fullscreen(c->xdg_toplevel, false);
		return;
	}

	if (want && c->fullscreen_denied) {
		g_debug("%s asked for fullscreen again; the user said no",
		        c->app_id != NULL ? c->app_id : "a window");
#ifdef GOWL_HAVE_XWAYLAND
		if (client_is_x11(c))
			wlr_xwayland_surface_set_fullscreen(c->xwayland_surface,
			                                    false);
		else
#endif
			wlr_xdg_toplevel_set_fullscreen(c->xdg_toplevel, false);
		return;
	}

	if (want != (c->isfullscreen ? TRUE : FALSE))
		setfullscreen(c->compositor, c, want);
}

/**
 * on_client_maximize:
 *
 * Called when a client requests maximize.  We don't support
 * maximize, so just send an empty configure to ack the request.
 */
static void
on_client_maximize(struct wl_listener *listener, void *data)
{
	GowlClient *c;

	c = wl_container_of(listener, c, maximize);
	(void)data;

	if (c->xdg_toplevel->base->initialized)
		wlr_xdg_surface_schedule_configure(c->xdg_toplevel->base);
}

/**
 * on_client_set_title:
 *
 * Called when a client updates its title.
 */
static void
on_client_set_title(struct wl_listener *listener, void *data)
{
	GowlClient *c;
	GowlCompositor *self;
	GowlClient *focused;

	c = wl_container_of(listener, c, set_title);
	self = c->compositor;
	(void)data;

#ifdef GOWL_HAVE_XWAYLAND
	if (client_is_x11(c)) {
		g_free(c->title);
		c->title = g_strdup(c->xwayland_surface->title);

		g_free(c->app_id);
		c->app_id = g_strdup(c->xwayland_surface->class);
	} else
#endif
	{
		g_free(c->title);
		c->title = g_strdup(c->xdg_toplevel->title);

		g_free(c->app_id);
		c->app_id = g_strdup(c->xdg_toplevel->app_id);
	}

	/* Push title to IPC if this is the focused client */
	focused = focustop(self, self->selmon);
	if (self->ipc != NULL && focused == c)
		gowl_ipc_push_event(self->ipc, "EVENT title %s",
		                     c->title != NULL ? c->title : "");
	gowl_foreign_toplevel_client_title(c);
	g_signal_emit_by_name(self, "client-title-changed", c);
	raise_all_client_popups(self);

	/* Refresh the screencast window list's title/app_id (no-op on
	 * monitor-only wlroots).  The wlroots provider ADDS a window it
	 * does not track yet, so an embedded one is skipped here or its
	 * first title change would put it on the list it was left off. */
	if (self->capture_provider != NULL && !c->isembedded)
		gowl_capture_provider_update_window(
			(GowlCaptureProvider *)self->capture_provider, c);
}

#ifdef GOWL_HAVE_XWAYLAND
/**
 * on_xwayland_associate:
 *
 * Emitted when the X11 surface gains its inner wlr_surface.  At this
 * point the real map/unmap signals become available, so we hook them
 * (reusing the shared on_client_map / on_client_unmap handlers).
 * Ported from dwl's associatex11().
 */
static void
on_xwayland_associate(struct wl_listener *listener, void *data)
{
	GowlClient *c;

	c = wl_container_of(listener, c, associate);
	(void)data;

	LISTEN(&c->xwayland_surface->surface->events.map,
	       &c->map,   on_client_map);
	LISTEN(&c->xwayland_surface->surface->events.unmap,
	       &c->unmap, on_client_unmap);
}

/**
 * on_xwayland_dissociate:
 *
 * Emitted when the X11 surface loses its inner wlr_surface.  Remove
 * the map/unmap listeners added in on_xwayland_associate.
 * Ported from dwl's dissociatex11().
 */
static void
on_xwayland_dissociate(struct wl_listener *listener, void *data)
{
	GowlClient *c;

	c = wl_container_of(listener, c, dissociate);
	(void)data;

	wl_list_remove(&c->map.link);
	wl_list_remove(&c->unmap.link);
}

/**
 * on_xwayland_request_configure:
 *
 * An X11 client asked to move/resize itself.  Unmanaged or floating
 * clients are honoured directly; tiled clients have their managed
 * geometry re-asserted.
 * Ported from dwl's configurex11().
 */
static void
on_xwayland_request_configure(struct wl_listener *listener, void *data)
{
	GowlClient *c;
	GowlCompositor *self;
	struct wlr_xwayland_surface_configure_event *ev;

	c = wl_container_of(listener, c, configure);
	self = c->compositor;
	ev = (struct wlr_xwayland_surface_configure_event *)data;

	/* Not yet mapped, or unmanaged: nothing of ours to keep in step,
	 * honour the request verbatim. */
	if (c->scene == NULL || client_is_unmanaged(c)) {
		wlr_xwayland_surface_configure(c->xwayland_surface,
		                               ev->x, ev->y, ev->width,
		                               ev->height);
		return;
	}

	/*
	 * A floating window that moves or resizes itself -- a game
	 * switching resolution, a dialog growing for a longer message --
	 * is followed, frame and all.  Granting the request verbatim and
	 * leaving c->geom where it was, which is what this did, put the
	 * border, the clip and the hit-test at one size and the content at
	 * another.  Not while the pointer is dragging it: the grab owns
	 * the geometry until the button comes up.  A fullscreen or tiled
	 * window gets its managed geometry re-asserted instead.
	 *
	 * So does a staged or an embedded window, floating as both are.
	 * Their place is not theirs: a staged window's is its stage cell
	 * (gowl-stage.c), and following an X11 program that positions
	 * itself (Wine centring, Java restoring its geometry) moved an
	 * agent's window onto the person's screen, out of the stage
	 * capture; an embedded window's is the area its host gave it.
	 */
	if (c->isfloating && !c->isfullscreen && c != self->grabbed_client
	    && !c->isstaged && !c->isembedded) {
		struct wlr_box want;

		/* The frame around the asked-for content: the border, plus
		 * whatever decoration a module keeps above it. */
		want.x      = ev->x - (gint)c->bw;
		want.y      = ev->y - (gint)c->bw - GOWL_CLIENT_INSET_TOP(c);
		want.width  = ev->width + 2 * (gint)c->bw;
		want.height = ev->height + 2 * (gint)c->bw
		              + GOWL_CLIENT_INSET_TOP(c);
		resize_client(self, c, want, FALSE);
		return;
	}

	resize_client(self, c, c->geom, FALSE);
}

/**
 * on_xwayland_set_geometry:
 *
 * The X server moved or resized the window.  For a managed window
 * that is our own configure coming back and c->geom already knows;
 * an unmanaged one positions itself -- a tooltip following the
 * pointer, a submenu re-anchored to fit on screen -- and the only
 * place gowl learns where it went is here.  Ported from dwl's
 * setgeometryx11().
 */
static void
on_xwayland_set_geometry(struct wl_listener *listener, void *data)
{
	GowlClient *c;

	c = wl_container_of(listener, c, set_geometry);
	(void)data;

	if (!client_is_unmanaged(c) || c->scene == NULL)
		return;

	c->geom.x      = c->xwayland_surface->x;
	c->geom.y      = c->xwayland_surface->y;
	c->geom.width  = c->xwayland_surface->width;
	c->geom.height = c->xwayland_surface->height;
	wlr_scene_node_set_position(&c->scene->node, c->geom.x, c->geom.y);
}

/**
 * on_xwayland_set_hints:
 *
 * WM_HINTS changed.  The one bit a window manager acts on is
 * UrgencyHint -- "your download finished" -- which is the X11 route to
 * the same flag xdg-activation sets for Wayland clients, and which the
 * bar draws as an urgent tag.  Not for the window that has the
 * keyboard: it is already being looked at.  Ported from dwl's
 * sethints().
 */
static void
on_xwayland_set_hints(struct wl_listener *listener, void *data)
{
	GowlClient *c;
	GowlCompositor *self;
	gboolean urgent;

	c = wl_container_of(listener, c, set_hints);
	self = c->compositor;
	(void)data;

	if (self == NULL || c->xwayland_surface->hints == NULL
	    || client_is_unmanaged(c))
		return;
	if (c == focustop(self, self->selmon))
		return;

	/* The flag bit itself, not xcb_icccm_wm_hints_get_urgency(): that
	 * is a library call, and an embedder that links libgowl.a -- cmacs
	 * -- would then have to link xcb-icccm too for one bit test. */
	urgent = (c->xwayland_surface->hints->flags
	          & XCB_ICCCM_WM_HINT_X_URGENCY) != 0;
	c->isurgent = urgent;
	if (c->scene != NULL)
		client_set_border_color(self, c, urgent ? self->urgent_color
		                                        : self->unfocus_color);
	gowl_client_set_urgent(c, urgent);
}

/**
 * on_xwayland_request_activate:
 *
 * An X11 client asked to be focused.
 * Ported from dwl's activatex11().
 */
static void
on_xwayland_request_activate(struct wl_listener *listener, void *data)
{
	GowlClient *c;

	c = wl_container_of(listener, c, activate);
	(void)data;

	if (c->scene != NULL && c->compositor != NULL && c->mon != NULL)
		gowl_compositor_activate_client(c->compositor, c);
	else if (c->scene != NULL && c->compositor != NULL)
		gowl_compositor_focus_client(c->compositor, c, TRUE);
}

/*
 * on_xwayland_request_move:
 *
 * An X11 client asked to be moved (_NET_WM_MOVERESIZE move).  Start an
 * interactive move grab, mirroring the XDG path.
 */
static void
on_xwayland_request_move(struct wl_listener *listener, void *data)
{
	GowlClient *c;

	c = wl_container_of(listener, c, request_move);
	(void)data;

	/* X11 has no serial to check (see client_may_start_grab()), but a
	 * button must still be down, and a staged window may not have the
	 * real pointer. */
	if (c->compositor != NULL && c->scene != NULL
	    && client_may_start_grab(c->compositor, c, 0, FALSE))
		begin_interactive(c->compositor, c, GOWL_CURSOR_MODE_MOVE, 0);
}

/*
 * on_xwayland_request_resize:
 *
 * An X11 client asked to be resized (_NET_WM_MOVERESIZE edge drag, e.g.
 * grabbing the edge of Zoom's main window).  The event carries the
 * dragged edges; start an edge-aware interactive resize grab.
 */
static void
on_xwayland_request_resize(struct wl_listener *listener, void *data)
{
	GowlClient *c;
	struct wlr_xwayland_resize_event *event;

	c = wl_container_of(listener, c, request_resize);
	event = (struct wlr_xwayland_resize_event *)data;

	if (c->compositor != NULL && c->scene != NULL
	    && client_may_start_grab(c->compositor, c, 0, FALSE))
		begin_interactive(c->compositor, c,
		                  GOWL_CURSOR_MODE_RESIZE, event->edges);
}

/**
 * on_new_xwayland_surface:
 *
 * Emitted when a new X11 window appears.  Creates a GowlClient backed
 * by the wlr_xwayland_surface and wires its lifecycle listeners.  The
 * inner wlr_surface and real map/unmap are not available until the
 * associate event.
 * Ported from dwl's createnotifyx11().
 */
static void
on_new_xwayland_surface(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_xwayland_surface *xsurface;
	GowlClient *c;
	gint border_width;

	self = wl_container_of(listener, self, new_xwayland_surface);
	xsurface = (struct wlr_xwayland_surface *)data;

	c = (GowlClient *)g_object_new(GOWL_TYPE_CLIENT, NULL);
	c->xwayland_surface = xsurface;
	c->compositor       = self;
	c->decoration       = NULL;
	xsurface->data      = c;

	/* Override-redirect surfaces (menus, tooltips, DND) are never
	 * tiled; they take the unmanaged map path (see client_is_unmanaged
	 * in on_client_map), float, and carry no border. */
	if (xsurface->override_redirect)
		c->isfloating = TRUE;

	/* Set border width from config; unmanaged (override-redirect)
	 * surfaces get no border, matching dwl. */
	border_width = 1;
	if (self->config != NULL)
		g_object_get(self->config, "border-width", &border_width, NULL);
	c->bw = xsurface->override_redirect ? 0 : (guint)border_width;

	/* Register X11 surface lifecycle listeners.  map/unmap are added
	 * later in on_xwayland_associate once the inner surface exists. */
	LISTEN(&xsurface->events.associate,         &c->associate,
	       on_xwayland_associate);
	LISTEN(&xsurface->events.dissociate,        &c->dissociate,
	       on_xwayland_dissociate);
	LISTEN(&xsurface->events.destroy,           &c->destroy_surface,
	       on_client_destroy);
	LISTEN(&xsurface->events.request_configure, &c->configure,
	       on_xwayland_request_configure);
	LISTEN(&xsurface->events.request_activate,  &c->activate,
	       on_xwayland_request_activate);
	LISTEN(&xsurface->events.request_fullscreen, &c->fullscreen,
	       on_client_fullscreen);
	LISTEN(&xsurface->events.request_move,      &c->request_move,
	       on_xwayland_request_move);
	LISTEN(&xsurface->events.request_resize,    &c->request_resize,
	       on_xwayland_request_resize);
	LISTEN(&xsurface->events.set_title,         &c->set_title,
	       on_client_set_title);
	LISTEN(&xsurface->events.set_geometry,      &c->set_geometry,
	       on_xwayland_set_geometry);
	LISTEN(&xsurface->events.set_hints,         &c->set_hints,
	       on_xwayland_set_hints);

	/* Per-surface type log.  Default level is g_debug (quiet); set
	 * GOWL_DEBUG_XWAYLAND=1 to promote to g_message so the line lands
	 * in the session log even at the default warning log-level.  This
	 * is the diagnostic for "is app X's transient window override-
	 * redirect (unmanaged) or a managed toplevel?" -- e.g. whether a
	 * Zoom dialog takes the client_is_unmanaged path. */
	if (g_getenv("GOWL_DEBUG_XWAYLAND") != NULL)
		g_message("XWayland surface: %s  class=%s title=%s",
		          xsurface->override_redirect
		              ? "OVERRIDE-REDIRECT (unmanaged)" : "MANAGED",
		          xsurface->class != NULL ? xsurface->class : "?",
		          xsurface->title != NULL ? xsurface->title : "?");
	else
		g_debug("New XWayland surface created (%s)",
		        xsurface->override_redirect
		            ? "override-redirect" : "managed");
}

/**
 * on_xwayland_ready:
 *
 * Emitted every time the XWayland server is up -- the first time, and
 * again after each lazy restart -- and its display name is final.
 * Publish DISPLAY so X11 children launched from gowl find it, and hand
 * the new window manager the seat.
 *
 * The seat has to be handed over again on every start, not once at
 * creation.  Lazy Xwayland exits ten seconds after its last X client
 * leaves, and wlroots' xwm_destroy() then calls
 * wlr_xwayland_set_seat(xwayland, NULL): the wlr_xwayland forgets the
 * seat for good, so the next xwm it creates has none.  An xwm without
 * a seat bridges no clipboard in either direction -- an X11 copy never
 * reaches a Wayland window, and a Wayland copy never reaches an X11
 * one -- and says nothing about it.  That was every X11 copy after the
 * first idle spell of a session: Bitwarden, Steam, wine, all of them.
 * Setting it again here also makes the new xwm take X ownership of
 * whatever is on the Wayland clipboard at that moment.
 */
static void
on_xwayland_ready(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;

	self = wl_container_of(listener, self, xwayland_ready);
	(void)data;

	if (self->xwayland != NULL && self->wlr_seat != NULL
	    && self->xwayland->seat != self->wlr_seat)
		wlr_xwayland_set_seat(self->xwayland, self->wlr_seat);

	if (self->xwayland != NULL && self->xwayland->display_name != NULL) {
		setenv("DISPLAY", self->xwayland->display_name, 1);
		g_message("XWayland ready on DISPLAY=%s",
		          self->xwayland->display_name);
	}
}
#endif /* GOWL_HAVE_XWAYLAND */

/*
 * GowlPopup:
 *
 * The compositor's hold on one xdg_popup, from its creation to its
 * destruction.  It used to be a bare heap listener on the surface's
 * commit that only its own handler took off -- so a popup destroyed
 * before its first commit (a client killed between get_popup and the
 * commit, or one that tears a popup down unshown) left it on the
 * surface, and wlroots asserts that a surface's commit signal is empty
 * when the surface goes: the whole session aborted.  The popup's own
 * destroy now ends all of it.  It also listens for `reposition', which
 * xdg_wm_base v3 clients (GTK4 popovers, browser menus that grow) use
 * to move a popup that is already up; wlroots leaves the constraint to
 * the compositor, and gowl only ever applied it at the first commit.
 */
typedef struct {
	struct wlr_xdg_popup *popup;
	struct wl_listener    commit;
	struct wl_listener    reposition;
	struct wl_listener    destroy;
} GowlPopup;

static void on_popup_reposition (struct wl_listener *listener, void *data);
static void on_popup_destroy    (struct wl_listener *listener, void *data);

/**
 * on_new_xdg_popup:
 *
 * Called when an XDG popup is created.  Defers scene tree creation
 * until the popup's initial commit, matching dwl's createpopup().
 */
static void
on_new_xdg_popup(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_popup *popup;
	GowlPopup *p;

	(void)listener;
	popup = (struct wlr_xdg_popup *)data;

	p = g_new0(GowlPopup, 1);
	p->popup = popup;
	LISTEN(&popup->base->surface->events.commit, &p->commit,
	       on_popup_commit);
	LISTEN(&popup->events.reposition, &p->reposition,
	       on_popup_reposition);
	LISTEN(&popup->events.destroy, &p->destroy, on_popup_destroy);
}

/*
 * popup_unconstrain:
 * @popup: a popup that has had its initial commit
 *
 * Keeps @popup inside the area its window may draw in, by the
 * positioner's own rules.  wlroots wants the box in the coordinate
 * space of the root toplevel's SURFACE -- its origin is the surface
 * corner, which is the window geometry origin minus the geometry
 * offset (a GTK window's invisible shadow) -- so the box is the area
 * minus where that surface corner is drawn.  For a gowl window the
 * window geometry is drawn at the frame corner plus the border and
 * any title bar a module keeps (GOWL_CLIENT_INSET_TOP); the frame
 * corner alone put the box out by exactly that much.
 */
static void
popup_unconstrain(struct wlr_xdg_popup *popup)
{
	struct wlr_surface *s;
	struct wlr_box box;
	GowlClient *c;
	gint ox, oy;

	/* Walk up to the owning client.  A layer surface's popup has
	 * none (c stays NULL) and is handled below. */
	c = NULL;
	for (s = popup->parent; s != NULL; ) {
		struct wlr_xdg_surface *xdg;
		struct wlr_xdg_popup *p;

		xdg = wlr_xdg_surface_try_from_wlr_surface(s);
		if (xdg == NULL)
			break;

		if (xdg->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
			c = (GowlClient *)xdg->data;
			break;
		}

		p = wlr_xdg_popup_try_from_wlr_surface(s);
		if (p != NULL)
			s = p->parent;
		else
			break;
	}

	if (c != NULL) {
		/* Where the root surface's corner is, relative to the
		 * frame corner. */
		ox = (gint)c->bw;
		oy = (gint)c->bw + GOWL_CLIENT_INSET_TOP(c);
		if (c->xdg_toplevel != NULL) {
			ox -= c->xdg_toplevel->base->geometry.x;
			oy -= c->xdg_toplevel->base->geometry.y;
		}

		/* A staged window's popup is kept inside its own stage
		 * cell.  A staged window keeps a c->mon but sits tens of
		 * thousands of pixels away from it; the monitor box would
		 * slide the popup across onto the person's real screen,
		 * drawn over their desktop and taking their clicks.  The
		 * stage output is exactly the window's frame (gowl-stage.c),
		 * so the box is that. */
		if (c->isstaged) {
			box.x = -ox;
			box.y = -oy;
			box.width = c->geom.width;
			box.height = c->geom.height;
			wlr_xdg_popup_unconstrain_from_box(popup, &box);
		} else if (c->mon != NULL) {
			box = c->mon->w;
			box.x -= c->geom.x + ox;
			box.y -= c->geom.y + oy;
			wlr_xdg_popup_unconstrain_from_box(popup, &box);
		}
	} else {
		/* A layer surface's popup: within its output, measured
		 * from where the surface is (dwl does the same). */
		struct wlr_layer_surface_v1 *lsurf =
			wlr_layer_surface_v1_try_from_wlr_surface(popup->parent);
		GowlLayerSurface *ls = lsurf != NULL ? lsurf->data : NULL;

		if (ls != NULL && ls->mon != NULL && ls->scene != NULL) {
			box = ls->mon->m;
			box.x -= ls->scene->node.x;
			box.y -= ls->scene->node.y;
			wlr_xdg_popup_unconstrain_from_box(popup, &box);
		}
	}
}

/**
 * on_popup_commit:
 *
 * Called on each commit of a popup surface until the initial one.
 * On the initial commit, creates the scene XDG surface under the
 * parent's popup tree, constrains the popup to the monitor bounds,
 * then stops listening to commits (the popup's destroy still ends the
 * rest).  Ported from dwl's commitpopup().
 */
static void
on_popup_commit(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_popup *popup;
	struct wlr_xdg_toplevel *toplevel;
	struct wlr_scene_tree *parent_tree;
	GowlPopup *p;

	p = wl_container_of(listener, p, commit);
	popup = p->popup;
	(void)data;

	if (!popup->base->initial_commit)
		return;

	if (popup->parent == NULL)
		goto done;

	parent_tree = (struct wlr_scene_tree *)popup->parent->data;
	if (parent_tree == NULL)
		goto done;

	/*
	 * A toplevel's popups go in its own popup tree, not straight in
	 * its frame.  The client places a popup relative to its window
	 * geometry, and the frame's corner is the border's: a menu came
	 * up a border width up and left of where it belonged, and under
	 * a floating desktop's title bar a whole bar's height too high,
	 * over the combo box that opened it.  The popup tree is kept where
	 * the window's content is (client_place_popups).  Not the content
	 * node itself: the clip set on that one would cut the popups.
	 */
	toplevel = wlr_xdg_toplevel_try_from_wlr_surface(popup->parent);
	if (toplevel != NULL) {
		GowlClient *c = (GowlClient *)toplevel->base->data;

		if (c != NULL && c->scene == parent_tree && c->popups != NULL) {
			parent_tree = c->popups;
			client_place_popups(c);
			wlr_scene_node_raise_to_top(&c->popups->node);
		}
	}

	popup->base->surface->data = wlr_scene_xdg_surface_create(
		parent_tree, popup->base);

	popup_unconstrain(popup);

done:
	/* Commits are of no more interest; the destroy takes the rest.
	 * Re-initialised so that destroy's remove is harmless. */
	wl_list_remove(&p->commit.link);
	wl_list_init(&p->commit.link);
}

/*
 * on_popup_reposition:
 *
 * xdg_popup.reposition: wlroots has computed the new geometry from the
 * new positioner and leaves the constraint to us -- without this a
 * popover that grows near a screen edge (or a staged window's, near
 * its cell's) opened off the output or across onto the next one.
 */
static void
on_popup_reposition(struct wl_listener *listener, void *data)
{
	GowlPopup *p;

	p = wl_container_of(listener, p, reposition);
	(void)data;

	popup_unconstrain(p->popup);
}

/*
 * on_popup_destroy:
 *
 * The popup is going: every listener of ours comes off its surface
 * and the popup before wlroots frees them (and asserts on any left).
 */
static void
on_popup_destroy(struct wl_listener *listener, void *data)
{
	GowlPopup *p;

	p = wl_container_of(listener, p, destroy);
	(void)data;

	wl_list_remove(&p->commit.link);
	wl_list_remove(&p->reposition.link);
	wl_list_remove(&p->destroy.link);
	g_free(p);
}

/* -----------------------------------------------------------
 * Layer shell map from wlr layer to gowl scene layer
 * ----------------------------------------------------------- */
static gint
layermap(enum zwlr_layer_shell_v1_layer layer)
{
	switch (layer) {
	case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND: return GOWL_SCENE_LAYER_BG;
	case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:     return GOWL_SCENE_LAYER_BOTTOM;
	case ZWLR_LAYER_SHELL_V1_LAYER_TOP:        return GOWL_SCENE_LAYER_TOP;
	case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:    return GOWL_SCENE_LAYER_OVERLAY;
	default:                                    return GOWL_SCENE_LAYER_TOP;
	}
}

/**
 * gowl_compositor_arrangelayers:
 *
 * Arranges all layer surfaces on monitor @m, computing exclusive
 * zones and updating the monitor's usable window area.
 * Ported from dwl's arrangelayers()/arrangelayer().
 */
void
gowl_compositor_arrangelayers(
	GowlCompositor *self,
	GowlMonitor    *m
){
	struct wlr_box usable_area;
	GList *l;
	gint pass;

	if (m == NULL || m->wlr_output == NULL)
		return;

	usable_area = m->m;

	/* Two-pass arrangement: exclusive first, then non-exclusive.
	 * wlr_scene_layer_surface_v1_configure() subtracts exclusive
	 * zones from usable_area when the surface has exclusive_zone > 0. */
	for (pass = 0; pass < 2; pass++) {
		for (l = m->layer_surfaces; l != NULL; l = l->next) {
			GowlLayerSurface *ls = (GowlLayerSurface *)l->data;

			if (ls->scene_layer_surface == NULL)
				continue;

			if (pass == 0 &&
			    ls->wlr_layer_surface->current.exclusive_zone <= 0)
				continue;
			if (pass == 1 &&
			    ls->wlr_layer_surface->current.exclusive_zone > 0)
				continue;

			wlr_scene_layer_surface_v1_configure(
				ls->scene_layer_surface, &m->m, &usable_area);
			/* Popups go where the surface went. */
			if (ls->popups != NULL)
				wlr_scene_node_set_position(&ls->popups->node,
					ls->scene->node.x, ls->scene->node.y);
		}
	}

	/* Subtract bar insets.  The active bar provider reports separate
	   top and bottom insets so a two-bar layout (top + bottom) shrinks
	   the usable area from both edges. */
	if (self->module_mgr != NULL) {
		gint top = 0, bottom = 0;
		gowl_module_manager_get_bar_insets(self->module_mgr, m,
		                                    &top, &bottom);
		if (top > 0) {
			usable_area.y += top;
			usable_area.height -= top;
		}
		if (bottom > 0)
			usable_area.height -= bottom;
	}

	/* If usable area changed, update window area, re-tile, and
	 * notify listeners via the `usable-area-changed' signal so
	 * integration layers (cmacs `--gowl` reflowing embedded app
	 * buffers, external bars tracking their available canvas) can
	 * react without polling. */
	if (!wlr_box_equal(&usable_area, &m->w)) {
		struct wlr_box old_w = m->w;
		m->w = usable_area;
		gowl_compositor_arrange(self, m);
		gowl_monitor_emit_usable_area_changed(
			m,
			old_w.x, old_w.y, old_w.width, old_w.height,
			usable_area.x, usable_area.y,
			usable_area.width, usable_area.height);
	}

	/* Check for keyboard-interactive layer surfaces (top, overlay) */
	for (l = m->layer_surfaces; l != NULL; l = l->next) {
		GowlLayerSurface *ls = (GowlLayerSurface *)l->data;

		if (!gowl_layer_takes_keyboard(
			    self->locked,
			    ls->mapped,
			    (guint32)ls->wlr_layer_surface
				->current.keyboard_interactive,
			    (gint)ls->wlr_layer_surface->current.layer))
			continue;

		/* Already granted and still focused: nothing to do.
		 * arrangelayers runs on every commit of the surface, and
		 * re-running the hand-off below would emit a redundant
		 * wl_keyboard.leave / .enter pair each time.  Clients see
		 * that churn (it is visible in WAYLAND_DEBUG traces), and
		 * a launcher that treats a leave as "dismiss me" would
		 * act on it. */
		if (self->exclusive_layer == ls
		    && self->wlr_seat->keyboard_state.focused_surface
		       == ls->wlr_layer_surface->surface)
			return;

		layer_grant_keyboard(self, ls, TRUE);
		return;
	}

	/* No keyboard-interactive surface left on this monitor.  If the
	 * grab holder lived here it has stopped asking for the keyboard
	 * (it committed keyboard_interactive = 0, or dropped below the
	 * TOP layer) -- release the grab and hand the keyboard back to
	 * the topmost client rather than leaving the seat focused on
	 * nothing. */
	if (self->exclusive_layer != NULL
	    && self->exclusive_layer->mon == m) {
		self->exclusive_layer = NULL;
		gowl_compositor_focus_client(self,
			focustop(self, self->selmon), TRUE);
	}
}

/*
 * layer_grant_keyboard:
 * @ls: a mapped layer surface that asks for the keyboard
 * @exclusive: %TRUE for keyboard_interactive = exclusive, which holds
 *   the keyboard until it unmaps or stops asking; %FALSE for on_demand,
 *   which only receives it (on map, or when clicked) and loses it to
 *   the next focus change like any window
 *
 * The one place a layer surface is given wl_keyboard focus.
 *
 * Exclusive: drop any previous grab before clearing client focus, so
 * the focus_client() guard does not refuse our own hand-off, then
 * claim the grab BEFORE notifying enter.  From here until the surface
 * unmaps, every other focus change is refused -- that is what keeps a
 * launcher from ending up visible but deaf when an arrange, a pointer
 * enter, or a host embedder tries to refocus a window a few
 * milliseconds later.
 *
 * On demand: it used to take that same grab, and a panel or dock that
 * declares on_demand (it wants typing only when the user picks it)
 * then held the keyboard for as long as it was up -- no click or key
 * binding could focus a window again.  Now it is refused like any
 * other focus change while the session is locked or another grab
 * holds, and given no grab of its own.
 */
static void
layer_grant_keyboard(
	GowlCompositor   *self,
	GowlLayerSurface *ls,
	gboolean          exclusive
){
	if (ls->wlr_layer_surface == NULL)
		return;
	if (exclusive) {
		self->exclusive_layer = NULL;
		gowl_compositor_focus_client(self, NULL, FALSE);
		self->exclusive_layer = ls;
	} else {
		if (self->locked || gowl_compositor_keyboard_is_grabbed(self))
			return;
		if (self->wlr_seat->keyboard_state.focused_surface
		    == ls->wlr_layer_surface->surface)
			return;
		gowl_compositor_focus_client(self, NULL, FALSE);
	}

	/* No held keys: the key that opened a launcher must not reach it
	 * as already pressed. */
	wlr_seat_keyboard_notify_enter(self->wlr_seat,
		ls->wlr_layer_surface->surface, NULL, 0, NULL);
}

/*
 * layer_focus_on_click:
 * @surface: the surface under the pointer at a button press, with no
 *   window there
 *
 * A press on an on-demand layer surface (a panel's search field, a
 * dock's run box) is the user picking it: it gets the keyboard, with
 * no grab, so a later click on a window takes it back.
 */
static void
layer_focus_on_click(
	GowlCompositor     *self,
	struct wlr_surface *surface
){
	struct wlr_layer_surface_v1 *lsurf;
	GowlLayerSurface *ls;

	lsurf = wlr_layer_surface_v1_try_from_wlr_surface(
		wlr_surface_get_root_surface(surface));
	if (lsurf == NULL)
		return;
	ls = (GowlLayerSurface *)lsurf->data;
	if (ls == NULL || ls->wlr_layer_surface == NULL)
		return;
	if (gowl_layer_focus_on_demand(self->locked, ls->mapped,
		    (guint32)lsurf->current.keyboard_interactive,
		    (gint)lsurf->current.layer, TRUE))
		layer_grant_keyboard(self, ls, FALSE);
}

/*
 * The scene layer a layer surface's popups belong in: its own, but at
 * least the TOP one, so a background or bottom surface's menu is not
 * under the windows.
 */
static struct wlr_scene_tree *
layer_popup_parent(GowlCompositor *self, enum zwlr_layer_shell_v1_layer layer)
{
	if (layer < ZWLR_LAYER_SHELL_V1_LAYER_TOP)
		return self->layers[GOWL_SCENE_LAYER_TOP];
	return self->layers[layermap(layer)];
}

/**
 * on_new_layer_surface:
 *
 * Called when a new layer shell surface is created.
 * Creates a GowlLayerSurface, registers lifecycle listeners, and
 * assigns it to the appropriate scene layer.
 * Ported from dwl's createlayersurface().
 */
static void
on_new_layer_surface(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_layer_surface_v1 *wlr_layer_surface;
	struct wlr_scene_tree *scene_layer;
	GowlLayerSurface *ls;
	GowlMonitor *m;

	self = wl_container_of(listener, self, new_layer_surface);
	wlr_layer_surface = (struct wlr_layer_surface_v1 *)data;

	/* Assign to selected monitor if not specified */
	if (wlr_layer_surface->output == NULL) {
		if (self->selmon == NULL || self->selmon->wlr_output == NULL) {
			wlr_layer_surface_v1_destroy(wlr_layer_surface);
			return;
		}
		wlr_layer_surface->output = self->selmon->wlr_output;
	}

	/* An output that is not a monitor (a stage output, one already on
	 * its way out): there is nowhere to put the surface, and one left
	 * unconfigured would wait for ever.  Closed, the client tries
	 * again on an output that exists. */
	m = (GowlMonitor *)wlr_layer_surface->output->data;
	if (m == NULL) {
		wlr_layer_surface_v1_destroy(wlr_layer_surface);
		return;
	}

	scene_layer = self->layers[layermap(wlr_layer_surface->pending.layer)];

	/* Create a GowlLayerSurface to wrap this layer surface */
	ls = (GowlLayerSurface *)g_object_new(GOWL_TYPE_LAYER_SURFACE, NULL);
	ls->wlr_layer_surface  = wlr_layer_surface;
	ls->mon                = m;
	ls->compositor         = self;
	ls->layer              = (gint)wlr_layer_surface->pending.layer;
	wlr_layer_surface->data = ls;

	/* Create the scene layer surface */
	ls->scene_layer_surface = wlr_scene_layer_surface_v1_create(
		scene_layer, wlr_layer_surface);
	ls->scene = ls->scene_layer_surface->tree;
	/* Its popups' tree, which on_popup_commit() finds through the
	 * surface's data (dwl's createlayersurface() does the same).
	 * Nothing set it, so a layer surface's popup -- a bar's menu, a
	 * launcher's completion list -- was never put in the scene: it
	 * mapped and was never seen. */
	ls->popups = wlr_scene_tree_create(layer_popup_parent(self,
		wlr_layer_surface->pending.layer));
	wlr_layer_surface->surface->data = ls->popups;
	/* NOTE: do NOT set ls->scene->node.data here.  The xytonode()
	 * tree walk casts all non-NULL node.data as GowlClient*, so
	 * storing a GowlLayerSurface* would cause a type confusion
	 * crash when the pointer hovers over a layer surface. Layer
	 * surface data is accessed via wlr_layer_surface->data or
	 * wl_container_of() instead. */

	/* Register surface event listeners */
	LISTEN(&wlr_layer_surface->surface->events.commit,
	       &ls->commit, on_layer_commit);
	LISTEN(&wlr_layer_surface->surface->events.unmap,
	       &ls->unmap, on_layer_unmap);
	LISTEN(&wlr_layer_surface->events.destroy,
	       &ls->destroy_surface, on_layer_destroy);

	/* Add to monitor's layer surface list */
	m->layer_surfaces = g_list_append(m->layer_surfaces, ls);

	/* Send enter event for the output */
	wlr_surface_send_enter(wlr_layer_surface->surface,
	                       wlr_layer_surface->output);

	g_debug("New layer surface on %s (layer %d)",
	        m->wlr_output->name, wlr_layer_surface->pending.layer);
}

/**
 * on_layer_commit:
 *
 * Called on every layer surface commit.  On initial commit,
 * arranges layers immediately.  On subsequent commits, handles
 * layer changes and re-arranges.
 * Ported from dwl's commitlayersurfacenotify().
 */
static void
on_layer_commit(struct wl_listener *listener, void *data)
{
	GowlLayerSurface *ls;
	GowlCompositor *self;
	struct wlr_scene_tree *target_layer;
	struct wlr_layer_surface_v1_state old_state;
	gboolean was_mapped;

	ls = wl_container_of(listener, ls, commit);
	self = ls->compositor;
	(void)data;

	if (ls->wlr_layer_surface->initial_commit) {
		/* Temporarily set current state to pending for initial arrange */
		old_state = ls->wlr_layer_surface->current;
		ls->wlr_layer_surface->current = ls->wlr_layer_surface->pending;
		gowl_compositor_arrangelayers(self, ls->mon);
		ls->wlr_layer_surface->current = old_state;
		return;
	}

	if (ls->wlr_layer_surface->current.committed == 0 &&
	    ls->mapped == ls->wlr_layer_surface->surface->mapped)
		return;
	was_mapped = ls->mapped;
	ls->mapped = ls->wlr_layer_surface->surface->mapped;

	/* Check if the surface moved to a different layer */
	target_layer = self->layers[layermap(
		ls->wlr_layer_surface->current.layer)];
	if (target_layer != ls->scene->node.parent) {
		wlr_scene_node_reparent(&ls->scene->node, target_layer);
		/* Its open menus with it: left behind, a bar moved to the
		 * overlay layer had them drawn, and clicked, underneath. */
		if (ls->popups != NULL)
			wlr_scene_node_reparent(&ls->popups->node,
				layer_popup_parent(self,
					ls->wlr_layer_surface->current.layer));
		ls->layer = (gint)ls->wlr_layer_surface->current.layer;
	}

	gowl_compositor_arrangelayers(self, ls->mon);

	if (!was_mapped && ls->mapped) {
		/* An on-demand drawer or launcher that just opened gets the
		 * keyboard, without the grab an exclusive one holds. */
		if (gowl_layer_focus_on_demand(self->locked, TRUE,
			    (guint32)ls->wlr_layer_surface
				->current.keyboard_interactive,
			    (gint)ls->wlr_layer_surface->current.layer, FALSE))
			layer_grant_keyboard(self, ls, FALSE);
		/* GowlLayerSurface::map was declared and documented and
		 * never emitted: a module waiting on it waited for ever. */
		g_signal_emit_by_name(ls, "map");
	}
}

/**
 * on_layer_unmap:
 *
 * Called when a layer surface is unmapped (hidden).
 * Ported from dwl's unmaplayersurfacenotify().
 */
static void
on_layer_unmap(struct wl_listener *listener, void *data)
{
	GowlLayerSurface *ls;
	GowlCompositor *self;

	ls = wl_container_of(listener, ls, unmap);
	self = ls->compositor;
	(void)data;

	ls->mapped = FALSE;
	wlr_scene_node_set_enabled(&ls->scene->node, FALSE);

	/* Release the keyboard grab first: while it is held every focus
	 * change below is refused, including the restore. */
	if (self->exclusive_layer == ls)
		self->exclusive_layer = NULL;

	/* Re-arrange, which also re-grants the keyboard to any other
	 * keyboard-interactive layer surface still up on this monitor
	 * (a second launcher, an on-screen keyboard). */
	if (ls->mon != NULL)
		gowl_compositor_arrangelayers(self, ls->mon);

	/* If this layer surface still had keyboard focus, restore client
	 * focus.  Already handled when arrangelayers found a successor
	 * or released the grab itself, hence the surface test. */
	if (ls->wlr_layer_surface->surface ==
	    self->wlr_seat->keyboard_state.focused_surface)
		gowl_compositor_focus_client(self,
			focustop(self, self->selmon), TRUE);

	gowl_compositor_motionnotify(self, 0);

	g_signal_emit_by_name(ls, "unmap");
}

/**
 * on_layer_destroy:
 *
 * Called when a layer surface is destroyed.
 * Removes listeners, removes from monitor list, frees GowlLayerSurface.
 * Ported from dwl's destroylayersurfacenotify().
 */
static void
on_layer_destroy(struct wl_listener *listener, void *data)
{
	GowlLayerSurface *ls;

	ls = wl_container_of(listener, ls, destroy_surface);
	(void)data;

	/* Never leave a dangling grab pointer: layer_grab_active() reads
	 * through it on every focus change, and a surface can be
	 * destroyed without a preceding unmap (client crash). */
	if (ls->compositor != NULL && ls->compositor->exclusive_layer == ls)
		ls->compositor->exclusive_layer = NULL;

	/* Remove event listeners */
	wl_list_remove(&ls->commit.link);
	wl_list_remove(&ls->unmap.link);
	wl_list_remove(&ls->destroy_surface.link);

	/* The popups' tree, and the surface's link to it: a popup created
	 * after this must find no parent tree, not a freed one. */
	if (ls->wlr_layer_surface != NULL
	    && ls->wlr_layer_surface->surface != NULL
	    && ls->wlr_layer_surface->surface->data == (void *)ls->popups)
		ls->wlr_layer_surface->surface->data = NULL;
	if (ls->popups != NULL) {
		wlr_scene_node_destroy(&ls->popups->node);
		ls->popups = NULL;
	}

	/* Remove from monitor's layer surface list */
	if (ls->mon != NULL)
		ls->mon->layer_surfaces = g_list_remove(
			ls->mon->layer_surfaces, ls);

	/* Whoever holds a reference past this (a module, a Lisp wrapper)
	 * is told now -- GowlLayerSurface::destroy was never emitted --
	 * and afterwards finds the wlroots pointers gone rather than
	 * dangling: they are freed when this returns. */
	g_signal_emit_by_name(ls, "destroy");
	ls->wlr_layer_surface = NULL;
	ls->scene_layer_surface = NULL;
	ls->scene = NULL;
	ls->mapped = FALSE;
	ls->mon = NULL;

	g_debug("Layer surface destroyed");
	g_object_unref(ls);
}

static void
on_new_xdg_decoration(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_toplevel_decoration_v1 *dec;
	GowlClient *c;

	(void)listener;
	dec = (struct wlr_xdg_toplevel_decoration_v1 *)data;
	c = (GowlClient *)dec->toplevel->base->data;
	c->decoration = dec;

	LISTEN(&dec->events.request_mode, &c->set_decoration_mode,
	       on_request_decoration_mode);
	LISTEN(&dec->events.destroy, &c->destroy_decoration,
	       on_destroy_decoration);

	on_request_decoration_mode(&c->set_decoration_mode, dec);
}

/**
 * on_request_decoration_mode:
 *
 * Called when a client requests a decoration mode change.
 * Forces server-side decorations, but only if the XDG surface
 * has been initialized (i.e. has received its initial commit).
 * Ported from dwl's requestdecorationmode().
 */
static void
on_request_decoration_mode(struct wl_listener *listener, void *data)
{
	GowlClient *c;

	c = wl_container_of(listener, c, set_decoration_mode);

	if (c->xdg_toplevel->base->initialized)
		wlr_xdg_toplevel_decoration_v1_set_mode(c->decoration,
			WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

/**
 * on_destroy_decoration:
 *
 * Called when the decoration object is destroyed by the client.
 * Cleans up the decoration pointer and removes listeners.
 */
static void
on_destroy_decoration(struct wl_listener *listener, void *data)
{
	GowlClient *c;

	c = wl_container_of(listener, c, destroy_decoration);
	c->decoration = NULL;

	wl_list_remove(&c->set_decoration_mode.link);
	wl_list_remove(&c->destroy_decoration.link);
}

/* -----------------------------------------------------------
 * Session lock callbacks
 * ----------------------------------------------------------- */

/**
 * on_new_session_lock:
 *
 * Called when a lock client (e.g. swaylock) acquires the session lock.
 * Enables the locked background, unfocuses all clients, and listens
 * for lock surface creation and unlock events.
 * Ported from dwl's locksession().
 *
 * Refused while another lock holds the session, a lock client's or a
 * module's: it would cover the prompt that is up, take its keys, and
 * its unlock would open a session it never locked.  One whose lock
 * client died may be taken over, which is how a restarted lock program
 * gets its prompt back on the sealed screen.
 */
static void
on_new_session_lock(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_session_lock_v1 *session_lock;

	self = wl_container_of(listener, self, new_session_lock);
	session_lock = (struct wlr_session_lock_v1 *)data;

	/* Reject if already locked; the client is told `finished'. */
	if (self->lock_holder == GOWL_LOCK_HOLDER_CLIENT
	    || self->lock_holder == GOWL_LOCK_HOLDER_MODULE) {
		g_message("lock: refused a second lock client; the session is "
		          "already locked");
		wlr_session_lock_v1_destroy(session_lock);
		return;
	}

	/* Enable locked background */
	wlr_scene_node_set_enabled(&self->locked_bg->node, TRUE);

	/* Drop any layer-surface keyboard grab before unfocusing: the
	 * lock client owns input from here, and a grab left standing
	 * would refuse both this clear and the restore on unlock.  The
	 * same for an X11 popup's keyboard grab (exclusive_focus), which
	 * the focus gate honours just as strictly. */
	self->exclusive_layer = NULL;
	self->exclusive_focus = NULL;

	/* Unfocus all clients */
	gowl_compositor_focus_client(self, NULL, FALSE);

	/* Releases go to the lock client from here (see set_locked). */
	gowl_text_input_forget_presses(self);

	/* Store lock reference */
	self->cur_lock = session_lock;
	self->locked = TRUE;
	self->lock_holder = GOWL_LOCK_HOLDER_CLIENT;

	/* The pointer leaves the desktop with the keyboard. */
	lock_take_pointer(self);

	/* Register lock event listeners */
	LISTEN(&session_lock->events.new_surface,
	       &self->lock_new_surface, on_lock_surface_create);
	LISTEN(&session_lock->events.destroy,
	       &self->lock_destroy, on_session_lock_destroy);
	LISTEN(&session_lock->events.unlock,
	       &self->lock_unlock, on_session_unlock);

	/* The backdrop is the only thing covering the desktop until the
	 * client's first frame arrives, so make sure it covers all of it. */
	backdrops_sync(self);

	/* Confirm lock to the client */
	wlr_session_lock_v1_send_locked(session_lock);

	gowl_compositor_notify_lock_state(self, TRUE);
	g_debug("Session locked");
}

/*
 * lock_give_keyboard:
 * @self: the compositor
 * @surface: a session-lock surface
 *
 * The one place a session-lock surface is given the keyboard, both
 * when it appears and when the surface that had it is gone.  No held
 * keys are sent: a key pressed while the lock engaged must not reach
 * the password prompt as already down.  tests/test-close-guard.sh
 * counts this as the single lock-surface call site.
 */
static void
lock_give_keyboard(
	GowlCompositor     *self,
	struct wlr_surface *surface
){
	wlr_seat_keyboard_notify_enter(self->wlr_seat, surface, NULL, 0, NULL);
}

/*
 * lock_focus_remaining_surface:
 *
 * Gives the keyboard to a tracked lock surface, preferring one on an
 * output in the layout.  Called when the surface that had it is gone.
 */
static void
lock_focus_remaining_surface(GowlCompositor *self)
{
	GowlLockSurface *ls;
	GowlLockSurface *pick = NULL;

	wl_list_for_each(ls, &self->lock_surfaces, link) {
		GowlMonitor *m;

		if (ls->surface == NULL || ls->surface->surface == NULL)
			continue;
		m = ls->surface->output != NULL
			? (GowlMonitor *)ls->surface->output->data : NULL;
		if (m != NULL && m->in_layout) {
			pick = ls;
			break;
		}
		if (pick == NULL)
			pick = ls;
	}
	if (pick == NULL)
		return;
	lock_give_keyboard(self, pick->surface->surface);
}

/*
 * A tracked lock surface has gone (the client dropped it, or the output
 * it belonged to was unplugged).  wlroots destroys its scene tree with
 * the surface, so there is nothing here but the bookkeeping.
 */
static void
on_lock_surface_destroy(struct wl_listener *listener, void *data)
{
	GowlLockSurface *ls;
	GowlCompositor *self;
	struct wlr_surface *focused;
	gboolean had_keyboard;

	(void)data;
	ls = wl_container_of(listener, ls, destroy);
	self = ls->compositor;
	focused = self->wlr_seat->keyboard_state.focused_surface;
	had_keyboard = focused == NULL || focused == ls->surface->surface;
	wl_list_remove(&ls->destroy.link);
	wl_list_remove(&ls->link);
	g_free(ls);

	/*
	 * The keyboard goes to the lock surface made last, so with two
	 * outputs it is usually the external's.  Unplug that one while
	 * locked and its surface goes with it -- and nothing gave the
	 * keyboard to the one left: a key reaches only the seat's focused
	 * surface while locked, and a click does nothing, so the password
	 * prompt on the laptop panel got no keys and the only way back in
	 * was a VT switch.  Hand it to a remaining surface on an output
	 * that is still in the layout.
	 */
	if (had_keyboard && self->cur_lock != NULL)
		lock_focus_remaining_surface(self);
}

/**
 * gowl_compositor_arrange_lock_surfaces:
 *
 * Move every lock surface onto its output's current box and tell the
 * client the size it should be drawing.
 *
 * Called from the layout change, because a display unplugged while the
 * screen is locked moves the ones beside it -- and a lock surface left
 * at the old coordinates is a hole in the lock exactly where the desktop
 * used to be.  A display plugged IN gets no surface until its client
 * makes one, which is what the opaque backdrop underneath is for.
 */
static void
gowl_compositor_arrange_lock_surfaces(GowlCompositor *self)
{
	GowlLockSurface *ls;

	if (self == NULL || self->cur_lock == NULL)
		return;

	wl_list_for_each(ls, &self->lock_surfaces, link) {
		GowlMonitor *m;

		if (ls->surface->output == NULL)
			continue;
		m = (GowlMonitor *)ls->surface->output->data;
		if (m == NULL || !m->in_layout)
			continue;
		wlr_scene_node_set_position(&ls->tree->node, m->m.x, m->m.y);
		wlr_session_lock_surface_v1_configure(ls->surface,
			(guint32)m->m.width, (guint32)m->m.height);
	}
}

/**
 * on_lock_surface_create:
 *
 * Called when the lock client creates a lock surface for an output.
 * Creates a scene tree for the lock surface in the block layer.
 */
static void
on_lock_surface_create(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;
	struct wlr_session_lock_surface_v1 *lock_surface;
	struct wlr_scene_tree *tree;
	GowlLockSurface *ls;
	GowlMonitor *m;

	self = wl_container_of(listener, self, lock_new_surface);
	lock_surface = (struct wlr_session_lock_surface_v1 *)data;

	/* Create scene surface in the block layer */
	tree = wlr_scene_subsurface_tree_create(
		self->layers[GOWL_SCENE_LAYER_BLOCK],
		lock_surface->surface);
	if (tree == NULL)
		return;

	/* Remembered, so a later layout change can move it: see
	 * gowl_compositor_arrange_lock_surfaces(). */
	ls = g_new0(GowlLockSurface, 1);
	ls->compositor = self;
	ls->surface    = lock_surface;
	ls->tree       = tree;
	LISTEN(&lock_surface->events.destroy, &ls->destroy,
	       on_lock_surface_destroy);
	wl_list_insert(&self->lock_surfaces, &ls->link);

	/* Position on the correct output */
	m = (GowlMonitor *)lock_surface->output->data;
	if (m != NULL) {
		wlr_scene_node_set_position(&tree->node, m->m.x, m->m.y);
		wlr_session_lock_surface_v1_configure(lock_surface,
			(guint32)m->m.width, (guint32)m->m.height);
	}

	/* Give the lock surface keyboard focus */
	lock_give_keyboard(self, lock_surface->surface);
}

/**
 * on_session_lock_destroy:
 *
 * Called when the lock client disconnects without unlocking.
 * The session stays locked.
 */
static void
on_session_lock_destroy(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;

	self = wl_container_of(listener, self, lock_destroy);
	(void)data;

	wl_list_remove(&self->lock_new_surface.link);
	wl_list_remove(&self->lock_destroy.link);
	wl_list_remove(&self->lock_unlock.link);

	self->cur_lock = NULL;
	self->lock_holder = GOWL_LOCK_HOLDER_ORPHANED;

	/*
	 * The session stays locked.  That is the protocol's central
	 * promise -- a lock program that crashes must not open the screen
	 * -- and the opaque backdrop underneath is what keeps it, which is
	 * why it is sized to the whole layout rather than left at 0x0.
	 *
	 * But a sealed screen with no password prompt on it has no way out
	 * short of a VT switch, so the lock program is started again.  The
	 * budget in lock_respawn_allowed() is what stops a lock binary that
	 * dies on startup from being restarted forever; when it runs out
	 * the session stays sealed and says so, which is the safe end of
	 * the trade.
	 */
	if (self->lock_override) {
		g_debug("Lock client destroyed (unlocking on purpose)");
		return;
	}
	g_warning("the lock client exited without unlocking; the session "
	          "stays locked");
	if (self->locked) {
		if (lock_respawn_allowed(self) && lock_spawn_command(self))
			g_message("restarted the lock program");
		else
			g_warning("could not put a lock screen back up -- unlock "
			          "from another VT with `loginctl unlock-session'");
	}
}

/**
 * on_session_unlock:
 *
 * Called when the lock client unlocks the session.
 * Disables the locked background, restores focus.
 */
static void
on_session_unlock(struct wl_listener *listener, void *data)
{
	GowlCompositor *self;

	self = wl_container_of(listener, self, lock_unlock);
	(void)data;

	wl_list_remove(&self->lock_new_surface.link);
	wl_list_remove(&self->lock_destroy.link);
	wl_list_remove(&self->lock_unlock.link);

	self->cur_lock = NULL;
	self->locked = FALSE;
	self->lock_holder = GOWL_LOCK_HOLDER_NONE;

	wlr_scene_node_set_enabled(&self->locked_bg->node, FALSE);
	gowl_compositor_clear_lock_frame(self, NULL);

	/* Restore the keyboard (a launcher's grab first) and the cursor. */
	lock_restore_input(self);

	gowl_compositor_notify_lock_state(self, FALSE);
	g_debug("Session unlocked");
}

void
gowl_compositor_scroll_to_client(GowlCompositor *self, GowlClient *c)
{
 GowlLayoutEntry *e;
 GowlLayoutProviderInterface *iface;
 if (c == NULL || c->mon == NULL) return;
 e = gowl_layout_get(self, c->mon);
 /* Not every entry's provider is a layout provider: one registered
  * with an arrange function may name a module only for its active
  * state (see gowl_layout_allows_overflow). */
 if (e == NULL || e->provider == NULL || !GOWL_IS_LAYOUT_PROVIDER(e->provider))
  return;
 iface = GOWL_LAYOUT_PROVIDER_GET_IFACE(e->provider);
 if (iface->focus_client != NULL) iface->focus_client(e->provider, c);
}

void
gowl_compositor_scroll_by(GowlCompositor *self, GowlMonitor *m, gint dx)
{
 GowlLayoutEntry *e;
 GowlLayoutProviderInterface *iface;
 if (m == NULL) m = self->selmon;
 e = gowl_layout_get(self, m);
 if (e == NULL || e->provider == NULL || !GOWL_IS_LAYOUT_PROVIDER(e->provider))
  return;
 iface = GOWL_LAYOUT_PROVIDER_GET_IFACE(e->provider);
 if (iface->scroll != NULL) iface->scroll(e->provider, m, dx);
}

/**
 * gowl_compositor_emit_module_event:
 * @self: a #GowlCompositor
 * @module: the module's name
 * @format: printf-style format for what happened
 * @...: arguments for @format
 *
 * Announces a module's change of state twice over: as the
 * #GowlCompositor::module-event signal, for an embedder, and as an
 * `EVENT MODULE TEXT' line to IPC subscribers when there is a socket.
 * Must be called on the compositor thread.
 */
void
gowl_compositor_emit_module_event(
	GowlCompositor *self,
	const gchar    *module,
	const gchar    *format,
	...
){
	g_autofree gchar *text = NULL;
	va_list args;

	g_return_if_fail(GOWL_IS_COMPOSITOR(self));
	g_return_if_fail(module != NULL && format != NULL);

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);

	g_signal_emit(self, compositor_signals[SIGNAL_MODULE_EVENT], 0,
	              module, text);
	if (self->ipc != NULL)
		gowl_ipc_push_event(self->ipc, "EVENT %s %s", module, text);
}
