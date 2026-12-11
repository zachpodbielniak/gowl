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

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-bar"

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include <wayland-server-core.h>

#include "core/gowl-compositor.h"
#include "core/gowl-client.h"
#include "core/gowl-monitor.h"
#include "config/gowl-config.h"
#include "boxed/gowl-process-info.h"
#include "barkit/gowl-bar-host.h"

#include "bar-internal.h"
#include "interfaces/gowl-recording-provider.h"
#include "interfaces/gowl-screenshot-provider.h"
#include "boxed/gowl-capture-result.h"
#include "barkit/gowl-bar-plugin-proxy.h"
#include "module/gowl-module-manager.h"

/**
 * SECTION:bar-plugins-desktop
 * @title: Desktop bar plugins
 * @short_description: audio, media, containers, weather and the rest
 *
 * The plugins here all talk to something outside the compositor --- a
 * PipeWire session, a media player, podman, a weather service --- and
 * so all of them do their work in @poll_async.  That is not an
 * optimisation: the compositor's dispatch thread holds the lock every
 * editor primitive needs, and one `podman ps' on it would freeze the
 * editor as well as the bar.
 */

/* ----------------------------------------------------------------
 * audio
 * ---------------------------------------------------------------- */

typedef struct {
	gdouble    volume;         /* 0.0--1.0, may exceed 1 on boost */
	gboolean   muted;
	gdouble    source_volume;
	gboolean   source_muted;
	/* The device lists are rebuilt on the worker and walked by the
	   panel builder on the dispatch thread; `lock' guards them, and
	   the worker swaps fresh arrays in rather than emptying these. */
	GMutex     lock;
	gchar     *sink_name;
	gchar     *source_name;
	GPtrArray *sinks;          /* `id\tname\tactive' rows */
	GPtrArray *sources;
	gboolean   have_wpctl;
} AudioData;

static gpointer
audio_create(GowlBarPlugin *plugin)
{
	AudioData *ad;

	(void)plugin;
	ad = g_new0(AudioData, 1);
	g_mutex_init(&ad->lock);
	ad->sinks      = g_ptr_array_new_with_free_func(g_free);
	ad->sources    = g_ptr_array_new_with_free_func(g_free);
	ad->have_wpctl = bar_have_command("wpctl");
	return ad;
}

static void
audio_destroy(GowlBarPlugin *plugin, gpointer data)
{
	AudioData *ad = data;

	(void)plugin;
	if (ad == NULL)
		return;
	g_free(ad->sink_name);
	g_free(ad->source_name);
	g_ptr_array_unref(ad->sinks);
	g_ptr_array_unref(ad->sources);
	g_mutex_clear(&ad->lock);
	g_free(ad);
}

static gint
audio_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	return 2;
}

/* Read one wpctl volume line: `Volume: 0.40' or `Volume: 0.40
   [MUTED]'. */
static gboolean
audio_read_volume(const gchar *target, gdouble *volume, gboolean *muted)
{
	const gchar *argv[] = { "wpctl", "get-volume", NULL, NULL };
	g_autofree gchar *out = NULL;
	gdouble parsed;

	argv[2] = target;
	out = bar_run_argv_line(argv);
	if (out == NULL)
		return FALSE;

	if (sscanf(out, "Volume: %lf", &parsed) != 1)
		return FALSE;

	*volume = parsed;
	*muted  = (strstr(out, "[MUTED]") != NULL);
	return TRUE;
}

/* Collect the devices of one kind out of `wpctl status'.  The output
   is a tree drawn with box characters, so this looks for the section
   heading and then reads the indented rows until the blank line. */
static void
audio_read_devices(const gchar *status, const gchar *heading,
                   GPtrArray *out, gchar **active_name)
{
	g_auto(GStrv) lines = NULL;
	gboolean in_section;
	gint i;

	if (status == NULL)
		return;

	lines = g_strsplit(status, "\n", -1);
	in_section = FALSE;
	for (i = 0; lines[i] != NULL; i++) {
		const gchar *p;
		const gchar *dot;
		gboolean active;
		gint id;

		if (strstr(lines[i], heading) != NULL) {
			in_section = TRUE;
			continue;
		}
		if (!in_section)
			continue;

		/* A section ends at the next heading or at a line with no
		   device id in it. */
		if (strstr(lines[i], "Sources:") != NULL ||
		    strstr(lines[i], "Sinks:") != NULL ||
		    strstr(lines[i], "Devices:") != NULL ||
		    strstr(lines[i], "Filters:") != NULL ||
		    strstr(lines[i], "Streams:") != NULL) {
			if (strstr(lines[i], heading) == NULL)
				break;
		}

		/* Rows look like `  |  *   45. Generic Analog  [vol: 0.40]'
		   with a star marking the default. */
		active = (strchr(lines[i], '*') != NULL);
		p = lines[i];
		while (*p != '\0' && (*p < '0' || *p > '9'))
			p++;
		if (*p == '\0')
			continue;
		id = (gint)g_ascii_strtoll(p, NULL, 10);
		dot = strchr(p, '.');
		if (dot == NULL)
			continue;
		dot++;
		while (*dot == ' ')
			dot++;

		{
			g_autofree gchar *name = NULL;
			gchar *bracket;

			name = g_strdup(dot);
			bracket = strstr(name, "[vol:");
			if (bracket != NULL)
				*bracket = '\0';
			g_strstrip(name);
			if (name[0] == '\0')
				continue;

			g_ptr_array_add(out, g_strdup_printf("%d\t%s\t%d", id,
			                                     name,
			                                     active ? 1 : 0));
			if (active && active_name != NULL) {
				g_free(*active_name);
				*active_name = g_strdup(name);
			}
		}

		if (out->len >= 12)
			break;
	}
}

/* A speaker glyph matching the level, so the widget is legible without
   the percentage. */
static const gchar *
audio_glyph(gdouble volume, gboolean muted)
{
	if (muted)
		return "\xef\x9a\xa9";       /* U+F6A9 volume-mute */
	if (volume <= 0.01)
		return "\xef\x80\xa6";       /* U+F026 volume-off */
	if (volume < 0.5)
		return "\xef\x80\xa7";       /* U+F027 volume-down */
	return "\xef\x80\xa8";               /* U+F028 volume-up */
}

static void
audio_poll_async(GowlBarPlugin *plugin, gpointer data)
{
	AudioData *ad = data;
	gchar buf[48];

	ad->have_wpctl = bar_have_command("wpctl");
	if (!ad->have_wpctl) {
		gowl_bar_plugin_set_label(plugin, NULL);
		gowl_bar_plugin_set_icon(plugin, NULL);
		return;
	}

	if (!audio_read_volume("@DEFAULT_AUDIO_SINK@", &ad->volume,
	                       &ad->muted)) {
		gowl_bar_plugin_set_label(plugin, "VOL ?");
		gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_MUTED);
		return;
	}
	audio_read_volume("@DEFAULT_AUDIO_SOURCE@", &ad->source_volume,
	                  &ad->source_muted);

	/* Device enumeration costs a `wpctl status' parse, which is only
	   worth doing while the panel that shows it is open.  One status
	   call for both lists, built fresh and swapped in under the lock. */
	if (gowl_bar_plugin_get_setting_bool(plugin, "panel-open", FALSE)) {
		const gchar *argv[] = { "wpctl", "status", NULL };
		g_autofree gchar *status = NULL;
		g_autofree gchar *sink_name = NULL;
		g_autofree gchar *source_name = NULL;
		g_autoptr(GPtrArray) sinks = NULL;
		g_autoptr(GPtrArray) sources = NULL;

		status  = bar_run_argv(argv);
		sinks   = g_ptr_array_new_with_free_func(g_free);
		sources = g_ptr_array_new_with_free_func(g_free);
		audio_read_devices(status, "Sinks:", sinks, &sink_name);
		audio_read_devices(status, "Sources:", sources, &source_name);

		g_mutex_lock(&ad->lock);
		g_ptr_array_unref(ad->sinks);
		ad->sinks = g_steal_pointer(&sinks);
		g_ptr_array_unref(ad->sources);
		ad->sources = g_steal_pointer(&sources);
		g_free(ad->sink_name);
		ad->sink_name = g_steal_pointer(&sink_name);
		g_free(ad->source_name);
		ad->source_name = g_steal_pointer(&source_name);
		g_mutex_unlock(&ad->lock);
	}

	if (ad->muted)
		g_strlcpy(buf, "VOL MUTE", sizeof(buf));
	else
		g_snprintf(buf, sizeof(buf), "VOL %d%%",
		           (gint)(ad->volume * 100.0 + 0.5));
	gowl_bar_plugin_set_label(plugin, buf);
	gowl_bar_plugin_set_icon(plugin, audio_glyph(ad->volume, ad->muted));
	gowl_bar_plugin_set_color(plugin,
		ad->muted ? GOWL_BAR_COLOR_MUTED : GOWL_BAR_COLOR_TEXT);
}

static void
audio_panel_opened(GowlBarPlugin *plugin, gpointer data)
{
	(void)data;
	gowl_bar_plugin_set_setting(plugin, "panel-open", "true");
	gowl_bar_plugin_request_redraw(plugin);
}

/*
 * And stop when it closes.  Without this the flag is one-way: the first
 * open leaves the async poll enumerating audio devices every interval
 * for the rest of the session.
 */
static void
audio_panel_closed(GowlBarPlugin *plugin, gpointer data)
{
	(void)data;
	gowl_bar_plugin_set_setting(plugin, "panel-open", "false");
}

static GowlBarPanel *
audio_panel(GowlBarPlugin *plugin, gpointer data)
{
	AudioData *ad = data;
	GowlBarPanel *panel;
	GowlBarPanelItem *item;
	gchar buf[64];
	guint i;

	panel = gowl_bar_panel_new();
	gowl_bar_panel_set_width(panel, 420);

	if (!ad->have_wpctl) {
		gowl_bar_panel_add_hero(panel, "\xef\x80\xa8", "Audio",
		                        "wpctl not found");
		gowl_bar_panel_add_label(panel,
			"Install pipewire's wireplumber tools to control "
			"audio from here.");
		return panel;
	}

	item = gowl_bar_panel_add_hero(panel, audio_glyph(ad->volume,
	                                                  ad->muted),
	                               "Audio", "Easy listening");
	gowl_bar_panel_item_set_id(item, "mute");
	gowl_bar_panel_item_set_active(item, !ad->muted);

	g_snprintf(buf, sizeof(buf), "%d%%",
	           (gint)(ad->volume * 100.0 + 0.5));
	item = gowl_bar_panel_add_slider(panel, "output", "Output",
	                                 ad->volume);
	gowl_bar_panel_item_set_value(item, buf);
	gowl_bar_panel_item_set_step(item, 0.05);
	if (ad->muted)
		gowl_bar_panel_item_set_color(item, GOWL_BAR_COLOR_OVERLAY);

	/* The lists are the worker's to replace; hold them still. */
	g_mutex_lock(&ad->lock);
	for (i = 0; i < ad->sinks->len; i++) {
		g_auto(GStrv) fields = NULL;
		g_autofree gchar *row_id = NULL;

		fields = g_strsplit(g_ptr_array_index(ad->sinks, i), "\t", 3);
		if (g_strv_length(fields) < 3)
			continue;
		row_id = g_strdup_printf("sink:%s", fields[0]);
		item = gowl_bar_panel_add_row(panel, row_id, "\xef\x80\xa8",
		                              fields[1], NULL);
		gowl_bar_panel_item_set_active(item,
			g_strcmp0(fields[2], "1") == 0);
	}

	gowl_bar_panel_add_separator(panel);

	g_snprintf(buf, sizeof(buf), "%d%%",
	           (gint)(ad->source_volume * 100.0 + 0.5));
	item = gowl_bar_panel_add_slider(panel, "input", "Input",
	                                 ad->source_volume);
	gowl_bar_panel_item_set_value(item, buf);
	gowl_bar_panel_item_set_step(item, 0.05);
	if (ad->source_muted)
		gowl_bar_panel_item_set_color(item, GOWL_BAR_COLOR_OVERLAY);

	for (i = 0; i < ad->sources->len; i++) {
		g_auto(GStrv) fields = NULL;
		g_autofree gchar *row_id = NULL;

		fields = g_strsplit(g_ptr_array_index(ad->sources, i), "\t",
		                    3);
		if (g_strv_length(fields) < 3)
			continue;
		row_id = g_strdup_printf("source:%s", fields[0]);
		item = gowl_bar_panel_add_row(panel, row_id, "\xef\x84\xb0",
		                              fields[1], NULL);
		gowl_bar_panel_item_set_active(item,
			g_strcmp0(fields[2], "1") == 0);
	}
	g_mutex_unlock(&ad->lock);

	gowl_bar_panel_add_separator(panel);
	item = gowl_bar_panel_add_buttons(panel, "tool");
	gowl_bar_panel_add_button(item, "Mute output", ad->muted);
	gowl_bar_panel_add_button(item, "Mute input", ad->source_muted);
	gowl_bar_panel_add_button(item, "Mixer", FALSE);

	return panel;
}

static void
audio_action(GowlBarPlugin *plugin, gpointer data, const gchar *item_id,
             gint index, gdouble value, guint button)
{
	AudioData *ad = data;
	g_autofree gchar *line = NULL;

	(void)button;

	/* Whole percents, not a printf'd fraction: under a locale with a
	   decimal comma "%.2f" gave wpctl `0,50', which it rejects, and
	   the slider moved while the volume did not. */
	if (g_strcmp0(item_id, "output") == 0) {
		line = g_strdup_printf("wpctl set-volume @DEFAULT_AUDIO_SINK@ "
		                       "%d%%", (gint)(value * 100.0 + 0.5));
		gowl_bar_plugin_spawn(plugin, line);
		ad->volume = value;
		return;
	}
	if (g_strcmp0(item_id, "input") == 0) {
		line = g_strdup_printf("wpctl set-volume "
		                       "@DEFAULT_AUDIO_SOURCE@ %d%%",
		                       (gint)(value * 100.0 + 0.5));
		gowl_bar_plugin_spawn(plugin, line);
		ad->source_volume = value;
		return;
	}
	if (g_strcmp0(item_id, "mute") == 0) {
		gowl_bar_plugin_spawn(plugin,
			"wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle");
		ad->muted = !ad->muted;
		return;
	}
	if (item_id != NULL && g_str_has_prefix(item_id, "sink:")) {
		line = g_strdup_printf("wpctl set-default %s",
		                       item_id + strlen("sink:"));
		gowl_bar_plugin_spawn(plugin, line);
		return;
	}
	if (item_id != NULL && g_str_has_prefix(item_id, "source:")) {
		line = g_strdup_printf("wpctl set-default %s",
		                       item_id + strlen("source:"));
		gowl_bar_plugin_spawn(plugin, line);
		return;
	}
	if (g_strcmp0(item_id, "tool") == 0) {
		switch (index) {
		case 0:
			gowl_bar_plugin_spawn(plugin,
				"wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle");
			break;
		case 1:
			gowl_bar_plugin_spawn(plugin,
				"wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle");
			break;
		case 2: {
			const gchar *cmd;

			cmd = gowl_bar_plugin_get_setting(plugin,
			                                  "mixer-command");
			if (cmd != NULL) {
				gowl_bar_plugin_spawn(plugin, cmd);
			} else {
				/* Native pavucontrol, else the flatpak --
				   which is how it is usually installed. */
				g_autofree gchar *line = NULL;

				line = bar_app_command("pavucontrol",
					"org.pulseaudio.pavucontrol", NULL);
				gowl_bar_plugin_spawn(plugin, line);
			}
			break;
		}
		default:
			break;
		}
	}
}

static gboolean
audio_scroll(GowlBarPlugin *plugin, gpointer data, gdouble delta,
             gint discrete, guint modifiers)
{
	AudioData *ad = data;
	g_autofree gchar *line = NULL;
	gint steps;

	(void)modifiers;

	if (!ad->have_wpctl)
		return FALSE;

	steps = (discrete != 0) ? -discrete : ((delta > 0.0) ? -1 : 1);
	if (steps == 0)
		return FALSE;

	/* The wheel over a volume widget is the one scroll a bar may
	   claim without a modifier: the pointer is over the widget, so
	   there is no ambiguity about what it means. */
	line = g_strdup_printf("wpctl set-volume -l 1.5 "
	                       "@DEFAULT_AUDIO_SINK@ %d%%%c",
	                       (steps > 0) ? steps * 5 : -steps * 5,
	                       (steps > 0) ? '+' : '-');
	gowl_bar_plugin_spawn(plugin, line);
	return TRUE;
}

static gboolean
audio_click(GowlBarPlugin *plugin, gpointer data, guint button, gint x,
            gint y, guint modifiers)
{
	(void)data;
	(void)x;
	(void)y;
	(void)modifiers;

	if (button == BTN_MIDDLE) {
		gowl_bar_plugin_spawn(plugin,
			"wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle");
		return TRUE;
	}
	return FALSE;
}

static const GowlBarPluginVTable audio_vtable = {
	sizeof(GowlBarPluginVTable),
	audio_create, audio_destroy,
	NULL, NULL, NULL,
	audio_interval, NULL, audio_poll_async,
	NULL, NULL,
	audio_click, audio_scroll,
	audio_panel, audio_action,
	audio_panel_opened, audio_panel_closed,
	NULL,
	NULL,
	NULL, NULL
};

/* ----------------------------------------------------------------
 * media -- whatever is playing
 * ---------------------------------------------------------------- */

typedef struct {
	GMutex   lock;      /* the strings: rewritten on the worker, read
	                       by the panel on the dispatch thread */
	gchar   *artist;
	gchar   *title;
	gchar   *album;
	gchar   *status;
	gchar   *player;
	gboolean have_playerctl;
} MediaData;

static gpointer
media_create(GowlBarPlugin *plugin)
{
	MediaData *md;

	(void)plugin;
	md = g_new0(MediaData, 1);
	g_mutex_init(&md->lock);
	md->have_playerctl = bar_have_command("playerctl");
	return md;
}

