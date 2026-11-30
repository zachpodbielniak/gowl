/*
 * hop-test-client - a Wayland client for gowl-hop's tests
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
 * hop-test-client [--out FILE] [--frames FILE] [--color 0xAARRGGBB]
 *                 [--app-id ID] [--subsurface] [--animate]
 *
 * One xdg toplevel filled with a known colour, which:
 *   - checks that a round trip means what it means: after the second
 *     wl_display_roundtrip, wl_shm's formats MUST have arrived (through
 *     a proxy that answered wl_display.sync itself they would not);
 *   - appends every character it is typed to --out, so a test can see
 *     that keys reach the same process after a migration;
 *   - with --animate, draws every frame and writes the frame count to
 *     --frames, so a test can see frame callbacks survive a migration;
 *   - with --subsurface, puts a child surface in a corner;
 *   - with --xrgb, its shm buffers are XRGB8888: the top byte of
 *     --color is then padding, and a colour like 0x003366cc is opaque;
 *   - with --dmabuf, draws into GBM buffers (linear, on the render node
 *     $HOP_TEST_RENDER_NODE or /dev/dri/renderD128): the first made with
 *     the asynchronous `create', the rest with `create_immed'; with
 *     --feedback FILE it counts dmabuf feedback bursts (`done') there;
 *   - with --copy TEXT, takes the clipboard (text/plain) with TEXT at
 *     its first keyboard focus, and keeps serving it;
 *   - with --syncobj as well, commits with explicit sync: a DRM timeline
 *     imported once, an acquire point signalled from the CPU and a
 *     release point per commit.
 *
 * It writes its pid as the first line of --out.  Plain libwayland,
 * xkbcommon and the xdg-shell client code; no toolkit.
 */

#define _GNU_SOURCE
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef HOP_TEST_GPU
#include <gbm.h>
#include <xf86drm.h>
#include "linux-dmabuf-v1-client-protocol.h"
#include "linux-drm-syncobj-v1-client-protocol.h"
#endif

#define MAX_BUFFERS (3)

typedef struct {
	struct wl_buffer *wl;
	void             *data;
	size_t            size;
	int               width;
	int               height;
	int               busy;
#ifdef HOP_TEST_GPU
	struct gbm_bo    *bo;
#endif
} TBuffer;

typedef struct {
	struct wl_display       *display;
	struct wl_registry      *registry;
	struct wl_compositor    *compositor;
	struct wl_subcompositor *subcompositor;
	struct wl_shm           *shm;
	struct xdg_wm_base      *wm_base;
	struct wl_seat          *seat;
	struct wl_keyboard      *keyboard;
	struct wl_surface       *surface;
	struct xdg_surface      *xdg_surface;
	struct xdg_toplevel     *toplevel;
	struct wl_surface       *child;
	struct wl_subsurface    *subsurface;
	struct wl_buffer        *child_buffer;
	struct xkb_context      *xkb;
	struct xkb_keymap       *keymap;
	struct xkb_state        *xkb_state;
	TBuffer                  buffers[MAX_BUFFERS];
	int                      formats;
	int                      configured;
	int                      width;
	int                      height;
	int                      pending_width;
	int                      pending_height;
	int                      running;
	int                      animate;
	unsigned long            frames;
	uint32_t                 color;
	const char              *out;
	const char              *frames_file;
	const char              *app_id;
	int                      want_subsurface;
	int                      use_dmabuf;
	int                      use_syncobj;
	int                      xrgb;
	const char              *copy;
	struct wl_data_device_manager *ddm;
	struct wl_data_device   *data_device;
	struct wl_data_source   *source;
	const char              *feedback_file;
	unsigned long            feedbacks;
#ifdef HOP_TEST_GPU
	struct zwp_linux_dmabuf_v1 *dmabuf;
	struct zwp_linux_dmabuf_feedback_v1 *feedback;
	struct wp_linux_drm_syncobj_manager_v1 *sync_mgr;
	struct wp_linux_drm_syncobj_timeline_v1 *timeline;
	struct wp_linux_drm_syncobj_surface_v1 *sync_surface;
	struct gbm_device       *gbm;
	int                      drm_fd;
	uint32_t                 sync_handle;
	uint64_t                 point;
	struct wl_buffer        *created;
#endif
} TClient;

