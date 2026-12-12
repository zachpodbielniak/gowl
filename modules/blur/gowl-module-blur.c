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
 * Frosted glass and drop shadows.
 *
 * SINCE `window-backdrop', THE FROSTED PART IS ONE OF TWO.  The
 * liquid-glass module draws its node into the same place in the same
 * window's tree, so the two are alternatives rather than layers and that
 * setting picks which one draws.  The shadows are not part of that
 * choice: they are this module's alone, they have their own `shadow'
 * key, and they stay whichever backdrop is selected -- including none.
 *
 * Neither of these takes over the output the way the cube or the overview
 * do.  They add two nodes per window INSIDE that window's own scene tree
 * -- a blurred backdrop and a shadow, both below everything else the
 * client owns -- and otherwise leave the compositor alone.  That is why
 * this module has no sheet and no frame-by-frame drawing: once the nodes
 * are in place wlroots composites them, and the module only wakes up when
 * a window is placed or changes opacity.  A window an animation moves is
 * placed a step at a time; then the module only re-points its nodes -- the
 * backdrop cropped anew, the shadow stretched -- and draws the shadow
 * again once the window has landed.
 *
 * WHAT THE BLUR ACTUALLY BLURS, AND WHY IT MATTERS.
 *
 * It blurs the WALLPAPER, once, and shows a crop of that behind each
 * translucent window.  It does not blur other windows.  The honest
 * alternative -- capturing what is behind each translucent window
 * individually -- costs one full scene render per such window per frame,
 * which is three or four extra renders at sixty hertz for a look.  The
 * wallpaper approach costs one capture and one blur for as long as the
 * wallpaper stays put, and is indistinguishable in the common case of a
 * translucent terminal over the desktop.  Where it differs is a
 * translucent window over another window: you see blurred wallpaper
 * rather than a blurred version of the window below.  Documented, not
 * hidden.
 *
 * The shadows are analytic (gowl-blur-shadow.c): a blurred rectangle
 * evaluated in closed form rather than drawn and blurred, so they cost
 * one CPU pass per resize and nothing per frame.
 */

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-blur"

#include "gowl-blur-shadow.h"
#include "gowl-blur-geom.h"

#include "core/gowl-core-private.h"
#include "core/gowl-compositor.h"
#include "core/gowl-monitor.h"
#include "core/gowl-client.h"
#include "core/gowl-effects.h"
#include "core/gowl-frame-sink.h"
#include "config/gowl-config.h"
#include "boxed/gowl-color.h"
#include "fx/gowl-fx.h"

#include <drm_fourcc.h>
#include <wlr/render/allocator.h>
#include <wlr/render/swapchain.h>
#include "interfaces/gowl-scene-effect.h"
#include "interfaces/gowl-shutdown-handler.h"

#include <math.h>
#include <string.h>

#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

#include <gmodule.h>

/* Below this a window is opaque enough that a blurred backdrop would
 * never show through it. */
#define GOWL_BLUR_MIN_TRANSPARENCY 0.985

#define GOWL_TYPE_MODULE_BLUR (gowl_module_blur_get_type())
G_DECLARE_FINAL_TYPE(GowlModuleBlur, gowl_module_blur, GOWL, MODULE_BLUR,
                     GowlModule)

/**
 * GowlBlurBackdrop:
 *
 * One output's blurred wallpaper, as a buffer the scene can crop from.
 *
 * A buffer rather than a texture because the consumers are scene nodes,
 * not a shader: each translucent window shows a different rectangle of
 * the same image, which is exactly what wlr_scene_buffer's source box is
 * for.
 */
typedef struct {
	GowlMonitor       *monitor;      /* unowned */
	struct wlr_buffer *buffer;       /* locked */
	guint32            tags;         /* what was showing when it was made */
	gint               width, height;
	guint64            serial;       /* which blur this is: each build's own */
	/*
	 * Our OWN swapchain, not the output's.
	 *
	 * The backdrop is held for as long as the tag set does not change,
	 * which is a very long time in frame terms.  Holding a slot of the
	 * OUTPUT's swapchain for that long is wrong twice over: it takes a
	 * buffer permanently out of the rotation the output needs to
	 * present, and it ties the backdrop's contents to a pool the
	 * compositor keeps drawing the live desktop into.  If that slot is
	 * ever handed back out -- a swapchain recreated on a mode or format
	 * change, a lock dropped, a scanout path that does not consult the
	 * lock -- the backdrop stops being blurred wallpaper and becomes a
	 * photograph of whatever was on screen at that moment, windows and
	 * all.  On a tag switch, that is the tag you just left, showing
	 * through every translucent window on the tag you arrived at.
	 *
	 * GowlFxSheet in the same layer already allocates its own; this
	 * follows it.
	 */
	struct wlr_swapchain *swapchain;
	/* Which KERNEL this picture was softened with.  Without it,
	 * switching between blur and bokeh -- or moving any of their knobs
	 * -- changed nothing on screen until the next tag switch, because
	 * the only other thing that makes a backdrop stale is its size or
	 * its tags. */
	guint64            kernel_gen;
	/* The output's rotation and wallpaper this was captured under.  The
	 * size alone misses a half turn, which keeps it, and a new
	 * wallpaper, which nothing but the wallpaper module knows about. */
	GowlFxCaptureKey   key;
} GowlBlurBackdrop;