static void
media_destroy(GowlBarPlugin *plugin, gpointer data)
{
	MediaData *md = data;

	(void)plugin;
	if (md == NULL)
		return;
	g_free(md->artist);
	g_free(md->title);
	g_free(md->album);
	g_free(md->status);
	g_free(md->player);
	g_mutex_clear(&md->lock);
	g_free(md);
}

/* Replace the five strings in one critical section. */
static void
media_set(MediaData *md, const gchar *status, const gchar *artist,
          const gchar *title, const gchar *album, const gchar *player)
{
	g_mutex_lock(&md->lock);
	g_free(md->status); md->status = g_strdup(status);
	g_free(md->artist); md->artist = g_strdup(artist);
	g_free(md->title);  md->title  = g_strdup(title);
	g_free(md->album);  md->album  = g_strdup(album);
	g_free(md->player); md->player = g_strdup(player);
	g_mutex_unlock(&md->lock);
}

static gint
media_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	return 3;
}

static void
media_poll_async(GowlBarPlugin *plugin, gpointer data)
{
	MediaData *md = data;
	const gchar *argv[] = {
		"playerctl", "metadata", "--format",
		"{{status}}\t{{artist}}\t{{title}}\t{{album}}\t"
		"{{playerName}}", NULL
	};
	g_autofree gchar *out = NULL;
	g_auto(GStrv) fields = NULL;
	gchar buf[160];
	gint max_len;

	md->have_playerctl = bar_have_command("playerctl");
	if (!md->have_playerctl) {
		gowl_bar_plugin_set_label(plugin, NULL);
		gowl_bar_plugin_set_icon(plugin, NULL);
		return;
	}

	out = bar_run_argv_line(argv);
	if (out == NULL) {
		media_set(md, "", "", NULL, "", "");
		gowl_bar_plugin_set_label(plugin, NULL);
		gowl_bar_plugin_set_icon(plugin, NULL);
		return;
	}

	fields = g_strsplit(out, "\t", 5);
	{
		const gchar *f[5];
		gint i;

		for (i = 0; i < 5; i++)
			f[i] = (g_strv_length(fields) > (guint)i && fields[i] != NULL)
				? fields[i] : "";
		media_set(md, f[0], f[1], f[2], f[3], f[4]);
	}

	if (fields[2] == NULL || fields[2][0] == '\0') {
		gowl_bar_plugin_set_label(plugin, NULL);
		gowl_bar_plugin_set_icon(plugin, NULL);
		return;
	}

	max_len = gowl_bar_plugin_get_setting_int(plugin, "max-length", 40);
	if (fields[1] != NULL && fields[1][0] != '\0')
		g_snprintf(buf, sizeof(buf), "%s - %s", fields[1], fields[2]);
	else
		g_snprintf(buf, sizeof(buf), "%s", fields[2]);

	/* Truncate on a character boundary: a byte-wise cut through a
	   multi-byte glyph renders as a replacement box. */
	if (max_len > 0 && g_utf8_strlen(buf, -1) > max_len) {
		gchar *cut;

		cut = g_utf8_offset_to_pointer(buf, max_len);
		*cut = '\0';
	}

	gowl_bar_plugin_set_label(plugin, buf);
	gowl_bar_plugin_set_icon(plugin,
		(g_strcmp0(fields[0], "Playing") == 0)
			? "\xef\x81\x8b" : "\xef\x81\x8c");
	if (g_strcmp0(fields[0], "Playing") == 0)
		bar_plugin_apply_color(plugin,
			gowl_bar_plugin_get_setting(plugin, "color"),
			GOWL_BAR_COLOR_MAUVE);
	else
		gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_MUTED);
}

static GowlBarPanel *
media_panel(GowlBarPlugin *plugin, gpointer data)
{
	MediaData *md = data;
	GowlBarPanel *panel;
	GowlBarPanelItem *item;

	(void)plugin;

	panel = gowl_bar_panel_new();
	gowl_bar_panel_set_width(panel, 400);

	if (!md->have_playerctl) {
		gowl_bar_panel_add_hero(panel, "\xef\x80\x81", "Media",
		                        "playerctl not found");
		return panel;
	}

	g_mutex_lock(&md->lock);
	if (md->title == NULL || md->title[0] == '\0') {
		g_mutex_unlock(&md->lock);
		gowl_bar_panel_add_hero(panel, "\xef\x80\x81", "Media",
		                        "Nothing playing");
		return panel;
	}

	gowl_bar_panel_add_hero(panel, "\xef\x80\x81", md->title,
		(md->artist != NULL && md->artist[0] != '\0')
			? md->artist : "Unknown artist");
	if (md->album != NULL && md->album[0] != '\0')
		gowl_bar_panel_add_field(panel, "Album", md->album);
	gowl_bar_panel_add_field_pair(panel, "Player",
		(md->player != NULL && md->player[0] != '\0') ? md->player : "--",
		"Status",
		(md->status != NULL && md->status[0] != '\0') ? md->status : "--");

	gowl_bar_panel_add_separator(panel);
	item = gowl_bar_panel_add_buttons(panel, "transport");
	gowl_bar_panel_add_button(item, "\xe2\x8f\xae", FALSE);
	gowl_bar_panel_add_button(item,
		(g_strcmp0(md->status, "Playing") == 0) ? "\xe2\x8f\xb8"
		                                        : "\xe2\x96\xb6",
		FALSE);
	gowl_bar_panel_add_button(item, "\xe2\x8f\xad", FALSE);
	g_mutex_unlock(&md->lock);

	return panel;
}

static void
media_action(GowlBarPlugin *plugin, gpointer data, const gchar *item_id,
             gint index, gdouble value, guint button)
{
	(void)data;
	(void)value;
	(void)button;

	if (g_strcmp0(item_id, "transport") != 0)
		return;

	switch (index) {
	case 0:
		gowl_bar_plugin_spawn(plugin, "playerctl previous");
		break;
	case 1:
		gowl_bar_plugin_spawn(plugin, "playerctl play-pause");
		break;
	case 2:
		gowl_bar_plugin_spawn(plugin, "playerctl next");
		break;
	default:
		break;
	}
}

static gboolean
media_click(GowlBarPlugin *plugin, gpointer data, guint button, gint x,
            gint y, guint modifiers)
{
	(void)data;
	(void)x;
	(void)y;
	(void)modifiers;

	if (button == BTN_MIDDLE) {
		gowl_bar_plugin_spawn(plugin, "playerctl play-pause");
		return TRUE;
	}
	return FALSE;
}

static gboolean
media_scroll(GowlBarPlugin *plugin, gpointer data, gdouble delta,
             gint discrete, guint modifiers)
{
	gint steps;

	(void)data;
	(void)modifiers;

	/* A touchpad scrolls with no discrete steps at all -- only a
	   delta -- and reading the direction from `discrete' alone sent
	   every touchpad scroll to the previous track. */
	steps = (discrete != 0) ? discrete : ((delta > 0.0) ? 1 : -1);
	gowl_bar_plugin_spawn(plugin,
		(steps > 0) ? "playerctl next" : "playerctl previous");
	return TRUE;
}

static const GowlBarPluginVTable media_vtable = {
	sizeof(GowlBarPluginVTable),
	media_create, media_destroy,
	NULL, NULL, NULL,
	media_interval, NULL, media_poll_async,
	NULL, NULL,
	media_click, media_scroll,
	media_panel, media_action,
	NULL, NULL,
	NULL,
	NULL,
	NULL, NULL
};

/* ----------------------------------------------------------------
 * podman
 * ---------------------------------------------------------------- */

typedef struct {
	GMutex     lock;       /* guards `running': rebuilt on the worker,
	                          walked by the panel on the dispatch thread */
	GPtrArray *running;    /* `id\tname\timage\tstatus' rows */
	gint       total;
	gboolean   have_podman;
} PodmanData;

static gpointer
podman_create(GowlBarPlugin *plugin)
{
	PodmanData *pd;

	(void)plugin;
	pd = g_new0(PodmanData, 1);
	g_mutex_init(&pd->lock);
	pd->running = g_ptr_array_new_with_free_func(g_free);
	return pd;
}

static void
podman_destroy(GowlBarPlugin *plugin, gpointer data)
{
	PodmanData *pd = data;

	(void)plugin;
	if (pd == NULL)
		return;
	g_ptr_array_unref(pd->running);
	g_mutex_clear(&pd->lock);
	g_free(pd);
}

static gint
podman_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	return 30;
}

static void
podman_poll_async(GowlBarPlugin *plugin, gpointer data)
{
	PodmanData *pd = data;
	const gchar *argv[] = {
		"podman", "ps", "--all", "--format",
		"{{.ID}}\t{{.Names}}\t{{.Image}}\t{{.Status}}", NULL
	};
	g_autofree gchar *out = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GPtrArray) fresh = NULL;
	gchar buf[32];
	gint running, total, i;

	pd->have_podman = bar_have_command("podman");
	if (!pd->have_podman) {
		gowl_bar_plugin_set_label(plugin, NULL);
		gowl_bar_plugin_set_icon(plugin, NULL);
		return;
	}

	out = bar_run_argv(argv);
	fresh = g_ptr_array_new_with_free_func(g_free);
	running = 0;
	total = 0;

	if (out != NULL) {
		lines = g_strsplit(out, "\n", -1);
		for (i = 0; lines[i] != NULL; i++) {
			if (lines[i][0] == '\0')
				continue;
			total++;
			if (strncmp(lines[i], "\t", 1) == 0)
				continue;
			if (strstr(lines[i], "\tUp ") != NULL)
				running++;
			if (fresh->len < 24)
				g_ptr_array_add(fresh, g_strdup(lines[i]));
		}
	}

	g_mutex_lock(&pd->lock);
	g_ptr_array_unref(pd->running);
	pd->running = g_steal_pointer(&fresh);
	pd->total = total;
	g_mutex_unlock(&pd->lock);

	g_snprintf(buf, sizeof(buf), "POD %d", running);
	gowl_bar_plugin_set_label(plugin, buf);
	gowl_bar_plugin_set_icon(plugin, "\xef\x8c\x88");
	if (running > 0)
		bar_plugin_apply_color(plugin,
			gowl_bar_plugin_get_setting(plugin, "color"),
			GOWL_BAR_COLOR_PEACH);
	else
		gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_MUTED);
}

/* Re-list on the worker after a start, stop or prune, and rebuild the
   panel from what podman now says.  Refreshing the panel straight
   after spawning the verb showed the OLD state until the next poll,
   which is thirty seconds away -- a stop button that appeared to do
   nothing for half a minute. */
static void
podman_refresh_work(GowlBarPlugin *plugin, gpointer user_data)
{
	PodmanData *pd = user_data;
	const gchar *verb = gowl_bar_plugin_get_setting(plugin, "pending-verb");

	if (verb != NULL && verb[0] != '\0') {
		g_autofree gchar *out = NULL;

		/* The verb itself runs here too, synchronously, so the
		   listing that follows sees its result. */
		out = bar_run_shell_line(verb);
		gowl_bar_plugin_set_setting(plugin, "pending-verb", NULL);
	}
	podman_poll_async(plugin, pd);
	gowl_bar_plugin_request_panel_refresh(plugin);
}

static GowlBarPanel *
podman_panel(GowlBarPlugin *plugin, gpointer data)
{
	PodmanData *pd = data;
	GowlBarPanel *panel;
	GowlBarPanelItem *item;
	gchar buf[32];
	guint i, running;

	(void)plugin;

	panel = gowl_bar_panel_new();
	gowl_bar_panel_set_width(panel, 460);

	if (!pd->have_podman) {
		gowl_bar_panel_add_hero(panel, "\xef\x8c\x88", "Containers",
		                        "podman not found");
		return panel;
	}

	g_mutex_lock(&pd->lock);
	running = 0;
	for (i = 0; i < pd->running->len; i++) {
		if (strstr(g_ptr_array_index(pd->running, i), "\tUp ") != NULL)
			running++;
	}

	g_snprintf(buf, sizeof(buf), "%u", running);
	gowl_bar_panel_add_hero(panel, "\xef\x8c\x88", buf,
	                        "Containers running");

	g_snprintf(buf, sizeof(buf), "%d", pd->total);
	gowl_bar_panel_add_field(panel, "Defined", buf);

	if (pd->running->len == 0) {
		g_mutex_unlock(&pd->lock);
		gowl_bar_panel_add_label(panel, "No containers");
		return panel;
	}

	gowl_bar_panel_add_separator(panel);
	gowl_bar_panel_add_section(panel, "Containers");

	for (i = 0; i < pd->running->len; i++) {
		g_auto(GStrv) fields = NULL;
		g_autofree gchar *row_id = NULL;
		gboolean up;

		fields = g_strsplit(g_ptr_array_index(pd->running, i), "\t",
		                    4);
		if (g_strv_length(fields) < 4)
			continue;
		up = (strncmp(fields[3], "Up", 2) == 0);

		/* The state travels in the id: the click has to know which
		   verb to run, and `podman start X || podman stop X' never
		   stopped anything, because starting a running container
		   succeeds. */
		row_id = g_strdup_printf("container:%s:%s", up ? "up" : "down",
		                         fields[1]);
		item = gowl_bar_panel_add_row(panel, row_id,
			up ? "\xef\x81\x98" : "\xef\x81\x97",
			fields[1], fields[2]);
		gowl_bar_panel_item_set_value(item, fields[3]);
		gowl_bar_panel_item_set_value_color(item,
			up ? GOWL_BAR_COLOR_GREEN : GOWL_BAR_COLOR_MUTED);
		gowl_bar_panel_item_set_color(item,
			up ? GOWL_BAR_COLOR_GREEN : GOWL_BAR_COLOR_OVERLAY);
	}
	g_mutex_unlock(&pd->lock);

	gowl_bar_panel_add_separator(panel);
	item = gowl_bar_panel_add_buttons(panel, "tool");
	gowl_bar_panel_add_button(item, "Refresh", FALSE);
	gowl_bar_panel_add_button(item, "Prune", FALSE);

	return panel;
}

static void
podman_action(GowlBarPlugin *plugin, gpointer data, const gchar *item_id,
              gint index, gdouble value, guint button)
{
	PodmanData *pd = data;
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *line = NULL;

	(void)value;

	if (item_id != NULL && g_str_has_prefix(item_id, "container:")) {
		const gchar *rest = item_id + strlen("container:");
		const gchar *name;
		gboolean up;

		/* container:<up|down>:<name> */
		up = g_str_has_prefix(rest, "up:");
		name = strchr(rest, ':');
		if (name == NULL || name[1] == '\0')
			return;
		name++;

		quoted = g_shell_quote(name);
		/* Left starts or stops, right opens the logs.  Two verbs
		   is as much as a bar panel should offer for something
		   this consequential. */
		if (button == BTN_RIGHT) {
			const gchar *term;

			term = g_getenv("TERMINAL");
			if (term == NULL || term[0] == '\0')
				term = "gst";
			line = g_strdup_printf("%s -e podman logs -f %s", term,
			                       quoted);
			gowl_bar_plugin_spawn(plugin, line);
			return;
		}

		/* Run on the worker, then re-list, so the row flips when
		   podman has actually done it. */
		line = g_strdup_printf("podman %s %s", up ? "stop" : "start",
		                       quoted);
		gowl_bar_plugin_set_setting(plugin, "pending-verb", line);
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
			up ? "Stopping" : "Starting", name);
		gowl_bar_plugin_queue_work(plugin, podman_refresh_work, pd,
		                           NULL);
		return;
	}

	if (g_strcmp0(item_id, "tool") != 0)
		return;

	if (index == 0) {
		gowl_bar_plugin_queue_work(plugin, podman_refresh_work, pd,
		                           NULL);
	} else if (index == 1) {
		gowl_bar_plugin_set_setting(plugin, "pending-verb",
		                            "podman container prune -f");
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
			"Pruning containers",
			"Stopped containers are being removed.");
		gowl_bar_plugin_queue_work(plugin, podman_refresh_work, pd,
		                           NULL);
	}
}

static const GowlBarPluginVTable podman_vtable = {
	sizeof(GowlBarPluginVTable),
	podman_create, podman_destroy,
	NULL, NULL, NULL,
	podman_interval, NULL, podman_poll_async,
	NULL, NULL,
	NULL, NULL,
	podman_panel, podman_action,
	NULL, NULL,
	NULL,
	NULL,
	NULL, NULL
};

/* ----------------------------------------------------------------
 * weather
 * ---------------------------------------------------------------- */

typedef struct {
	GMutex lock;        /* the strings and the forecast: rewritten on
	                       the worker, read by the panel */
	gchar *current;     /* the bar's short form */
	gchar *location;
	gchar *condition;
	gchar *temp;
	gchar *feels_like;
	gchar *wind;
	gchar *humidity;
	GPtrArray *forecast;  /* `day\tcond\thigh\tlow' rows */
} WeatherData;

static gpointer
weather_create(GowlBarPlugin *plugin)
{
	WeatherData *wd;

	wd = g_new0(WeatherData, 1);
	g_mutex_init(&wd->lock);
	wd->forecast = g_ptr_array_new_with_free_func(g_free);
	/*
	 * Something to show before the first fetch lands.
	 *
	 * The poll is asynchronous and the service is somebody else's, so
	 * there is a window of a second or two -- longer on a slow link --
	 * where this widget has no text.  A widget with no label measures
	 * zero width and is dropped, so during that window the weather
	 * looked like it had never been added to the bar at all.
	 */
	gowl_bar_plugin_set_icon(plugin, "\xef\x83\x82");
	gowl_bar_plugin_set_label(plugin, "\xe2\x80\xa6");

	return wd;
}

static void
weather_destroy(GowlBarPlugin *plugin, gpointer data)
{
	WeatherData *wd = data;

	(void)plugin;
	if (wd == NULL)
		return;
	g_free(wd->current);
	g_free(wd->location);
	g_free(wd->condition);
	g_free(wd->temp);
	g_free(wd->feels_like);
	g_free(wd->wind);
	g_free(wd->humidity);
	g_ptr_array_unref(wd->forecast);
	g_mutex_clear(&wd->lock);
	g_free(wd);
}

