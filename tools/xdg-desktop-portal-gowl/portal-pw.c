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
 * portal-pw.c - The PipeWire stream a cast is delivered through.
 *
 * An application that asked for a screen cast is handed a PipeWire node
 * id and connects to it; this is the other end of that node.  This end
 * allocates the buffers (memfds, PW_STREAM_FLAG_ALLOC_BUFFERS), and each
 * one is wrapped as a wl_buffer so the compositor's capture writes
 * straight into the memory the application will read.  One copy, done
 * by the compositor, into its final destination.
 *
 * The pacing is the consumer's: a frame is requested only when PipeWire
 * hands back a buffer to fill, so an application that stops reading
 * stops the capture instead of building a queue.
 *
 * PipeWire's loop runs on this process's GLib main loop through its fd,
 * the same way the Wayland connection does, so everything here is
 * single-threaded and no locking is needed between the two halves.
 */

/* memfd_create(), F_ADD_SEALS */
#define _GNU_SOURCE 1

#include "portal-pw.h"

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/raw.h>
#include <spa/utils/result.h>
#include <spa/buffer/meta.h>

#include <glib-unix.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct _PortalPw {
	struct pw_loop    *loop;
	struct pw_context *context;
	struct pw_core    *core;
	guint              fd_source;
};

struct _PortalPwStream {
	PortalPw            *pw;
	PortalCapture       *capture_ctx;   /* for wrapping memfds as wl_buffers */
	PortalCaptureStream *capture;
	struct pw_stream    *stream;
	struct spa_hook      listener;

	guint32  width;
	guint32  height;
	guint32  stride;
	guint32  shm_format;
	enum spa_video_format spa_format;
	gboolean have_format;
	gboolean source_is_window;
	gboolean negotiated;

	/* The pw_buffer currently lent to the compositor, and the wl_buffer
	 * wrapping its memory.  One at a time; see the file comment. */
	struct pw_buffer *pending;
	gpointer          pending_wl;

	/* Told when the source goes away for good (the session closes). */
	PortalPwStreamEndedFunc on_ended;
	gpointer                ended_data;
	gboolean                ended;
};

/* PipeWire's fd on the GLib main loop, so both halves share a thread. */
static gboolean
on_pw_fd(gint fd, GIOCondition cond, gpointer data)
{
	PortalPw *self = data;

	(void)fd;
	(void)cond;
	pw_loop_iterate(self->loop, 0);
	return G_SOURCE_CONTINUE;
}

PortalPw *
portal_pw_new(GError **error)
{
	PortalPw *self;

	pw_init(NULL, NULL);

	self = g_new0(PortalPw, 1);
	self->loop = pw_loop_new(NULL);
	if (self->loop == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "could not create a PipeWire loop");
		g_free(self);
		return NULL;
	}
	self->context = pw_context_new(self->loop, NULL, 0);
	if (self->context == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "could not create a PipeWire context");
		portal_pw_free(self);
		return NULL;
	}
	self->core = pw_context_connect(self->context, NULL, 0);
	if (self->core == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                    "could not connect to PipeWire");
		portal_pw_free(self);
		return NULL;
	}
	self->fd_source = g_unix_fd_add(pw_loop_get_fd(self->loop), G_IO_IN,
	                                on_pw_fd, self);
	return self;
}

void
portal_pw_free(PortalPw *self)
{
	if (self == NULL)
		return;
	if (self->fd_source != 0)
		g_source_remove(self->fd_source);
	if (self->core != NULL)
		pw_core_disconnect(self->core);
	if (self->context != NULL)
		pw_context_destroy(self->context);
	if (self->loop != NULL)
		pw_loop_destroy(self->loop);
	g_free(self);
}

/*
 * A wl_shm format to the SPA video format with the same bytes in memory.
 *
 * The capture session reports wl_shm's enum, not a DRM fourcc: the two
 * agree for every format except the two oldest, where wl_shm uses 0 and
 * 1 rather than the fourccs 'AR24' and 'XR24'.  Getting this wrong
 * costs an hour, because the stream negotiates fine and only the
 * colours are wrong.
 *
 * The names also swap round: wl_shm's ARGB8888 is a little-endian
 * 32-bit word, so in memory the bytes are B, G, R, A -- which SPA calls
 * BGRA.
 */
