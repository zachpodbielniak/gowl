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

#include "gowl-embed-renderer.h"

/*
 * The attached client, weakly.  It used to be each subclass's raw,
 * unowned pointer: a client destroyed or finalized while attached --
 * an embedded application that exits on its own -- left the renderer
 * reading freed memory on its next commit.  Now a finalized client
 * reads as NULL, and the window's ::destroy detaches the renderer.
 */
typedef struct {
	GWeakRef client;
	gulong   destroy_handler;
} GowlEmbedRendererPrivate;

G_DEFINE_TYPE_WITH_PRIVATE(GowlEmbedRenderer, gowl_embed_renderer,
                           G_TYPE_OBJECT)

static gboolean
default_supports_dmabuf(GowlEmbedRenderer *self)
{
	(void)self;
	return FALSE;
}

#define EMBED_PRIV(self) \
	((GowlEmbedRendererPrivate *) \
	 gowl_embed_renderer_get_instance_private(self))

/* Lets go of the attached client: the weak reference and the handler
 * on its ::destroy. */
static void
forget_client(GowlEmbedRenderer *self)
{
	GowlEmbedRendererPrivate *priv = EMBED_PRIV(self);
	GObject *client = g_weak_ref_get(&priv->client);

	if (client != NULL) {
		if (priv->destroy_handler != 0)
			g_signal_handler_disconnect(client,
			                            priv->destroy_handler);
		g_object_unref(client);
	}
	priv->destroy_handler = 0;
	g_weak_ref_set(&priv->client, NULL);
}

/* The attached window was destroyed: nothing of it may be read again. */
static void
on_client_destroyed(GObject *client, gpointer data)
{
	(void)client;
	gowl_embed_renderer_detach(GOWL_EMBED_RENDERER(data));
}

static void
gowl_embed_renderer_dispose(GObject *object)
{
	forget_client(GOWL_EMBED_RENDERER(object));
	G_OBJECT_CLASS(gowl_embed_renderer_parent_class)->dispose(object);
}

static void
gowl_embed_renderer_finalize(GObject *object)
{
	g_weak_ref_clear(&EMBED_PRIV(GOWL_EMBED_RENDERER(object))->client);
	G_OBJECT_CLASS(gowl_embed_renderer_parent_class)->finalize(object);
}

static void
gowl_embed_renderer_class_init(GowlEmbedRendererClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose  = gowl_embed_renderer_dispose;
	object_class->finalize = gowl_embed_renderer_finalize;
	klass->attach          = NULL;
	klass->commit          = NULL;
	klass->resize          = NULL;
	klass->detach          = NULL;
	klass->supports_dmabuf = default_supports_dmabuf;
}

static void
gowl_embed_renderer_init(GowlEmbedRenderer *self)
{
	g_weak_ref_init(&EMBED_PRIV(self)->client, NULL);
}

gpointer
gowl_embed_renderer_dup_client(GowlEmbedRenderer *self)
{
	g_return_val_if_fail(GOWL_IS_EMBED_RENDERER(self), NULL);

	return g_weak_ref_get(&EMBED_PRIV(self)->client);
}

void
gowl_embed_renderer_attach(GowlEmbedRenderer *self, gpointer client)
{
	GowlEmbedRendererClass *klass;

	g_return_if_fail(GOWL_IS_EMBED_RENDERER(self));

	forget_client(self);
	if (client != NULL && G_IS_OBJECT(client)) {
		GowlEmbedRendererPrivate *priv = EMBED_PRIV(self);

		g_weak_ref_set(&priv->client, client);
		if (g_signal_lookup("destroy", G_OBJECT_TYPE(client)) != 0)
			priv->destroy_handler = g_signal_connect_object(
				client, "destroy",
				G_CALLBACK(on_client_destroyed), self, 0);
	}
	klass = GOWL_EMBED_RENDERER_GET_CLASS(self);
	if (klass->attach != NULL)
		klass->attach(self, client);
}

void
gowl_embed_renderer_commit(GowlEmbedRenderer *self)
{
	GowlEmbedRendererClass *klass;

	g_return_if_fail(GOWL_IS_EMBED_RENDERER(self));

	klass = GOWL_EMBED_RENDERER_GET_CLASS(self);
	if (klass->commit != NULL)
		klass->commit(self);
}

void
gowl_embed_renderer_resize(GowlEmbedRenderer *self,
                            gint               width,
                            gint               height)
{
	GowlEmbedRendererClass *klass;

	g_return_if_fail(GOWL_IS_EMBED_RENDERER(self));

	klass = GOWL_EMBED_RENDERER_GET_CLASS(self);
	if (klass->resize != NULL)
		klass->resize(self, width, height);
}

void
gowl_embed_renderer_detach(GowlEmbedRenderer *self)
{
	GowlEmbedRendererClass *klass;

	g_return_if_fail(GOWL_IS_EMBED_RENDERER(self));

	klass = GOWL_EMBED_RENDERER_GET_CLASS(self);
	if (klass->detach != NULL)
		klass->detach(self);
	forget_client(self);
}

gboolean
gowl_embed_renderer_supports_dmabuf(GowlEmbedRenderer *self)
{
	GowlEmbedRendererClass *klass;

	g_return_val_if_fail(GOWL_IS_EMBED_RENDERER(self), FALSE);

	klass = GOWL_EMBED_RENDERER_GET_CLASS(self);
	if (klass->supports_dmabuf != NULL)
		return klass->supports_dmabuf(self);
	return FALSE;
}