static gint
weather_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)data;
	/* Fifteen minutes: the service is somebody else's, and a bar that
	   polls it every tick is a bar that gets rate limited. */
	return gowl_bar_plugin_get_setting_int(plugin, "refresh", 900);
}

static void
weather_poll_async(GowlBarPlugin *plugin, gpointer data)
{
	WeatherData *wd = data;
	const gchar *location;
	const gchar *units;
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *out = NULL;
	g_autoptr(GPtrArray) forecast = NULL;
	const gchar *argv[] = { "curl", "-sf", "--max-time", "8", NULL, NULL };
	gint i;

	if (!bar_have_command("curl")) {
		/* Say so rather than vanishing.  A widget with no label
		   measures zero and is dropped from the bar, which is
		   indistinguishable from never having been configured. */
		gowl_bar_plugin_set_label(plugin, "no curl");
		gowl_bar_plugin_set_tooltip(plugin,
			"Weather needs curl, which is not installed");
		return;
	}

	location = gowl_bar_plugin_get_setting(plugin, "param");
	if (location == NULL)
		location = gowl_bar_plugin_get_setting(plugin, "location");
	if (location == NULL)
		location = "";
	/* Into the URL escaped: `weather:New York' is a location with a
	   space, and curl refuses a URL with a raw one. */
	escaped = g_uri_escape_string(location, NULL, FALSE);

	units = gowl_bar_plugin_get_setting(plugin, "units");
	if (units == NULL)
		units = "u";   /* wttr.in: u = imperial, m = metric */

	/* One request, several fields, tab separated: the forecast rows
	   come from the same call so the panel never has to make a second
	   round trip while the user is looking at it. */
	url = g_strdup_printf(
		"wttr.in/%s?format=%%c\\t%%t\\t%%f\\t%%w\\t%%h\\t%%l&%s",
		escaped, units);
	argv[4] = url;

	out = bar_run_argv_line(argv);
	if (out != NULL) {
		g_auto(GStrv) fields = NULL;

		fields = g_strsplit(out, "\t", 6);
		if (g_strv_length(fields) >= 6) {
			g_autofree gchar *current = NULL;

			current = g_strdup_printf("%s %s",
				g_strstrip(fields[0]), g_strstrip(fields[1]));

			g_mutex_lock(&wd->lock);
			g_free(wd->condition);
			wd->condition = g_strdup(fields[0]);
			g_free(wd->temp);
			wd->temp = g_strdup(fields[1]);
			g_free(wd->feels_like);
			wd->feels_like = g_strdup(g_strstrip(fields[2]));
			g_free(wd->wind);
			wd->wind = g_strdup(g_strstrip(fields[3]));
			g_free(wd->humidity);
			wd->humidity = g_strdup(g_strstrip(fields[4]));
			g_free(wd->location);
			wd->location = g_strdup(g_strstrip(fields[5]));
			g_free(wd->current);
			wd->current = g_strdup(current);
			g_mutex_unlock(&wd->lock);

			gowl_bar_plugin_set_label(plugin, current);
			gowl_bar_plugin_set_tooltip(plugin, fields[5]);
		}
	} else if (gowl_bar_plugin_get_setting(plugin, "weather-failed")
	           == NULL) {
		/* Keep the last reading on the bar, but say it is stale
		   where a hover can see it. */
		gowl_bar_plugin_set_setting(plugin, "weather-failed", "1");
		gowl_bar_plugin_set_tooltip(plugin,
			"Weather: wttr.in did not answer; showing the last "
			"reading");
	}
	if (out != NULL)
		gowl_bar_plugin_set_setting(plugin, "weather-failed", NULL);

	/* The three-day outlook, as one more line-oriented request. */
	forecast = g_ptr_array_new_with_free_func(g_free);
	{
		g_autofree gchar *furl = NULL;
		g_autofree gchar *fout = NULL;
		const gchar *fargv[] = { "curl", "-sf", "--max-time", "8",
		                         NULL, NULL };

		furl = g_strdup_printf(
			"wttr.in/%s?format=j1&%s", escaped, units);
		fargv[4] = furl;
		fout = bar_run_argv(fargv);

		if (fout != NULL) {
			const gchar *p = fout;

			/* Only three fields per day are needed, and each
			   appears once per day object in order, so a
			   forward scan is enough --- no JSON parser for
			   three strings. */
			for (i = 0; i < 3; i++) {
				const gchar *date, *maxt, *mint;
				g_autofree gchar *d = NULL;
				g_autofree gchar *hi = NULL;
				g_autofree gchar *lo = NULL;

				date = strstr(p, "\"date\":\"");
				if (date == NULL)
					break;
				maxt = strstr(date,
					(units[0] == 'm') ? "\"maxtempC\":\""
					                  : "\"maxtempF\":\"");
				mint = strstr(date,
					(units[0] == 'm') ? "\"mintempC\":\""
					                  : "\"mintempF\":\"");
				if (maxt == NULL || mint == NULL)
					break;

				{
					const gchar *s = date + 8;
					const gchar *e = strchr(s, '"');

					if (e == NULL)
						break;
					d = g_strndup(s, (gsize)(e - s));
				}
				{
					const gchar *s = strchr(maxt + 12, '"');
					const gchar *e;

					if (s == NULL)
						break;
					s++;
					e = strchr(s, '"');
					if (e == NULL)
						break;
					hi = g_strndup(s, (gsize)(e - s));
				}
				{
					const gchar *s = strchr(mint + 12, '"');
					const gchar *e;

					if (s == NULL)
						break;
					s++;
					e = strchr(s, '"');
					if (e == NULL)
						break;
					lo = g_strndup(s, (gsize)(e - s));
				}

				g_ptr_array_add(forecast,
					g_strdup_printf("%s\t%s\t%s", d, hi,
					                lo));
				p = mint;
			}
		}
	}

	/* A failed forecast fetch keeps the old one: an empty panel
	   section is worse than yesterday's outlook.  Swapped, never
	   emptied in place -- the panel may be reading it. */
	if (forecast->len > 0) {
		g_mutex_lock(&wd->lock);
		g_ptr_array_unref(wd->forecast);
		wd->forecast = g_steal_pointer(&forecast);
		g_mutex_unlock(&wd->lock);
	}
}

/* `2026-09-18' as `Fri 18', which is what a three-day outlook is read
   by; the ISO date is what wttr.in sends. */
static gchar *
weather_day_label(const gchar *iso_date)
{
	gint y = 0, m = 0, d = 0;
	GDateTime *dt;
	gchar *label;

	if (iso_date == NULL || sscanf(iso_date, "%d-%d-%d", &y, &m, &d) != 3)
		return g_strdup((iso_date != NULL) ? iso_date : "--");
	dt = g_date_time_new_local(y, m, d, 0, 0, 0.0);
	if (dt == NULL)
		return g_strdup(iso_date);
	label = g_date_time_format(dt, "%a %-d");
	g_date_time_unref(dt);
	return label;
}

static GowlBarPanel *
weather_panel(GowlBarPlugin *plugin, gpointer data)
{
	WeatherData *wd = data;
	GowlBarPanel *panel;
	guint i;

	(void)plugin;

	panel = gowl_bar_panel_new();
	gowl_bar_panel_set_width(panel, 420);

	g_mutex_lock(&wd->lock);
	if (wd->temp == NULL) {
		g_mutex_unlock(&wd->lock);
		gowl_bar_panel_add_hero(panel, "\xef\x83\x82", "Weather",
		                        "No reading yet");
		return panel;
	}

	gowl_bar_panel_add_hero(panel,
		(wd->condition != NULL) ? wd->condition : "\xef\x83\x82",
		wd->temp,
		(wd->location != NULL) ? wd->location : "Here");

	gowl_bar_panel_add_field_pair(panel, "Feels",
		(wd->feels_like != NULL) ? wd->feels_like : "--", "Wind",
		(wd->wind != NULL) ? wd->wind : "--");
	gowl_bar_panel_add_field(panel, "Humidity",
		(wd->humidity != NULL) ? wd->humidity : "--");

	if (wd->forecast->len > 0) {
		gowl_bar_panel_add_separator(panel);
		gowl_bar_panel_add_section(panel, "Forecast");

		for (i = 0; i < wd->forecast->len; i++) {
			g_auto(GStrv) fields = NULL;
			g_autofree gchar *range = NULL;
			g_autofree gchar *day = NULL;

			fields = g_strsplit(
				g_ptr_array_index(wd->forecast, i), "\t", 3);
			if (g_strv_length(fields) < 3)
				continue;
			day = weather_day_label(fields[0]);
			range = g_strdup_printf("%s\xc2\xb0 / %s\xc2\xb0",
			                        fields[1], fields[2]);
			gowl_bar_panel_add_field(panel, day, range);
		}
	}
	g_mutex_unlock(&wd->lock);

	return panel;
}

static const GowlBarPluginVTable weather_vtable = {
	sizeof(GowlBarPluginVTable),
	weather_create, weather_destroy,
	NULL, NULL, NULL,
	weather_interval, NULL, weather_poll_async,
	NULL, NULL,
	NULL, NULL,
	weather_panel, NULL,
	NULL, NULL,
	NULL,
	NULL,
	NULL, NULL
};

/* ----------------------------------------------------------------
 * git -- the focused window's repository
 * ---------------------------------------------------------------- */

typedef struct {
	GMutex lock;     /* `cwd' is written on the dispatch thread and
	                    read on the worker; a freed pointer is not "a
	                    whole-pointer swap", whatever the old comment
	                    said */
	gchar *cwd;
	gchar *branch;
	gint   dirty;
} GitData;

static gpointer
git_create(GowlBarPlugin *plugin)
{
	GitData *gd = g_new0(GitData, 1);

	(void)plugin;
	g_mutex_init(&gd->lock);
	return gd;
}

static void
git_destroy(GowlBarPlugin *plugin, gpointer data)
{
	GitData *gd = data;

	(void)plugin;
	if (gd == NULL)
		return;
	g_free(gd->cwd);
	g_free(gd->branch);
	g_mutex_clear(&gd->lock);
	g_free(gd);
}

static gint
git_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	return 5;
}

/* The focused client's working directory has to be read on the
   dispatch thread --- it walks compositor state --- so the sync poll
   snapshots it and the async poll does the git work. */
static void
git_poll(GowlBarPlugin *plugin, gpointer data)
{
	GitData *gd = data;
	const BarEnv *env = bar_env();
	GowlClient *focused;
	GowlProcessInfo *info;

	(void)plugin;

	if (env == NULL || env->compositor == NULL)
		return;

	focused = gowl_compositor_get_focused_client(
		GOWL_COMPOSITOR(env->compositor));
	if (focused == NULL)
		return;

	info = gowl_client_get_process_info(focused);
	if (info == NULL)
		return;
	if (info->cwd != NULL) {
		g_mutex_lock(&gd->lock);
		g_free(gd->cwd);
		gd->cwd = g_strdup(info->cwd);
		g_mutex_unlock(&gd->lock);
	}
	gowl_process_info_free(info);
}

static void
git_poll_async(GowlBarPlugin *plugin, gpointer data)
{
	GitData *gd = data;
	g_autofree gchar *cwd = NULL;
	g_autofree gchar *head_path = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *branch = NULL;
	gchar buf[160];
	gint dirty = 0;

	g_mutex_lock(&gd->lock);
	cwd = g_strdup(gd->cwd);
	g_mutex_unlock(&gd->lock);

	if (cwd == NULL) {
		gowl_bar_plugin_set_label(plugin, NULL);
		return;
	}

	/*
	 * Walk up to the working tree the cheap way; `git rev-parse'
	 * would be a subprocess per tick just to find the directory.
	 * bar_git_head_path() knows that `.git' may be a FILE -- a
	 * worktree, which is where feature work happens here -- so the
	 * widget no longer goes blank in every trees/<branch> checkout.
	 */
	head_path = bar_git_head_path(cwd);
	if (head_path == NULL ||
	    !g_file_get_contents(head_path, &head, NULL, NULL)) {
		gowl_bar_plugin_set_label(plugin, NULL);
		gowl_bar_plugin_set_tooltip(plugin, "Not in a git repository");
		return;
	}
	branch = bar_git_ref_label(head);

	{
		const gchar *argv[] = { "git", "-C", NULL, "status",
		                        "--porcelain", NULL };
		g_autofree gchar *status = NULL;
		const gchar *p;

		argv[2] = cwd;
		status = bar_run_argv(argv);
		if (status != NULL) {
			for (p = status; *p != '\0'; p++) {
				if (*p == '\n')
					dirty++;
			}
		}
	}

	g_mutex_lock(&gd->lock);
	g_free(gd->branch);
	gd->branch = g_strdup(branch);
	gd->dirty = dirty;
	g_mutex_unlock(&gd->lock);

	if (dirty > 0)
		g_snprintf(buf, sizeof(buf), "%s*%d", branch, dirty);
	else
		g_snprintf(buf, sizeof(buf), "%s", branch);
	gowl_bar_plugin_set_label(plugin, buf);
	gowl_bar_plugin_set_icon(plugin, "\xef\x90\x98");
	{
		g_autofree gchar *tip = NULL;

		tip = g_strdup_printf("%s on %s%s", cwd, branch,
			(dirty > 0) ? " (uncommitted changes)" : "");
		gowl_bar_plugin_set_tooltip(plugin, tip);
	}
	if (dirty > 0)
		gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_YELLOW);
	else
		bar_plugin_apply_color(plugin,
			gowl_bar_plugin_get_setting(plugin, "color"),
			GOWL_BAR_COLOR_TEXT);
}

static const GowlBarPluginVTable git_vtable = {
	sizeof(GowlBarPluginVTable),
	git_create, git_destroy,
	NULL, NULL, NULL,
	git_interval, git_poll, git_poll_async,
	NULL, NULL,
	NULL, NULL,
	NULL, NULL,
	NULL, NULL,
	NULL,
	NULL,
	NULL, NULL
};

/* ----------------------------------------------------------------
 * keymap
 * ---------------------------------------------------------------- */

static gint
keymap_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	return 2;
}

/*
 * The compositor's own keyboard, on the dispatch thread where it may
 * be asked.  This is the layout the keys actually produce -- switched
 * with the configured toggle, per the gowl config -- where `localectl'
 * reports the SYSTEM default, which is what the console boots with and
 * need not be what the session is typing in at all.  The systemd
 * answer stays as the fallback for a bar hosted with no compositor.
 */
static void
keymap_poll(GowlBarPlugin *plugin, gpointer data)
{
	const BarEnv *env = bar_env();
	const gchar *name = NULL;
	guint index = 0;

	(void)data;

	if (env != NULL && env->compositor != NULL)
		name = gowl_compositor_get_keyboard_layout(
			GOWL_COMPOSITOR(env->compositor), &index);

	if (name == NULL || name[0] == '\0') {
		/* Nothing to ask here; the worker asks localectl. */
		gowl_bar_plugin_set_setting(plugin, "keymap-fallback", "1");
		return;
	}
	gowl_bar_plugin_set_setting(plugin, "keymap-fallback", NULL);

	if (gowl_bar_plugin_get_setting_bool(plugin, "short", TRUE)) {
		/* "English (US)" is what xkb calls it; the bar has room for
		   "US".  The part in parentheses is the variant and reads
		   as the code most people know the layout by. */
		const gchar *open = strchr(name, '(');
		const gchar *close = (open != NULL) ? strchr(open, ')') : NULL;
		g_autofree gchar *shown = NULL;

		if (open != NULL && close != NULL && close > open + 1)
			shown = g_strndup(open + 1, (gsize)(close - open - 1));
		else
			shown = g_strdup(name);
		gowl_bar_plugin_set_label(plugin, shown);
	} else {
		gowl_bar_plugin_set_label(plugin, name);
	}
	gowl_bar_plugin_set_tooltip(plugin, name);
	bar_plugin_apply_color(plugin,
		gowl_bar_plugin_get_setting(plugin, "color"),
		GOWL_BAR_COLOR_TEXT);
}

static void
keymap_poll_async(GowlBarPlugin *plugin, gpointer data)
{
	g_autofree gchar *out = NULL;

	(void)data;

	if (!gowl_bar_plugin_get_setting_bool(plugin, "keymap-fallback",
	                                      FALSE))
		return;
	if (!bar_have_command("localectl"))
		return;
	{
		const gchar *argv[] = { "localectl", "status", NULL };

		out = bar_run_argv(argv);
	}
	if (out == NULL)
		return;

	{
		const gchar *p;

		p = strstr(out, "X11 Layout:");
		if (p == NULL)
			p = strstr(out, "VC Keymap:");
		if (p == NULL)
			return;
		p = strchr(p, ':');
		if (p == NULL)
			return;
		p++;
		while (*p == ' ')
			p++;
		{
			g_autofree gchar *layout = NULL;
			const gchar *nl = strchr(p, '\n');

			layout = (nl != NULL) ? g_strndup(p, (gsize)(nl - p))
			                      : g_strdup(p);
			g_strstrip(layout);
			gowl_bar_plugin_set_label(plugin, layout);
		}
	}
}

static const GowlBarPluginVTable keymap_vtable = {
	sizeof(GowlBarPluginVTable),
	NULL, NULL, NULL, NULL, NULL,
	keymap_interval, keymap_poll, keymap_poll_async,
	NULL, NULL, NULL, NULL,
	NULL, NULL,
	NULL, NULL,
	NULL,
	NULL,
	NULL, NULL
};

/* ----------------------------------------------------------------
 * confine -- the compositor's pointer confinement
 * ---------------------------------------------------------------- */

static gint
confine_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	return 1;
}

/*
 * Shown only while the compositor holds the pointer in a window --
 * `toggle_pointer_confine', a `confine-pointer' rule -- and gone the
 * rest of the time: a widget with no label and no icon measures zero
 * and is dropped.  It is a warning light, not a control panel.  The
 * tooltip says which window and how to get out.
 *
 * Read straight from the compositor on the dispatch thread, so it is
 * never more than a second behind and costs no subprocess.
 */