/*
 * How the one output-sized picture is softened.
 *
 * Two kernels, and `window-backdrop' picks: a box blur (`blur') or a
 * lens (`bokeh').  Both produce exactly the same thing -- one
 * output-sized texture that every window crops a piece out of -- which
 * is why bokeh is a second kernel here rather than a ninth module with
 * its own wallpaper capture, its own swapchain and its own copy of the
 * host half.
 *
 * Compared with memcmp(), so a knob nobody remembered to check cannot
 * leave the old picture on screen.
 */
typedef struct {
	gboolean          bokeh;
	gint              downscale;
	gint              passes;
	gdouble           brightness;
	GowlFxBokehParams lens;
} GowlBlurKernel;

struct _GowlModuleBlur {
	GowlModule  parent_instance;
	GWeakRef    compositor;
	GowlFxGl   *gl;
	gboolean    gl_tried;
	GList      *backdrops;   /* GowlBlurBackdrop* */
	gboolean    capturing;
	guint64     serial;      /* the last backdrop built */
	GowlBlurKernel kernel;
	gboolean    kernel_known;
	guint64     kernel_gen;
};

static gboolean
blur_style_is_ours(GowlBackdropStyle style)
{
	return style == GOWL_BACKDROP_BLUR || style == GOWL_BACKDROP_BOKEH;
}

/*
 * Read the kernel out of the config; %TRUE when it changed.
 *
 * The brightness is in here too, and it is not decoration: the box blur
 * ships at 0.9 because a blurred wallpaper behind text wants holding
 * back, and the bokeh ships at 1.0 because its whole point is that
 * bright things stay bright.
 */
static gboolean
blur_read_kernel(GowlModuleBlur *mod, GowlConfig *config)
{
	GowlBlurKernel k;

	memset(&k, 0, sizeof(k));
	k.bokeh = gowl_config_get_backdrop_style(config) == GOWL_BACKDROP_BOKEH;
	if (k.bokeh) {
		gowl_fx_bokeh_params_init(&k.lens);
		k.lens.radius    = (gfloat)gowl_config_get_bokeh_radius(config);
		k.lens.downscale = gowl_config_get_bokeh_downscale(config);
		k.lens.samples   = gowl_config_get_bokeh_samples(config);
		k.lens.blades    = gowl_config_get_bokeh_blades(config);
		k.lens.rotation  = (gfloat)gowl_config_get_bokeh_rotation(config);
		k.lens.highlight = (gfloat)gowl_config_get_bokeh_highlight(config);
		k.lens.threshold = (gfloat)gowl_config_get_bokeh_threshold(config);
		k.lens.edge      = (gfloat)gowl_config_get_bokeh_edge(config);
		k.brightness     = gowl_config_get_bokeh_brightness(config);
	} else {
		k.downscale  = gowl_config_get_blur_downscale(config);
		k.passes     = gowl_config_get_blur_passes(config);
		k.brightness = gowl_config_get_blur_brightness(config);
	}

	if (mod->kernel_known && memcmp(&k, &mod->kernel, sizeof(k)) == 0)
		return FALSE;
	mod->kernel = k;
	mod->kernel_known = TRUE;
	mod->kernel_gen++;
	return TRUE;
}

/* Per-client decoration, hung off the client so it lives and dies with
 * it and needs no separate bookkeeping. */
#define GOWL_BLUR_DATA_KEY "gowl-blur-nodes"

typedef struct {
	struct wlr_scene_buffer *shadow;
	struct wlr_scene_buffer *backdrop;
	/* On each node's destroy signal for as long as it lives, so a node
	 * that goes with the client's tree clears its pointer here: a pointer
	 * that is set always names a live node.  blur_client_event() says why
	 * the module cannot simply know. */
	struct wl_listener       shadow_destroy;
	struct wl_listener       backdrop_destroy;
	/* What the current shadow was drawn for, so it is only redrawn when
	 * something it depends on has actually changed. */
	gint    shadow_w, shadow_h, shadow_radius;
	gdouble shadow_opacity;
	/* Which blur of the wallpaper the backdrop shows (GowlBlurBackdrop's
	 * serial), so its buffer is only set again when there is a new one. */
	guint64 backdrop_serial;
} GowlBlurNodes;

static void blur_effect_init(GowlSceneEffectInterface *iface);
static void blur_shutdown_init(GowlShutdownHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleBlur, gowl_module_blur, GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_SCENE_EFFECT, blur_effect_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_SHUTDOWN_HANDLER, blur_shutdown_init))

/* ── Plumbing ────────────────────────────────────────────────────── */

static void
blur_on_shadow_destroy(struct wl_listener *listener, void *data)
{
	GowlBlurNodes *nodes;

	(void)data;
	nodes = wl_container_of(listener, nodes, shadow_destroy);
	wl_list_remove(&listener->link);
	nodes->shadow = NULL;
}