static enum spa_video_format
spa_format_from_shm(guint32 shm)
{
	switch (shm) {
	case 0u:           /* WL_SHM_FORMAT_ARGB8888 */
	case 0x34325241u:  /* the same thing as a fourcc */
		return SPA_VIDEO_FORMAT_BGRA;
	case 1u:           /* WL_SHM_FORMAT_XRGB8888 */
	case 0x34325258u:
		return SPA_VIDEO_FORMAT_BGRx;
	case 0x34324241u:  /* ABGR8888 */
		return SPA_VIDEO_FORMAT_RGBA;
	case 0x34324258u:  /* XBGR8888 */
		return SPA_VIDEO_FORMAT_RGBx;
	default:
		return SPA_VIDEO_FORMAT_UNKNOWN;
	}
}

/* wl_output_transform and SPA's transformation enum name the same eight
 * transforms in the same order; spelled out so a reordering on either
 * side is a compile-time-visible table, not a silent cast. */
static uint32_t
spa_transform_from_wl(guint32 t)
{
	static const uint32_t map[8] = {
		SPA_META_TRANSFORMATION_None,
		SPA_META_TRANSFORMATION_90,
		SPA_META_TRANSFORMATION_180,
		SPA_META_TRANSFORMATION_270,
		SPA_META_TRANSFORMATION_Flipped,
		SPA_META_TRANSFORMATION_Flipped90,
		SPA_META_TRANSFORMATION_Flipped180,
		SPA_META_TRANSFORMATION_Flipped270,
	};

	return map[t & 7u];
}

/* Ask the compositor for the next frame into whatever buffer PipeWire
 * has ready for us.  No buffer, no capture: the consumer sets the pace. */
static void
request_frame(PortalPwStream *self)
{
	struct pw_buffer *b;

	if (self->pending != NULL || self->stream == NULL || !self->negotiated)
		return;
	b = pw_stream_dequeue_buffer(self->stream);
	if (b == NULL)
		return;
	self->pending = b;
	self->pending_wl = b->user_data;
	portal_capture_stream_submit(self->capture, self->pending_wl);
}

static void
on_capture_ready(PortalCaptureStream *capture, gpointer data)
{
	PortalPwStream *self = data;
	struct spa_buffer *buf;

	(void)capture;
	if (self->pending == NULL)
		return;

	buf = self->pending->buffer;
	/* The frame's orientation: an output's frame is in its native
	 * orientation and the consumer turns it (a portrait monitor was
	 * cast sideways). */
	{
		struct spa_meta_videotransform *vt;

		vt = spa_buffer_find_meta_data(buf, SPA_META_VideoTransform,
		                               sizeof(*vt));
		if (vt != NULL)
			vt->transform = spa_transform_from_wl(
				portal_capture_stream_get_transform(self->capture));
	}
	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = (int32_t)self->stride;
	buf->datas[0].chunk->size = self->stride * self->height;
	buf->datas[0].chunk->flags = 0;

	pw_stream_queue_buffer(self->stream, self->pending);
	self->pending = NULL;
	self->pending_wl = NULL;

	/* Straight on to the next one: the dequeue fails harmlessly when
	 * the consumer has not returned a buffer yet, and add_buffer /
	 * process wake us again when it does. */
	request_frame(self);
}

static void
on_capture_stopped(PortalCaptureStream *capture, gpointer data)
{
	PortalPwStream *self = data;

	(void)capture;
	g_debug("pw: the capture source went away; ending the stream");
	if (self->stream != NULL)
		pw_stream_set_active(self->stream, false);
	/* Ending the PipeWire stream is not enough: the ScreenCast session
	 * stayed open on a stream that would never produce a frame, and
	 * the application showed the last one for ever.  The owner closes
	 * the session (which emits Closed). */
	if (!self->ended) {
		self->ended = TRUE;
		if (self->on_ended != NULL)
			self->on_ended(self, self->ended_data);
	}
}

/*
 * A frame failed on buffer constraints: the source was resized while
 * it was in flight.  The pw_buffer lent for it is given back to
 * PipeWire here.  Only a renegotiation's remove_buffer used to clear
 * `pending', and a window resized and back again before PipeWire acted
 * re-announces the format it already had -- no renegotiation, so the
 * buffer stayed lent, request_frame() refused for ever, and the cast
 * froze.  The next frame is asked for when the compositor announces
 * the constraints again (on_capture_size).
 */
static void
on_capture_failed(PortalCaptureStream *capture, gpointer data)
{
	PortalPwStream *self = data;
	struct pw_buffer *b = self->pending;

	(void)capture;
	if (b == NULL)
		return;
	self->pending = NULL;
	self->pending_wl = NULL;
	if (self->stream == NULL)
		return;
#if PW_CHECK_VERSION(1, 2, 0)
	pw_stream_return_buffer(self->stream, b);
#else
	/* No pw_stream_return_buffer() before 1.2: queue it empty and
	 * marked corrupted, which a consumer skips. */
	b->buffer->datas[0].chunk->size = 0;
	b->buffer->datas[0].chunk->flags = SPA_CHUNK_FLAG_CORRUPTED;
	pw_stream_queue_buffer(self->stream, b);
#endif
}