static void
confine_poll(GowlBarPlugin *plugin, gpointer data)
{
	const BarEnv *env = bar_env();
	GowlCompositor *comp;
	GowlClient *c;
	g_autofree gchar *tip = NULL;
	const gchar *label;

	(void)data;

	c = NULL;
	comp = NULL;
	if (env != NULL && env->compositor != NULL) {
		comp = GOWL_COMPOSITOR(env->compositor);
		c = gowl_compositor_get_pointer_confine_client(comp);
	}
	if (c == NULL) {
		gowl_bar_plugin_set_icon(plugin, NULL);
		gowl_bar_plugin_set_label(plugin, NULL);
		gowl_bar_plugin_set_tooltip(plugin, NULL);
		return;
	}

	tip = g_strdup_printf("Pointer confined to %s%s\n%s releases",
		gowl_client_get_app_id(c) != NULL
			? gowl_client_get_app_id(c) : "the window",
		gowl_compositor_pointer_confine_pins_focus(comp)
			? " (focus pinned)" : "",
		gowl_config_get_pointer_confine_escape(
			gowl_compositor_get_config(comp)));
	label = gowl_bar_plugin_get_setting(plugin, "label");
	/* nf-md-cursor_default_click (U+F0CFD): a pointer, held. */
	gowl_bar_plugin_set_icon(plugin, "\xf3\xb0\xb3\xbd");
	gowl_bar_plugin_set_label(plugin, label != NULL ? label : "confined");
	gowl_bar_plugin_set_tooltip(plugin, tip);
	bar_plugin_apply_color(plugin,
		gowl_bar_plugin_get_setting(plugin, "color"),
		GOWL_BAR_COLOR_PEACH);
}

/* A left click lets go -- the same release the escape key does. */
static gboolean
confine_click(GowlBarPlugin *plugin, gpointer data, guint button,
              gint x, gint y, guint modifiers)
{
	const BarEnv *env = bar_env();
	GowlCompositor *comp;

	(void)plugin;
	(void)data;
	(void)x;
	(void)y;
	(void)modifiers;

	if (button != BTN_LEFT || env == NULL || env->compositor == NULL)
		return FALSE;
	comp = GOWL_COMPOSITOR(env->compositor);
	if (gowl_compositor_pointer_confine_is_active(comp))
		gowl_compositor_toggle_pointer_confine(comp);
	return TRUE;
}

static const GowlBarPluginVTable confine_vtable = {
	sizeof(GowlBarPluginVTable),
	NULL, NULL, NULL, NULL, NULL,
	confine_interval, confine_poll, NULL,
	NULL, NULL, confine_click, NULL,
	NULL, NULL,
	NULL, NULL,
	NULL,
	NULL,
	NULL, NULL
};

/* ----------------------------------------------------------------
 * display -- scale and brightness
 * ---------------------------------------------------------------- */

typedef struct {
	gint     brightness;    /* 0--100, or -1 when there is no backlight */
	gchar   *backlight;     /* the sysfs device name */
	gint     max_brightness;
	/*
	 * Software dimming, for an output whose panel ignores the backlight.
	 *
	 * On an eDP panel in HDR the luminance comes from the PQ signal, not
	 * from the backlight: the write still lands, the kernel still takes
	 * it, actual_brightness still tracks -- and nothing on screen
	 * changes.  The only lever left is the gamma ramp, and the only way
	 * to reach one is as a wlr-gamma-control-v1 client, because wlroots
	 * 0.20 exposes no way for the compositor to set an output's LUT
	 * itself (and its scene colour transform is explicitly unusable once
	 * an image description is set, which is exactly what HDR sets).
	 *
	 * Brightness and the night light are therefore THE SAME RAMP, which
	 * is why they are kept together here and always applied together.
	 * Before this they were two commands that each clobbered the other.
	 */
	gdouble  gamma_brightness;  /* 0.1 .. 1.0; gammastep's own floor */
	gint     gamma_temp;        /* kelvin; 6500 is neutral */
	GPid     gamma_pid;         /* the gammastep this plugin started */
	GSList  *gamma_reap;        /* ones asked to quit, not yet waited on */
} DisplayData;

/* gammastep will not go below this, and says so. */
#define DISPLAY_GAMMA_MIN_BRIGHTNESS (0.1)
#define DISPLAY_NEUTRAL_TEMP         (6500)

static gboolean display_backlight_governs (GowlBarPlugin *plugin);
static void     display_apply_gamma (GowlBarPlugin *plugin, DisplayData *dd);
static void     display_gamma_stop (DisplayData *dd);
static void     display_gamma_reap (DisplayData *dd);

static gpointer
display_create(GowlBarPlugin *plugin)
{
	DisplayData *dd;

	(void)plugin;
	dd = g_new0(DisplayData, 1);
	dd->brightness = -1;
	dd->gamma_brightness = 1.0;
	dd->gamma_temp = DISPLAY_NEUTRAL_TEMP;
	return dd;
}

static void
display_destroy(GowlBarPlugin *plugin, gpointer data)
{
	DisplayData *dd = data;

	(void)plugin;
	if (dd == NULL)
		return;
	/* The ramp is the child's, and it puts back what it found when it
	   is asked to go -- so the screen returns to normal on unload
	   rather than staying dim with nothing left to undo it. */
	display_gamma_stop(dd);
	display_gamma_reap(dd);
	g_slist_free(dd->gamma_reap);
	g_free(dd->backlight);
	g_free(dd);
}

static gint
display_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	return 5;
}

/* Find the first backlight device.  A laptop has one; a desktop has
   none, and the panel then offers scale alone rather than a slider
   that does nothing. */
static void
display_find_backlight(DisplayData *dd)
{
	g_autoptr(GDir) dir = NULL;
	const gchar *name;
	g_autofree gchar *first = NULL;

	if (dd->backlight != NULL)
		return;

	dir = g_dir_open("/sys/class/backlight", 0, NULL);
	if (dir == NULL)
		return;

	/*
	 * A laptop can expose two: the GPU's own (type `raw', which is
	 * the one that works) and the firmware's acpi_video0 (`firmware',
	 * which on many machines accepts writes and changes nothing).
	 * The kernel documents `raw' as the native interface; take it
	 * when it is there and whatever came first otherwise.
	 */
	while ((name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *type_path = NULL;
		g_autofree gchar *type = NULL;

		type_path = g_build_filename("/sys/class/backlight", name,
		                             "type", NULL);
		if (g_file_get_contents(type_path, &type, NULL, NULL)) {
			g_strstrip(type);
			if (strcmp(type, "raw") == 0) {
				dd->backlight = g_strdup(name);
				return;
			}
		}
		if (first == NULL)
			first = g_strdup(name);
	}
	dd->backlight = g_steal_pointer(&first);
}

static void
display_poll(GowlBarPlugin *plugin, gpointer data)
{
	DisplayData *dd = data;
	g_autofree gchar *path = NULL;
	g_autofree gchar *max_path = NULL;
	g_autofree gchar *value = NULL;
	g_autofree gchar *max_value = NULL;

	display_gamma_reap(dd);

	display_find_backlight(dd);
	if (dd->backlight == NULL) {
		/*
		 * No backlight is the normal case on a desktop, and the
		 * panel is still worth opening -- it carries the output's
		 * name, size and the scale buttons.  Labelled rather than
		 * left as a bare glyph, because a lone icon in a row of
		 * readings is easy to miss and easy to mistake for tofu
		 * when the Nerd Font is not installed.
		 */
		gowl_bar_plugin_set_icon(plugin, "\xef\x84\x88");
		gowl_bar_plugin_set_label(plugin, "Display");
		gowl_bar_plugin_set_tooltip(plugin,
			"Monitor, scale and brightness settings");
		return;
	}

	path = g_strdup_printf("/sys/class/backlight/%s/brightness",
	                       dd->backlight);
	max_path = g_strdup_printf("/sys/class/backlight/%s/max_brightness",
	                           dd->backlight);
	if (!g_file_get_contents(path, &value, NULL, NULL) ||
	    !g_file_get_contents(max_path, &max_value, NULL, NULL))
		return;

	dd->max_brightness = (gint)g_ascii_strtoll(max_value, NULL, 10);
	if (dd->max_brightness <= 0)
		return;
	dd->brightness = (gint)((g_ascii_strtoll(value, NULL, 10) * 100) /
	                        dd->max_brightness);

	if (gowl_bar_plugin_get_setting_bool(plugin, "labels", FALSE)) {
		gchar buf[32];

		g_snprintf(buf, sizeof(buf), "%d%%", dd->brightness);
		gowl_bar_plugin_set_label(plugin, buf);
	} else {
		gowl_bar_plugin_set_label(plugin, NULL);
	}
	gowl_bar_plugin_set_icon(plugin, "\xef\x84\x88");
}

/*
 * The output scales offered, and the only place they are listed.  The
 * panel builds its buttons from this and the action indexes back into
 * it, so the two cannot drift into offering one scale and applying
 * another.
 */
static const struct {
	const gchar *label;
	gdouble      value;
} display_text_sizes[] = {
	{ "S",  0.85 },
	{ "M",  1.0  },
	{ "L",  1.2  },
	{ "XL", 1.45 }
};

static const struct {
	const gchar *label;
	gdouble      value;
} display_scales[] = {
	{ "1x",    1.0  },
	{ "1.25x", 1.25 },
	{ "1.6x",  1.6  },
	{ "2x",    2.0  },
	{ "3.2x",  3.2  },
	{ "4x",    4.0  }
};

static GowlBarPanel *
display_panel(GowlBarPlugin *plugin, gpointer data)
{
	DisplayData *dd = data;
	GowlBarPanel *panel;
	GowlBarPanelItem *item;
	GowlMonitor *mon = bar_plugin_monitor(plugin);
	gchar buf[32];

	panel = gowl_bar_panel_new();
	gowl_bar_panel_set_width(panel, 420);

	gowl_bar_panel_add_hero(panel, "\xef\x84\x88", "Display",
		!display_backlight_governs(plugin) ? "HDR: dimmed in software"
		: (dd->brightness >= 0) ? "Adjustable brightness"
		                        : "Fixed brightness");

	/*
	 * WHICH SLIDER THIS IS depends on the output.
	 *
	 * With the backlight in charge it is the backlight, in percent of
	 * the panel's own range.  In HDR it cannot be: the panel takes its
	 * luminance from the PQ signal and the backlight write, which still
	 * succeeds, changes nothing anybody can see.  A slider that moves,
	 * updates its reading and does nothing is the exact failure this
	 * file already refuses to ship for the HDR toggle below -- so in HDR
	 * it drives the gamma ramp instead, and says so.
	 */
	if (!display_backlight_governs(plugin)) {
		if (bar_have_command("gammastep")) {
			g_snprintf(buf, sizeof(buf), "%d%%",
			           (gint)(dd->gamma_brightness * 100.0 + 0.5));
			item = gowl_bar_panel_add_slider(panel, "brightness",
				"Brightness (software)", dd->gamma_brightness);
			gowl_bar_panel_item_set_value(item, buf);
			gowl_bar_panel_item_set_step(item, 0.05);
			gowl_bar_panel_item_set_color(item,
				GOWL_BAR_COLOR_YELLOW);
		} else {
			gowl_bar_panel_add_field_pair(panel, "Brightness",
				"Needs gammastep", "Why",
				"HDR panel ignores the backlight");
		}
	} else if (dd->brightness >= 0) {
		g_snprintf(buf, sizeof(buf), "%d%%", dd->brightness);
		item = gowl_bar_panel_add_slider(panel, "brightness",
			"Brightness", (gdouble)dd->brightness / 100.0);
		gowl_bar_panel_item_set_value(item, buf);
		gowl_bar_panel_item_set_step(item, 0.05);
		gowl_bar_panel_item_set_color(item, GOWL_BAR_COLOR_YELLOW);
	}

	if (mon != NULL) {
		gint mx, my, mw, mh;

		gowl_monitor_get_geometry(mon, &mx, &my, &mw, &mh);
		g_snprintf(buf, sizeof(buf), "%dx%d", mw, mh);
		gowl_bar_panel_add_field_pair(panel, "Output",
			gowl_monitor_get_name(mon), "Size", buf);
	}

	gowl_bar_panel_add_separator(panel);
	gowl_bar_panel_add_section(panel, "Text size");
	{
		/* Lit from the theme's actual scale, not a hard-coded "M":
		   the buttons used to show medium whatever had been chosen. */
		GowlBarHost *host = gowl_bar_plugin_get_host(plugin);
		const GowlBarTheme *theme = (host != NULL)
			? gowl_bar_host_get_theme(host) : NULL;
		gdouble cur = (theme != NULL)
			? gowl_bar_theme_get_scale(theme) : 1.0;
		gsize i;

		item = gowl_bar_panel_add_buttons(panel, "text-size");
		for (i = 0; i < G_N_ELEMENTS(display_text_sizes); i++) {
			gowl_bar_panel_add_button(item,
				display_text_sizes[i].label,
				ABS(cur - display_text_sizes[i].value) < 0.01);
		}
	}

	/*
	 * Output scale.  These apply immediately through
	 * gowl_monitor_set_scale(); the row is built from the same table
	 * the action reads, so the button that is lit is the scale the
	 * output is actually running at rather than a guess.
	 */
	if (mon != NULL) {
		gdouble cur = gowl_monitor_get_scale(mon);
		gsize   i;

		gowl_bar_panel_add_separator(panel);
		gowl_bar_panel_add_section(panel, "Scale");
		item = gowl_bar_panel_add_buttons(panel, "scale");
		for (i = 0; i < G_N_ELEMENTS(display_scales); i++) {
			gowl_bar_panel_add_button(item,
				display_scales[i].label,
				ABS(cur - display_scales[i].value) < 0.01);
		}
	}

	/*
	 * HDR, but only on an output that advertises BT.2020 and PQ.  A
	 * toggle that cannot work is worse than no toggle: it invites the
	 * one question -- "why did nothing happen?" -- that the panel
	 * cannot answer.  A capable output that is currently SDR gets the
	 * switch; an incapable one gets a line saying so, because "my
	 * monitor is HDR and this says it is not" is a fact worth
	 * surfacing (it is usually the cable, or a mode the display only
	 * offers at a lower refresh rate).
	 */
	if (mon != NULL) {
		gowl_bar_panel_add_separator(panel);
		gowl_bar_panel_add_section(panel, "Colour");
		/*
		 * Two ways to be refused, and they want different words.
		 * The DISPLAY not offering BT.2020 and PQ is a cable, a
		 * port or a refresh rate; the RENDERER not being able to
		 * convert colour is this build, and saying "not offered"
		 * for it sends somebody to check their cable for an
		 * afternoon.
		 */
		if (gowl_monitor_supports_hdr(mon)) {
			item = gowl_bar_panel_add_toggle(panel, "hdr",
				"HDR (BT.2020, PQ)",
				gowl_monitor_get_hdr(mon));
			gowl_bar_panel_item_set_color(item,
				GOWL_BAR_COLOR_MAUVE);
		} else if (gowl_monitor_hdr_display_capable(mon)) {
			gowl_bar_panel_add_field_pair(panel, "HDR",
				"Renderer cannot convert colour",
				"Anyway", "hdr-unmanaged: true");
		} else {
			gowl_bar_panel_add_field_pair(panel, "HDR",
				"Display does not offer BT.2020 and PQ",
				"Output", gowl_monitor_get_name(mon));
		}
	}

	gowl_bar_panel_add_separator(panel);
	item = gowl_bar_panel_add_buttons(panel, "tool");
	gowl_bar_panel_add_button(item, "Night light", FALSE);
	gowl_bar_panel_add_button(item, "Outputs", FALSE);

	return panel;
}

/*
 * Whether the backlight actually governs what the eye sees.
 *
 * It does not on an output in HDR: the panel is being driven in PQ,
 * which carries absolute luminance, and the SDR backlight no longer
 * decides anything.  Nothing reports this -- the write succeeds -- so it
 * has to be inferred from the output's state.
 *
 * The output's, not the session's: with one screen in HDR and one not,
 * this answers differently for the two bars, and answering from the
 * focused screen put a software slider on the SDR panel whenever the
 * pointer wandered onto the HDR one.
 */
static gboolean
display_backlight_governs(GowlBarPlugin *plugin)
{
	GowlMonitor *mon;

	mon = bar_plugin_monitor(plugin);
	if (mon == NULL)
		return TRUE;
	return !gowl_monitor_get_hdr(mon);
}

/*
 * Ask the gammastep this plugin started to put the ramp back and go.
 *
 * By pid, and only ever the pid we spawned.  A pattern kill would also
 * take a gammastep of the user's own -- a service, or one they left
 * running by hand -- and a supervised one would simply come back and
 * fight whatever we set next.  The pid cannot be recycled underneath
 * us because the child is spawned G_SPAWN_DO_NOT_REAP_CHILD: it stays
 * a zombie, holding its number, until display_gamma_reap() waits on it.
 */
static void
display_gamma_stop(DisplayData *dd)
{
	if (dd->gamma_pid == 0)
		return;

	kill((pid_t)dd->gamma_pid, SIGTERM);
	dd->gamma_reap = g_slist_prepend(dd->gamma_reap,
		GINT_TO_POINTER((gint)dd->gamma_pid));
	dd->gamma_pid = 0;
}

/*
 * Wait on the ones that have gone, once per poll.
 *
 * Nothing else will: Emacs's SIGCHLD handler only looks at processes it
 * knows about, and GLib only at children it is watching, so a child
 * spawned with G_SPAWN_DO_NOT_REAP_CHILD from here is ours to collect.
 * ECHILD is treated as gone as well, for the case where something did
 * reap it first.
 */
static void
display_gamma_reap(DisplayData *dd)
{
	GSList *kept = NULL;
	GSList *l;

	for (l = dd->gamma_reap; l != NULL; l = l->next) {
		GPid   pid = (GPid)GPOINTER_TO_INT(l->data);
		pid_t  done;

		done = waitpid((pid_t)pid, NULL, WNOHANG);
		if (done > 0 || (done < 0 && errno == ECHILD)) {
			g_spawn_close_pid(pid);
			continue;
		}
		kept = g_slist_prepend(kept, l->data);
	}
	g_slist_free(dd->gamma_reap);
	dd->gamma_reap = kept;

	/* The live one can die on its own -- the compositor may refuse the
	   gamma control, or the user may stop it -- and leaving a stale pid
	   behind would mean signalling a number that is no longer it. */
	if (dd->gamma_pid != 0) {
		pid_t done = waitpid((pid_t)dd->gamma_pid, NULL, WNOHANG);

		if (done > 0 || (done < 0 && errno == ECHILD)) {
			g_spawn_close_pid(dd->gamma_pid);
			dd->gamma_pid = 0;
		}
	}
}

/*
 * Put the ramp where the two settings say it should be.
 *
 * One client for both, because they are one ramp: a night light set
 * without the brightness would drop the dimming, and vice versa.  When
 * both are neutral no client is left holding an identity ramp -- the
 * old one is stopped and the hardware's own gamma comes back.
 *
 * The new client is started BEFORE the old one is told to quit.  The
 * compositor hands the gamma control to whoever asked last, so the
 * replacement is already driving the output by the time the old process
 * goes; stopping first would put the screen back to full brightness for
 * as long as the next gammastep takes to start, which across a slider
 * drag is a strobe.
 */
static void
display_apply_gamma(GowlBarPlugin *plugin, DisplayData *dd)
{
	gchar  temp[16];
	gchar  bright[G_ASCII_DTOSTR_BUF_SIZE];
	gchar *argv[7];
	g_autoptr(GError) error = NULL;
	GPid   pid = 0;

	if (!bar_have_command("gammastep")) {
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
			"Brightness",
			"Needs gammastep: in HDR the panel takes its luminance "
			"from the signal, not the backlight.");
		return;
	}

	if (dd->gamma_temp == DISPLAY_NEUTRAL_TEMP
	    && dd->gamma_brightness >= 0.999) {
		display_gamma_stop(dd);
		return;
	}

	/* -P resets whatever was on the ramp before applying, so a
	   replacement never compounds with what it replaced.  The
	   brightness is formatted in the C locale: gammastep parses a
	   dot, and a decimal-comma locale gave it `0,50'. */
	g_snprintf(temp, sizeof(temp), "%d", dd->gamma_temp);
	g_ascii_formatd(bright, sizeof(bright), "%.2f", dd->gamma_brightness);
	argv[0] = (gchar *)"gammastep";
	argv[1] = (gchar *)"-P";
	argv[2] = (gchar *)"-O";
	argv[3] = temp;
	argv[4] = (gchar *)"-b";
	argv[5] = bright;
	argv[6] = NULL;

	if (!g_spawn_async(NULL, argv, NULL,
	                   G_SPAWN_SEARCH_PATH |
	                   G_SPAWN_DO_NOT_REAP_CHILD |
	                   G_SPAWN_STDOUT_TO_DEV_NULL |
	                   G_SPAWN_STDERR_TO_DEV_NULL,
	                   NULL, NULL, &pid, &error)) {
		g_warning("gowl-bar: cannot start gammastep: %s",
		          error->message);
		return;
	}

	display_gamma_stop(dd);
	dd->gamma_pid = pid;
}