static void
blur_on_backdrop_destroy(struct wl_listener *listener, void *data)
{
	GowlBlurNodes *nodes;

	(void)data;
	nodes = wl_container_of(listener, nodes, backdrop_destroy);
	wl_list_remove(&listener->link);
	nodes->backdrop = NULL;
}

/* Take @buf (which may be NULL) as the shadow, and follow its lifetime. */
static void
blur_set_shadow(GowlBlurNodes *nodes, struct wlr_scene_buffer *buf)
{
	nodes->shadow = buf;
	if (buf == NULL)
		return;
	nodes->shadow_destroy.notify = blur_on_shadow_destroy;
	wl_signal_add(&buf->node.events.destroy, &nodes->shadow_destroy);
}

/* Take @buf (which may be NULL) as the backdrop, and follow its lifetime. */
static void
blur_set_backdrop(GowlBlurNodes *nodes, struct wlr_scene_buffer *buf)
{
	nodes->backdrop = buf;
	if (buf == NULL)
		return;
	nodes->backdrop_destroy.notify = blur_on_backdrop_destroy;
	wl_signal_add(&buf->node.events.destroy, &nodes->backdrop_destroy);
}

/* Stop following the nodes and leave them where they are, in a tree that
 * is about to be destroyed with them in it. */
static void
blur_forget_nodes(GowlBlurNodes *nodes)
{
	if (nodes->shadow != NULL) {
		wl_list_remove(&nodes->shadow_destroy.link);
		nodes->shadow = NULL;
	}
	if (nodes->backdrop != NULL) {
		wl_list_remove(&nodes->backdrop_destroy.link);
		nodes->backdrop = NULL;
	}
}

static void
blur_nodes_free(gpointer data)
{
	GowlBlurNodes *nodes = data;

	/*
	 * A node that went with the client's tree has already cleared its
	 * pointer through its destroy listener, so whatever is still set here
	 * is alive -- the module being disabled, or a window whose effects
	 * are reset while its tree stays -- and must go by hand.  Each
	 * listener takes itself off as its node goes.
	 */
	if (nodes->shadow != NULL)
		wlr_scene_node_destroy(&nodes->shadow->node);
	if (nodes->backdrop != NULL)
		wlr_scene_node_destroy(&nodes->backdrop->node);
	g_free(nodes);
}

static GowlBlurNodes *
blur_nodes(GowlClient *c, gboolean create)
{
	GowlBlurNodes *nodes = g_object_get_data(G_OBJECT(c), GOWL_BLUR_DATA_KEY);

	if (nodes == NULL && create) {
		nodes = g_new0(GowlBlurNodes, 1);
		g_object_set_data_full(G_OBJECT(c), GOWL_BLUR_DATA_KEY, nodes,
		                       blur_nodes_free);
	}
	return nodes;
}

static void
blur_clear_nodes(GowlClient *c)
{
	if (g_object_get_data(G_OBJECT(c), GOWL_BLUR_DATA_KEY) != NULL)
		g_object_set_data(G_OBJECT(c), GOWL_BLUR_DATA_KEY, NULL);
}

static void
blur_ensure_gl(GowlModuleBlur *mod, GowlCompositor *self)
{
	if (mod->gl != NULL || mod->gl_tried)
		return;
	if (self == NULL || self->renderer == NULL)
		return;

	mod->gl_tried = TRUE;
	mod->gl = gowl_fx_gl_new(self->renderer);
}

static void
blur_backdrop_free(GowlBlurBackdrop *bd)
{
	if (bd == NULL)
		return;
	if (bd->buffer != NULL)
		wlr_buffer_unlock(bd->buffer);
	g_clear_pointer(&bd->swapchain, wlr_swapchain_destroy);
	g_free(bd);
}

static void
blur_drop_backdrops(GowlModuleBlur *mod)
{
	g_list_free_full(mod->backdrops, (GDestroyNotify)blur_backdrop_free);
	mod->backdrops = NULL;
}

static GowlBlurBackdrop *
blur_backdrop_for(GowlModuleBlur *mod, GowlMonitor *m)
{
	GList *l;

	for (l = mod->backdrops; l != NULL; l = l->next) {
		GowlBlurBackdrop *bd = l->data;

		if (bd->monitor == m)
			return bd;
	}
	return NULL;
}

/* ── The blurred wallpaper ───────────────────────────────────────── */

/*
 * Capture the desktop with every window hidden, blur it, and keep the
 * result as a buffer.
 *
 * Keyed on the tag set as well as the output, because per-tag wallpapers
 * mean the answer changes when the tags do -- and a blurred backdrop
 * showing the previous tag's wallpaper is exactly the sort of thing
 * nobody notices in review and everybody notices on screen.
 */
/*
 * A buffer of our own to keep the blurred wallpaper in.
 *
 * Modelled on GowlFxSheet: the output's render format first, falling
 * back to plain opaque 8888, which every GBM allocator can produce even
 * when a driver refuses the output's format for an off-screen buffer.
 */