static int
make_shm_fd(
	size_t size
){
	int fd;

	fd = memfd_create("hop-test-client", MFD_CLOEXEC);
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)size) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void
buffer_release(
	void             *data,
	struct wl_buffer *buffer
){
	TBuffer *b;

	(void)buffer;
	b = (TBuffer *)data;
	b->busy = 0;
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

#ifdef HOP_TEST_GPU
static void
params_created(
	void                              *data,
	struct zwp_linux_buffer_params_v1 *params,
	struct wl_buffer                  *buffer
){
	(void)params;
	((TClient *)data)->created = buffer;
}

static void
params_failed(
	void                              *data,
	struct zwp_linux_buffer_params_v1 *params
){
	(void)data;
	(void)params;
	fprintf(stderr, "hop-test-client: dmabuf import failed\n");
	exit(5);
}

static const struct zwp_linux_buffer_params_v1_listener params_listener = {
	params_created, params_failed
};

/*
 * make_dmabuf:
 * @c: the client
 * @b: a buffer slot of the current size
 * @asynchronous: use `create' and wait for `created'
 *
 * Returns: 0 on success.
 */
static int
make_dmabuf(
	TClient *c,
	TBuffer *b,
	int      asynchronous
){
	struct zwp_linux_buffer_params_v1 *params;
	uint64_t mod;
	int fd;

	b->bo = gbm_bo_create(c->gbm, (uint32_t)b->width, (uint32_t)b->height,
	                      GBM_FORMAT_ARGB8888, GBM_BO_USE_LINEAR);
	if (b->bo == NULL)
		return -1;
	fd = gbm_bo_get_fd(b->bo);
	mod = gbm_bo_get_modifier(b->bo);
	params = zwp_linux_dmabuf_v1_create_params(c->dmabuf);
	zwp_linux_buffer_params_v1_add(params, fd, 0, gbm_bo_get_offset(b->bo, 0),
	                               gbm_bo_get_stride(b->bo),
	                               (uint32_t)(mod >> 32),
	                               (uint32_t)(mod & 0xffffffffu));
	close(fd);
	if (asynchronous) {
		c->created = NULL;
		zwp_linux_buffer_params_v1_add_listener(params, &params_listener, c);
		zwp_linux_buffer_params_v1_create(params, b->width, b->height,
		                                  GBM_FORMAT_ARGB8888, 0);
		while (c->created == NULL && wl_display_dispatch(c->display) != -1)
			;
		b->wl = c->created;
	} else {
		b->wl = zwp_linux_buffer_params_v1_create_immed(params, b->width,
		                                                b->height,
		                                                GBM_FORMAT_ARGB8888, 0);
	}
	zwp_linux_buffer_params_v1_destroy(params);
	return b->wl != NULL ? 0 : -1;
}

/*
 * fill_dmabuf:
 * @b: a dmabuf slot
 * @color: ARGB
 */
static void
fill_dmabuf(
	TBuffer *b,
	uint32_t color
){
	uint32_t stride;
	void *map_data;
	uint8_t *p;
	int x;
	int y;

	map_data = NULL;
	p = gbm_bo_map(b->bo, 0, 0, (uint32_t)b->width, (uint32_t)b->height,
	               GBM_BO_TRANSFER_WRITE, &stride, &map_data);
	if (p == NULL)
		return;
	for (y = 0; y < b->height; y++) {
		uint32_t *row;

		row = (uint32_t *)(p + (size_t)y * stride);
		for (x = 0; x < b->width; x++)
			row[x] = color;
	}
	gbm_bo_unmap(b->bo, map_data);
}

static void
fb_done(
	void                                *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb
){
	TClient *c;
	FILE *f;

	(void)fb;
	c = (TClient *)data;
	c->feedbacks++;
	if (c->feedback_file == NULL)
		return;
	f = fopen(c->feedback_file, "w");
	if (f != NULL) {
		fprintf(f, "%lu\n", c->feedbacks);
		fclose(f);
	}
}

static void
fb_table(
	void                                *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb,
	int32_t                              fd,
	uint32_t                             size
){
	(void)data;
	(void)fb;
	(void)size;
	close(fd);
}

static void
fb_array(
	void                                *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb,
	struct wl_array                     *a
){
	(void)data;
	(void)fb;
	(void)a;
}

static void
fb_void(
	void                                *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb
){
	(void)data;
	(void)fb;
}

static void
fb_flags(
	void                                *data,
	struct zwp_linux_dmabuf_feedback_v1 *fb,
	uint32_t                             flags
){
	(void)data;
	(void)fb;
	(void)flags;
}

static const struct zwp_linux_dmabuf_feedback_v1_listener fb_listener = {
	fb_done, fb_table, fb_array, fb_void, fb_array, fb_array, fb_flags
};

/*
 * gpu_init:
 * @c: the client, after the registry
 *
 * Returns: 0 when everything --dmabuf/--syncobj asked for is there.
 */
static int
gpu_init(
	TClient *c
){
	const char *node;
	int fd;

	if (c->dmabuf == NULL) {
		fprintf(stderr, "hop-test-client: no zwp_linux_dmabuf_v1\n");
		return -1;
	}
	node = getenv("HOP_TEST_RENDER_NODE");
	c->drm_fd = open(node != NULL ? node : "/dev/dri/renderD128",
	                 O_RDWR | O_CLOEXEC);
	if (c->drm_fd < 0)
		return -1;
	c->gbm = gbm_create_device(c->drm_fd);
	if (c->gbm == NULL)
		return -1;
	c->feedback = zwp_linux_dmabuf_v1_get_default_feedback(c->dmabuf);
	zwp_linux_dmabuf_feedback_v1_add_listener(c->feedback, &fb_listener, c);
	if (!c->use_syncobj)
		return 0;
	if (c->sync_mgr == NULL) {
		fprintf(stderr, "hop-test-client: no wp_linux_drm_syncobj_manager_v1\n");
		return -1;
	}
	if (drmSyncobjCreate(c->drm_fd, 0, &c->sync_handle) != 0
	    || drmSyncobjHandleToFD(c->drm_fd, c->sync_handle, &fd) != 0)
		return -1;
	c->timeline = wp_linux_drm_syncobj_manager_v1_import_timeline(c->sync_mgr,
	                                                              fd);
	close(fd);
	return 0;
}

/*
 * sync_points:
 * @c: the client, about to commit a buffer
 *
 * The acquire point is signalled at once (the CPU wrote the pixels and
 * is done); the release point is the compositor's to signal.
 */
static void
sync_points(
	TClient *c
){
	uint64_t acquire;
	uint64_t release;

	if (c->sync_surface == NULL)
		return;
	acquire = ++c->point;
	release = ++c->point;
	drmSyncobjTimelineSignal(c->drm_fd, &c->sync_handle, &acquire, 1);
	wp_linux_drm_syncobj_surface_v1_set_acquire_point(c->sync_surface,
		c->timeline, (uint32_t)(acquire >> 32), (uint32_t)acquire);
	wp_linux_drm_syncobj_surface_v1_set_release_point(c->sync_surface,
		c->timeline, (uint32_t)(release >> 32), (uint32_t)release);
}
#endif

/*
 * get_buffer:
 * @c: the client
 *
 * Returns: a free buffer of the current size, made when there is none.
 */
static TBuffer *
get_buffer(
	TClient *c
){
	int i;

	for (i = 0; i < MAX_BUFFERS; i++) {
		TBuffer *b;
		struct wl_shm_pool *pool;
		int fd;

		b = &c->buffers[i];
		if (b->busy)
			continue;
		if (b->wl != NULL && (b->width != c->width || b->height != c->height)) {
			wl_buffer_destroy(b->wl);
			if (b->data != NULL)
				munmap(b->data, b->size);
			b->data = NULL;
#ifdef HOP_TEST_GPU
			if (b->bo != NULL)
				gbm_bo_destroy(b->bo);
			b->bo = NULL;
#endif
			b->wl = NULL;
		}
		if (b->wl != NULL)
			return b;
		b->width = c->width;
		b->height = c->height;
#ifdef HOP_TEST_GPU
		if (c->use_dmabuf) {
			static int made = 0;

			if (make_dmabuf(c, b, made++ == 0) != 0)
				return NULL;
			wl_buffer_add_listener(b->wl, &buffer_listener, b);
			return b;
		}
#endif
		b->size = (size_t)b->width * (size_t)b->height * 4;
		fd = make_shm_fd(b->size);
		if (fd < 0)
			return NULL;
		b->data = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		               fd, 0);
		if (b->data == MAP_FAILED) {
			close(fd);
			return NULL;
		}
		/* the pool goes at once: gowl-hop must rebuild it as a ghost */
		pool = wl_shm_create_pool(c->shm, fd, (int32_t)b->size);
		b->wl = wl_shm_pool_create_buffer(pool, 0, b->width, b->height,
		                                  b->width * 4,
		                                  c->xrgb ? WL_SHM_FORMAT_XRGB8888
		                                          : WL_SHM_FORMAT_ARGB8888);
		wl_shm_pool_destroy(pool);
		close(fd);
		wl_buffer_add_listener(b->wl, &buffer_listener, b);
		return b;
	}
	return NULL;
}