static void
display_set_brightness(DisplayData *dd, gdouble fraction)
{
	g_autofree gchar *line = NULL;

	if (dd->backlight == NULL || dd->max_brightness <= 0)
		return;

	/* brightnessctl if it is there; writing the sysfs file directly
	   needs root, and silently failing is worse than not offering. */
	if (!bar_have_command("brightnessctl"))
		return;

	line = g_strdup_printf("brightnessctl -d %s set %d%%", dd->backlight,
	                       (gint)(fraction * 100.0 + 0.5));
	bar_spawn_shell(line);
	dd->brightness = (gint)(fraction * 100.0 + 0.5);
}

static void
display_action(GowlBarPlugin *plugin, gpointer data, const gchar *item_id,
               gint index, gdouble value, guint button)
{
	DisplayData *dd = data;
	const GowlBarTheme *theme;

	(void)button;
	(void)theme;

	if (g_strcmp0(item_id, "brightness") == 0) {
		if (display_backlight_governs(plugin)) {
			display_set_brightness(dd, value);
		} else {
			/*
			 * HDR: the backlight is not what the eye sees.  Dim the
			 * ramp instead, and keep the night light with it.
			 *
			 * Quantised to the slider's own step, and applied only
			 * when the step actually changes.  A drag delivers a
			 * value per pointer motion and each one here is a
			 * process launch -- the backlight branch above is a
			 * write to a sysfs file and does not care.
			 */
			gdouble want = CLAMP(value,
				DISPLAY_GAMMA_MIN_BRIGHTNESS, 1.0);

			want = ((gint)(want * 20.0 + 0.5)) / 20.0;
			if (ABS(want - dd->gamma_brightness) < 0.001)
				return;
			dd->gamma_brightness = want;
			display_apply_gamma(plugin, dd);
		}
		return;
	}

	if (g_strcmp0(item_id, "text-size") == 0) {
		gchar scale[G_ASCII_DTOSTR_BUF_SIZE];

		if (index < 0 || (gsize)index >= G_N_ELEMENTS(display_text_sizes))
			return;
		/* The theme scale is a bar setting, so this goes back
		   through the module's own configuration path rather than
		   reaching into the theme: a change made here should look
		   exactly like one made in the config file.  Formatted in
		   the C locale, since the setting is parsed that way. */
		g_ascii_formatd(scale, sizeof(scale), "%.2f",
		                display_text_sizes[index].value);
		/*
		 * Applied through the host, so a change made here takes the
		 * same path as one written in the config file and the bar
		 * re-measures.  This used to store a `requested-scale' that
		 * nothing read, which meant the buttons moved but the text
		 * never did.
		 */
		if (gowl_bar_plugin_set_bar_setting(plugin, "theme-scale",
		                                    scale)) {
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
				"Bar text size",
				"Add theme-scale to the bar configuration to "
				"keep it across restarts.");
			gowl_bar_plugin_request_redraw(plugin);
		} else {
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
				"Bar text size",
				"This host does not allow changing it.");
		}
		return;
	}

	if (g_strcmp0(item_id, "hdr") == 0) {
		GowlMonitor  *mon;
		gboolean      want;

		/* The output the panel was built for -- the switch says
		   what it is going to do to THAT screen, so it has to do
		   it to that one. */
		mon = bar_plugin_monitor(plugin);
		if (mon == NULL)
			return;
		/* The switch carries the state it was flipped INTO.  A host
		 * that sends no value (or an older bar) gets the live state
		 * inverted instead, which is the same answer for a panel that
		 * was just built -- and is what kept this working at all
		 * while the bar was sending a flat 0.0 for every toggle,
		 * except that a flat 0.0 is not "no value", so the fallback
		 * never ran and HDR could only ever be turned off. */
		if (value < 0.0)
			want = !gowl_monitor_get_hdr(mon);
		else
			want = value > 0.5 ? TRUE : FALSE;

		if (want && !gowl_monitor_supports_hdr(mon)) {
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
				"HDR",
				gowl_monitor_hdr_display_capable(mon)
				? "This renderer cannot convert colour, so SDR "
				  "windows would reach the panel unconverted "
				  "inside a PQ signal.  Set `hdr-unmanaged: "
				  "true' to have it anyway."
				: "This output does not offer BT.2020 and PQ.");
			return;
		}
		if (gowl_monitor_set_hdr(mon, want)) {
			/* Honest about what is missing, because from here on
			 * the screen does not look the way anybody expects and
			 * the reason is not on screen. */
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW, "HDR",
				!want ? "Off: back to sRGB."
				: gowl_monitor_hdr_color_managed(mon)
				? "On: BT.2020, PQ, 10-bit. SDR content is "
				  "passed through, not tone-mapped."
				: "On: BT.2020, PQ, 10-bit. This renderer does "
				  "not convert colour, so everything will look "
				  "brighter and the panel runs at its peak.");
			/*
			 * Leaving HDR gives the backlight back, so the software
			 * dimming that stood in for it while there goes -- or
			 * the screen would be dim twice over, with a slider
			 * reading the backlight and no sign of the other half.
			 * The night light is a setting rather than a stand-in
			 * and stays.
			 */
			if (!want && dd->gamma_brightness < 0.999) {
				dd->gamma_brightness = 1.0;
				display_apply_gamma(plugin, dd);
			}
			gowl_bar_plugin_request_redraw(plugin);
		} else {
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
				"HDR", "The output refused the change.");
		}
		return;
	}

	if (g_strcmp0(item_id, "scale") == 0) {
		GowlMonitor  *mon;

		if (index < 0 || (gsize)index >= G_N_ELEMENTS(display_scales))
			return;
		mon = bar_plugin_monitor(plugin);
		if (mon == NULL)
			return;
		if (gowl_monitor_set_scale(mon, display_scales[index].value)) {
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
				"Display scale", display_scales[index].label);
			gowl_bar_plugin_request_redraw(plugin);
		} else {
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
				"Display scale",
				"The output refused that scale.");
		}
		return;
	}

	if (g_strcmp0(item_id, "tool") == 0) {
		if (index == 0) {
			const gchar *cmd;

			cmd = gowl_bar_plugin_get_setting(plugin,
			                                  "nightlight-command");
			if (cmd != NULL) {
				gowl_bar_plugin_spawn(plugin, cmd);
			} else {
				/*
				 * Through the shared ramp, not a command of its
				 * own.  The two used to be separate: turning the
				 * night light on threw away any software dimming
				 * and dimming threw away the night light, because
				 * both are the same ramp and each rewrote it from
				 * scratch.
				 */
				dd->gamma_temp =
					(dd->gamma_temp == DISPLAY_NEUTRAL_TEMP)
					? 4000 : DISPLAY_NEUTRAL_TEMP;
				display_apply_gamma(plugin, dd);
			}
		} else if (index == 1) {
			const gchar *cmd;

			cmd = gowl_bar_plugin_get_setting(plugin,
			                                  "outputs-command");
			gowl_bar_plugin_spawn(plugin,
				(cmd != NULL) ? cmd : "wdisplays");
		}
	}
}

static gboolean
display_scroll(GowlBarPlugin *plugin, gpointer data, gdouble delta,
               gint discrete, guint modifiers)
{
	DisplayData *dd = data;
	gint steps;

	(void)modifiers;

	steps = (discrete != 0) ? -discrete : ((delta > 0.0) ? -1 : 1);

	/*
	 * The same split as the panel's slider.  The wheel over this widget
	 * means "brightness", not "backlight", and on an HDR output those
	 * are no longer the same thing -- so it moves the ramp instead,
	 * rather than turning a knob that is not connected to anything.
	 */
	if (!display_backlight_governs(plugin)) {
		gdouble want;

		want = CLAMP(dd->gamma_brightness + steps * 0.05,
		             DISPLAY_GAMMA_MIN_BRIGHTNESS, 1.0);
		if (ABS(want - dd->gamma_brightness) >= 0.001) {
			dd->gamma_brightness = want;
			display_apply_gamma(plugin, dd);
		}
		return TRUE;
	}

	if (dd->brightness < 0)
		return FALSE;

	display_set_brightness(dd,
		CLAMP((gdouble)(dd->brightness + steps * 5) / 100.0, 0.0, 1.0));
	return TRUE;
}

static const GowlBarPluginVTable display_vtable = {
	sizeof(GowlBarPluginVTable),
	display_create, display_destroy,
	NULL, NULL, NULL,
	display_interval, display_poll, NULL,
	NULL, NULL,
	NULL, display_scroll,
	display_panel, display_action,
	NULL, NULL,
	NULL,
	NULL,
	NULL, NULL
};


/* ----------------------------------------------------------------
 * recorder
 *
 * A screen recorder that asks WHAT to record before it starts.
 *
 * The button it replaces ran one fixed command --- typically
 * `wf-recorder -g "$(slurp)"' --- which quietly degrades into recording
 * everything when slurp is not installed, because an empty -g is not an
 * error.  Offering the choice explicitly also lets the compositor
 * supply the geometry it already knows: for a window there is no reason
 * to make the user draw a rectangle around something gowl can measure.
 *
 * Every command is a setting, so a different recorder can be dropped in
 * without touching this.
 * ---------------------------------------------------------------- */

typedef struct {
	gint64    started;      /* g_get_monotonic_time(), 0 when idle */
	gchar    *scope;        /* what the running recording covers */
	/*
	 * Whether a recording is running, as last seen by the ASYNC poll.
	 *
	 * Cached rather than asked for on demand because finding out costs
	 * a subprocess, and everything except the async poll -- the sync
	 * poll, the panel, a click -- runs on the compositor thread while
	 * it holds cmacs_gowl_mutex.  Forking `pidof' there once a second
	 * does not make the bar slow, it freezes the editor.
	 */
	gboolean  running;
	/*
	 * The wf-recorder THIS widget started, by pid.
	 *
	 * Stopped by that pid and never by name: `pkill -INT wf-recorder'
	 * would also stop one the user started in a terminal, and the
	 * display widget already refuses to pattern-kill its gammastep for
	 * the same reason.  Spawned G_SPAWN_DO_NOT_REAP_CHILD so the pid
	 * cannot be recycled before display-style reaping collects it.
	 */
	GPid      pid;
	GSList   *reap;
	gint64    last_check;   /* when pidof last ran, for the throttle */
} RecorderData;

static gpointer
recorder_create(GowlBarPlugin *plugin)
{
	(void)plugin;
	return g_new0(RecorderData, 1);
}

/* Wait on the children that have gone, and notice our own going. */
static void
recorder_reap(RecorderData *rd)
{
	GSList *kept = NULL;
	GSList *l;

	for (l = rd->reap; l != NULL; l = l->next) {
		GPid  pid = (GPid)GPOINTER_TO_INT(l->data);
		pid_t done = waitpid((pid_t)pid, NULL, WNOHANG);

		if (done > 0 || (done < 0 && errno == ECHILD)) {
			g_spawn_close_pid(pid);
			continue;
		}
		kept = g_slist_prepend(kept, l->data);
	}
	g_slist_free(rd->reap);
	rd->reap = kept;

	if (rd->pid != 0) {
		pid_t done = waitpid((pid_t)rd->pid, NULL, WNOHANG);

		if (done > 0 || (done < 0 && errno == ECHILD)) {
			g_spawn_close_pid(rd->pid);
			rd->pid = 0;
		}
	}
}

static void
recorder_destroy(GowlBarPlugin *plugin, gpointer data)
{
	RecorderData *rd = data;

	(void)plugin;
	if (rd == NULL)
		return;
	/* A recording outliving its widget is still a file being
	   written; ask it to finish cleanly rather than orphan it. */
	if (rd->pid != 0) {
		kill((pid_t)rd->pid, SIGINT);
		rd->reap = g_slist_prepend(rd->reap,
			GINT_TO_POINTER((gint)rd->pid));
		rd->pid = 0;
	}
	recorder_reap(rd);
	g_slist_free(rd->reap);
	g_free(rd->scope);
	g_free(rd);
}

/*
 * Whether a recording is running, from the cache the async poll fills.
 *
 * The compositor's own provider can be asked for nothing -- it is a
 * pointer dereference -- so that part stays live, and so is our own
 * child's pid.  Only a recorder somebody else started costs a process
 * to find, and that answer is whatever the last async poll saw.
 */
static gboolean
recorder_running(GowlBarPlugin *plugin, RecorderData *rd)
{
	const BarEnv *env = bar_env();

	(void)plugin;

	if (env != NULL && env->compositor != NULL) {
		GowlCompositor        *comp;
		GowlRecordingProvider *prov;

		comp = GOWL_COMPOSITOR(env->compositor);
		prov = (GowlRecordingProvider *)
			gowl_module_manager_get_recording_provider(
				gowl_compositor_get_module_manager(comp));
		if (prov != NULL
		    && gowl_recording_provider_is_recording(prov))
			return TRUE;
	}

	if (rd != NULL && rd->pid != 0)
		return TRUE;
	return rd != NULL && rd->running;
}

/*
 * The one thing here that costs a subprocess, on the worker thread --
 * and only every few seconds while idle.  The widget polls once a
 * second to keep its elapsed clock honest, and forking pidof on every
 * one of those was a process a second for the life of the session to
 * notice a recording somebody started by hand.
 */
static void
recorder_poll_async(GowlBarPlugin *plugin, gpointer data)
{
	RecorderData     *rd = data;
	const gchar      *proc;
	g_autofree gchar *line = NULL;
	g_autofree gchar *out = NULL;
	gint64            now = g_get_monotonic_time();

	if (rd == NULL)
		return;
	if (rd->pid != 0)
		return;    /* ours is known without asking */
	if (!rd->running && now - rd->last_check < 5 * G_USEC_PER_SEC)
		return;
	rd->last_check = now;

	if (!bar_have_command("pidof")) {
		rd->running = FALSE;
		return;
	}

	proc = gowl_bar_plugin_get_setting(plugin, "process");
	if (proc == NULL || *proc == '\0')
		proc = "wf-recorder";

	line = g_strdup_printf("pidof %s", proc);
	out = bar_run_shell_line(line);
	rd->running = (out != NULL && *out != '\0');
}

