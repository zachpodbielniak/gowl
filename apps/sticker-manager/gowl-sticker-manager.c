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
 * gowl-sticker-manager.c - A small GTK4 window over the sticker library.
 *
 * For a gowl session without cmacs (cmacs has M-x cmacs-stickers, which
 * is the same thing as a buffer).  Everything it shows and changes is
 * libgowl's GowlStickerStore, and zips go through the same importer
 * and exporter as `gowl-sticker', compiled in -- so the window, the
 * command line, cmacs and the Super+space menu always agree.
 *
 * Layout: a sidebar of collections and their packs; the selected pack
 * (or a search) as a grid of stickers.  Click a sticker for what can be
 * done to it.  Drop zips on the window to import them, images to add
 * them to the selected pack.
 */

#include <adwaita.h>
#include <gtk/gtk.h>
#include <string.h>

#include "stickers/gowl-sticker.h"
#include "stickers/gowl-sticker-store.h"
#include "stickers/gowl-sticker-image.h"
#include "sticker-archive.h"

#define APP_ID      "org.gowl.StickerManager"
#define THUMB_PX    (112)

typedef struct {
	AdwApplication   *app;
	GtkWindow        *window;
	GowlStickerStore *store;
	GtkListBox       *sidebar;
	GtkFlowBox       *grid;
	GtkSearchEntry   *search;
	AdwToastOverlay  *toasts;
	GtkLabel         *title;
	gchar            *sel_collection;   /* the selected pack */
	gchar            *sel_pack;
} Manager;

static void refresh_sidebar(Manager *m);
static void refresh_grid(Manager *m);

static void
toast(
	Manager     *m,
	const gchar *fmt,
	...
) G_GNUC_PRINTF(2, 3);

static void
toast(
	Manager     *m,
	const gchar *fmt,
	...
){
	va_list ap;
	g_autofree gchar *text = NULL;

	va_start(ap, fmt);
	text = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	adw_toast_overlay_add_toast(m->toasts, adw_toast_new(text));
}

static void
reload_all(Manager *m)
{
	gowl_sticker_store_reload(m->store, NULL);
	refresh_sidebar(m);
	refresh_grid(m);
}

/* ------------------------------------------------------------------ */
/* Sidebar                                                            */
/* ------------------------------------------------------------------ */

static void
on_row_selected(
	GtkListBox    *box,
	GtkListBoxRow *row,
	gpointer       data
){
	Manager *m = data;
	const gchar *col;
	const gchar *pack;

	if (row == NULL)
		return;
	col = g_object_get_data(G_OBJECT(row), "collection");
	pack = g_object_get_data(G_OBJECT(row), "pack");
	if (pack == NULL)
		return;     /* a collection heading */
	g_free(m->sel_collection);
	g_free(m->sel_pack);
	m->sel_collection = g_strdup(col);
	m->sel_pack = g_strdup(pack);
	gtk_editable_set_text(GTK_EDITABLE(m->search), "");
	refresh_grid(m);
}

static void
refresh_sidebar(Manager *m)
{
	g_autoptr(GPtrArray) cols = NULL;
	GtkWidget *child;
	guint i;
	guint j;

	while ((child = gtk_widget_get_first_child(GTK_WIDGET(m->sidebar))) != NULL)
		gtk_list_box_remove(m->sidebar, child);

	cols = gowl_sticker_store_list_collections(m->store);
	for (i = 0; i < cols->len; i++) {
		GowlStickerCollection *c = g_ptr_array_index(cols, i);
		GPtrArray *packs = gowl_sticker_collection_get_packs(c);
		GtkWidget *head;
		GtkWidget *label;

		label = gtk_label_new(gowl_sticker_collection_get_name(c));
		gtk_widget_add_css_class(label, "heading");
		gtk_label_set_xalign(GTK_LABEL(label), 0.0);
		head = gtk_list_box_row_new();
		gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(head), label);
		gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(head), FALSE);
		gtk_widget_set_margin_top(head, 8);
		g_object_set_data_full(G_OBJECT(head), "collection",
		                       g_strdup(gowl_sticker_collection_get_id(c)), g_free);
		gtk_list_box_append(m->sidebar, head);

		for (j = 0; j < packs->len; j++) {
			GowlStickerPack *p = g_ptr_array_index(packs, j);
			GtkWidget *row;
			GtkWidget *box;
			GtkWidget *name;
			GtkWidget *count;
			g_autofree gchar *n = NULL;

			box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
			name = gtk_label_new(gowl_sticker_pack_get_name(p));
			gtk_label_set_xalign(GTK_LABEL(name), 0.0);
			gtk_widget_set_hexpand(name, TRUE);
			n = g_strdup_printf("%u", gowl_sticker_pack_get_stickers(p)->len);
			count = gtk_label_new(n);
			gtk_widget_add_css_class(count, "dim-label");
			gtk_box_append(GTK_BOX(box), name);
			gtk_box_append(GTK_BOX(box), count);
			gtk_widget_set_margin_start(box, 16);
			row = gtk_list_box_row_new();
			gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
			g_object_set_data_full(G_OBJECT(row), "collection",
			                       g_strdup(gowl_sticker_collection_get_id(c)), g_free);
			g_object_set_data_full(G_OBJECT(row), "pack",
			                       g_strdup(gowl_sticker_pack_get_id(p)), g_free);
			gtk_list_box_append(m->sidebar, row);
			if (m->sel_pack == NULL) {
				m->sel_collection = g_strdup(gowl_sticker_collection_get_id(c));
				m->sel_pack = g_strdup(gowl_sticker_pack_get_id(p));
			}
			if (g_strcmp0(m->sel_collection, gowl_sticker_collection_get_id(c)) == 0 &&
			    g_strcmp0(m->sel_pack, gowl_sticker_pack_get_id(p)) == 0)
				gtk_list_box_select_row(m->sidebar, GTK_LIST_BOX_ROW(row));
		}
	}
}

/* ------------------------------------------------------------------ */
/* A sticker's actions                                                */
/* ------------------------------------------------------------------ */

static const gchar *
id_of(GtkWidget *w)
{
	return g_object_get_data(G_OBJECT(w), "sticker-id");
}

/*
 * copy_sticker:
 *
 * Onto the clipboard as an image (and as the file): what a chat
 * window's paste wants.
 */
static void
copy_sticker(
	Manager     *m,
	const gchar *id
){
	g_autoptr(GowlSticker) s = gowl_sticker_store_lookup(m->store, id);
	g_autoptr(GFile) f = NULL;
	g_autoptr(GdkTexture) tex = NULL;
	GdkClipboard *cb;

	if (s == NULL)
		return;
	f = g_file_new_for_path(gowl_sticker_get_path(s));
	tex = gdk_texture_new_from_file(f, NULL);
	cb = gtk_widget_get_clipboard(GTK_WIDGET(m->window));
	if (tex != NULL)
		gdk_clipboard_set_texture(cb, tex);
	else
		gdk_clipboard_set(cb, G_TYPE_FILE, f);
	gowl_sticker_store_note_used(m->store, id);
	toast(m, "Copied %s", gowl_sticker_get_name(s));
}

typedef struct {
	Manager  *m;
	gchar    *id;
	GtkEntry *name;
	GtkEntry *tags;
	GtkEntry *mood;
} EditCtx;

static void
edit_ctx_free(EditCtx *c)
{
	g_free(c->id);
	g_free(c);
}

/* The GClosureNotify forms, so no function pointer is cast. */
static void
edit_ctx_notify(
	gpointer  data,
	GClosure *closure
){
	edit_ctx_free(data);
}

static void
free_notify(
	gpointer  data,
	GClosure *closure
){
	g_free(data);
}

static void
on_edit_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        data
){
	EditCtx *c = data;
	g_autoptr(GError) err = NULL;
	g_auto(GStrv) parts = NULL;
	GPtrArray *tags;
	guint i;

	if (g_strcmp0(response, "save") != 0)
		return;
	parts = g_strsplit(gtk_editable_get_text(GTK_EDITABLE(c->tags)), ",", -1);
	tags = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; parts[i] != NULL; i++) {
		g_strstrip(parts[i]);
		if (parts[i][0] != '\0')
			g_ptr_array_add(tags, g_strdup(parts[i]));
	}
	g_ptr_array_add(tags, NULL);
	if (!gowl_sticker_store_update_sticker(c->m->store, c->id,
	        gtk_editable_get_text(GTK_EDITABLE(c->name)),
	        (const gchar * const *)tags->pdata,
	        gtk_editable_get_text(GTK_EDITABLE(c->mood)), &err))
		toast(c->m, "%s", err->message);
	g_ptr_array_unref(tags);
	refresh_grid(c->m);
}

static GtkEntry *
labelled_entry(
	GtkBox      *box,
	const gchar *label,
	const gchar *value
){
	GtkWidget *l = gtk_label_new(label);
	GtkWidget *e = gtk_entry_new();

	gtk_label_set_xalign(GTK_LABEL(l), 0.0);
	gtk_editable_set_text(GTK_EDITABLE(e), value != NULL ? value : "");
	gtk_box_append(box, l);
	gtk_box_append(box, e);
	return GTK_ENTRY(e);
}

static void
edit_sticker(
	Manager     *m,
	const gchar *id
){
	g_autoptr(GowlSticker) s = gowl_sticker_store_lookup(m->store, id);
	g_autofree gchar *tags = NULL;
	AdwDialog *d;
	GtkWidget *box;
	EditCtx *c;

	if (s == NULL)
		return;
	tags = gowl_sticker_get_tags(s) != NULL
		? g_strjoinv(", ", (gchar **)gowl_sticker_get_tags(s)) : g_strdup("");
	d = adw_alert_dialog_new("Edit sticker", id);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	c = g_new0(EditCtx, 1);
	c->m = m;
	c->id = g_strdup(id);
	c->name = labelled_entry(GTK_BOX(box), "Name", gowl_sticker_get_name(s));
	c->tags = labelled_entry(GTK_BOX(box), "Tags (comma-separated)", tags);
	c->mood = labelled_entry(GTK_BOX(box),
		"Mood (happy, laughing, smug, angry, sad, surprised, love, tired, "
		"confused, cool, calm)", gowl_sticker_get_mood(s));
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(d), box);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(d), "cancel", "Cancel",
	                               "save", "Save", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(d), "save",
	                                         ADW_RESPONSE_SUGGESTED);
	g_signal_connect_data(d, "response", G_CALLBACK(on_edit_response), c,
	                      edit_ctx_notify, 0);
	adw_dialog_present(d, GTK_WIDGET(m->window));
}

static void
on_remove_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        data
){
	EditCtx *c = data;
	g_autoptr(GError) err = NULL;

	if (g_strcmp0(response, "remove") != 0)
		return;
	if (!gowl_sticker_store_remove_sticker(c->m->store, c->id, &err))
		toast(c->m, "%s", err->message);
	else
		toast(c->m, "Moved to the trash");
	reload_all(c->m);
}

static void
remove_sticker(
	Manager     *m,
	const gchar *id
){
	AdwDialog *d;
	EditCtx *c;

	d = adw_alert_dialog_new("Remove this sticker?",
	                         "It goes to the trash, where it can be restored.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(d), "cancel", "Cancel",
	                               "remove", "Remove", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(d), "remove",
	                                         ADW_RESPONSE_DESTRUCTIVE);
	c = g_new0(EditCtx, 1);
	c->m = m;
	c->id = g_strdup(id);
	g_signal_connect_data(d, "response", G_CALLBACK(on_remove_response), c,
	                      edit_ctx_notify, 0);
	adw_dialog_present(d, GTK_WIDGET(m->window));
}

/* The popover's buttons all land here, told which by their name. */
static void
on_action_clicked(
	GtkButton *button,
	gpointer   data
){
	Manager *m = data;
	const gchar *what = gtk_widget_get_name(GTK_WIDGET(button));
	g_autofree gchar *id = g_strdup(id_of(GTK_WIDGET(button)));
	GtkWidget *pop = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);

	if (pop != NULL)
		gtk_popover_popdown(GTK_POPOVER(pop));
	if (g_strcmp0(what, "copy") == 0) {
		copy_sticker(m, id);
	} else if (g_strcmp0(what, "edit") == 0) {
		edit_sticker(m, id);
	} else if (g_strcmp0(what, "favorite") == 0) {
		g_autoptr(GowlSticker) s = gowl_sticker_store_lookup(m->store, id);

		if (s != NULL)
			gowl_sticker_store_set_favorite(m->store, id,
			                                !gowl_sticker_get_favorite(s), NULL);
		refresh_grid(m);
	} else if (g_strcmp0(what, "cover") == 0) {
		gowl_sticker_store_move_sticker(m->store, id, NULL, NULL, 0, NULL);
		refresh_grid(m);
	} else if (g_strcmp0(what, "remove") == 0) {
		remove_sticker(m, id);
	}
}

static GtkWidget *
action_button(
	Manager     *m,
	const gchar *id,
	const gchar *what,
	const gchar *label
){
	GtkWidget *b = gtk_button_new_with_label(label);

	gtk_widget_set_name(b, what);
	gtk_widget_add_css_class(b, "flat");
	g_object_set_data_full(G_OBJECT(b), "sticker-id", g_strdup(id), g_free);
	g_signal_connect(b, "clicked", G_CALLBACK(on_action_clicked), m);
	return b;
}

/* ------------------------------------------------------------------ */
/* Grid                                                               */
/* ------------------------------------------------------------------ */

static GtkWidget *
sticker_tile(
	Manager     *m,
	GowlSticker *s
){
	g_autoptr(GError) err = NULL;
	g_autofree gchar *thumb = NULL;
	g_autofree gchar *tip = NULL;
	GtkWidget *menu;
	GtkWidget *pop;
	GtkWidget *box;
	GtkWidget *pic;
	GtkWidget *label;
	GtkWidget *popbox;
	const gchar *id = gowl_sticker_get_id(s);

	/* The store's thumbnail: one decoder for every format a pack may
	 * hold, and cached by hash. */
	thumb = gowl_sticker_store_thumbnail(m->store, s, THUMB_PX, &err);
	pic = thumb != NULL ? gtk_picture_new_for_filename(thumb)
	                    : gtk_image_new_from_icon_name("image-missing");
	gtk_widget_set_size_request(pic, THUMB_PX, THUMB_PX);
	if (GTK_IS_PICTURE(pic))
		gtk_picture_set_content_fit(GTK_PICTURE(pic), GTK_CONTENT_FIT_CONTAIN);

	label = gtk_label_new(gowl_sticker_get_name(s));
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 12);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_box_append(GTK_BOX(box), pic);
	gtk_box_append(GTK_BOX(box), label);
	if (gowl_sticker_get_favorite(s)) {
		GtkWidget *star = gtk_label_new("★ favourite");
		gtk_widget_add_css_class(star, "accent");
		gtk_box_append(GTK_BOX(box), star);
	}

	popbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_box_append(GTK_BOX(popbox), action_button(m, id, "copy", "Copy"));
	gtk_box_append(GTK_BOX(popbox), action_button(m, id, "edit", "Name, tags, mood…"));
	gtk_box_append(GTK_BOX(popbox), action_button(m, id, "favorite",
		gowl_sticker_get_favorite(s) ? "Not a favourite" : "Favourite"));
	gtk_box_append(GTK_BOX(popbox), action_button(m, id, "cover", "Make the pack's cover"));
	gtk_box_append(GTK_BOX(popbox), action_button(m, id, "remove", "Remove…"));
	pop = gtk_popover_new();
	gtk_popover_set_child(GTK_POPOVER(pop), popbox);

	menu = gtk_menu_button_new();
	gtk_menu_button_set_child(GTK_MENU_BUTTON(menu), box);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu), pop);
	gtk_widget_add_css_class(menu, "flat");
	tip = g_strdup_printf("%s\n%s / %s", gowl_sticker_get_name(s),
	                      gowl_sticker_get_collection_name(s),
	                      gowl_sticker_get_pack_name(s));
	gtk_widget_set_tooltip_text(menu, tip);
	return menu;
}

static void
refresh_grid(Manager *m)
{
	g_autoptr(GPtrArray) list = NULL;
	const gchar *query = gtk_editable_get_text(GTK_EDITABLE(m->search));
	GtkWidget *child;
	guint i;

	while ((child = gtk_widget_get_first_child(GTK_WIDGET(m->grid))) != NULL)
		gtk_flow_box_remove(m->grid, child);

	if (query != NULL && *query != '\0') {
		list = gowl_sticker_store_search(m->store, query, 300);
		gtk_label_set_text(m->title, "Search");
	} else if (m->sel_pack != NULL) {
		g_autoptr(GowlStickerPack) p =
			gowl_sticker_store_lookup_pack(m->store, m->sel_collection, m->sel_pack);

		list = g_ptr_array_new_with_free_func(g_object_unref);
		if (p != NULL) {
			GPtrArray *st = gowl_sticker_pack_get_stickers(p);

			for (i = 0; i < st->len; i++)
				g_ptr_array_add(list, g_object_ref(g_ptr_array_index(st, i)));
			gtk_label_set_text(m->title, gowl_sticker_pack_get_name(p));
		}
	} else {
		list = g_ptr_array_new_with_free_func(g_object_unref);
		gtk_label_set_text(m->title, "No stickers yet: import a zip or make a pack");
	}
	for (i = 0; i < list->len; i++)
		gtk_flow_box_append(m->grid, sticker_tile(m, g_ptr_array_index(list, i)));
}

static void
on_search_changed(
	GtkSearchEntry *entry,
	gpointer        data
){
	refresh_grid(data);
}

/* ------------------------------------------------------------------ */
/* Importing, adding, exporting                                       */
/* ------------------------------------------------------------------ */

/*
 * take_files:
 *
 * Dropped or chosen files: a zip is imported as a new collection, an
 * image is added to the selected pack.
 */
static void
take_files(
	Manager *m,
	GSList  *files
){
	guint imported = 0;
	guint added = 0;
	GSList *l;

	for (l = files; l != NULL; l = l->next) {
		g_autofree gchar *path = g_file_get_path(l->data);
		g_autoptr(GError) err = NULL;
		GowlStickerImageInfo info;

		if (path == NULL)
			continue;
		if (gowl_sticker_image_sniff_file(path, &info, NULL, NULL)) {
			g_autofree gchar *id = NULL;

			if (m->sel_pack == NULL) {
				toast(m, "Make or pick a pack to add images to");
				return;
			}
			id = gowl_sticker_store_add_file(m->store, m->sel_collection,
			                                 m->sel_pack, path, NULL, NULL,
			                                 TRUE, &err);
			if (id == NULL)
				toast(m, "%s", err->message);
			else
				added++;
		} else {
			g_autoptr(StickerImportResult) r =
				sticker_archive_import(m->store, path, NULL, &err);

			if (r == NULL) {
				toast(m, "%s", err->message);
			} else {
				imported++;
				g_free(m->sel_collection);
				g_free(m->sel_pack);
				m->sel_collection = g_strdup(r->collection_id);
				m->sel_pack = NULL;
			}
		}
	}
	reload_all(m);
	if (imported > 0)
		toast(m, "Imported %u zip(s)", imported);
	if (added > 0)
		toast(m, "Added %u sticker(s)", added);
}

static gboolean
on_drop(
	GtkDropTarget *target,
	const GValue  *value,
	gdouble        x,
	gdouble        y,
	gpointer       data
){
	GdkFileList *list;

	if (!G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST))
		return FALSE;
	list = g_value_get_boxed(value);
	take_files(data, gdk_file_list_get_files(list));
	return TRUE;
}

static void
on_open_done(
	GObject      *src,
	GAsyncResult *res,
	gpointer      data
){
	g_autoptr(GListModel) files = NULL;
	GSList *list = NULL;
	guint i;

	files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(src), res, NULL);
	if (files == NULL)
		return;
	for (i = 0; i < g_list_model_get_n_items(files); i++)
		list = g_slist_append(list, g_list_model_get_item(files, i));
	take_files(data, list);
	g_slist_free_full(list, g_object_unref);
}

static void
on_import_clicked(
	GtkButton *b,
	gpointer   data
){
	Manager *m = data;
	g_autoptr(GtkFileDialog) d = gtk_file_dialog_new();

	gtk_file_dialog_set_title(d, "Import sticker zips, or add images to the pack");
	gtk_file_dialog_open_multiple(d, m->window, NULL, on_open_done, m);
}

typedef struct {
	Manager            *m;
	StickerExportFormat fmt;
} ExportCtx;

static void
on_save_done(
	GObject      *src,
	GAsyncResult *res,
	gpointer      data
){
	ExportCtx *c = data;
	g_autoptr(GFile) f = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(src), res, NULL);
	g_autoptr(GPtrArray) packs = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GError) err = NULL;
	g_autofree gchar *path = NULL;
	GowlStickerPack *p;

	if (f == NULL) {
		g_free(c);
		return;
	}
	path = g_file_get_path(f);
	p = gowl_sticker_store_lookup_pack(c->m->store, c->m->sel_collection,
	                                   c->m->sel_pack);
	if (p != NULL)
		g_ptr_array_add(packs, p);
	if (!sticker_archive_export(c->m->store, c->fmt, packs, path, &err))
		toast(c->m, "%s", err->message);
	else
		toast(c->m, "Wrote %s", path);
	g_free(c);
}

static void
export_as(
	Manager            *m,
	StickerExportFormat fmt
){
	g_autoptr(GtkFileDialog) d = gtk_file_dialog_new();
	g_autofree gchar *name = NULL;
	ExportCtx *c;

	if (m->sel_pack == NULL) {
		toast(m, "Pick a pack to export");
		return;
	}
	name = g_strdup_printf("%s%s.zip", m->sel_pack,
	                       fmt == STICKER_EXPORT_MATRIX ? "-matrix" : "");
	gtk_file_dialog_set_initial_name(d, name);
	c = g_new0(ExportCtx, 1);
	c->m = m;
	c->fmt = fmt;
	gtk_file_dialog_save(d, m->window, NULL, on_save_done, c);
}

static void
on_export_pack(GtkButton *b, gpointer data)
{
	export_as(data, STICKER_EXPORT_PACK);
}

static void
on_export_app(GtkButton *b, gpointer data)
{
	export_as(data, STICKER_EXPORT_APP);
}

static void
on_export_matrix(GtkButton *b, gpointer data)
{
	export_as(data, STICKER_EXPORT_MATRIX);
}

typedef struct {
	Manager  *m;
	GtkEntry *name;
	GtkEntry *author;
} PackCtx;

static void
on_new_pack_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        data
){
	PackCtx *c = data;
	g_autoptr(GError) err = NULL;
	g_autofree gchar *id = NULL;
	const gchar *name = gtk_editable_get_text(GTK_EDITABLE(c->name));
	const gchar *author = gtk_editable_get_text(GTK_EDITABLE(c->author));

	if (g_strcmp0(response, "create") != 0 || *name == '\0')
		return;
	id = gowl_sticker_store_create_pack(c->m->store, NULL, name,
	                                    *author ? author : NULL, &err);
	if (id == NULL) {
		toast(c->m, "%s", err->message);
		return;
	}
	g_free(c->m->sel_collection);
	g_free(c->m->sel_pack);
	c->m->sel_collection = g_strdup(GOWL_STICKER_LOCAL_COLLECTION);
	c->m->sel_pack = g_steal_pointer(&id);
	reload_all(c->m);
	toast(c->m, "Made the pack: now drop images on the window");
}

static void
on_new_pack(
	GtkButton *b,
	gpointer   data
){
	Manager *m = data;
	AdwDialog *d = adw_alert_dialog_new("New pack",
		"A pack of your own, in the collection \xe2\x80\x9cMy stickers\xe2\x80\x9d.");
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	PackCtx *c = g_new0(PackCtx, 1);

	c->m = m;
	c->name = labelled_entry(GTK_BOX(box), "Name", "");
	c->author = labelled_entry(GTK_BOX(box), "Author (optional)", g_get_real_name());
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(d), box);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(d), "cancel", "Cancel",
	                               "create", "Create", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(d), "create",
	                                         ADW_RESPONSE_SUGGESTED);
	g_signal_connect_data(d, "response", G_CALLBACK(on_new_pack_response), c,
	                      free_notify, 0);
	adw_dialog_present(d, GTK_WIDGET(m->window));
}

/* ------------------------------------------------------------------ */
/* Window                                                             */
/* ------------------------------------------------------------------ */

static GtkWidget *
export_menu(Manager *m)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *pop = gtk_popover_new();
	GtkWidget *btn = gtk_menu_button_new();
	GtkWidget *a = gtk_button_new_with_label("LibreSticker pack (.zip)");
	GtkWidget *b = gtk_button_new_with_label("LibreSticker app backup (.zip)");
	GtkWidget *c = gtk_button_new_with_label("Matrix image pack (*-matrix.zip)");

	gtk_widget_add_css_class(a, "flat");
	gtk_widget_add_css_class(b, "flat");
	gtk_widget_add_css_class(c, "flat");
	g_signal_connect(a, "clicked", G_CALLBACK(on_export_pack), m);
	g_signal_connect(b, "clicked", G_CALLBACK(on_export_app), m);
	g_signal_connect(c, "clicked", G_CALLBACK(on_export_matrix), m);
	gtk_box_append(GTK_BOX(box), a);
	gtk_box_append(GTK_BOX(box), b);
	gtk_box_append(GTK_BOX(box), c);
	gtk_popover_set_child(GTK_POPOVER(pop), box);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(btn), pop);
	gtk_menu_button_set_label(GTK_MENU_BUTTON(btn), "Export");
	return btn;
}

static void
on_activate(
	GApplication *app,
	gpointer      data
){
	Manager *m = data;
	GtkWidget *win;
	GtkWidget *header;
	GtkWidget *split;
	GtkWidget *side_scroll;
	GtkWidget *grid_scroll;
	GtkWidget *right;
	GtkWidget *import;
	GtkWidget *newpack;
	GtkWidget *toolbar;
	GtkDropTarget *drop;

	if (m->window != NULL) {
		gtk_window_present(m->window);
		return;
	}
	win = adw_application_window_new(GTK_APPLICATION(app));
	m->window = GTK_WINDOW(win);
	gtk_window_set_title(m->window, "Stickers");
	gtk_window_set_default_size(m->window, 1000, 680);

	m->sidebar = GTK_LIST_BOX(gtk_list_box_new());
	gtk_widget_add_css_class(GTK_WIDGET(m->sidebar), "navigation-sidebar");
	g_signal_connect(m->sidebar, "row-selected", G_CALLBACK(on_row_selected), m);
	side_scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(side_scroll), GTK_WIDGET(m->sidebar));
	gtk_widget_set_size_request(side_scroll, 240, -1);

	m->grid = GTK_FLOW_BOX(gtk_flow_box_new());
	gtk_flow_box_set_selection_mode(m->grid, GTK_SELECTION_NONE);
	gtk_flow_box_set_max_children_per_line(m->grid, 30);
	gtk_widget_set_valign(GTK_WIDGET(m->grid), GTK_ALIGN_START);
	gtk_widget_set_margin_start(GTK_WIDGET(m->grid), 12);
	gtk_widget_set_margin_end(GTK_WIDGET(m->grid), 12);
	grid_scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(grid_scroll), GTK_WIDGET(m->grid));
	gtk_widget_set_vexpand(grid_scroll, TRUE);

	m->title = GTK_LABEL(gtk_label_new(""));
	gtk_widget_add_css_class(GTK_WIDGET(m->title), "title-2");
	gtk_label_set_xalign(m->title, 0.0);
	gtk_widget_set_margin_start(GTK_WIDGET(m->title), 16);
	gtk_widget_set_margin_top(GTK_WIDGET(m->title), 12);

	right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_box_append(GTK_BOX(right), GTK_WIDGET(m->title));
	gtk_box_append(GTK_BOX(right), grid_scroll);

	split = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
	gtk_paned_set_start_child(GTK_PANED(split), side_scroll);
	gtk_paned_set_end_child(GTK_PANED(split), right);
	gtk_paned_set_shrink_start_child(GTK_PANED(split), FALSE);
	/* The grid takes the room; the sidebar keeps its own width. */
	gtk_paned_set_resize_start_child(GTK_PANED(split), FALSE);
	gtk_paned_set_position(GTK_PANED(split), 260);

	header = adw_header_bar_new();
	import = gtk_button_new_with_label("Import…");
	gtk_widget_set_tooltip_text(import, "Import sticker zips, or add images to the selected pack");
	g_signal_connect(import, "clicked", G_CALLBACK(on_import_clicked), m);
	newpack = gtk_button_new_from_icon_name("list-add-symbolic");
	gtk_widget_set_tooltip_text(newpack, "New pack");
	g_signal_connect(newpack, "clicked", G_CALLBACK(on_new_pack), m);
	m->search = GTK_SEARCH_ENTRY(gtk_search_entry_new());
	gtk_search_entry_set_placeholder_text(m->search, "Search names, tags, moods");
	g_signal_connect(m->search, "search-changed", G_CALLBACK(on_search_changed), m);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), import);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), newpack);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), export_menu(m));
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), GTK_WIDGET(m->search));

	m->toasts = ADW_TOAST_OVERLAY(adw_toast_overlay_new());
	adw_toast_overlay_set_child(m->toasts, split);
	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), GTK_WIDGET(m->toasts));
	adw_application_window_set_content(ADW_APPLICATION_WINDOW(win), toolbar);

	drop = gtk_drop_target_new(GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
	g_signal_connect(drop, "drop", G_CALLBACK(on_drop), m);
	gtk_widget_add_controller(win, GTK_EVENT_CONTROLLER(drop));

	refresh_sidebar(m);
	refresh_grid(m);
	gtk_window_present(m->window);
}

static const gchar *LICENSE_TEXT =
	"gowl-sticker-manager - manage the gowl sticker library\n"
	"Copyright (C) 2026  Zach Podbielniak\n"
	"License AGPLv3+: GNU AGPL version 3 or later "
	"<https://www.gnu.org/licenses/agpl.html>.\n"
	"This is free software: you are free to change and redistribute it.\n"
	"There is NO WARRANTY, to the extent permitted by law.\n";

int
main(
	int    argc,
	char **argv
){
	Manager m;
	gboolean license = FALSE;
	gchar *dir = NULL;
	GOptionEntry entries[] = {
		{ "license", 0, 0, G_OPTION_ARG_NONE, &license, "Show the license", NULL },
		{ "dir", 0, 0, G_OPTION_ARG_FILENAME, &dir,
		  "Another library folder (default $GOWL_STICKER_DIR, else "
		  "$XDG_DATA_HOME/gowl/stickers)", "DIR" },
		{ NULL }
	};
	gint rc;

	memset(&m, 0, sizeof(m));
	m.app = adw_application_new(APP_ID, G_APPLICATION_DEFAULT_FLAGS);
	g_application_add_main_option_entries(G_APPLICATION(m.app), entries);
	g_application_set_option_context_summary(G_APPLICATION(m.app),
		"Manage the gowl sticker library: collections, packs, import, export.");
	g_application_set_option_context_description(G_APPLICATION(m.app),
		"Examples:\n"
		"  gowl-sticker-manager\n"
		"  gowl-sticker-manager --dir ~/stickers-test\n"
		"\n"
		"Drop libresticker zips on the window to import them; drop images\n"
		"to add them to the selected pack.");
	{
		/* --license and --dir are read before the application runs,
		 * so a second instance does not swallow them. */
		g_autoptr(GOptionContext) ctx = g_option_context_new(NULL);

		g_option_context_add_main_entries(ctx, entries, NULL);
		g_option_context_set_ignore_unknown_options(ctx, TRUE);
		g_option_context_set_help_enabled(ctx, FALSE);
		g_option_context_parse(ctx, &argc, &argv, NULL);
	}
	if (license) {
		g_print("%s", LICENSE_TEXT);
		return 0;
	}
	m.store = dir != NULL ? gowl_sticker_store_new(dir, NULL, NULL)
	                      : g_object_ref(gowl_sticker_store_get_default());
	g_signal_connect(m.app, "activate", G_CALLBACK(on_activate), &m);
	rc = g_application_run(G_APPLICATION(m.app), argc, argv);
	g_object_unref(m.app);
	g_object_unref(m.store);
	g_free(m.sel_collection);
	g_free(m.sel_pack);
	g_free(dir);
	return rc;
}