static void draw (TClient *c);

static void
frame_done(
	void               *data,
	struct wl_callback *cb,
	uint32_t            time
){
	TClient *c;
	FILE *f;

	(void)time;
	c = (TClient *)data;
	wl_callback_destroy(cb);
	c->frames++;
	if (c->frames_file != NULL) {
		f = fopen(c->frames_file, "w");
		if (f != NULL) {
			fprintf(f, "%lu\n", c->frames);
			fclose(f);
		}
	}
	draw(c);
}

static const struct wl_callback_listener frame_listener = { frame_done };

/*
 * draw:
 * @c: the client
 *
 * Fills a buffer with the colour (animated: the colour's blue channel
 * stepping each frame, never black) and commits it.
 */
static void
draw(
	TClient *c
){
	TBuffer *b;
	uint32_t *px;
	uint32_t color;
	size_t i;
	size_t n;

	b = get_buffer(c);
	if (b == NULL)
		return;
	color = c->color;
	if (c->animate)
		color = (color & 0xffffff00u) | (uint32_t)(0x40 + (c->frames % 0x80));
#ifdef HOP_TEST_GPU
	if (b->bo != NULL) {
		fill_dmabuf(b, color);
		sync_points(c);
	} else
#endif
	{
		px = (uint32_t *)b->data;
		n = (size_t)b->width * (size_t)b->height;
		for (i = 0; i < n; i++)
			px[i] = color;
	}
	wl_surface_attach(c->surface, b->wl, 0, 0);
	wl_surface_damage_buffer(c->surface, 0, 0, b->width, b->height);
	if (c->animate) {
		struct wl_callback *cb;

		cb = wl_surface_frame(c->surface);
		wl_callback_add_listener(cb, &frame_listener, c);
	}
	b->busy = 1;
	wl_surface_commit(c->surface);
}