/* The video format the compositor is offering, as a SPA param. */
static const struct spa_pod *
build_format(PortalPwStream *self, struct spa_pod_builder *b)
{
	struct spa_rectangle size = SPA_RECTANGLE(self->width, self->height);
	struct spa_fraction framerate = SPA_FRACTION(0, 1);
	struct spa_fraction max_framerate = SPA_FRACTION(60, 1);

	return spa_pod_builder_add_object(b,
		SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
		SPA_FORMAT_mediaType,      SPA_POD_Id(SPA_MEDIA_TYPE_video),
		SPA_FORMAT_mediaSubtype,   SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
		SPA_FORMAT_VIDEO_format,   SPA_POD_Id(self->spa_format),
		SPA_FORMAT_VIDEO_size,     SPA_POD_Rectangle(&size),
		/* A variable framerate: frames arrive when the screen changes,
		 * which is the honest description of a screen cast. */
		SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&framerate),
		SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(
			&max_framerate, &framerate, &max_framerate));
}

static void
on_capture_size(PortalCaptureStream *capture, guint32 width, guint32 height,
                guint32 format, gpointer data)
{
	PortalPwStream *self = data;
	enum spa_video_format spa_fmt;
	guint8 buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
	const struct spa_pod *params[1];

	(void)capture;

	/*
	 * This fires during the constructor's wait for the first
	 * constraints, before there is a pw_stream to update -- the
	 * constructor reads the geometry itself once the wait returns.
	 * Only a LATER size event, from a window that was resized, has
	 * anything to tell PipeWire.
	 */
	if (self->stream == NULL) {
		self->width = width;
		self->height = height;
		self->stride = width * 4;
		self->shm_format = format;
		return;
	}

	spa_fmt = spa_format_from_shm(format);
	if (spa_fmt == SPA_VIDEO_FORMAT_UNKNOWN) {
		g_warning("pw: the compositor offered wl_shm format %u, which "
		          "this backend does not know", format);
		return;
	}
	if (self->have_format && self->width == width && self->height == height
	    && self->shm_format == format) {
		/* Nothing to renegotiate -- but a frame that failed on the
		 * way here (on_capture_failed) is waiting for this. */
		request_frame(self);
		return;
	}

	self->width = width;
	self->height = height;
	self->stride = width * 4;
	self->shm_format = format;
	self->spa_format = spa_fmt;
	self->have_format = TRUE;

	params[0] = build_format(self, &b);
	pw_stream_update_params(self->stream, params, 1);
}

/* PipeWire settled on a format: tell it what buffers we need. */
static void
on_stream_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
	PortalPwStream *self = data;
	guint8 buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
	const struct spa_pod *params[3];
	struct spa_video_info_raw info;

	if (param == NULL || id != SPA_PARAM_Format)
		return;
	spa_zero(info);
	if (spa_format_video_raw_parse(param, &info) < 0)
		return;

	self->width = info.size.width;
	self->height = info.size.height;
	self->stride = self->width * 4;

	/*
	 * MemFd only, and mappable: every buffer has to become a wl_shm
	 * pool, which needs a file descriptor the compositor can map.  A
	 * DmaBuf would be faster still, but it would also mean matching the
	 * compositor's device and modifiers, and shm is what the capture
	 * session offers first.
	 */
	params[0] = spa_pod_builder_add_object(&b,
		SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
		SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
		SPA_PARAM_BUFFERS_blocks,  SPA_POD_Int(1),
		SPA_PARAM_BUFFERS_size,    SPA_POD_Int((int)(self->stride * self->height)),
		SPA_PARAM_BUFFERS_stride,  SPA_POD_Int((int)self->stride),
		SPA_PARAM_BUFFERS_align,   SPA_POD_Int(16),
		SPA_PARAM_BUFFERS_dataType,
			SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd));
	params[1] = spa_pod_builder_add_object(&b,
		SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
		SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
		SPA_PARAM_META_size, SPA_POD_Int((int)sizeof(struct spa_meta_header)));
	params[2] = spa_pod_builder_add_object(&b,
		SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
		SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoTransform),
		SPA_PARAM_META_size,
			SPA_POD_Int((int)sizeof(struct spa_meta_videotransform)));

	pw_stream_update_params(self->stream, params, 3);
	self->negotiated = TRUE;
	request_frame(self);
}