static void
recorder_poll(GowlBarPlugin *plugin, gpointer data)
{
	RecorderData *rd = data;
	gchar buf[64];

	if (rd == NULL)
		return;

	recorder_reap(rd);

	if (!recorder_running(plugin, rd)) {
		if (rd->started != 0) {
			rd->started = 0;
			g_clear_pointer(&rd->scope, g_free);
		}
		gowl_bar_plugin_set_label(plugin, NULL);
		/* Hollow circle (U+F10C) and dimmed while idle, so the
		   recording state reads without looking twice. */
		gowl_bar_plugin_set_icon(plugin, "\xef\x84\x8c");
		gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_MUTED);
		gowl_bar_plugin_set_tooltip(plugin, "Record the screen");
		return;
	}

	if (rd->started == 0)
		rd->started = g_get_monotonic_time();

	g_snprintf(buf, sizeof(buf), "%02d:%02d",
	           (gint)((g_get_monotonic_time() - rd->started) / 60000000),
	           (gint)(((g_get_monotonic_time() - rd->started) / 1000000) % 60));
	gowl_bar_plugin_set_label(plugin, buf);
	/* A FILLED circle while recording (U+F111), against the hollow
	   one when idle -- the shape says it as well as the colour does,
	   which matters at a glance and to anyone who cannot rely on the
	   red. */
	gowl_bar_plugin_set_icon(plugin, "\xef\x84\x91");
	gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_RED);
	gowl_bar_plugin_set_tooltip(plugin,
		rd->scope != NULL ? rd->scope : "Recording");
}

static gint
recorder_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	return 1;
}

static GowlBarPanel *
recorder_panel(GowlBarPlugin *plugin, gpointer data)
{
	RecorderData     *rd = data;
	GowlBarPanel     *panel;
	GowlBarPanelItem *item;

	panel = gowl_bar_panel_new();
	gowl_bar_panel_set_width(panel, 380);

	if (recorder_running(plugin, rd)) {
		gowl_bar_panel_add_hero(panel, "\xef\x8f\x9b", "Recording",
			rd != NULL && rd->scope != NULL ? rd->scope : NULL);
		gowl_bar_panel_add_separator(panel);
		item = gowl_bar_panel_add_buttons(panel, "stop");
		gowl_bar_panel_add_button(item, "Stop", TRUE);
		return panel;
	}

	gowl_bar_panel_add_hero(panel, "\xef\x8f\x9b", "Record",
	                        "Choose what to capture");
	gowl_bar_panel_add_separator(panel);
	gowl_bar_panel_add_section(panel, "Capture");
	item = gowl_bar_panel_add_buttons(panel, "start");
	gowl_bar_panel_add_button(item, "Screen", FALSE);
	gowl_bar_panel_add_button(item, "Window", FALSE);
	gowl_bar_panel_add_button(item, "Region", FALSE);

	if (!bar_have_command("wf-recorder"))
		gowl_bar_panel_add_field(panel, "Missing", "wf-recorder");
	else if (!bar_have_command("slurp"))
		gowl_bar_panel_add_field(panel, "Note",
			"slurp is missing; Region is unavailable");

	return panel;
}

/* The geometry for each scope, or NULL to let the recorder decide.
   Window geometry comes from the compositor rather than from the user
   drawing a box round something it already knows the bounds of. */
static gchar *
recorder_geometry(gint index, gchar **scope_out)
{
	const BarEnv *env = bar_env();
	GowlClient   *c;
	gint          x, y, w, h;

	if (index == 1 && env != NULL && env->compositor != NULL) {
		c = gowl_compositor_get_focused_client(
			GOWL_COMPOSITOR(env->compositor));
		if (c != NULL) {
			gowl_client_get_geometry(c, &x, &y, &w, &h);
			if (w > 0 && h > 0) {
				*scope_out = g_strdup("Focused window");
				return g_strdup_printf("%d,%d %dx%d",
				                       x, y, w, h);
			}
		}
		return NULL;
	}

	if (index == 2) {
		*scope_out = g_strdup("Region");
		return g_strdup("$(slurp)");
	}

	*scope_out = g_strdup("Whole screen");
	return NULL;
}

/*
 * Start a recording through the compositor's own provider.
 *
 * Returns FALSE when there is nothing to start it with, or when the
 * provider refused, so the caller can fall back.  A refusal is not
 * necessarily a fault: the module gates on ffmpeg being present.
 */
static gboolean
recorder_start_native(GowlBarPlugin *plugin, gint index, gchar **scope_out)
{
	const BarEnv          *env = bar_env();
	GowlRecordingProvider *prov;
	GowlCompositor        *comp;
	GowlMonitor           *mon;
	GowlClient            *client = NULL;
	GowlCaptureMode        mode;
	const gchar           *mon_name = NULL;
	g_autoptr(GError)      err = NULL;

	if (env == NULL || env->compositor == NULL)
		return FALSE;
	comp = GOWL_COMPOSITOR(env->compositor);

	prov = (GowlRecordingProvider *)
		gowl_module_manager_get_recording_provider(gowl_compositor_get_module_manager(comp));
	if (prov == NULL)
		return FALSE;

	switch (index) {
	case 1:
		mode = GOWL_CAPTURE_MODE_WINDOW;
		client = gowl_compositor_get_focused_client(comp);
		if (client == NULL)
			return FALSE;
		*scope_out = g_strdup("Focused window");
		break;
	case 2:
		mode = GOWL_CAPTURE_MODE_AREA;
		*scope_out = g_strdup("Region");
		break;
	default:
		/* THE screen, singular, meaning the one whose bar this
		   button is in -- not whichever one has the focus. */
		mode = GOWL_CAPTURE_MODE_DESKTOP;
		mon = bar_plugin_monitor(plugin);
		if (mon != NULL)
			mon_name = gowl_monitor_get_name(mon);
		*scope_out = g_strdup("Whole screen");
		break;
	}

	if (!gowl_recording_provider_start(prov, mode, mon_name, client,
	                                   0, 0, 0, 0, NULL, &err)) {
		g_clear_pointer(scope_out, g_free);
		return FALSE;
	}
	return TRUE;
}

static void
recorder_action(GowlBarPlugin *plugin, gpointer data, const gchar *item_id,
                gint index, gdouble value, guint button)
{
	RecorderData     *rd = data;
	g_autofree gchar *geom = NULL;
	g_autofree gchar *scope = NULL;
	g_autofree gchar *line = NULL;
	const gchar      *dir;
	const gchar      *proc;

	(void)value;
	(void)button;

	if (g_strcmp0(item_id, "stop") == 0) {
		const BarEnv *env = bar_env();

		/* Ours first, by pid.  SIGINT is how wf-recorder is told to
		   finish the file. */
		if (rd != NULL && rd->pid != 0) {
			kill((pid_t)rd->pid, SIGINT);
			rd->reap = g_slist_prepend(rd->reap,
				GINT_TO_POINTER((gint)rd->pid));
			rd->pid = 0;
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
				"Recording stopped", rd->scope);
			return;
		}

		if (env != NULL && env->compositor != NULL) {
			GowlCompositor        *comp;
			GowlRecordingProvider *prov;

			comp = GOWL_COMPOSITOR(env->compositor);
			prov = (GowlRecordingProvider *)
				gowl_module_manager_get_recording_provider(
					gowl_compositor_get_module_manager(comp));
			if (prov != NULL
			    && gowl_recording_provider_is_recording(prov)) {
				g_autofree gchar *path = NULL;

				gowl_recording_provider_stop(prov, &path, NULL);
				/* stop() leaves ffmpeg finishing the file; it
				   has to be reaped by someone, and this runs on
				   the compositor thread, which may not wait for
				   it.  Without this every recording stopped
				   here stayed a zombie. */
				gowl_recording_provider_finalize_later(prov);
				gowl_bar_plugin_notify(plugin,
					GOWL_BAR_TOAST_LOW,
					"Recording stopped", path);
				return;
			}
		}
		/* A recorder this widget did not start -- one the poll
		   found by name -- can only be stopped by name.  The user
		   pressed Stop on a widget that showed it running, so
		   that is what they asked for; a recording of our own
		   never reaches this line. */
		proc = gowl_bar_plugin_get_setting(plugin, "process");
		if (proc == NULL || *proc == '\0')
			proc = "wf-recorder";
		line = g_strdup_printf("pkill -INT -x %s", proc);
		gowl_bar_plugin_spawn(plugin, line);
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
			"Recording stopped", NULL);
		return;
	}

	if (g_strcmp0(item_id, "start") != 0)
		return;

	if (!bar_have_command("wf-recorder")) {
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
			"Cannot record", "wf-recorder is not installed.");
		return;
	}
	if (index == 2 && !bar_have_command("slurp")) {
		/* Without this the command becomes -g "" and wf-recorder
		   records the whole screen, which is not what was asked
		   for and gives no hint that anything went wrong. */
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
			"Cannot record a region",
			"slurp is not installed.");
		return;
	}

	/*
	 * The compositor's own recorder first.  It captures through the
	 * scene, so a window is the window rather than a rectangle that
	 * happens to be over it, and it needs neither wf-recorder nor
	 * slurp.  It falls through to wf-recorder when no recording module
	 * is loaded or the provider refuses -- until this call existed the
	 * provider had no callers at all, so the fallback is what keeps a
	 * newly-exercised path from being the only path.
	 */
	if (recorder_start_native(plugin, index, &scope))
		return;

	geom = recorder_geometry(index, &scope);
	if (index == 1 && geom == NULL) {
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
			"Cannot record a window", "Nothing is focused.");
		return;
	}

	dir = gowl_bar_plugin_get_setting(plugin, "directory");
	if (dir == NULL || *dir == '\0')
		dir = "~/Videos";

	/*
	 * Started here, by this widget, so it is ours to stop by pid.
	 * The directory and the file name are made in C rather than by
	 * `mkdir -p ... && ... $(date ...)': that line was spawned
	 * through an argv parser that knows no `&&' and no `$(...)', so
	 * mkdir got them as arguments and nothing was ever recorded.
	 * Only the region needs a shell -- for slurp's output -- and it
	 * `exec's the recorder, so the pid we hold is wf-recorder's.
	 */
	{
		g_autofree gchar *expanded = bar_expand_tilde(dir);
		g_autofree gchar *stamp = NULL;
		g_autofree gchar *path = NULL;
		g_autoptr(GDateTime) now = g_date_time_new_now_local();
		g_autoptr(GError) error = NULL;
		gchar *argv[8];
		gint n = 0;
		GPid pid = 0;

		if (g_mkdir_with_parents(expanded, 0755) != 0) {
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
				"Cannot record", "The recording directory "
				"cannot be created.");
			return;
		}
		stamp = g_date_time_format(now, "%F-%H%M%S");
		path = g_strdup_printf("%s/rec-%s.mp4", expanded, stamp);

		if (geom != NULL && strcmp(geom, "$(slurp)") == 0) {
			g_autofree gchar *qpath = g_shell_quote(path);

			line = g_strdup_printf(
				"exec wf-recorder -g \"$(slurp)\" -f %s", qpath);
			argv[n++] = (gchar *)"/bin/sh";
			argv[n++] = (gchar *)"-c";
			argv[n++] = line;
		} else {
			argv[n++] = (gchar *)"wf-recorder";
			if (geom != NULL) {
				argv[n++] = (gchar *)"-g";
				argv[n++] = geom;
			}
			argv[n++] = (gchar *)"-f";
			argv[n++] = path;
		}
		argv[n] = NULL;

		if (!g_spawn_async(NULL, argv, NULL,
		                   G_SPAWN_SEARCH_PATH |
		                   G_SPAWN_DO_NOT_REAP_CHILD |
		                   G_SPAWN_STDOUT_TO_DEV_NULL |
		                   G_SPAWN_STDERR_TO_DEV_NULL,
		                   NULL, NULL, &pid, &error)) {
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
				"Cannot record", error->message);
			return;
		}
		if (rd != NULL) {
			if (rd->pid != 0)
				rd->reap = g_slist_prepend(rd->reap,
					GINT_TO_POINTER((gint)rd->pid));
			rd->pid = pid;
		}
	}

	if (rd != NULL) {
		g_free(rd->scope);
		rd->scope = g_steal_pointer(&scope);
		rd->started = 0;   /* poll starts the clock once it is up */
	}
	gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
		"Recording", rd != NULL ? rd->scope : NULL);
}

static const GowlBarPluginVTable recorder_vtable = {
	sizeof(GowlBarPluginVTable),
	recorder_create, recorder_destroy,
	NULL, NULL, NULL,
	recorder_interval, recorder_poll, recorder_poll_async,
	NULL, NULL,
	NULL, NULL,
	recorder_panel, recorder_action,
	NULL, NULL,
	NULL,
	NULL,
	NULL, NULL
};


/* ----------------------------------------------------------------
 * screenshot
 *
 * The recorder's still sibling: it asks WHAT to capture, then hands
 * the job to the compositor's own screenshot module, which saves a PNG
 * under ~/Pictures/Screenshots and puts it on the clipboard.
 *
 * The native path is preferred for the same reason the recorder
 * prefers its provider: gowl already knows where a window is, so
 * capturing one needs no rectangle drawn round it and no slurp, and a
 * window is the window rather than whatever happens to be on top of
 * it.  grim and slurp remain the fallback for a session where the
 * screenshot module is not loaded.
 * ---------------------------------------------------------------- */

typedef struct {
	/*
	 * What the last capture produced, for the tooltip and the panel.
	 * There is no running state to track -- a screenshot is over
	 * before the poll comes round again -- so this is the only thing
	 * worth remembering.
	 */
	gchar *last_path;
} ShotData;

/*
 * The plugin a pending capture belongs to, held weakly.
 *
 * An area selection finishes whenever the user finishes dragging,
 * which may be after the plugin was hot-reloaded out from under it.
 * A raw pointer would be dangling by then; a weak ref just comes back
 * NULL and the result is dropped.
 */
typedef struct {
	GWeakRef plugin;
} ShotPending;

static gpointer
shot_create(GowlBarPlugin *plugin)
{
	(void)plugin;
	return g_new0(ShotData, 1);
}

static void
shot_destroy(GowlBarPlugin *plugin, gpointer data)
{
	ShotData *sd = data;

	(void)plugin;
	if (sd == NULL)
		return;
	g_free(sd->last_path);
	g_free(sd);
}

/* The compositor's screenshot module, or NULL when none is loaded. */
static GowlScreenshotProvider *
shot_provider(void)
{
	const BarEnv *env = bar_env();

	if (env == NULL || env->compositor == NULL)
		return NULL;
	return (GowlScreenshotProvider *)
		gowl_module_manager_get_screenshot_provider(
			gowl_compositor_get_module_manager(
				GOWL_COMPOSITOR(env->compositor)));
}

/*
 * Hand a capture to an annotator.
 *
 * `annotate-command' wins if set; it is given the path as its last
 * argument.  Otherwise the first of satty or swappy that is installed,
 * and failing those cmacs itself -- which always works, because
 * cmacs-screenshot-annotate falls back to an ordinary image buffer on
 * a build without imgedit rather than refusing.
 *
 * So the order is "what you asked for", "what the desktop has", "the
 * editor that is already running", and there is no fourth case where
 * nothing happens.
 */
static gboolean shot_annotate_after(GowlBarPlugin *plugin);

/* The command that opens @path in cmacs.  Always available: the elisp
   side falls back to an image buffer on a build without imgedit. */
static gchar *
shot_cmacs_line(const gchar *path)
{
	g_autofree gchar *quoted = bar_elisp_quote(path);

	return g_strdup_printf(
		"emacsctl eval '(cmacs-screenshot-annotate \"%s\")'", quoted);
}

/*
 * Hand a capture to an annotator.
 *
 * @how names one explicitly -- "cmacs", "satty", "swappy", or a
 * command line to append the path to -- and is NULL for "whatever the
 * configuration says", which is the `annotate-with' setting and
 * otherwise auto.
 *
 * Auto is: annotate-command if set, then satty, then swappy, then
 * cmacs.  cmacs is last there because it is the one that always
 * resolves, so the chain can never run out; it is NOT last in the
 * sense of least preferred, which is why it also has its own button
 * and its own setting value.  A machine with satty installed should
 * still be able to send a capture to the editor it is already running.
 */
static void
shot_annotate(GowlBarPlugin *plugin, const gchar *path, const gchar *how)
{
	const gchar      *cmd;
	g_autofree gchar *line = NULL;

	if (path == NULL || *path == '\0') {
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
			"Nothing to annotate", "No capture yet.");
		return;
	}

	if (how == NULL || *how == '\0')
		how = gowl_bar_plugin_get_setting(plugin, "annotate-with");

	if (g_strcmp0(how, "cmacs") == 0) {
		line = shot_cmacs_line(path);
	} else if (g_strcmp0(how, "satty") == 0) {
		line = g_strdup_printf("satty --filename '%s'", path);
	} else if (g_strcmp0(how, "swappy") == 0) {
		line = g_strdup_printf("swappy -f '%s'", path);
	} else if (how != NULL && *how != '\0'
	           && g_strcmp0(how, "auto") != 0) {
		/* A command line of the user's own; the path is appended. */
		line = g_strdup_printf("%s '%s'", how, path);
	} else {
		cmd = gowl_bar_plugin_get_setting(plugin, "annotate-command");
		if (cmd != NULL && *cmd != '\0')
			line = g_strdup_printf("%s '%s'", cmd, path);
		else if (bar_have_command("satty"))
			line = g_strdup_printf("satty --filename '%s'", path);
		else if (bar_have_command("swappy"))
			line = g_strdup_printf("swappy -f '%s'", path);
		else
			line = shot_cmacs_line(path);
	}

	gowl_bar_plugin_spawn(plugin, line);
}

/* Where a fallback capture is written.  Kept in step with the
   screenshot module's own default so both paths land in one place. */
static const gchar *
shot_directory(GowlBarPlugin *plugin)
{
	const gchar *dir = gowl_bar_plugin_get_setting(plugin, "directory");

	if (dir == NULL || *dir == '\0')
		return "~/Pictures/Screenshots";
	return dir;
}

/*
 * The annotators offered, in the order they are shown.
 *
 * Computed in ONE place because the panel adds the buttons and the
 * action indexes back into them: satty and swappy only appear when
 * they are installed, so a hard-coded index would select the wrong
 * one on a machine missing either.  Auto and cmacs are always there --
 * cmacs needs nothing installed, which is what makes it safe to offer
 * unconditionally.
 *
 * Returns the count; @out must hold at least 4.
 */