static void
xdg_surface_configure(
	void               *data,
	struct xdg_surface *xs,
	uint32_t            serial
){
	TClient *c;
	int first;

	c = (TClient *)data;
	xdg_surface_ack_configure(xs, serial);
	if (c->pending_width > 0)
		c->width = c->pending_width;
	if (c->pending_height > 0)
		c->height = c->pending_height;
	first = !c->configured;
	c->configured = 1;
	/* animating, frames draw; otherwise each configure does */
	if (!c->animate || first)
		draw(c);
}

static const struct xdg_surface_listener xdg_surface_listener = {
	xdg_surface_configure
};

static void
toplevel_configure(
	void                *data,
	struct xdg_toplevel *t,
	int32_t              w,
	int32_t              h,
	struct wl_array     *states
){
	TClient *c;

	(void)t;
	(void)states;
	c = (TClient *)data;
	c->pending_width = w;
	c->pending_height = h;
}

static void
toplevel_close(
	void                *data,
	struct xdg_toplevel *t
){
	(void)t;
	((TClient *)data)->running = 0;
}

static void
toplevel_bounds(
	void                *data,
	struct xdg_toplevel *t,
	int32_t              w,
	int32_t              h
){
	(void)data;
	(void)t;
	(void)w;
	(void)h;
}

static void
toplevel_caps(
	void                *data,
	struct xdg_toplevel *t,
	struct wl_array     *caps
){
	(void)data;
	(void)t;
	(void)caps;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	toplevel_configure, toplevel_close, toplevel_bounds, toplevel_caps
};