static struct wlr_buffer *
blur_acquire_buffer(GowlCompositor *self, GowlMonitor *m, GowlBlurBackdrop *bd)
{
	struct wlr_output *output = m->wlr_output;
	gint               width, height;

	if (output == NULL || self->allocator == NULL)
		return NULL;

	/*
	 * UPRIGHT, like the capture it holds: the backdrop node is a scene
	 * buffer in the window's tree, in layout coordinates, and the output
	 * rotates it on the way out.  Sizing this from output->width and
	 * ->height -- the mode's, in the panel's own orientation -- squeezed
	 * a sideways picture into it on a rotated screen.
	 */
	gowl_fx_capture_size(m, 1, &width, &height);
	if (width <= 0 || height <= 0)
		return NULL;

	/* Reallocate when the output changed shape under us; a stale
	 * swapchain hands back a buffer of the wrong size. */
	if (bd->swapchain != NULL
	    && (bd->width != width || bd->height != height))
		g_clear_pointer(&bd->swapchain, wlr_swapchain_destroy);

	if (bd->swapchain == NULL) {
		struct wlr_drm_format format;
		uint64_t              modifier = DRM_FORMAT_MOD_INVALID;

		memset(&format, 0, sizeof(format));
		format.format    = output->render_format;
		format.len       = 1;
		format.capacity  = 1;
		format.modifiers = &modifier;

		bd->swapchain = wlr_swapchain_create(self->allocator,
			width, height, &format);
		if (bd->swapchain == NULL) {
			format.format = DRM_FORMAT_XRGB8888;
			bd->swapchain = wlr_swapchain_create(self->allocator,
				width, height, &format);
		}
		if (bd->swapchain == NULL)
			return NULL;
	}

	return wlr_swapchain_acquire(bd->swapchain);
}

static gboolean
blur_build_backdrop(GowlModuleBlur *mod, GowlCompositor *self, GowlMonitor *m,
                     GowlBlurBackdrop *bd)
{
	GowlFxVis         *vis;
	GowlFxTexture      raw;
	GowlFxTexture      soft;
	struct wlr_buffer *out = NULL;
	GowlFxPass        *pass;
	GowlFxQuad         quad;
	gboolean           ok = FALSE;
	gint               i;

	memset(&raw, 0, sizeof(raw));
	memset(&soft, 0, sizeof(soft));

	mod->capturing = TRUE;
	vis = gowl_fx_vis_begin();

	/* Everything except the background layers.  What is left is the
	 * wallpaper, which is what gets blurred. */
	gowl_fx_vis_hide_layer(vis, self, GOWL_SCENE_LAYER_TILE, FALSE);
	gowl_fx_vis_hide_layer(vis, self, GOWL_SCENE_LAYER_FLOAT, FALSE);
	gowl_fx_vis_hide_layer(vis, self, GOWL_SCENE_LAYER_TOP, FALSE);
	gowl_fx_vis_hide_layer(vis, self, GOWL_SCENE_LAYER_FS, FALSE);
	gowl_fx_vis_hide_layer(vis, self, GOWL_SCENE_LAYER_OVERLAY, FALSE);
	gowl_fx_vis_hide_layer(vis, self, GOWL_SCENE_LAYER_BLOCK, FALSE);
	/*
	 * And the effect sheets, which the layer sweep above cannot reach:
	 * they hang off scene->tree beside the layers, and one holds an
	 * opaque picture of the desktop WITH its windows.  Without this a
	 * backdrop rebuilt during a cube or expo animation captured the tag
	 * being left and cached it as the current one.
	 */
	gowl_fx_vis_hide_sheets(vis);
	for (i = 0; i < 4; i++) {
		if (self->rec_indicator[i] != NULL)
			gowl_fx_vis_set(vis, &self->rec_indicator[i]->node, FALSE);
	}
	if (m->fullscreen_bg != NULL)
		gowl_fx_vis_set(vis, &m->fullscreen_bg->node, FALSE);

	if (gowl_fx_capture(mod->gl, self, m, &raw, 1)) {
		out = blur_acquire_buffer(self, m, bd);
		ok = out != NULL;
	}

	gowl_fx_vis_restore(vis);
	mod->capturing = FALSE;

	if (!ok) {
		gowl_fx_texture_drop(mod->gl, &raw);
		if (out != NULL)
			wlr_buffer_unlock(out);
		return FALSE;
	}

	blur_read_kernel(mod, self->config);
	if (mod->kernel.bokeh) {
		ok = gowl_fx_texture_bokeh(mod->gl, &soft, &raw, &mod->kernel.lens);
		/* A driver that could not build the bokeh shader still gets a
		 * backdrop: the box blur is not what was asked for, but it is a
		 * great deal closer to it than nothing behind the window. */
		if (!ok)
			ok = gowl_fx_texture_blur(mod->gl, &soft, &raw, 2, 3);
	} else {
		ok = gowl_fx_texture_blur(mod->gl, &soft, &raw,
		                          mod->kernel.downscale,
		                          mod->kernel.passes);
	}

	/* Draw the blurred texture back into the buffer the scene will
	 * sample, at the output's full size. */
	if (ok) {
		pass = gowl_fx_pass_begin(mod->gl, out);
		if (pass != NULL) {
			gdouble bright = mod->kernel.brightness;
			gfloat  clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

			gowl_fx_pass_clear(pass, clear);
			gowl_fx_quad_init(&quad);
			quad.texture = soft.tex;
			quad.tint[0] = (gfloat)bright;
			quad.tint[1] = (gfloat)bright;
			quad.tint[2] = (gfloat)bright;
			gowl_fx_pass_quad(pass, &quad);
			gowl_fx_pass_end(pass);
		} else {
			ok = FALSE;
		}
	}

	gowl_fx_texture_drop(mod->gl, &raw);
	gowl_fx_texture_drop(mod->gl, &soft);

	if (!ok) {
		wlr_buffer_unlock(out);
		return FALSE;
	}

	if (bd->buffer != NULL)
		wlr_buffer_unlock(bd->buffer);
	bd->buffer = out;
	bd->tags   = m->tagset[m->seltags];
	bd->width  = out->width;
	bd->height = out->height;
	/* A new blur, so every backdrop showing the last one is re-pointed --
	 * and only then, which is what the serial is for. */
	bd->serial = ++mod->serial;
	bd->kernel_gen = mod->kernel_gen;
	gowl_fx_capture_key_take(&bd->key, m);
	return TRUE;
}