static gint
shot_annotators(const gchar **out)
{
	gint n = 0;

	out[n++] = "auto";
	out[n++] = "cmacs";
	if (bar_have_command("satty"))
		out[n++] = "satty";
	if (bar_have_command("swappy"))
		out[n++] = "swappy";
	return n;
}

/* The chosen annotator, as it would be written in the setting. */
static const gchar *
shot_annotate_with(GowlBarPlugin *plugin)
{
	const gchar *v = gowl_bar_plugin_get_setting(plugin, "annotate-with");

	return (v != NULL && *v != '\0') ? v : "auto";
}

/* A label for a name, so the row reads as prose rather than config. */
static const gchar *
shot_annotator_label(const gchar *name)
{
	if (g_strcmp0(name, "auto") == 0)
		return "Auto";
	if (g_strcmp0(name, "cmacs") == 0)
		return "cmacs";
	return name;
}

/* Whether a capture opens in an annotator as soon as it lands. */
static gboolean
shot_annotate_after(GowlBarPlugin *plugin)
{
	const gchar *v = gowl_bar_plugin_get_setting(plugin, "annotate-after");

	return (v != NULL && (g_strcmp0(v, "1") == 0
	                      || g_strcmp0(v, "true") == 0
	                      || g_strcmp0(v, "yes") == 0));
}

static void
shot_poll(GowlBarPlugin *plugin, gpointer data)
{
	ShotData               *sd = data;
	GowlScreenshotProvider *prov;

	gowl_bar_plugin_set_label(plugin, NULL);
	gowl_bar_plugin_set_icon(plugin, "\xef\x80\xb0");   /* camera */

	prov = shot_provider();
	if (prov != NULL && gowl_screenshot_provider_is_selecting(prov)) {
		/* Lit while a selection is up, dim otherwise -- the same
		   language the toggle buttons use, and the only state a
		   screenshot button actually has. */
		gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_YELLOW);
		gowl_bar_plugin_set_tooltip(plugin,
			"Drag to select, Escape to cancel");
		return;
	}

	gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_MUTED);
	gowl_bar_plugin_set_tooltip(plugin,
		sd != NULL && sd->last_path != NULL
			? sd->last_path : "Take a screenshot");
}

static gint
shot_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	return 1;
}

static GowlBarPanel *
shot_panel(GowlBarPlugin *plugin, gpointer data)
{
	ShotData         *sd = data;
	GowlBarPanel     *panel;
	GowlBarPanelItem *item;

	panel = gowl_bar_panel_new();
	gowl_bar_panel_set_width(panel, 380);

	gowl_bar_panel_add_hero(panel, "\xef\x80\xb0", "Screenshot",
	                        "Choose what to capture");
	gowl_bar_panel_add_separator(panel);
	gowl_bar_panel_add_section(panel, "Capture");
	item = gowl_bar_panel_add_buttons(panel, "shot");
	gowl_bar_panel_add_button(item, "Screen", FALSE);
	gowl_bar_panel_add_button(item, "Window", FALSE);
	gowl_bar_panel_add_button(item, "Selection", FALSE);

	gowl_bar_panel_add_separator(panel);
	gowl_bar_panel_add_section(panel, "Annotate");
	{
		const gchar *names[4];
		const gchar *chosen = shot_annotate_with(plugin);
		gint         n, i;

		item = gowl_bar_panel_add_buttons(panel, "with");
		n = shot_annotators(names);
		for (i = 0; i < n; i++) {
			gowl_bar_panel_add_button(item,
				shot_annotator_label(names[i]),
				g_strcmp0(names[i], chosen) == 0);
		}
	}
	gowl_bar_panel_add_toggle(panel, "auto", "Annotate after capture",
		shot_annotate_after(plugin));
	gowl_bar_panel_add_field(panel, "Saved to", shot_directory(plugin));

	if (sd != NULL && sd->last_path != NULL) {
		GowlBarPanelItem *row;

		gowl_bar_panel_add_field(panel, "Last", sd->last_path);
		row = gowl_bar_panel_add_buttons(panel, "last");
		gowl_bar_panel_add_button(row, "Annotate", FALSE);
		gowl_bar_panel_add_button(row, "In cmacs", FALSE);
	}

	/*
	 * Only worth warning about when there is no native provider:
	 * with the screenshot module loaded, grim and slurp are never
	 * reached and saying they are missing would be a lie.
	 */
	if (shot_provider() == NULL) {
		if (!bar_have_command("grim"))
			gowl_bar_panel_add_field(panel, "Missing", "grim");
		else if (!bar_have_command("slurp"))
			gowl_bar_panel_add_field(panel, "Note",
				"slurp is missing; Selection is unavailable");
	}

	return panel;
}

/*
 * Where the capture ended up, once the module says it is done.
 *
 * Runs on the compositor thread, as every provider callback does, so
 * it does no work beyond a toast and a string copy.
 */
static void
shot_finished(GowlCaptureResult *result, gpointer user_data)
{
	ShotPending            *pending = user_data;
	g_autoptr(GowlBarPlugin) plugin = NULL;
	const gchar            *path;

	plugin = g_weak_ref_get(&pending->plugin);
	g_weak_ref_clear(&pending->plugin);
	g_free(pending);

	if (plugin == NULL) {
		/* Reloaded mid-selection.  The capture still happened and
		   was still saved; there is just nobody left to tell. */
		gowl_capture_result_free(result);
		return;
	}

	if (gowl_capture_result_is_cancelled(result)) {
		gowl_capture_result_free(result);
		return;
	}

	path = gowl_capture_result_get_path(result);
	if (path != NULL) {
		ShotData *sd = NULL;
		gboolean  annotate = shot_annotate_after(plugin);

		/* The plugin handed to a vtable callback IS the proxy, so
		   its instance data is reachable -- and it is alive for as
		   long as the weak ref above resolved. */
		if (GOWL_IS_BAR_PLUGIN_PROXY(plugin))
			sd = gowl_bar_plugin_proxy_get_data(
				GOWL_BAR_PLUGIN_PROXY(plugin));

		if (sd != NULL) {
			g_free(sd->last_path);
			sd->last_path = g_strdup(path);
		}
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
			annotate ? "Screenshot -- annotating"
			         : "Screenshot copied", path);
		if (annotate)
			shot_annotate(plugin, path, NULL);
	} else {
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
			"Screenshot failed", NULL);
	}
	gowl_capture_result_free(result);
}

/*
 * Capture through the compositor's module.  FALSE means there was
 * nothing to capture with, or nothing to capture, so the caller falls
 * back to grim.
 */
static gboolean
shot_capture_native(GowlBarPlugin *plugin, gint index)
{
	GowlScreenshotProvider *prov = shot_provider();
	const BarEnv           *env = bar_env();
	GowlClient             *client = NULL;
	GowlMonitor            *mon;
	GowlCaptureMode         mode;
	const gchar            *mon_name = NULL;
	ShotPending            *pending;

	if (prov == NULL || env == NULL || env->compositor == NULL)
		return FALSE;

	switch (index) {
	case 1:
		/* No client: the module arms its picker and captures the
		   window you click.  Passing the focused one would
		   photograph whatever was focused when the panel opened,
		   which is not the window you were pointing at. */
		mode = GOWL_CAPTURE_MODE_WINDOW;
		break;
	case 2:
		mode = GOWL_CAPTURE_MODE_AREA;
		break;
	default:
		/* The screen this widget is on, as above. */
		mode = GOWL_CAPTURE_MODE_DESKTOP;
		mon = bar_plugin_monitor(plugin);
		if (mon != NULL)
			mon_name = gowl_monitor_get_name(mon);
		break;
	}

	pending = g_new0(ShotPending, 1);
	g_weak_ref_init(&pending->plugin, plugin);
	gowl_screenshot_provider_capture(prov, mode, mon_name, client,
	                                 shot_finished, pending);
	return TRUE;
}

/*
 * A capture deferred by one frame, holding its plugin weakly: the bar
 * can be reloaded in the 120ms between closing the panel and taking
 * the picture.
 *
 * On the COMPOSITOR's event loop, not GLib's.  Under cmacs the default
 * GMainContext is the Emacs thread's, so a GLib timeout added here fired
 * shot_take() on the editor's thread -- walking the client list and
 * calling the screenshot provider with no lock held, beside the
 * dispatch thread that owns them.  wl_event_loop_add_timer() fires
 * where every other plugin callback runs.
 */
typedef struct {
	GWeakRef                plugin;
	gint                    index;
	struct wl_event_source *source;
} ShotDeferred;

static void shot_take(GowlBarPlugin *plugin, gint index);

static int
shot_deferred_fire(void *user_data)
{
	ShotDeferred            *d = user_data;
	g_autoptr(GowlBarPlugin) plugin = g_weak_ref_get(&d->plugin);

	if (plugin != NULL)
		shot_take(plugin, d->index);

	wl_event_source_remove(d->source);
	g_weak_ref_clear(&d->plugin);
	g_free(d);
	return 0;
}

static void
shot_action(GowlBarPlugin *plugin, gpointer data, const gchar *item_id,
            gint index, gdouble value, guint button)
{
	GowlBarHost *host;

	(void)data;
	(void)value;
	(void)button;

	if (g_strcmp0(item_id, "with") == 0) {
		const gchar *names[4];
		gint         n = shot_annotators(names);

		if (index < 0 || index >= n)
			return;
		gowl_bar_plugin_set_setting(plugin, "annotate-with",
		                            names[index]);
		gowl_bar_plugin_request_panel_refresh(plugin);
		return;
	}

	if (g_strcmp0(item_id, "auto") == 0) {
		gowl_bar_plugin_set_setting(plugin, "annotate-after",
			shot_annotate_after(plugin) ? "0" : "1");
		gowl_bar_plugin_request_panel_refresh(plugin);
		return;
	}

	if (g_strcmp0(item_id, "last") == 0) {
		ShotData *sd = data;

		if (sd != NULL)
			shot_annotate(plugin, sd->last_path,
			              (index == 1) ? "cmacs" : NULL);
		return;
	}

	if (g_strcmp0(item_id, "shot") != 0)
		return;

	/*
	 * Close the dropdown before capturing anything.
	 *
	 * The panel is a scene node like any other, and a capture renders
	 * the scene as it stands -- so a screen capture taken straight
	 * from the panel photographs the panel.  The two interactive
	 * modes want it gone as well: dragging a selection or picking a
	 * window under an open dropdown is nonsense.
	 */
	host = gowl_bar_plugin_get_host(plugin);
	if (host != NULL)
		gowl_bar_host_close_panel(host);

	/*
	 * ...and give it a frame to actually leave.  Closing marks the
	 * bar for redraw; the redraw happens on the next frame, so a
	 * capture issued in this call stack would still find the old
	 * contents in the scene.  A screenshot is not time-critical to
	 * the millisecond, and this is the difference between the picture
	 * being right and being wrong.
	 */
	{
		const BarEnv *env = bar_env();
		struct wl_event_loop *loop = NULL;
		ShotDeferred *d;

		if (env != NULL && env->compositor != NULL)
			loop = gowl_compositor_get_event_loop(
				GOWL_COMPOSITOR(env->compositor));
		if (loop == NULL) {
			/* No compositor loop to defer on: take it now, with
			   the panel possibly still in the picture. */
			shot_take(plugin, index);
			return;
		}

		d = g_new0(ShotDeferred, 1);
		g_weak_ref_init(&d->plugin, plugin);
		d->index  = index;
		d->source = wl_event_loop_add_timer(loop, shot_deferred_fire, d);
		if (d->source == NULL) {
			g_weak_ref_clear(&d->plugin);
			g_free(d);
			shot_take(plugin, index);
			return;
		}
		wl_event_source_timer_update(d->source, 120);
	}
	return;
}

/* The capture itself, once the panel is off the screen. */
static void
shot_take(GowlBarPlugin *plugin, gint index)
{
	g_autofree gchar *line = NULL;
	g_autofree gchar *geom = NULL;
	const gchar      *dir;

	if (shot_capture_native(plugin, index))
		return;

	if (!bar_have_command("grim")) {
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
			"Cannot take a screenshot",
			"No screenshot module is loaded and grim "
			"is not installed.");
		return;
	}

	if (index == 1) {
		/*
		 * Window picking without the module: feed slurp every
		 * window's box on stdin, which makes it snap to whole
		 * windows and return the one clicked.  gowl knows where
		 * the windows are, so the fallback can pick a window
		 * rather than settling for the focused one -- which is
		 * the window you were NOT pointing at.
		 */
		const BarEnv *env = bar_env();
		g_autoptr(GString) boxes = g_string_new(NULL);
		GList *clients, *l;

		if (!bar_have_command("slurp")) {
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
				"Cannot pick a window",
				"slurp is not installed.");
			return;
		}

		clients = (env != NULL && env->compositor != NULL)
			? gowl_compositor_get_clients(
				GOWL_COMPOSITOR(env->compositor))
			: NULL;
		for (l = clients; l != NULL; l = l->next) {
			GowlClient  *c = GOWL_CLIENT(l->data);
			GowlMonitor *m = gowl_client_get_monitor(c);
			gint x, y, w, h;

			/* Only what is actually on screen.  Offering a box
			   for a window on another tag would let you "pick"
			   something you cannot see, and grim would then
			   photograph whatever is in that rectangle now. */
			if (m == NULL)
				continue;
			if ((gowl_client_get_tags(c)
			     & gowl_monitor_get_tags(m)) == 0)
				continue;

			gowl_client_get_geometry(c, &x, &y, &w, &h);
			if (w > 0 && h > 0)
				g_string_append_printf(boxes,
					"%d,%d %dx%d\n", x, y, w, h);
		}

		if (boxes->len == 0) {
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
				"Cannot pick a window",
				"There are no windows open.");
			return;
		}
		geom = g_strdup_printf("$(printf '%s' | slurp)", boxes->str);
	} else if (index == 2) {
		if (!bar_have_command("slurp")) {
			/* An empty -g is not an error to grim: it would
			   silently capture everything, which is not what
			   was asked for. */
			gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_NORMAL,
				"Cannot capture a selection",
				"slurp is not installed.");
			return;
		}
		geom = g_strdup("$(slurp)");
	}

	dir = shot_directory(plugin);

	/*
	 * wl-copy is allowed to be missing: the file is the deliverable
	 * and the clipboard is the convenience, so a session without
	 * wl-clipboard still gets its screenshot.
	 */
	if (geom != NULL)
		line = g_strdup_printf(
			"mkdir -p %s && f=%s/shot-$(date +%%F-%%H%%M%%S).png "
			"&& grim -g \"%s\" \"$f\" "
			"&& { command -v wl-copy >/dev/null 2>&1 "
			"&& wl-copy --type image/png < \"$f\"; true; }",
			dir, dir, geom);
	else
		line = g_strdup_printf(
			"mkdir -p %s && f=%s/shot-$(date +%%F-%%H%%M%%S).png "
			"&& grim \"$f\" "
			"&& { command -v wl-copy >/dev/null 2>&1 "
			"&& wl-copy --type image/png < \"$f\"; true; }",
			dir, dir);

	gowl_bar_plugin_spawn(plugin, line);
	gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
		"Screenshot saved", dir);
}

static const GowlBarPluginVTable screenshot_vtable = {
	sizeof(GowlBarPluginVTable),
	shot_create, shot_destroy,
	NULL, NULL, NULL,
	shot_interval, shot_poll, NULL,
	NULL, NULL,
	NULL, NULL,
	shot_panel, shot_action,
	NULL, NULL,
	NULL,
	NULL,
	NULL, NULL
};


/* ----------------------------------------------------------------
 * notifications
 *
 * How many are waiting, whether Do Not Disturb is on, and one click to
 * the backlog.
 *
 * The daemon is cmacs-side elisp, and the widget does NOT ask it
 * anything: every poll, panel and click here runs on the compositor
 * thread, and a round trip into the Lisp VM from there is a deadlock
 * waiting for a quiet afternoon.  So the daemon PUSHES -- it sets this
 * widget's settings through gowl-bar-configure whenever the count or
 * the mode changes, and the widget only ever renders what it was last
 * told.  A daemon that is not running simply never pushes, and the
 * widget reads zero.
 * ---------------------------------------------------------------- */

static gint
notif_count(GowlBarPlugin *plugin)
{
	const gchar *v = gowl_bar_plugin_get_setting(plugin, "count");

	return (v != NULL) ? (gint)g_ascii_strtoll(v, NULL, 10) : 0;
}

static gboolean
notif_dnd(GowlBarPlugin *plugin)
{
	const gchar *v = gowl_bar_plugin_get_setting(plugin, "dnd");

	return (v != NULL
	        && (g_strcmp0(v, "1") == 0 || g_strcmp0(v, "true") == 0
	            || g_strcmp0(v, "yes") == 0));
}

/* A command setting, or its default.  Every action is overridable for
   the same reason the recorder's are: a different daemon can be dropped
   in without touching this. */
static const gchar *
notif_command(GowlBarPlugin *plugin, const gchar *key, const gchar *fallback)
{
	const gchar *v = gowl_bar_plugin_get_setting(plugin, key);

	return (v != NULL && *v != '\0') ? v : fallback;
}

static void
notif_poll(GowlBarPlugin *plugin, gpointer data)
{
	gint     count = notif_count(plugin);
	gboolean dnd = notif_dnd(plugin);
	gchar    buf[32];

	(void)data;

	if (dnd) {
		/* Bell with a slash (U+F1F6): the mode reads from the shape
		   as well as the colour, which matters at a glance. */
		gowl_bar_plugin_set_icon(plugin, "\xef\x87\xb6");
		gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_MUTED);
		if (count > 0) {
			g_snprintf(buf, sizeof(buf), "%d", count);
			gowl_bar_plugin_set_label(plugin, buf);
		} else {
			gowl_bar_plugin_set_label(plugin, NULL);
		}
		gowl_bar_plugin_set_tooltip(plugin, "Do not disturb");
		return;
	}

	gowl_bar_plugin_set_icon(plugin, "\xef\x83\xb3");   /* bell */

	if (count <= 0) {
		gowl_bar_plugin_set_label(plugin, NULL);
		gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_MUTED);
		gowl_bar_plugin_set_tooltip(plugin, "No new notifications");
		return;
	}

	g_snprintf(buf, sizeof(buf), "%d", count);
	gowl_bar_plugin_set_label(plugin, buf);
	gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_YELLOW);
	gowl_bar_plugin_set_tooltip(plugin,
		notif_command(plugin, "last", "Unread notifications"));
}