static void
wm_ping(
	void               *data,
	struct xdg_wm_base *wm,
	uint32_t            serial
){
	(void)data;
	xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void
shm_format(
	void          *data,
	struct wl_shm *shm,
	uint32_t       format
){
	(void)shm;
	(void)format;
	((TClient *)data)->formats++;
}

static const struct wl_shm_listener shm_listener = { shm_format };

static void
kb_keymap(
	void               *data,
	struct wl_keyboard *kb,
	uint32_t            format,
	int32_t             fd,
	uint32_t            size
){
	TClient *c;
	char *map;

	(void)kb;
	c = (TClient *)data;
	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
		close(fd);
		return;
	}
	map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED)
		return;
	if (c->xkb_state != NULL)
		xkb_state_unref(c->xkb_state);
	if (c->keymap != NULL)
		xkb_keymap_unref(c->keymap);
	c->keymap = xkb_keymap_new_from_string(c->xkb, map,
	                                       XKB_KEYMAP_FORMAT_TEXT_V1,
	                                       XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	c->xkb_state = c->keymap != NULL ? xkb_state_new(c->keymap) : NULL;
}

static void
src_target(
	void                  *data,
	struct wl_data_source *src,
	const char            *mime
){
	(void)data;
	(void)src;
	(void)mime;
}

static void
src_send(
	void                  *data,
	struct wl_data_source *src,
	const char            *mime,
	int32_t                fd
){
	TClient *c;
	size_t len;

	(void)src;
	(void)mime;
	c = (TClient *)data;
	len = strlen(c->copy);
	if (write(fd, c->copy, len) != (ssize_t)len)
		fprintf(stderr, "hop-test-client: short clipboard write\n");
	close(fd);
}

static void
src_cancelled(
	void                  *data,
	struct wl_data_source *src
){
	TClient *c;

	c = (TClient *)data;
	wl_data_source_destroy(src);
	if (c->source == src)
		c->source = NULL;
}

static void
src_void(
	void                  *data,
	struct wl_data_source *src
){
	(void)data;
	(void)src;
}

static void
src_action(
	void                  *data,
	struct wl_data_source *src,
	uint32_t               action
){
	(void)data;
	(void)src;
	(void)action;
}

static const struct wl_data_source_listener src_listener = {
	src_target, src_send, src_cancelled, src_void, src_void, src_action
};

/*
 * take_clipboard:
 * @c: the client
 * @serial: the keyboard enter that allows it
 */
static void
take_clipboard(
	TClient  *c,
	uint32_t  serial
){
	if (c->copy == NULL || c->ddm == NULL || c->seat == NULL
	    || c->source != NULL)
		return;
	if (c->data_device == NULL)
		c->data_device = wl_data_device_manager_get_data_device(c->ddm,
		                                                        c->seat);
	c->source = wl_data_device_manager_create_data_source(c->ddm);
	wl_data_source_add_listener(c->source, &src_listener, c);
	wl_data_source_offer(c->source, "text/plain;charset=utf-8");
	wl_data_source_offer(c->source, "text/plain");
	wl_data_device_set_selection(c->data_device, c->source, serial);
}

static void
kb_enter(
	void               *data,
	struct wl_keyboard *kb,
	uint32_t            serial,
	struct wl_surface  *s,
	struct wl_array    *keys
){
	(void)kb;
	(void)s;
	(void)keys;
	take_clipboard((TClient *)data, serial);
}

static void
kb_leave(
	void               *data,
	struct wl_keyboard *kb,
	uint32_t            serial,
	struct wl_surface  *s
){
	(void)data;
	(void)kb;
	(void)serial;
	(void)s;
}

static void
kb_key(
	void               *data,
	struct wl_keyboard *kb,
	uint32_t            serial,
	uint32_t            time,
	uint32_t            key,
	uint32_t            state
){
	TClient *c;
	char buf[16];
	FILE *f;

	(void)kb;
	(void)serial;
	(void)time;
	c = (TClient *)data;
	if (state != WL_KEYBOARD_KEY_STATE_PRESSED || c->xkb_state == NULL
	    || c->out == NULL)
		return;
	if (xkb_state_key_get_utf8(c->xkb_state, key + 8, buf, sizeof(buf)) <= 0)
		return;
	if (buf[0] == '\r')
		buf[0] = '\n';
	f = fopen(c->out, "a");
	if (f != NULL) {
		fputs(buf, f);
		fclose(f);
	}
}

static void
kb_modifiers(
	void               *data,
	struct wl_keyboard *kb,
	uint32_t            serial,
	uint32_t            dep,
	uint32_t            lat,
	uint32_t            lock,
	uint32_t            group
){
	TClient *c;

	(void)kb;
	(void)serial;
	c = (TClient *)data;
	if (c->xkb_state != NULL)
		xkb_state_update_mask(c->xkb_state, dep, lat, lock, 0, 0, group);
}

