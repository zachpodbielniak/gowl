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

#include "gowl-focus-token.h"
#include "core/gowl-client.h"

/**
 * struct _GowlFocusToken:
 * @saved_client: the previously focused #GowlClient, held weakly: a
 *   client finalized while the token lives reads as %NULL, and so does
 *   one whose window was destroyed (gowl_client_is_destroyed()).  It
 *   was a raw pointer, and an embedder holding a token across an
 *   embedded application's exit focused freed memory on the pop.
 * @reason: why the redirect was initiated (recorded for signals and
 *   introspection)
 *
 * Private representation of a #GowlFocusToken.
 */
struct _GowlFocusToken {
	GWeakRef        saved_client;
	GowlFocusReason reason;
};

G_DEFINE_BOXED_TYPE(GowlFocusToken, gowl_focus_token,
                    gowl_focus_token_copy, gowl_focus_token_free)

GowlFocusToken *
gowl_focus_token_new(gpointer        saved_client,
                      GowlFocusReason reason)
{
	GowlFocusToken *self;

	self = g_slice_new0(GowlFocusToken);
	g_weak_ref_init(&self->saved_client,
	                saved_client != NULL && G_IS_OBJECT(saved_client)
	                ? saved_client : NULL);
	self->reason = reason;

	return self;
}

GowlFocusToken *
gowl_focus_token_copy(const GowlFocusToken *self)
{
	GowlFocusToken *copy;
	gpointer client;

	if (self == NULL)
		return NULL;

	client = g_weak_ref_get((GWeakRef *)&self->saved_client);
	copy = gowl_focus_token_new(client, self->reason);
	if (client != NULL)
		g_object_unref(client);
	return copy;
}

void
gowl_focus_token_free(GowlFocusToken *self)
{
	if (self == NULL)
		return;
	g_weak_ref_clear(&self->saved_client);
	g_slice_free(GowlFocusToken, self);
}

gpointer
gowl_focus_token_dup_saved_client(const GowlFocusToken *self)
{
	gpointer client;

	if (self == NULL)
		return NULL;
	client = g_weak_ref_get((GWeakRef *)&self->saved_client);
	if (client != NULL && GOWL_IS_CLIENT(client)
	    && gowl_client_is_destroyed(client)) {
		g_object_unref(client);
		return NULL;
	}
	return client;
}

gpointer
gowl_focus_token_get_saved_client(const GowlFocusToken *self)
{
	gpointer client = gowl_focus_token_dup_saved_client(self);

	/* A peek: alive now (some holder keeps it), so the pointer stays
	 * good for the caller's own use; never a freed one. */
	if (client != NULL)
		g_object_unref(client);
	return client;
}

GowlFocusReason
gowl_focus_token_get_reason(const GowlFocusToken *self)
{
	if (self == NULL)
		return GOWL_FOCUS_REASON_EXPLICIT;
	return self->reason;
}