static GowlBlurBackdrop *
blur_ensure_backdrop(GowlModuleBlur *mod, GowlCompositor *self, GowlMonitor *m)
{
	GowlBlurBackdrop *bd = blur_backdrop_for(mod, m);
	gboolean stale;
	gint     out_w, out_h;

	if (bd == NULL) {
		bd = g_new0(GowlBlurBackdrop, 1);
		bd->monitor = m;
		mod->backdrops = g_list_prepend(mod->backdrops, bd);
	}

	blur_read_kernel(mod, self->config);
	gowl_fx_capture_size(m, 1, &out_w, &out_h);
	stale = gowl_blur_backdrop_stale(bd->buffer != NULL,
	                                 bd->tags, m->tagset[m->seltags],
	                                 bd->width, bd->height,
	                                 out_w, out_h)
	        || !gowl_fx_capture_key_matches(&bd->key, m)
	        || bd->kernel_gen != mod->kernel_gen;

	if (stale && !blur_build_backdrop(mod, self, m, bd))
		return NULL;
	return bd->buffer != NULL ? bd : NULL;
}

/* ── Per-client decoration ───────────────────────────────────────── */

static gboolean
blur_client_eligible(GowlClient *c)
{
	/* Fullscreen windows cover the wallpaper entirely, so neither
	 * decoration could be seen; embedder-pinned ones are placed by
	 * somebody else and must not gain nodes they did not ask for. */
	return c != NULL && c->scene != NULL && !c->isfullscreen
	       && !gowl_fx_client_is_pinned(c);
}

/*
 * Work from the frame as DRAWN, not from c->geom.
 *
 * A layout that allows overflow (scrolling) leaves c->geom unclipped on
 * purpose -- it is the window's place in a strip wider than the screen --
 * and a floating window dragged half off the monitor is never clipped at
 * all.  Either way c->geom can describe a rectangle that is largely not on
 * this output, while c->frame is where the compositor actually put the
 * scene node.  Handing the former to wlroots as a source box is what
 * aborted the session.  And while an animation moves the window, c->geom
 * is where it is going and c->frame where it is now, which is what the
 * decorations have to match.  Before the window is first drawn there is
 * no frame, and its geometry is all there is.
 */
static struct wlr_box
blur_drawn_frame(GowlClient *c)
{
	if (c->frame.width > 0 && c->frame.height > 0)
		return c->frame;
	return c->geom;
}

/* Whether the window has come to rest: no effect presents it at a
 * geometry of its own.  client_placed is told; the other hooks ask. */
static gboolean
blur_settled(GowlClient *c)
{
	return !gowl_effects_has_geometry(c);
}

/*
 * The shadow, around the frame as drawn and offset so the light appears
 * to come from above.
 *
 * Drawing it is the one expensive thing in an otherwise free effect -- a
 * CPU pass over every pixel of it -- so it is drawn only when something
 * the picture depends on has changed, and only for a window at rest
 * (@settled).  A window being dragged changes position every frame and
 * size never.  One an animation is moving changes size on every step: the
 * picture it already has is stretched over each frame instead, and drawn
 * again for the size it lands at.  A window with no shadow yet gets one
 * drawn for where it is going.
 */