static void
kb_repeat(
	void               *data,
	struct wl_keyboard *kb,
	int32_t             rate,
	int32_t             delay
){
	(void)data;
	(void)kb;
	(void)rate;
	(void)delay;
}

static const struct wl_keyboard_listener kb_listener = {
	kb_keymap, kb_enter, kb_leave, kb_key, kb_modifiers, kb_repeat
};

static void
seat_caps(
	void           *data,
	struct wl_seat *seat,
	uint32_t        caps
){
	TClient *c;

	c = (TClient *)data;
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && c->keyboard == NULL) {
		c->keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(c->keyboard, &kb_listener, c);
	} else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && c->keyboard != NULL) {
		/* as a toolkit does: the keyboard went, so let it go, and ask
		 * again when it comes back (a move to a seat without one) */
		if (wl_keyboard_get_version(c->keyboard) >= 3)
			wl_keyboard_release(c->keyboard);
		else
			wl_keyboard_destroy(c->keyboard);
		c->keyboard = NULL;
	}
}

static void
seat_name(
	void           *data,
	struct wl_seat *seat,
	const char     *name
){
	(void)data;
	(void)seat;
	(void)name;
}

static const struct wl_seat_listener seat_listener = { seat_caps, seat_name };

static void
reg_global(
	void               *data,
	struct wl_registry *reg,
	uint32_t            name,
	const char         *iface,
	uint32_t            version
){
	TClient *c;

	c = (TClient *)data;
	if (strcmp(iface, "wl_compositor") == 0) {
		c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
		                                 version < 4 ? version : 4);
	} else if (strcmp(iface, "wl_subcompositor") == 0) {
		c->subcompositor = wl_registry_bind(reg, name,
		                                    &wl_subcompositor_interface, 1);
	} else if (strcmp(iface, "wl_shm") == 0) {
		c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
		wl_shm_add_listener(c->shm, &shm_listener, c);
	} else if (strcmp(iface, "xdg_wm_base") == 0) {
		c->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(c->wm_base, &wm_listener, c);
	} else if (strcmp(iface, "wl_seat") == 0 && c->seat == NULL) {
		c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
		                           version < 5 ? version : 5);
		wl_seat_add_listener(c->seat, &seat_listener, c);
#ifdef HOP_TEST_GPU
	} else if (strcmp(iface, "zwp_linux_dmabuf_v1") == 0 && version >= 4) {
		c->dmabuf = wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface,
		                             4);
	} else if (strcmp(iface, "wp_linux_drm_syncobj_manager_v1") == 0) {
		c->sync_mgr = wl_registry_bind(reg, name,
		                               &wp_linux_drm_syncobj_manager_v1_interface,
		                               1);
#endif
	} else if (strcmp(iface, "wl_data_device_manager") == 0) {
		c->ddm = wl_registry_bind(reg, name, &wl_data_device_manager_interface,
		                          version < 3 ? version : 3);
	} else if (strcmp(iface, "wl_output") == 0) {
		/* bound and never used: its global goes away at a migration */
		wl_registry_bind(reg, name, &wl_output_interface, 1);
	}
}

static void
reg_remove(
	void               *data,
	struct wl_registry *reg,
	uint32_t            name
){
	(void)data;
	(void)reg;
	(void)name;
}

static const struct wl_registry_listener reg_listener = {
	reg_global, reg_remove
};