static gint
notif_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	/*
	 * The state is pushed, not polled, so this only has to be often
	 * enough that a push lands promptly -- the settings are already
	 * in memory when it runs.
	 */
	return 1;
}

static GowlBarPanel *
notif_panel(GowlBarPlugin *plugin, gpointer data)
{
	GowlBarPanel     *panel;
	GowlBarPanelItem *item;
	const gchar      *last;
	gint              count = notif_count(plugin);
	gchar             sub[64];

	(void)data;

	panel = gowl_bar_panel_new();
	gowl_bar_panel_set_width(panel, 380);

	if (count > 0)
		g_snprintf(sub, sizeof(sub), "%d waiting", count);
	else
		g_snprintf(sub, sizeof(sub), "Nothing waiting");

	gowl_bar_panel_add_hero(panel, "\xef\x83\xb3", "Notifications", sub);
	gowl_bar_panel_add_separator(panel);
	gowl_bar_panel_add_toggle(panel, "dnd", "Do not disturb",
	                          notif_dnd(plugin));

	last = gowl_bar_plugin_get_setting(plugin, "last");
	if (last != NULL && *last != '\0') {
		gowl_bar_panel_add_separator(panel);
		gowl_bar_panel_add_field(panel, "Last", last);
	}

	gowl_bar_panel_add_separator(panel);
	item = gowl_bar_panel_add_buttons(panel, "act");
	gowl_bar_panel_add_button(item, "History", FALSE);
	gowl_bar_panel_add_button(item, "Clear", FALSE);

	return panel;
}

static void
notif_action(GowlBarPlugin *plugin, gpointer data, const gchar *item_id,
             gint index, gdouble value, guint button)
{
	(void)data;
	(void)value;
	(void)button;

	if (g_strcmp0(item_id, "dnd") == 0) {
		/*
		 * Move the switch now and let the daemon's push correct it.
		 *
		 * The command is asynchronous -- it spawns emacsctl, which
		 * talks to the daemon, which pushes the new state back --
		 * so waiting for the truth means the toggle sits under the
		 * finger doing nothing for as long as that round trip
		 * takes.  It looked like the button did not work, and only
		 * appeared to catch up when some LATER action rebuilt the
		 * panel.
		 */
		gowl_bar_plugin_set_setting(plugin, "dnd",
		                            notif_dnd(plugin) ? "0" : "1");
		gowl_bar_plugin_spawn(plugin,
			notif_command(plugin, "command-dnd",
				"emacsctl eval '(cmacs-notify-bar-toggle-dnd)'"));
		gowl_bar_plugin_request_panel_refresh(plugin);
		return;
	}

	if (g_strcmp0(item_id, "act") != 0)
		return;

	if (index == 1) {
		gowl_bar_plugin_set_setting(plugin, "count", "0");
		gowl_bar_plugin_spawn(plugin,
			notif_command(plugin, "command-clear",
				"emacsctl eval '(cmacs-notify-bar-clear)'"));
		gowl_bar_plugin_request_panel_refresh(plugin);
		return;
	}

	gowl_bar_plugin_spawn(plugin,
		notif_command(plugin, "command-open",
			"emacsctl eval '(cmacs-notify-bar-show-history)'"));
}

static const GowlBarPluginVTable notifications_vtable = {
	sizeof(GowlBarPluginVTable),
	NULL, NULL,
	NULL, NULL, NULL,
	notif_interval, notif_poll, NULL,
	NULL, NULL,
	NULL, NULL,
	notif_panel, notif_action,
	NULL, NULL,
	NULL,
	NULL,
	NULL, NULL
};


/* ----------------------------------------------------------------
 * clipboard
 *
 * The history the `clipboard' module keeps, as a list you can pick
 * from, yank with `y' and delete with `x'.
 *
 * The store is read straight off disk rather than through the module's
 * IPC, because reading it is a file read and IPC would have to happen
 * on the compositor thread.  The path is derived the same way the
 * module derives it -- the one duplicated fact here, and the reason
 * both spell it out rather than one asking the other.
 * ---------------------------------------------------------------- */

#define CLIPW_MAX_ROWS (14)

typedef struct {
	gchar    *id;                 /* the store's id, as text */
	gchar    *preview;
	gboolean  is_image;
} ClipwEntry;

typedef struct {
	GPtrArray *entries;           /* element-type ClipwEntry, newest first */
	/*
	 * Guards @entries.  It is written by the async poll on a worker
	 * and read by the sync poll, the panel builder and the key
	 * handler on the dispatch thread, and the host serialises none of
	 * that -- its async_inflight flag only stops a poll overlapping
	 * itself.  Rebuilding this array frees every ClipwEntry, so
	 * without the lock the panel can be walking strings that have
	 * just been freed.
	 */
	GMutex     lock;
	/*
	 * Panel item index -> entry index, filled while the panel is
	 * built.  A panel has a hero, a separator and a section before its
	 * first row, so the focused item index is not the row number and
	 * guessing the offset would break the first time the panel grows a
	 * line.
	 */
	GArray    *row_map;
} ClipwData;

static void
clipw_entry_free(gpointer data)
{
	ClipwEntry *e = data;

	g_free(e->id);
	g_free(e->preview);
	g_free(e);
}

static gpointer
clipw_create(GowlBarPlugin *plugin)
{
	ClipwData *cd = g_new0(ClipwData, 1);

	(void)plugin;
	cd->entries = g_ptr_array_new_with_free_func(clipw_entry_free);
	cd->row_map = g_array_new(FALSE, FALSE, sizeof(gint));
	g_mutex_init(&cd->lock);
	return cd;
}

static void
clipw_destroy(GowlBarPlugin *plugin, gpointer data)
{
	ClipwData *cd = data;

	(void)plugin;
	if (cd == NULL)
		return;
	g_ptr_array_unref(cd->entries);
	g_array_unref(cd->row_map);
	g_mutex_clear(&cd->lock);
	g_free(cd);
}

static gchar *
clipw_index_path(void)
{
	return g_build_filename(g_get_user_state_dir(), "gowl", "clipboard",
	                        "index", NULL);
}

/* Replace the visible list with a freshly built one.  The old array is
   dropped only while the lock is held, so nothing can be reading it. */
static void
clipw_swap(ClipwData *cd, GPtrArray **fresh)
{
	g_mutex_lock(&cd->lock);
	g_ptr_array_unref(cd->entries);
	cd->entries = g_steal_pointer(fresh);
	g_mutex_unlock(&cd->lock);
}

/* Reading the index is a file read, so it belongs on the worker. */
static void
clipw_poll_async(GowlBarPlugin *plugin, gpointer data)
{
	ClipwData        *cd = data;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_auto(GStrv)     lines = NULL;
	g_autoptr(GPtrArray) fresh = NULL;
	gint              i;

	if (cd == NULL)
		return;

	path = clipw_index_path();
	fresh = g_ptr_array_new_with_free_func(clipw_entry_free);

	if (!g_file_get_contents(path, &body, NULL, NULL)) {
		clipw_swap(cd, &fresh);
		return;
	}

	lines = g_strsplit(body, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_auto(GStrv) f = NULL;
		ClipwEntry   *e;

		if (*lines[i] == '\0')
			continue;
		/* id \t mime \t bytes \t preview */
		f = g_strsplit(lines[i], "\t", 4);
		if (f[0] == NULL || f[3] == NULL)
			continue;

		e = g_new0(ClipwEntry, 1);
		e->id = g_strdup(f[0]);
		e->preview = g_strdup(f[3]);
		e->is_image = (f[1] != NULL
		               && g_str_has_prefix(f[1], "image/"));
		g_ptr_array_add(fresh, e);
	}
	clipw_swap(cd, &fresh);
}

static void
clipw_poll(GowlBarPlugin *plugin, gpointer data)
{
	ClipwData *cd = data;
	guint      n = 0;
	gchar      buf[32];

	if (cd != NULL) {
		g_mutex_lock(&cd->lock);
		n = cd->entries->len;
		g_mutex_unlock(&cd->lock);
	}

	gowl_bar_plugin_set_icon(plugin, "\xef\x83\x8a");     /* clipboard */

	if (n == 0) {
		gowl_bar_plugin_set_label(plugin, NULL);
		gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_MUTED);
		gowl_bar_plugin_set_tooltip(plugin, "Clipboard history (empty)");
		return;
	}

	g_snprintf(buf, sizeof(buf), "%u", n);
	gowl_bar_plugin_set_label(plugin, buf);
	gowl_bar_plugin_set_color(plugin, GOWL_BAR_COLOR_TEXT);
	gowl_bar_plugin_set_tooltip(plugin,
		"Clipboard history -- j/k to move, y to copy, x to delete");
}

static gint
clipw_interval(GowlBarPlugin *plugin, gpointer data)
{
	(void)plugin;
	(void)data;
	return 2;
}

/* Run one of the clipboard module's commands.  In-process: the module
   is loaded in this compositor, so this is a call, not a subprocess. */
static void
clipw_command(const gchar *fmt, ...)
{
	const BarEnv     *env = bar_env();
	g_autofree gchar *line = NULL;
	g_autofree gchar *reply = NULL;
	va_list           ap;

	if (env == NULL || env->compositor == NULL)
		return;

	va_start(ap, fmt);
	line = g_strdup_vprintf(fmt, ap);
	va_end(ap);

	reply = gowl_compositor_run_command(GOWL_COMPOSITOR(env->compositor),
	                                   line);
}

static GowlBarPanel *
clipw_panel(GowlBarPlugin *plugin, gpointer data)
{
	ClipwData        *cd = data;
	GowlBarPanel     *panel;
	GowlBarPanelItem *item;
	guint             i, shown;
	gint              item_index = 0;

	panel = gowl_bar_panel_new();
	gowl_bar_panel_set_width(panel, 460);

	if (cd != NULL)
		g_array_set_size(cd->row_map, 0);

	gowl_bar_panel_add_hero(panel, "\xef\x83\x8a", "Clipboard",
		"y copy   x delete   j/k move");
	item_index++;
	gowl_bar_panel_add_separator(panel);
	item_index++;

	if (cd == NULL) {
		gowl_bar_panel_add_field(panel, "History", "Empty");
		return panel;
	}

	/* Held across the whole build: every preview string below belongs
	   to the array, and the worker may replace it at any moment. */
	g_mutex_lock(&cd->lock);
	if (cd->entries->len == 0) {
		g_mutex_unlock(&cd->lock);
		gowl_bar_panel_add_field(panel, "History", "Empty");
		return panel;
	}

	shown = MIN(cd->entries->len, (guint)CLIPW_MAX_ROWS);
	for (i = 0; i < shown; i++) {
		ClipwEntry       *e = g_ptr_array_index(cd->entries, i);
		g_autofree gchar *row_id = NULL;
		gint              entry_index = (gint)i;

		row_id = g_strdup_printf("clip:%s", e->id);
		item = gowl_bar_panel_add_row(panel, row_id,
			e->is_image ? "\xef\x87\x85" : "\xef\x83\x9c",
			e->preview, NULL);
		(void)item;

		/* Remember which entry this panel item is, so a key with a
		   focused item can act on the right one. */
		if (cd != NULL) {
			while ((gint)cd->row_map->len < item_index) {
				gint none = -1;

				g_array_append_val(cd->row_map, none);
			}
			g_array_append_val(cd->row_map, entry_index);
		}
		item_index++;
	}

	g_mutex_unlock(&cd->lock);

	gowl_bar_panel_add_separator(panel);
	item = gowl_bar_panel_add_buttons(panel, "act");
	gowl_bar_panel_add_button(item, "Clear all", FALSE);

	return panel;
}

/* The entry a focused panel item stands for, or NULL. */
static ClipwEntry *
clipw_entry_for_item(ClipwData *cd, gint item_index)
{
	gint entry_index;

	if (cd == NULL || item_index < 0
	    || item_index >= (gint)cd->row_map->len)
		return NULL;
	entry_index = g_array_index(cd->row_map, gint, item_index);
	if (entry_index < 0 || entry_index >= (gint)cd->entries->len)
		return NULL;
	return g_ptr_array_index(cd->entries, entry_index);
}

static void
clipw_action(GowlBarPlugin *plugin, gpointer data, const gchar *item_id,
             gint index, gdouble value, guint button)
{
	(void)data;
	(void)index;
	(void)value;
	(void)button;

	if (item_id == NULL)
		return;

	if (g_strcmp0(item_id, "act") == 0) {
		clipw_command("clipboard-clear");
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
			"Clipboard history cleared", NULL);
		gowl_bar_plugin_request_panel_refresh(plugin);
		return;
	}

	if (g_str_has_prefix(item_id, "clip:")) {
		clipw_command("clipboard-copy %s", item_id + 5);
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
			"Copied", NULL);
	}
}

/*
 * The keys that make this a picker rather than a list.
 *
 * j/k, Escape and Return are the host's, because they mean the same
 * thing in every panel.  These two do not: `x' in a Wi-Fi list would
 * be alarming.
 */
static gboolean
clipw_panel_key(GowlBarPlugin *plugin, gpointer data, guint keysym,
                guint modifiers, gint focused_item)
{
	ClipwData  *cd = data;
	ClipwEntry *e;

	(void)modifiers;

	if (cd == NULL)
		return FALSE;

	/* Copy what is needed out from under the lock: the commands below
	   can run for a while, and the worker must not be blocked on this
	   for the length of a file read. */
	g_mutex_lock(&cd->lock);
	e = clipw_entry_for_item(cd, focused_item);
	if (e == NULL) {
		g_mutex_unlock(&cd->lock);
		return FALSE;
	}

	switch (keysym) {
	case XKB_KEY_y: {
		g_autofree gchar *id = g_strdup(e->id);
		g_autofree gchar *preview = g_strdup(e->preview);

		g_mutex_unlock(&cd->lock);
		clipw_command("clipboard-copy %s", id);
		gowl_bar_plugin_notify(plugin, GOWL_BAR_TOAST_LOW,
			"Copied", preview);
		return TRUE;
	}
	case XKB_KEY_x:
	case XKB_KEY_Delete:
	case XKB_KEY_BackSpace: {
		g_autofree gchar *id = g_strdup(e->id);

		/* Drop it locally too, so the panel redraws without it
		   rather than waiting for the next poll to notice. */
		g_ptr_array_remove(cd->entries, e);
		g_mutex_unlock(&cd->lock);

		clipw_command("clipboard-delete %s", id);
		gowl_bar_plugin_request_panel_refresh(plugin);
		return TRUE;
	}
	default:
		break;
	}
	g_mutex_unlock(&cd->lock);
	return FALSE;
}

static const GowlBarPluginVTable clipboard_vtable = {
	sizeof(GowlBarPluginVTable),
	clipw_create, clipw_destroy,
	NULL, NULL, NULL,
	clipw_interval, clipw_poll, clipw_poll_async,
	NULL, NULL,
	NULL, NULL,
	clipw_panel, clipw_action,
	NULL, NULL,
	clipw_panel_key,
	NULL,
	NULL, NULL
};


/* ----------------------------------------------------------------
 * Registration
 * ---------------------------------------------------------------- */

/**
 * bar_register_desktop_plugins:
 * @registry: the registry to populate
 */
void
bar_register_desktop_plugins(GowlBarRegistry *registry)
{
	gowl_bar_registry_register_vtable(registry, "audio", "Audio",
		"Output and input volume, with a device panel",
		&audio_vtable);
	gowl_bar_registry_register_vtable(registry, "media", "Media",
		"What is playing, with transport controls", &media_vtable);
	gowl_bar_registry_register_vtable(registry, "podman", "Containers",
		"Running containers, with start and stop", &podman_vtable);
	gowl_bar_registry_register_vtable(registry, "weather", "Weather",
		"Current conditions and a three-day outlook",
		&weather_vtable);
	gowl_bar_registry_register_vtable(registry, "git", "Git branch",
		"The focused window's repository", &git_vtable);
	gowl_bar_registry_register_vtable(registry, "keymap", "Keyboard layout",
		"The active keyboard layout", &keymap_vtable);
	gowl_bar_registry_register_vtable(registry, "confine", "Pointer confined",
		"Shown while the pointer is held in a window", &confine_vtable);
	gowl_bar_registry_register_vtable(registry, "display", "Display",
		"Brightness and output settings", &display_vtable);

	gowl_bar_registry_register_alias(registry, "volume", "audio");
	gowl_bar_registry_register_alias(registry, "vol", "audio");
	gowl_bar_registry_register_alias(registry, "pod", "podman");
	gowl_bar_registry_register_vtable(registry, "recorder",
		"Screen recorder",
		"Record the screen, a window or a region", &recorder_vtable);

	gowl_bar_registry_register_vtable(registry, "clipboard",
		"Clipboard history",
		"Recent clipboard entries; y copies, x deletes",
		&clipboard_vtable);
	gowl_bar_registry_register_alias(registry, "clip", "clipboard");

	gowl_bar_registry_register_vtable(registry, "notifications",
		"Notifications",
		"Unread count, do-not-disturb, and the backlog",
		&notifications_vtable);
	gowl_bar_registry_register_alias(registry, "notify", "notifications");
	gowl_bar_registry_register_alias(registry, "notification",
	                                 "notifications");

	gowl_bar_registry_register_vtable(registry, "screenshot",
		"Screenshot",
		"Capture the screen, a window or a selection",
		&screenshot_vtable);

	gowl_bar_registry_register_alias(registry, "brightness", "display");
	gowl_bar_registry_register_alias(registry, "record", "recorder");
	gowl_bar_registry_register_alias(registry, "shot", "screenshot");
	gowl_bar_registry_register_alias(registry, "screencap", "screenshot");
}