static void
blur_apply_shadow(GowlModuleBlur *mod, GowlCompositor *self, GowlClient *c,
                   GowlBlurNodes *nodes, const struct wlr_box *frame,
                   gboolean settled)
{
	gint    radius = gowl_config_get_shadow_radius(self->config);
	gdouble opacity = gowl_config_get_shadow_opacity(self->config);
	gint    pad, width, height, draw_w, draw_h;
	gdouble rgb[3] = { 0.0, 0.0, 0.0 };

	if (!gowl_config_get_shadow(self->config) || radius <= 0
	    || (c->rule_flags & GOWL_CLIENT_RULE_NO_SHADOW)
	    || opacity <= 0.0 || frame->width <= 0 || frame->height <= 0) {
		if (nodes->shadow != NULL) {
			wlr_scene_node_destroy(&nodes->shadow->node);
			nodes->shadow = NULL;
		}
		return;
	}

	/* The size a new picture would be drawn for. */
	draw_w = frame->width;
	draw_h = frame->height;
	if (!settled && c->geom.width > 0 && c->geom.height > 0) {
		draw_w = c->geom.width;
		draw_h = c->geom.height;
	}

	if (nodes->shadow == NULL
	    || nodes->shadow_radius != radius
	    || nodes->shadow_opacity != opacity
	    || (settled && (nodes->shadow_w != draw_w
	                    || nodes->shadow_h != draw_h))) {
		const gchar *spec = gowl_config_get_shadow_color(self->config);
		GowlColor *color = spec != NULL ? gowl_color_new_from_hex(spec) : NULL;
		guint8 *pixels;
		struct wlr_buffer *buffer;

		if (color != NULL) {
			rgb[0] = color->r;
			rgb[1] = color->g;
			rgb[2] = color->b;
			gowl_color_free(color);
		}

		if (nodes->shadow != NULL) {
			wlr_scene_node_destroy(&nodes->shadow->node);
			nodes->shadow = NULL;
		}

		pad    = radius * 2;
		width  = draw_w + pad * 2;
		height = draw_h + pad * 2;
		pixels = gowl_blur_shadow_render(
			width, height, (gdouble)pad, (gdouble)pad,
			(gdouble)draw_w, (gdouble)draw_h,
			(gdouble)radius, (gdouble)MAX(0, (gint)c->bw) + 6.0,
			opacity, rgb);
		if (pixels == NULL)
			return;
		buffer = gowl_raw_buffer_create(pixels, width, height, width * 4);
		g_free(pixels);
		if (buffer == NULL)
			return;

		blur_set_shadow(nodes, wlr_scene_buffer_create(c->scene, buffer));
		wlr_buffer_drop(buffer);
		if (nodes->shadow == NULL)
			return;
		nodes->shadow_w = draw_w;
		nodes->shadow_h = draw_h;
		nodes->shadow_radius = radius;
		nodes->shadow_opacity = opacity;
	}

	/* Over the frame as drawn: the picture's own size once the window is
	 * at rest, stretched to each step while it moves. */
	pad = nodes->shadow_radius * 2;
	wlr_scene_buffer_set_dest_size(nodes->shadow, frame->width + pad * 2,
	                               frame->height + pad * 2);
	wlr_scene_node_set_position(&nodes->shadow->node,
	                            -pad + gowl_config_get_shadow_offset_x(self->config),
	                            -pad + gowl_config_get_shadow_offset_y(self->config));
}

static void
blur_apply_backdrop(GowlModuleBlur *mod, GowlCompositor *self, GowlClient *c,
                     GowlBlurNodes *nodes, const struct wlr_box *frame)
{
	GowlBlurBackdrop *bd;
	struct wlr_fbox   src;
	struct wlr_box    vis;

	/*
	 * `window-backdrop' picks between this and the liquid-glass module,
	 * which draws its node into the same place in the same tree.  Both
	 * being switched on does not layer them -- it hides one behind the
	 * other while still paying for both -- so this stands down unless
	 * the blur is what was asked for.  The older boolean `blur' key
	 * still switches this off outright whatever the style is.
	 *
	 * `bokeh' is the same node built with the other kernel, so it is
	 * this module's too.
	 */
	if (!blur_style_is_ours(gowl_config_get_backdrop_style(self->config))
	    || !gowl_config_get_blur(self->config)
	    || (c->rule_flags & GOWL_CLIENT_RULE_NO_BLUR)
	    || c->alpha >= GOWL_BLUR_MIN_TRANSPARENCY
	    || c->mon == NULL) {
		if (nodes->backdrop != NULL) {
			wlr_scene_node_destroy(&nodes->backdrop->node);
			nodes->backdrop = NULL;
		}
		return;
	}

	bd = blur_ensure_backdrop(mod, self, c->mon);
	if (bd == NULL)
		return;

	/*
	 * A new node shows the current blur; one already there is re-pointed
	 * only when the wallpaper has been blurred again.  Setting a buffer
	 * drops the texture the scene made from the last one, and this runs
	 * on every step of an animation.
	 */
	if (nodes->backdrop == NULL) {
		blur_set_backdrop(nodes,
		                  wlr_scene_buffer_create(c->scene, bd->buffer));
		if (nodes->backdrop == NULL)
			return;
		nodes->backdrop_serial = bd->serial;
	} else if (nodes->backdrop_serial != bd->serial) {
		wlr_scene_buffer_set_buffer(nodes->backdrop, bd->buffer);
		nodes->backdrop_serial = bd->serial;
	}

	if (!gowl_blur_backdrop_box(frame, &c->mon->m, bd->width, bd->height,
	                            &src, &vis)) {
		wlr_scene_node_set_enabled(&nodes->backdrop->node, FALSE);
		return;
	}
	wlr_scene_node_set_enabled(&nodes->backdrop->node, TRUE);

	wlr_scene_buffer_set_source_box(nodes->backdrop, &src);
	wlr_scene_buffer_set_dest_size(nodes->backdrop, vis.width, vis.height);
	/* The node is a child of c->scene, which sits at the frame origin. */
	wlr_scene_node_set_position(&nodes->backdrop->node,
	                            vis.x - frame->x, vis.y - frame->y);
}