static void
add_subsurface(
	TClient *c
){
	struct wl_shm_pool *pool;
	uint32_t *px;
	int fd;
	int i;

	fd = make_shm_fd(32 * 32 * 4);
	if (fd < 0)
		return;
	px = mmap(NULL, 32 * 32 * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (px == MAP_FAILED) {
		close(fd);
		return;
	}
	for (i = 0; i < 32 * 32; i++)
		px[i] = 0xff00ff00u;
	munmap(px, 32 * 32 * 4);
	pool = wl_shm_create_pool(c->shm, fd, 32 * 32 * 4);
	c->child_buffer = wl_shm_pool_create_buffer(pool, 0, 32, 32, 32 * 4,
	                                            WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	c->child = wl_compositor_create_surface(c->compositor);
	c->subsurface = wl_subcompositor_get_subsurface(c->subcompositor,
	                                                c->child, c->surface);
	wl_subsurface_set_position(c->subsurface, 8, 8);
	wl_surface_attach(c->child, c->child_buffer, 0, 0);
	wl_surface_damage_buffer(c->child, 0, 0, 32, 32);
	wl_surface_commit(c->child);
}

int
main(
	int    argc,
	char **argv
){
	TClient c;
	FILE *f;
	int i;

	memset(&c, 0, sizeof(c));
	c.width = 320;
	c.height = 240;
	c.color = 0xff3366ccu;
	c.app_id = "hop-test";
	c.running = 1;
	for (i = 1; i < argc; i++) {
		/* whether this build has the GPU half, for a test deciding to skip */
		if (strcmp(argv[i], "--has-gpu") == 0) {
#ifdef HOP_TEST_GPU
			return 0;
#else
			return 1;
#endif
		}
		if (strcmp(argv[i], "--out") == 0 && i + 1 < argc)
			c.out = argv[++i];
		else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
			c.frames_file = argv[++i];
		else if (strcmp(argv[i], "--color") == 0 && i + 1 < argc)
			c.color = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if (strcmp(argv[i], "--app-id") == 0 && i + 1 < argc)
			c.app_id = argv[++i];
		else if (strcmp(argv[i], "--animate") == 0)
			c.animate = 1;
		else if (strcmp(argv[i], "--subsurface") == 0)
			c.want_subsurface = 1;
		else if (strcmp(argv[i], "--copy") == 0 && i + 1 < argc)
			c.copy = argv[++i];
		else if (strcmp(argv[i], "--dmabuf") == 0)
			c.use_dmabuf = 1;
		else if (strcmp(argv[i], "--syncobj") == 0)
			c.use_syncobj = 1;
		else if (strcmp(argv[i], "--xrgb") == 0)
			c.xrgb = 1;
		else if (strcmp(argv[i], "--feedback") == 0 && i + 1 < argc)
			c.feedback_file = argv[++i];
	}
	if (c.out != NULL) {
		f = fopen(c.out, "w");
		if (f != NULL) {
			fprintf(f, "pid %d\n", (int)getpid());
			fclose(f);
		}
	}

	c.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	c.display = wl_display_connect(NULL);
	if (c.display == NULL) {
		fprintf(stderr, "hop-test-client: cannot connect: %s\n",
		        strerror(errno));
		return 1;
	}
	c.registry = wl_display_get_registry(c.display);
	wl_registry_add_listener(c.registry, &reg_listener, &c);
	wl_display_roundtrip(c.display);
	wl_display_roundtrip(c.display);
	if (c.compositor == NULL || c.shm == NULL || c.wm_base == NULL) {
		fprintf(stderr, "hop-test-client: missing globals\n");
		return 2;
	}
	/* the round trip must have brought wl_shm's formats */
	if (c.formats == 0) {
		fprintf(stderr, "hop-test-client: no shm formats after a round trip\n");
		return 3;
	}

#ifdef HOP_TEST_GPU
	if (c.use_dmabuf && gpu_init(&c) != 0) {
		fprintf(stderr, "hop-test-client: no GPU path\n");
		return 6;
	}
#else
	if (c.use_dmabuf) {
		fprintf(stderr, "hop-test-client: built without GBM\n");
		return 6;
	}
#endif
	c.surface = wl_compositor_create_surface(c.compositor);
#ifdef HOP_TEST_GPU
	if (c.use_syncobj && c.sync_mgr != NULL)
		c.sync_surface = wp_linux_drm_syncobj_manager_v1_get_surface(c.sync_mgr,
		                                                             c.surface);
#endif
	c.xdg_surface = xdg_wm_base_get_xdg_surface(c.wm_base, c.surface);
	xdg_surface_add_listener(c.xdg_surface, &xdg_surface_listener, &c);
	c.toplevel = xdg_surface_get_toplevel(c.xdg_surface);
	xdg_toplevel_add_listener(c.toplevel, &toplevel_listener, &c);
	xdg_toplevel_set_title(c.toplevel, "hop test");
	xdg_toplevel_set_app_id(c.toplevel, c.app_id);
	if (c.want_subsurface && c.subcompositor != NULL)
		add_subsurface(&c);
	wl_surface_commit(c.surface);

	while (c.running && wl_display_dispatch(c.display) != -1)
		;
	if (c.running) {
		fprintf(stderr, "hop-test-client: connection lost: %s\n",
		        strerror(wl_display_get_error(c.display)));
		return 4;
	}
	wl_display_disconnect(c.display);
	return 0;
}