/*
 * Each buffer gets a memfd of OUR making, wrapped as a wl_buffer, kept
 * in the pw_buffer's user_data so the frame path is a pointer read
 * rather than a lookup.
 *
 * Ours, not PipeWire's: the stream is connected with
 * PW_STREAM_FLAG_ALLOC_BUFFERS, which means the APPLICATION fills in
 * the buffer memory here -- datas[0].type arrives as the bitmask of
 * types the peer accepts, not as a type, and the fd is -1.  This used
 * to expect a ready-made memfd, found none, and returned: every cast
 * negotiated, reported a node id, linked, and delivered no frame at
 * all, with the consumer logging "unknown buffer data type -1".  The
 * portal tests only checked the node id; they now pull frames.
 */
static void
on_stream_add_buffer(void *data, struct pw_buffer *buffer)
{
	PortalPwStream *self = data;
	struct spa_data *d = &buffer->buffer->datas[0];
	gsize size = (gsize)self->stride * self->height;
	gint fd;

	buffer->user_data = NULL;
	if ((d->type & (1u << SPA_DATA_MemFd)) == 0) {
		g_warning("pw: the consumer accepts no memfd buffers (types "
		          "0x%x); they cannot be a capture target", d->type);
		return;
	}
	fd = memfd_create("gowl-portal-cast", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0 || ftruncate(fd, (off_t)size) < 0) {
		g_warning("pw: cannot make a %zu-byte buffer: %s", size,
		          g_strerror(errno));
		if (fd >= 0)
			close(fd);
		return;
	}
	/* The size can never change under the compositor's mapping. */
	fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);

	d->type = SPA_DATA_MemFd;
	d->flags = SPA_DATA_FLAG_READWRITE;
	d->fd = fd;
	d->mapoffset = 0;
	d->maxsize = (guint32)size;
	d->data = NULL;   /* the consumer maps it; so does the compositor */
	d->chunk->offset = 0;
	d->chunk->size = 0;
	d->chunk->stride = (gint32)self->stride;

	buffer->user_data = portal_capture_shm_buffer(
		self->capture_ctx, fd, size, self->width,
		self->height, self->stride, self->shm_format);
	request_frame(self);
}

static void
on_stream_remove_buffer(void *data, struct pw_buffer *buffer)
{
	PortalPwStream *self = data;
	struct spa_data *d = &buffer->buffer->datas[0];

	if (self->pending == buffer) {
		self->pending = NULL;
		self->pending_wl = NULL;
	}
	portal_capture_buffer_destroy(buffer->user_data);
	buffer->user_data = NULL;
	/* The memfd add_buffer made. */
	if (d->type == SPA_DATA_MemFd && d->fd >= 0) {
		close((gint)d->fd);
		d->fd = -1;
	}
}

static void
on_stream_state_changed(void *data, enum pw_stream_state old,
                        enum pw_stream_state state, const char *err)
{
	PortalPwStream *self = data;

	(void)old;
	g_debug("pw: stream %s%s%s", pw_stream_state_as_string(state),
	        err != NULL ? ": " : "", err != NULL ? err : "");
	if (state == PW_STREAM_STATE_STREAMING)
		request_frame(self);
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_stream_state_changed,
	.param_changed = on_stream_param_changed,
	.add_buffer    = on_stream_add_buffer,
	.remove_buffer = on_stream_remove_buffer,
};