/*
 * The shadow at the very bottom of the window's tree and the backdrop
 * straight above it: both under everything the client draws, the backdrop
 * over the shadow, which is outside the window's rectangle anyway.  Only
 * what is out of place is moved -- a move damages the node, and this runs
 * on every step of an animation.
 */
static void
blur_restack(GowlBlurNodes *nodes)
{
	if (nodes->shadow != NULL)
		wlr_scene_node_lower_to_bottom(&nodes->shadow->node);
	if (nodes->backdrop == NULL)
		return;
	if (nodes->shadow != NULL)
		wlr_scene_node_place_above(&nodes->backdrop->node,
		                           &nodes->shadow->node);
	else
		wlr_scene_node_lower_to_bottom(&nodes->backdrop->node);
}

static void
blur_update_client(GowlModuleBlur *mod, GowlCompositor *self, GowlClient *c,
                    gboolean settled)
{
	GowlBlurNodes  *nodes;
	struct wlr_box  frame;

	blur_ensure_gl(mod, self);
	if (mod->gl == NULL || self->config == NULL || self->locked)
		return;

	if (!blur_client_eligible(c)) {
		blur_clear_nodes(c);
		return;
	}

	frame = blur_drawn_frame(c);
	nodes = blur_nodes(c, TRUE);
	blur_apply_shadow(mod, self, c, nodes, &frame, settled);
	blur_apply_backdrop(mod, self, c, nodes, &frame);
	blur_restack(nodes);
}

/* ── Hooks ───────────────────────────────────────────────────────── */

/*
 * Never claims an event, and has no use for GEOMETRY: that stops at the
 * first provider to claim it, which for every tile is the animation module
 * sorted ahead of this one, so the decorations never heard of a resize
 * from it.  Where a window is drawn arrives through client_placed below,
 * which every provider gets.  What is left here is a window a tag switch
 * reveals (the wallpaper behind it may be another tag's now), the end of
 * a drag, and letting go.
 */
static gboolean
blur_client_event(GowlSceneEffect *effect, GowlCompositor *self, GowlClient *c,
                   GowlSceneEffectEvent event, const struct wlr_box *previous,
                   gboolean interactive)
{
	GowlModuleBlur *mod = GOWL_MODULE_BLUR(effect);

	g_weak_ref_set(&mod->compositor, self);

	if (c == NULL || mod->capturing)
		return FALSE;

	switch (event) {
	case GOWL_SCENE_EFFECT_UNMAP:
		/* The tree the nodes hang off is destroyed straight after this
		 * and takes them with it: stop following them and leave them to
		 * it. */
		if (g_object_get_data(G_OBJECT(c), GOWL_BLUR_DATA_KEY) != NULL) {
			blur_forget_nodes(blur_nodes(c, FALSE));
			blur_clear_nodes(c);
		}
		break;
	case GOWL_SCENE_EFFECT_DESTROY:
		/*
		 * Two different things arrive as DESTROY.  A window that is gone:
		 * its tree went at unmap with the nodes in it, and their destroy
		 * listeners have cleared the pointers.  And a window the
		 * compositor is taking over as an overlay, showing in a panel or
		 * giving back, whose tree stays: forgetting the nodes then left
		 * the old shadow and a backdrop at the tile's size hanging off
		 * the window -- another pair on every trip into the scratchpad
		 * and back, spilling into the next column.  Destroy whichever are
		 * still alive; the next placement builds them for where the
		 * window is now.
		 */
		blur_clear_nodes(c);
		break;
	case GOWL_SCENE_EFFECT_REVEAL:
	case GOWL_SCENE_EFFECT_RELEASE:
		blur_update_client(mod, self, c, blur_settled(c));
		break;
	default:
		break;
	}
	return FALSE;
}

/*
 * The window is drawn at a new frame: placed by whichever provider claimed
 * its GEOMETRY or by the compositor, a step of an animation, or the step
 * that lands it.  While it is still moving (@settled is FALSE) the
 * decorations only follow it; once it is at rest the shadow is drawn for
 * the size it came to.
 */
static void
blur_client_placed(GowlSceneEffect *effect, GowlCompositor *self,
                    GowlClient *c, gboolean settled)
{
	GowlModuleBlur *mod = GOWL_MODULE_BLUR(effect);

	g_weak_ref_set(&mod->compositor, self);

	if (c == NULL || mod->capturing)
		return;
	blur_update_client(mod, self, c, settled);
}