PortalPwStream *
portal_pw_stream_new(PortalPw *self, PortalCapture *capture_ctx,
                     const PortalCaptureSource *source, gboolean with_cursor,
                     GError **error)
{
	PortalPwStream *stream;
	struct pw_properties *props;
	guint8 buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
	const struct spa_pod *params[1];
	guint32 w = 0;
	guint32 h = 0;
	int res;

	g_return_val_if_fail(self != NULL, NULL);
	g_return_val_if_fail(capture_ctx != NULL, NULL);
	g_return_val_if_fail(source != NULL, NULL);

	stream = g_new0(PortalPwStream, 1);
	stream->pw = self;
	stream->capture_ctx = capture_ctx;
	stream->source_is_window = source->is_window;

	/* The capture session first: its constraints are what the PipeWire
	 * stream has to advertise, and they only arrive from the
	 * compositor.  Advertising a guess and correcting it later makes
	 * every consumer renegotiate on the first frame. */
	stream->capture = portal_capture_stream_new(capture_ctx, source,
		with_cursor, on_capture_size, on_capture_ready, on_capture_stopped,
		stream, error);
	if (stream->capture == NULL) {
		g_free(stream);
		return NULL;
	}
	portal_capture_stream_set_failed_func(stream->capture,
	                                      on_capture_failed);
	if (!portal_capture_stream_wait_ready(stream->capture, 2000)) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
			"the compositor never described the capture source");
		portal_capture_stream_free(stream->capture);
		g_free(stream);
		return NULL;
	}
	portal_capture_stream_get_geometry(stream->capture, &w, &h);
	stream->width = w;
	stream->height = h;
	stream->stride = w * 4;
	stream->shm_format = portal_capture_stream_get_format(stream->capture);
	stream->spa_format = spa_format_from_shm(stream->shm_format);
	if (stream->spa_format == SPA_VIDEO_FORMAT_UNKNOWN) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
			"the compositor offered wl_shm format %u, which this "
			"backend does not know", stream->shm_format);
		portal_capture_stream_free(stream->capture);
		g_free(stream);
		return NULL;
	}
	stream->have_format = TRUE;

	props = pw_properties_new(
		PW_KEY_MEDIA_CLASS, "Video/Source",
		PW_KEY_MEDIA_ROLE, "Screen",
		PW_KEY_MEDIA_CATEGORY, "Capture",
		PW_KEY_NODE_NAME,
			source->is_window ? "gowl-window" : "gowl-screen",
		PW_KEY_NODE_DESCRIPTION,
			source->title != NULL ? source->title : "gowl capture",
		NULL);
	stream->stream = pw_stream_new(self->core, "gowl-screencast", props);
	if (stream->stream == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "could not create a PipeWire stream");
		portal_capture_stream_free(stream->capture);
		g_free(stream);
		return NULL;
	}
	pw_stream_add_listener(stream->stream, &stream->listener, &stream_events,
	                       stream);

	params[0] = build_format(stream, &b);
	res = pw_stream_connect(stream->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
		PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_ALLOC_BUFFERS, params, 1);
	if (res < 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		            "could not connect the PipeWire stream: %s",
		            spa_strerror(res));
		pw_stream_destroy(stream->stream);
		portal_capture_stream_free(stream->capture);
		g_free(stream);
		return NULL;
	}

	/*
	 * Until the server has bound the node, its id is SPA_ID_INVALID
	 * and it has no serial -- and Start() is about to put both in its
	 * reply.  A short bounded wait on PipeWire's loop, here, rather
	 * than an id of 4294967295 that a consumer would try to connect
	 * to.
	 */
	{
		gint64 end = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;

		while (g_get_monotonic_time() < end
		       && (pw_stream_get_node_id(stream->stream) == SPA_ID_INVALID
		           || portal_pw_stream_serial(stream) == 0)) {
			enum pw_stream_state state =
				pw_stream_get_state(stream->stream, NULL);

			if (state == PW_STREAM_STATE_ERROR)
				break;
			pw_loop_iterate(self->loop, 50);
		}
	}

	return stream;
}

void
portal_pw_stream_set_ended_func(PortalPwStream          *stream,
                                PortalPwStreamEndedFunc  on_ended,
                                gpointer                 data)
{
	if (stream == NULL)
		return;
	stream->on_ended = on_ended;
	stream->ended_data = data;
}

guint64
portal_pw_stream_serial(PortalPwStream *stream)
{
	const struct pw_properties *props;
	const char *value;
	guint64 serial = 0;

	if (stream == NULL || stream->stream == NULL)
		return 0;
	props = pw_stream_get_properties(stream->stream);
	value = props != NULL ? pw_properties_get(props, PW_KEY_OBJECT_SERIAL)
	                      : NULL;
	if (value == NULL
	    || !g_ascii_string_to_unsigned(value, 10, 1, G_MAXUINT64, &serial,
	                                   NULL))
		return 0;
	return serial;
}

guint32
portal_pw_stream_node_id(PortalPwStream *stream)
{
	if (stream == NULL || stream->stream == NULL)
		return SPA_ID_INVALID;
	return pw_stream_get_node_id(stream->stream);
}

void
portal_pw_stream_get_size(PortalPwStream *stream, guint32 *width,
                          guint32 *height)
{
	if (width != NULL)
		*width = stream != NULL ? stream->width : 0;
	if (height != NULL)
		*height = stream != NULL ? stream->height : 0;
}

void
portal_pw_stream_free(PortalPwStream *stream)
{
	if (stream == NULL)
		return;
	if (stream->stream != NULL) {
		spa_hook_remove(&stream->listener);
		pw_stream_destroy(stream->stream);
	}
	portal_capture_stream_free(stream->capture);
	g_free(stream);
}