static void
blur_alpha_changed(GowlSceneEffect *effect, GowlClient *c, gfloat alpha)
{
	GowlModuleBlur *mod = GOWL_MODULE_BLUR(effect);
	GowlCompositor *self = c != NULL ? c->compositor : NULL;

	/* A window becoming translucent is exactly when it needs a blurred
	 * backdrop, and becoming opaque is when it should lose one. */
	if (self != NULL)
		blur_update_client(mod, self, c, blur_settled(c));
}

static void
blur_monitor_removed(GowlSceneEffect *effect, GowlCompositor *self,
                      GowlMonitor *m)
{
	GowlModuleBlur   *mod = GOWL_MODULE_BLUR(effect);
	GowlBlurBackdrop *bd = blur_backdrop_for(mod, m);

	if (bd != NULL) {
		mod->backdrops = g_list_remove(mod->backdrops, bd);
		blur_backdrop_free(bd);
	}
}

static void
blur_finish(GowlSceneEffect *effect, GowlCompositor *self)
{
	GowlModuleBlur *mod = GOWL_MODULE_BLUR(effect);
	GList *l;

	/* Drop the nodes while the scene is still alive, then the buffers,
	 * then GL -- the reverse of how they were made. */
	if (self != NULL) {
		for (l = self->clients; l != NULL; l = l->next)
			blur_clear_nodes(l->data);
	}
	blur_drop_backdrops(mod);
	g_clear_pointer(&mod->gl, gowl_fx_gl_free);
	mod->gl_tried = FALSE;
	/* The compositor weak ref is KEPT.  This runs on a GPU reset as well
	 * as at teardown, and across a reset the compositor lives on: a
	 * cleared ref sent a later deactivate down its no-compositor branch,
	 * which skips the per-window cleanup, until some hook happened to
	 * bind again.  A weak ref keeps nothing alive, and the dispatch is
	 * closed at teardown, so nothing re-binds a dying compositor. */
}

static void
blur_effect_init(GowlSceneEffectInterface *iface)
{
	iface->client_event    = blur_client_event;
	iface->alpha_changed   = blur_alpha_changed;
	iface->monitor_removed = blur_monitor_removed;
	iface->finish          = blur_finish;
	iface->client_placed   = blur_client_placed;
}

static void
blur_shutdown(GowlShutdownHandler *handler, gpointer compositor)
{
	blur_finish(GOWL_SCENE_EFFECT(handler), compositor);
}

static void
blur_shutdown_init(GowlShutdownHandlerInterface *iface)
{
	iface->on_shutdown = blur_shutdown;
}

/* ── Module ──────────────────────────────────────────────────────── */

/*
 * After the animation module, for the hooks both of them hear -- REVEAL,
 * RELEASE, an opacity change: by the time this module reads the frame,
 * the window is where the animation put it.
 *
 * Priority is NOT how the decorations follow a window, and cannot be.  A
 * CONSUMABLE hook stops at the first provider to claim it, and the
 * animation module claims GEOMETRY for every tile, so from here no resize
 * was ever seen: a window that shrank drew its old shadow and backdrop
 * across its neighbour.  They follow client_placed, which is BROADCAST
 * and reaches every provider whatever its priority.
 */
#define GOWL_BLUR_PRIORITY (10)

static gboolean
blur_activate(GowlModule *base)
{
	gowl_module_set_priority(base, GOWL_BLUR_PRIORITY);
	return TRUE;
}

static void
blur_deactivate(GowlModule *base)
{
	GowlModuleBlur *mod = GOWL_MODULE_BLUR(base);
	GowlCompositor *self = g_weak_ref_get(&mod->compositor);

	if (self != NULL) {
		blur_finish(GOWL_SCENE_EFFECT(mod), self);
		g_object_unref(self);
	} else {
		blur_drop_backdrops(mod);
		g_clear_pointer(&mod->gl, gowl_fx_gl_free);
		mod->gl_tried = FALSE;
	}
}

static const gchar *blur_name(GowlModule *m)    { return "blur"; }
static const gchar *blur_version(GowlModule *m) { return "0.1.0"; }
static const gchar *blur_description(GowlModule *m)
{
	return "Blurs the desktop behind translucent windows and adds shadows";
}

static void
blur_finalize(GObject *object)
{
	GowlModuleBlur *mod = GOWL_MODULE_BLUR(object);

	blur_deactivate(GOWL_MODULE(object));
	g_weak_ref_clear(&mod->compositor);
	G_OBJECT_CLASS(gowl_module_blur_parent_class)->finalize(object);
}

static void
gowl_module_blur_class_init(GowlModuleBlurClass *klass)
{
	GowlModuleClass *mod = GOWL_MODULE_CLASS(klass);

	mod->activate        = blur_activate;
	mod->deactivate      = blur_deactivate;
	mod->get_name        = blur_name;
	mod->get_description = blur_description;
	mod->get_version     = blur_version;
	G_OBJECT_CLASS(klass)->finalize = blur_finalize;
}

static void
gowl_module_blur_init(GowlModuleBlur *mod)
{
	g_weak_ref_init(&mod->compositor, NULL);
	gowl_module_set_priority(GOWL_MODULE(mod), GOWL_BLUR_PRIORITY);
}

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_BLUR;
}
