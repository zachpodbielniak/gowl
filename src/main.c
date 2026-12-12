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

#include "gowl.h"
#include "config/gowl-keybind.h"
#include "core/gowl-layout-registry.h"
#include "ipc/gowl-ipc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>

/*
 * Global pointers exported for C config shared objects.
 * The user's config.c declares these as extern and accesses
 * them from gowl_config_init() at dlopen time.
 */
GowlCompositor *gowl_compositor = NULL;
GowlConfig     *gowl_config = NULL;

/**
 * GowlBuiltinModule:
 *
 * Static registry of known modules for --list-modules and
 * --modules CSV generation.  Each entry maps a module name
 * to its description and default YAML config snippet.
 */
typedef struct {
	const gchar *name;
	const gchar *description;
	const gchar *yaml_snippet;
	const gchar *c_snippet;
} GowlBuiltinModule;

static const GowlBuiltinModule builtin_modules[] = {
	{ "tile", "Master/stack layout", "  tile: { enabled: true }\n", " *   - tile: master/stack layout\n" },
	{ "monocle", "Full-area stacked layout", "  monocle: { enabled: true }\n", " *   - monocle: full-area layout\n" },
	{ "float", "Free window placement", "  float: { enabled: true }\n", " *   - float: free placement\n" },
	{ "scrolling", "Horizontal scrolling columns", "  scrolling: { enabled: true }\n", " *   - scrolling: horizontal columns\n" },

	{
		"animation",
		"Window pops, fades, layout motion, and settling jiggles",
		"  animation:\n"
		"    enabled: true\n",
		" *   - animation: optional window motion effects\n"
	},
	{
		"cube",
		"Turns the desktop as a solid when the tag changes",
		"  cube:\n"
		"    enabled: true\n",
		" *   - cube: rotate the desktop on a tag switch\n"
	},
	{
		"expo",
		"Shows every tag at once as a grid of live thumbnails",
		"  expo:\n"
		"    enabled: true\n",
		" *   - expo: all tags at once, as a grid\n"
	},
	{
		"switcher",
		"Alt-tab as a 3D strip of live window previews",
		"  switcher:\n"
		"    enabled: true\n",
		" *   - switcher: alt-tab with live previews\n"
	},
	{
		"magnifier",
		"Zooms the whole output around the pointer",
		"  magnifier:\n"
		"    enabled: true\n",
		" *   - magnifier: screen zoom on modifier+wheel\n"
	},
	{
		"menu",
		"One card listing everything the session can be told to do",
		"  menu:\n"
		"    enabled: true\n",
		" *   - menu: one list of what the session can do, on Super+space\n"
	},
	{
		"crt",
		"Puts the whole output through a cathode ray tube",
		"  crt:\n"
		"    enabled: true\n",
		" *   - crt: the whole screen on a curved, scanned tube\n"
	},
	{
		"blur",
		"Blurs the desktop behind translucent windows and adds shadows",
		"  blur:\n"
		"    enabled: true\n",
		" *   - blur: frosted glass and drop shadows\n"
	},
	{
		"liquidglass",
		"Refracts the wallpaper through translucent windows",
		"  liquidglass:\n"
		"    enabled: true\n",
		" *   - liquidglass: the wallpaper, refracted through the window\n"
	},
	{
		"liquidwater",
		"Shows the wallpaper through a moving water surface",
		"  liquidwater:\n"
		"    enabled: true\n",
		" *   - liquidwater: the wallpaper, through moving water\n"
	},
	{
		"liquidrain",
		"Shows the wallpaper through a rained-on window",
		"  liquidrain:\n"
		"    enabled: true\n",
		" *   - liquidrain: the wallpaper, through a rainy window\n"
	},
	{
		"snow",
		"Snow falling past the window, settling on it and melting off",
		"  snow:\n"
		"    enabled: true\n",
		" *   - snow: flakes that settle, melt into beads and run off\n"
	},
	{
		"leaves",
		"Autumn leaves falling past the window and collecting on it",
		"  leaves:\n"
		"    enabled: true\n",
		" *   - leaves: autumn, with a wind that takes them off again\n"
	},
	{
		"fizz",
		"Shows the wallpaper through a glass of something carbonated",
		"  fizz:\n"
		"    enabled: true\n",
		" *   - fizz: bubbles rising through a carbonated drink\n"
	},
	{
		"soapfilm",
		"Shows the wallpaper through an iridescent soap film",
		"  soapfilm:\n"
		"    enabled: true\n",
		" *   - soapfilm: thin-film interference, draining and popping\n"
	},
	{
		"embers",
		"Shows sparks rising from a fire below the window",
		"  embers:\n"
		"    enabled: true\n",
		" *   - embers: sparks cooling as they rise, through heat haze\n"
	},
	{
		"submerged",
		"Shows the wallpaper as though the window were under water",
		"  submerged:\n"
		"    enabled: true\n",
		" *   - submerged: absorption with depth, caustics and shafts\n"
	},
	{
		"dew",
		"Draws an orb web across the window, strung with dew",
		"  dew:\n"
		"    enabled: true\n",
		" *   - dew: an orb web, each drop a lens\n"
	},
	{
		"hints",
		"Labels every window with a key that focuses it",
		"  hints:\n"
		"    enabled: true\n",
		" *   - hints: a letter on every window, press it to focus\n"
	},
	{
		"autostart",
		"Spawn configured commands on compositor startup",
		"  autostart:\n"
		"    enabled: true\n"
		"    commands:\n"
		"      - \"gowlbar\"\n",
		" *   - autostart: spawn commands on startup\n"
	},
	{
		"centeredmaster",
		"Centered master tiling layout",
		"  centeredmaster:\n"
		"    enabled: true\n",
		" *   - centeredmaster: |M| layout\n"
	},
	{
		"fibonacci",
		"Fibonacci spiral tiling layout",
		"  fibonacci:\n"
		"    enabled: true\n",
		" *   - fibonacci: [@] layout\n"
	},
	{
		"ipc",
		"Handle IPC commands (ping, version, quit, reload)",
		"  ipc:\n"
		"    enabled: true\n",
		" *   - ipc: handle IPC commands\n"
	},
	{
		"movestack",
		"Move clients up/down in the tiling stack",
		"  movestack:\n"
		"    enabled: true\n",
		" *   - movestack: reorder clients in stack\n"
	},
	{
		"pertag",
		"Per-view mfact and nmaster, swapped on pre-arrange (the core keeps each view's layout)",
		"  pertag:\n"
		"    enabled: true\n",
		" *   - pertag: per-view mfact and nmaster\n"
	},
	{
		"floatdesk",
		"Floating desktop per workspace: title bars, minimize, snap, dock",
		"  floatdesk:\n"
		"    enabled: true\n"
		"    dock-position: bottom\n",
		" *   - floatdesk: floating desktop workspaces with a dock\n"
	},
	{
		"scratchpad",
		"A panel of windows that slides up from the bottom (Super+s)",
		"  scratchpad:\n"
		"    enabled: true\n"
		"    width-pct: 1.0\n"
		"    height-pct: 0.666667\n"
		"    gap: 0\n",
		" *   - scratchpad: slide-up panel of windows\n"
	},
	{
		"swallow",
		"Window swallowing: a program started from a terminal takes its place (opt-in)",
		"  swallow:\n"
		"    enabled: true\n"
		"    terminals:\n"
		"      - \"st-256color\"\n"
		"      - \"kitty\"\n"
		"      - \"foot\"\n",
		" *   - swallow: a terminal's program takes its place\n"
	},
	{
		"vanitygaps",
		"Configurable inner and outer gaps for tiling layouts",
		"  vanitygaps:\n"
		"    enabled: true\n"
		"    inner-h: 5\n"
		"    inner-v: 5\n"
		"    outer-h: 5\n"
		"    outer-v: 5\n",
		" *   - vanitygaps: configurable gaps\n"
	},
	{
		"copyhighlight",
		"Sync primary selection to clipboard on change",
		"  copyhighlight:\n"
		"    enabled: true\n",
		" *   - copyhighlight: primary selection to clipboard\n"
	},
	{
		"mcp",
		"MCP server for AI compositor control (requires MCP=1 build)",
		"  mcp:\n"
		"    enabled: true\n"
		"    transport-stdio: true\n"
		"    transport-http: false\n",
		" *   - mcp: AI compositor control via MCP protocol\n"
	},
	{ NULL, NULL, NULL, NULL }
};

/* Default YAML config content for --generate-yaml-config.
 *
 * NOTE: The config parser expects a FLAT mapping — all property keys
 * (border-width, log-level, keybinds, etc.) must be at the root level.
 * Nested sections like "compositor:" are NOT supported by the parser;
 * they are used here only as YAML comments for human organisation.
 * Key names MUST use hyphens (log-level, not log_level).
 */
static const gchar *default_yaml_config =
	"# Gowl Default Configuration\n"
	"# Search order: ./data/ > ~/.config/gowl/ > /etc/gowl/ > /usr/local/gowl/\n"
	"#\n"
	"# Generate this file with: gowl --generate-yaml-config > ~/.config/gowl/config.yaml\n"
	"\n"
	"# Compositor settings\n"
	"log-level: \"warning\"\n"
	"log-file: \"~/.config/gowl/gowl.log\"\n"
	"repeat-rate: 25\n"
	"repeat-delay: 600\n"
	"terminal: \"gst\"\n"
	"menu: \"wofi --show drun\"\n"
	"sloppyfocus: true\n"
	"\n"
	"# Windows that get NO effects: no backdrop, no shadow, no open or\n"
	"# close animation.  Added to a built-in list -- steam,\n"
	"# steamwebhelper, mutter-devkit -- which cannot be configured\n"
	"# away, so games and a nested GNOME session need nothing here.\n"
	"# Matched against a window's app_id and against the command name\n"
	"# of its process and every ancestor, so naming a launcher covers\n"
	"# what it launches.  GOWL_NO_FX=1 in a process's environment does\n"
	"# the same for that process and its children, with no config.\n"
	"no-fx-apps: \"\"\n"
	"\n"
	"# Palette -- one set of colours for the whole session.  Every colour\n"
	"# setting below may be a literal, a name from this palette, or\n"
	"# \"name/aa\" for the same colour at a different opacity.\n"
	"# Flavours: mocha, macchiato, frappe, latte, dwm.\n"
	"palette:\n"
	"  name: mocha\n"
	"\n"
	"# Appearance\n"
	"border-width: 2\n"
	"border-color-focus: accent\n"
	"border-color-unfocus: surface\n"
	"border-color-urgent: red\n"
	"\n"
	"# Layout\n"
	"mfact: 0.55\n"
	"nmaster: 1\n"
	"\n"
	"# Tags\n"
	"tag-count: 9\n"
	"\n"
	"# Motion.  Only POSITION is animated; see the manual for why.\n"
	"# Curves: linear, ease-out-quint, ease-in-out-cubic,\n"
	"#         almost-linear, quick.\n"
	"animations: true\n"
	"animation-duration: 150\n"
	"animation-duration-open: 190\n"
	"animation-duration-close: 120\n"
	"# ease-out-back and spring overshoot; the rest do not.\n"
	"animation-curve: \"ease-out-expo\"\n"
	"\n"
	"# Scrolling layout column width, as a fraction of usable width.\n"
	"scroll-column-width: 0.5\n"
	"\n"
	"# Keybinds\n"
	"keybinds:\n"
	"  # Launch applications\n"
	"  \"Super+Return\": { action: spawn, arg: \"gst\" }\n"
	"  \"Super+p\": { action: spawn, arg: \"wofi --show drun\" }\n"
	"  \"Super+Shift+p\": { action: spawn, arg: \"wofi --show run\" }\n"
	"\n"
	"  # Client management\n"
	"  \"Super+Shift+c\": { action: kill_client }\n"
	"  # The menu (modules/menu, not enabled here) -- Super+Shift+space\n"
	"  # with every program on $PATH too.  Fullscreen is Super+f.\n"
	"  \"Super+space\": { action: ipc_command, arg: \"menu\" }\n"
	"  \"Super+Shift+space\": { action: ipc_command, arg: \"menu-path\" }\n"
	"  \"Super+Shift+Return\": { action: zoom }\n"
	"\n"
	"  # Focus navigation\n"
	"  \"Super+j\": { action: focus_stack, arg: \"+1\" }\n"
	"  \"Super+k\": { action: focus_stack, arg: \"-1\" }\n"
	"\n"
	"  # Master area adjustment\n"
	"  \"Super+h\": { action: set_mfact, arg: \"-0.05\" }\n"
	"  \"Super+l\": { action: set_mfact, arg: \"+0.05\" }\n"
	"  \"Super+i\": { action: inc_nmaster, arg: \"+1\" }\n"
	"  \"Super+d\": { action: inc_nmaster, arg: \"-1\" }\n"
	"\n"
	"  # Both f keys are the WINDOW, not the layout.  Fullscreen and\n"
	"  # floating are what you reach for mid-task; changing the tag's\n"
	"  # layout by accident while looking for either is the more\n"
	"  # expensive mistake, and a tag that has quietly gone to the float\n"
	"  # layout looks like the tiling broke.\n"
	"  #\n"
	"  # Floating a window takes it out of the tiling and re-tiles what\n"
	"  # is left; unfloating puts it back into the current tag's layout.\n"
	"  \"Super+f\": { action: toggle_fullscreen }\n"
	"  \"Super+Shift+f\": { action: toggle_float }\n"
	"\n"
	"  # A floating window normally sits ON TOP of the tiling.  These\n"
	"  # push it behind instead, so the tiles underneath can be worked\n"
	"  # on without moving or closing it; the same key brings it back,\n"
	"  # and it keeps the keyboard while it is down.  The second key is\n"
	"  # every floating window on the screen at once.\n"
	"  \"Super+Alt+b\": { action: toggle_below }\n"
	"  \"Super+Ctrl+Alt+b\": { action: toggle_below_all }\n"
	"\n"
	"  # Keep the pointer inside the focused window -- a game that never\n"
	"  # locks it itself -- or let it go.  Super+Ctrl+Escape always lets\n"
	"  # go, whatever else has the keyboard.\n"
	"  \"Super+g\": { action: toggle_pointer_confine }\n"
	"\n"
	"  # Layout selection.  The float LAYOUT -- every window floating at\n"
	"  # once -- has no key here; it is reached by cycling, like the\n"
	"  # eight other layouts that never had one.\n"
	"  \"Super+t\": { action: set_layout, arg: \"tile\" }\n"
	"  \"Super+m\": { action: set_layout, arg: \"monocle\" }\n"
	"  \"Super+Tab\": { action: cycle_layout }\n"
	"  \"Super+v\": { action: set_split, arg: \"vsplit\" }\n"
	"  \"Super+Shift+v\": { action: set_split, arg: \"normal\" }\n"
	"\n"
	"  # What shows through a translucent window.  Fourteen of them:\n"
	"  # rain, storm, snow, leaves, fizz, submerged, embers, soap, dew,\n"
	"  # water, glass, bokeh, blur, nothing -- and `crt\', which is not a\n"
	"  # backdrop at all but the whole screen on a tube, last on the tour.\n"
	"  # Every backdrop module reads `window-backdrop', so this is\n"
	"  # instant and needs none of them loaded to be bound.\n"
	"  \"Super+Shift+apostrophe\": { action: cycle_backdrop, desc: \"Cycle the window backdrop\" }\n"
	"\n"
	"  # What a tag switch looks like: the cube, slide, fade, the sphere\n"
	"  # and the rest, then `random', round the loaded transition\n"
	"  # modules.  Super+: -- the level-0 name for that key is semicolon.\n"
	"  \"Super+Shift+semicolon\": { action: cycle_tag_transition, desc: \"Cycle the tag transition\" }\n"
	"\n"
	"  # The tube is the last stop of that same key.  There is a\n"
	"  # `toggle_crt' action for a key of its own, bound to nothing\n"
	"  # here: the pointer is not curved with the rest of the picture,\n"
	"  # so see `crt-curvature' before reaching for one.\n"
	"\n"
	"  # Put a letter on every visible window and focus the one you\n"
	"  # press -- tmux's `C-b q' for a compositor, and the fastest way\n"
	"  # to reach a window on a large or a multi-output desk.  Needs\n"
	"  # the `hints' module; harmless while it is not loaded.\n"
	"  \"Super+q\": { action: ipc_command, arg: \"hints\", desc: \"Label the windows\" }\n"
	"\n"
	"  # Locking.  A compositor bind, so it works whatever has the\n"
	"  # keyboard and whichever tag is in view.\n"
	"  \"Super+Shift+l\": { action: lock, desc: \"Lock the session\" }\n"
	"\n"
	"  # Scratchpad: a panel of windows that slides up from the bottom\n"
	"  \"Super+s\": { action: ipc_command, arg: \"scratchpad-toggle\" }\n"
	"  \"Super+Alt+s\": { action: ipc_command, arg: \"scratchpad-add\" }\n"
	"  \"Super+Ctrl+s\": { action: ipc_command, arg: \"scratchpad-remove\" }\n"
	"  \"Super+Ctrl+Shift+s\": { action: ipc_command, arg: \"scratchpad-remove\" }\n"
	"\n"
	"  # Multi-monitor\n"
	"  \"Super+comma\": { action: focus_monitor, arg: \"-1\" }\n"
	"  \"Super+period\": { action: focus_monitor, arg: \"+1\" }\n"
	"  \"Super+Shift+comma\": { action: move_to_monitor, arg: \"-1\" }\n"
	"  \"Super+Shift+period\": { action: move_to_monitor, arg: \"+1\" }\n"
	"\n"
	"  # View all tags / tag all\n"
	"  \"Super+0\": { action: tag_view, arg: \"0\" }\n"
	"  \"Super+Shift+0\": { action: tag_set, arg: \"0\" }\n"
	"\n"
	"  # Tag switching (Super+1 through Super+9)\n"
	"  \"Super+1\": { action: tag_view, arg: \"1\" }\n"
	"  \"Super+2\": { action: tag_view, arg: \"2\" }\n"
	"  \"Super+3\": { action: tag_view, arg: \"4\" }\n"
	"  \"Super+4\": { action: tag_view, arg: \"8\" }\n"
	"  \"Super+5\": { action: tag_view, arg: \"16\" }\n"
	"  \"Super+6\": { action: tag_view, arg: \"32\" }\n"
	"  \"Super+7\": { action: tag_view, arg: \"64\" }\n"
	"  \"Super+8\": { action: tag_view, arg: \"128\" }\n"
	"  \"Super+9\": { action: tag_view, arg: \"256\" }\n"
	"\n"
	"  # Tag assignment (Super+Shift+1 through Super+Shift+9)\n"
	"  \"Super+Shift+1\": { action: tag_set, arg: \"1\" }\n"
	"  \"Super+Shift+2\": { action: tag_set, arg: \"2\" }\n"
	"  \"Super+Shift+3\": { action: tag_set, arg: \"4\" }\n"
	"  \"Super+Shift+4\": { action: tag_set, arg: \"8\" }\n"
	"  \"Super+Shift+5\": { action: tag_set, arg: \"16\" }\n"
	"  \"Super+Shift+6\": { action: tag_set, arg: \"32\" }\n"
	"  \"Super+Shift+7\": { action: tag_set, arg: \"64\" }\n"
	"  \"Super+Shift+8\": { action: tag_set, arg: \"128\" }\n"
	"  \"Super+Shift+9\": { action: tag_set, arg: \"256\" }\n"
	"\n"
	"  # Session\n"
	"  \"Super+Shift+q\": { action: quit, desc: \"Quit gowl\" }\n"
	"  \"Super+Shift+r\": { action: reload_config, desc: \"Reload config\" }\n"
	"\n"
	"  # Media, volume and brightness keys.  These take no modifier;\n"
	"  # dispatch matches a cleaned modifier mask, so zero is fine.\n"
	"  # wpctl comes with wireplumber; brightnessctl and playerctl are\n"
	"  # separate packages and these binds are inert without them.\n"
	"  \"XF86AudioRaiseVolume\":\n"
	"    { action: spawn, desc: \"Volume up\",\n"
	"      arg: \"wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ 5%+\" }\n"
	"  \"XF86AudioLowerVolume\":\n"
	"    { action: spawn, desc: \"Volume down\",\n"
	"      arg: \"wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%-\" }\n"
	"  \"XF86AudioMute\":\n"
	"    { action: spawn, desc: \"Mute output\",\n"
	"      arg: \"wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle\" }\n"
	"  \"XF86AudioMicMute\":\n"
	"    { action: spawn, desc: \"Mute microphone\",\n"
	"      arg: \"wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle\" }\n"
	"  \"XF86MonBrightnessUp\":\n"
	"    { action: spawn, desc: \"Brightness up\",\n"
	"      arg: \"brightnessctl set 5%+\" }\n"
	"  \"XF86MonBrightnessDown\":\n"
	"    { action: spawn, desc: \"Brightness down\",\n"
	"      arg: \"brightnessctl set 5%-\" }\n"
	"  \"XF86AudioPlay\":\n"
	"    { action: spawn, desc: \"Play / pause\", arg: \"playerctl play-pause\" }\n"
	"  \"XF86AudioNext\":\n"
	"    { action: spawn, desc: \"Next track\", arg: \"playerctl next\" }\n"
	"  \"XF86AudioPrev\":\n"
	"    { action: spawn, desc: \"Previous track\", arg: \"playerctl previous\" }\n"
	"\n"
	"rules: []\n"
	"\n"
	"autostart: []\n"
	"\n"
	"monitors: {}\n"
	"\n"
	"modules:\n"
	"  tile: { enabled: true }\n"
	"  monocle: { enabled: true }\n"
	"  float: { enabled: true }\n"
	"  animation:\n"
	"    enabled: false\n"
	"  vanitygaps:\n"
	"    enabled: false\n"
	"  pertag:\n"
	"    enabled: false\n"
	"  autostart:\n"
	"    enabled: true\n";

/* ── Module discovery ────────────────────────────────────────────── */

/**
 * gowl_module_search_dirs:
 *
 * The module search path, highest priority first.
 *
 * ONE definition, used by the startup loader AND by --list-modules.
 * They used to be different things: the loader walked the filesystem
 * while the listing printed a hand-written table in this file, and the
 * table drifted.  By the time anybody noticed it was missing six of the
 * twelve layouts and a third of everything else, which made it look as
 * though those layouts were not modules at all.  A list of what is
 * installed has to be produced by looking at what is installed.
 *
 * Returns: (transfer full) (array zero-terminated=1): the directories
 *   that exist, in the order a module is looked for.
 */
static gchar **
gowl_module_search_dirs(void)
{
	GPtrArray        *dirs = g_ptr_array_new();
	g_autofree gchar *exe_path = NULL;

	/* Next to the running binary: a development tree, and it wins, so a
	 * build in place shadows an installed copy. */
	exe_path = g_file_read_link("/proc/self/exe", NULL);
	if (exe_path != NULL) {
		g_autofree gchar *bin_dir = g_path_get_dirname(exe_path);
		gchar *dev = g_build_filename(bin_dir, "modules", NULL);

		if (g_file_test(dev, G_FILE_TEST_IS_DIR))
			g_ptr_array_add(dirs, dev);
		else
			g_free(dev);
	}

	if (g_file_test(GOWL_MODULEDIR, G_FILE_TEST_IS_DIR))
		g_ptr_array_add(dirs, g_strdup(GOWL_MODULEDIR));

	g_ptr_array_add(dirs, NULL);
	return (gchar **)g_ptr_array_free(dirs, FALSE);
}

/**
 * gowl_module_path_for:
 * @name: a module name, as the config spells it
 *
 * Where @name would be loaded from, without loading it.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL when no
 *   directory on the search path has it.
 */
static gchar *
gowl_module_path_for(const gchar *name)
{
	g_auto(GStrv) dirs = gowl_module_search_dirs();
	gint i;

	if (name == NULL || *name == '\0')
		return NULL;

	for (i = 0; dirs != NULL && dirs[i] != NULL; i++) {
		g_autofree gchar *so = g_strdup_printf("%s.so", name);
		gchar *path = g_build_filename(dirs[i], so, NULL);

		if (g_file_test(path, G_FILE_TEST_EXISTS))
			return path;
		g_free(path);
	}
	return NULL;
}

/**
 * GowlFoundModule:
 * @name: the name the config and --modules use, from the file name
 * @path: the copy that would actually be loaded
 * @shadowed: (element-type utf8): lower-priority copies, in order
 * @description: what the module says about itself, or %NULL
 * @error: why it could not be loaded, or %NULL
 *
 * One module as found on disk.  @shadowed is the point of
 * --list-modules-ex: two copies of a module on the path is not an error
 * and not visible any other way, and it is exactly what makes a fix
 * appear not to have taken effect.
 */
typedef struct {
	gchar     *name;
	gchar     *path;
	GPtrArray *shadowed;
	gchar     *description;
	gchar     *error;
} GowlFoundModule;

static void
found_module_free(gpointer data)
{
	GowlFoundModule *m = data;

	g_free(m->name);
	g_free(m->path);
	g_free(m->description);
	g_free(m->error);
	g_clear_pointer(&m->shadowed, g_ptr_array_unref);
	g_free(m);
}

static gint
found_module_cmp(gconstpointer a, gconstpointer b)
{
	const GowlFoundModule *ma = *(GowlFoundModule * const *)a;
	const GowlFoundModule *mb = *(GowlFoundModule * const *)b;

	return g_strcmp0(ma->name, mb->name);
}

/**
 * gowl_scan_modules:
 *
 * Every module on the search path, sorted by name.
 *
 * A module is named by its file: `blur.so' is `blur', which is what the
 * config's `modules:' mapping and --modules take.  The first directory
 * that has a given name wins and the rest are recorded as shadowed
 * rather than dropped.
 *
 * Each winner is loaded far enough to ask it what it is -- loaded, not
 * activated, exactly as the compositor does at startup before it
 * activates anything -- so the descriptions cannot drift from the
 * modules.  One that will not load is still listed, with the reason.
 *
 * Returns: (transfer full) (element-type GowlFoundModule)
 */
static GPtrArray *
gowl_scan_modules(void)
{
	g_auto(GStrv)  dirs = gowl_module_search_dirs();
	GPtrArray     *found;
	GHashTable    *by_name;
	gint           i;

	found = g_ptr_array_new_with_free_func(found_module_free);
	by_name = g_hash_table_new(g_str_hash, g_str_equal);

	for (i = 0; dirs != NULL && dirs[i] != NULL; i++) {
		GDir        *dir;
		const gchar *entry;

		dir = g_dir_open(dirs[i], 0, NULL);
		if (dir == NULL)
			continue;

		while ((entry = g_dir_read_name(dir)) != NULL) {
			GowlFoundModule *m;
			g_autofree gchar *name = NULL;
			gchar *path;

			if (!g_str_has_suffix(entry, ".so"))
				continue;
			name = g_strndup(entry, strlen(entry) - 3);
			path = g_build_filename(dirs[i], entry, NULL);

			m = g_hash_table_lookup(by_name, name);
			if (m != NULL) {
				/* A copy further down the path: it will never be
				 * loaded, and saying so is the whole point of -ex. */
				g_ptr_array_add(m->shadowed, path);
				continue;
			}

			m = g_new0(GowlFoundModule, 1);
			m->name = g_strdup(name);
			m->path = path;
			m->shadowed = g_ptr_array_new_with_free_func(g_free);
			g_ptr_array_add(found, m);
			g_hash_table_insert(by_name, m->name, m);
		}
		g_dir_close(dir);
	}
	g_hash_table_destroy(by_name);

	/* Ask each one what it is. */
	for (i = 0; i < (gint)found->len; i++) {
		GowlFoundModule   *m = g_ptr_array_index(found, i);
		GowlModuleManager *mgr;
		GError            *err = NULL;

		mgr = gowl_module_manager_new();
		if (gowl_module_manager_load_module(mgr, m->path, &err)) {
			/* GowlModuleInfo, NOT GowlModule: the manager hands out
			 * descriptions, not the instances. */
			GList *infos = gowl_module_manager_get_modules(mgr);

			if (infos != NULL) {
				const gchar *d;

				d = gowl_module_info_get_description(
					(const GowlModuleInfo *)infos->data);
				m->description = g_strdup(d != NULL ? d : "");
			}
			g_list_free_full(infos, (GDestroyNotify)gowl_module_info_free);
		} else {
			m->error = g_strdup(err != NULL ? err->message : "load failed");
			g_clear_error(&err);
		}
		/* One manager per module: a module that aborts on load takes
		 * only itself down, and nothing here is ever activated. */
		g_object_unref(mgr);
	}

	g_ptr_array_sort(found, found_module_cmp);
	return found;
}

/**
 * find_builtin_module:
 * @name: module name to look up
 *
 * Searches the builtin_modules registry for a module by name.
 *
 * Returns: pointer to the entry, or %NULL if not found
 */
static const GowlBuiltinModule *
find_builtin_module(const gchar *name)
{
	gint i;

	for (i = 0; builtin_modules[i].name != NULL; i++) {
		if (strcmp(builtin_modules[i].name, name) == 0)
			return &builtin_modules[i];
	}

	/*
	 * Not every module needs an entry here.  The table exists for the
	 * few whose config is more than an on switch -- autostart's command
	 * list, the cube's angles -- and a module that has nothing to say
	 * beyond `enabled: true' should not have to be listed to be usable
	 * with --modules.  That expectation is what let the table drift out
	 * of step with modules/ in the first place.
	 */
	return NULL;
}

/**
 * parse_modules_csv:
 * @csv: comma-separated module names (e.g. "vanitygaps,autostart")
 * @out_count: (out): number of parsed names
 *
 * Splits a CSV string into an array of trimmed module names.
 * Caller must free the returned array with g_strfreev().
 *
 * Returns: %NULL-terminated array of module name strings
 */
static gchar **
parse_modules_csv(const gchar *csv, gint *out_count)
{
	gchar **parts;
	gint i;
	gint count;

	parts = g_strsplit(csv, ",", -1);
	count = 0;

	/* Trim whitespace from each entry */
	for (i = 0; parts[i] != NULL; i++) {
		g_strstrip(parts[i]);
		if (parts[i][0] != '\0')
			count++;
	}

	if (out_count != NULL)
		*out_count = count;

	return parts;
}

/**
 * generate_yaml_with_modules:
 * @modules_csv: comma-separated module names
 *
 * Prints the default YAML config with the modules section
 * replaced by entries for the specified modules (all enabled).
 */
static void
generate_yaml_with_modules(const gchar *modules_csv)
{
	g_autofree gchar *base = NULL;
	gchar **mod_names;
	gint count;
	gchar *modules_pos;
	gint i;

	mod_names = parse_modules_csv(modules_csv, &count);

	/* Print the base config up to the modules: section */
	base = g_strdup(default_yaml_config);
	modules_pos = strstr(base, "modules:\n");
	if (modules_pos != NULL)
		*modules_pos = '\0';

	g_print("%s", base);
	g_print("modules:\n");

	/* Emit each requested module's YAML snippet */
	for (i = 0; mod_names[i] != NULL; i++) {
		const GowlBuiltinModule *bmod;

		if (mod_names[i][0] == '\0')
			continue;

		bmod = find_builtin_module(mod_names[i]);
		if (bmod != NULL) {
			g_print("%s", bmod->yaml_snippet);
		} else {
			/* No entry in the table only means the module has nothing
			 * to configure beyond being on.  Refusing to emit anything
			 * for it -- which is what this did -- made half the
			 * catalogue unreachable from --modules. */
			g_autofree gchar *path = gowl_module_path_for(mod_names[i]);

			if (path != NULL) {
				g_print("  %s:\n    enabled: true\n", mod_names[i]);
			} else {
				g_printerr("warning: no module '%s' on the search path\n",
				           mod_names[i]);
			}
		}
	}

	g_strfreev(mod_names);
}

/**
 * generate_c_with_modules:
 * @modules_csv: comma-separated module names
 *
 * Prints the default C config template with comments listing
 * which modules are expected to be loaded.
 */
static void
generate_c_with_modules(const gchar *modules_csv)
{
	gchar **mod_names;
	gint i;

	mod_names = parse_modules_csv(modules_csv, NULL);

	g_print(
		"/*\n"
		" * gowl user configuration\n"
		" *\n"
		" * Compile args are taken from the CRISPY_PARAMS define if present,\n"
		" * otherwise pkg-config is used. This file is compiled to a .so and\n"
		" * loaded at startup. On compile failure, defaults are used.\n"
		" *\n"
		" * Optional build args override:\n"
		" * #define CRISPY_PARAMS \"-I/custom/path\"\n"
		" */\n"
		"\n"
		"#include <gowl/gowl.h>\n"
		"\n"
		"/*\n"
		" * Extern references to compositor objects.\n"
		" * These are resolved at dlopen time from the running compositor.\n"
		" */\n"
		"extern GowlCompositor *gowl_compositor;\n"
		"extern GowlConfig     *gowl_config;\n"
		"\n"
		"/*\n"
		" * gowl_config_init:\n"
		" *\n"
		" * Called after YAML config is loaded but before compositor starts.\n"
		" * Override or supplement YAML values here.\n"
		" * Return TRUE on success, FALSE to fall back to defaults.\n"
		" *\n"
		" * Modules enabled via YAML config:\n");

	for (i = 0; mod_names[i] != NULL; i++) {
		const GowlBuiltinModule *bmod;

		if (mod_names[i][0] == '\0')
			continue;

		bmod = find_builtin_module(mod_names[i]);
		if (bmod != NULL) {
			g_print("%s", bmod->c_snippet);
		} else {
			g_autofree gchar *path = gowl_module_path_for(mod_names[i]);

			if (path != NULL)
				g_print(" *   - %s\n", mod_names[i]);
			else
				g_printerr("warning: no module '%s' on the search path\n",
				           mod_names[i]);
		}
	}

	g_print(
		" */\n"
		"G_MODULE_EXPORT gboolean\n"
		"gowl_config_init(void)\n"
		"{\n"
		"    /* Example: override border width */\n"
		"    g_object_set(gowl_config,\n"
		"        \"border-width\", 3,\n"
		"        \"mfact\", 0.55,\n"
		"        NULL);\n"
		"\n"
		"    return TRUE;\n"
		"}\n"
		"\n"
		"/*\n"
		" * gowl_config_ready: (optional)\n"
		" *\n"
		" * Called once after the compositor is fully started and the\n"
		" * Wayland display is ready to accept clients.  Use this to\n"
		" * spawn status bars, notification daemons, or other Wayland\n"
		" * clients that need a running compositor.\n"
		" */\n"
		"/* G_MODULE_EXPORT void\n"
		"gowl_config_ready(void)\n"
		"{\n"
		"} */\n");

	g_strfreev(mod_names);
}

/**
 * print_module_list:
 *
 * Prints all known modules with a short summary.
 */
static void
print_module_list(gboolean verbose)
{
	g_autoptr(GPtrArray) found = NULL;
	g_auto(GStrv)        dirs = NULL;
	guint                i;
	gint                 d;

	found = gowl_scan_modules();
	dirs = gowl_module_search_dirs();

	g_print("Available gowl modules:\n\n");
	if (verbose) {
		g_print("  %-18s %-52s %s\n", "MODULE", "DESCRIPTION", "PATH");
		g_print("  %-18s %-52s %s\n", "------", "-----------", "----");
	} else {
		g_print("  %-18s %s\n", "MODULE", "DESCRIPTION");
		g_print("  %-18s %s\n", "------", "-----------");
	}

	for (i = 0; i < found->len; i++) {
		GowlFoundModule *m = g_ptr_array_index(found, i);
		const gchar *desc;

		desc = m->error != NULL ? "(will not load)"
		     : (m->description != NULL && *m->description != '\0')
		       ? m->description : "";

		if (verbose) {
			guint k;

			g_print("  %-18s %-52s %s\n", m->name, desc, m->path);
			if (m->error != NULL)
				g_print("  %-18s   %s\n", "", m->error);
			/* A second copy further down the path never loads.  It is
			 * not an error and nothing else would show it, which is
			 * why it is here. */
			for (k = 0; k < m->shadowed->len; k++) {
				g_print("  %-18s   shadowed: %s\n", "",
				        (const gchar *)g_ptr_array_index(m->shadowed, k));
			}
		} else {
			g_print("  %-18s %s\n", m->name, desc);
		}
	}

	if (found->len == 0)
		g_print("  (none found)\n");

	g_print("\nSearched, in order:\n");
	for (d = 0; dirs != NULL && dirs[d] != NULL; d++)
		g_print("  %d. %s\n", d + 1, dirs[d]);
	if (dirs == NULL || dirs[0] == NULL)
		g_print("  (no module directory exists)\n");

	g_print("\n%u module(s).  Use --modules MODULE1,MODULE2 with "
	        "--generate-yaml-config\n"
	        "or --generate-c-config to include modules in generated "
	        "config.\n", found->len);
	if (!verbose)
		g_print("--list-modules-ex also shows where each one is.\n");
}

/* Default C config template for --generate-c-config */
static const gchar *default_c_config =
	"/*\n"
	" * gowl user configuration\n"
	" *\n"
	" * Compile args are taken from the CRISPY_PARAMS define if present,\n"
	" * otherwise pkg-config is used. This file is compiled to a .so and\n"
	" * loaded at startup. On compile failure, defaults are used.\n"
	" *\n"
	" * Optional build args override:\n"
	" * #define CRISPY_PARAMS \"-I/custom/path\"\n"
	" */\n"
	"\n"
	"#include <gowl/gowl.h>\n"
	"\n"
	"/*\n"
	" * Extern references to compositor objects.\n"
	" * These are resolved at dlopen time from the running compositor.\n"
	" */\n"
	"extern GowlCompositor *gowl_compositor;\n"
	"extern GowlConfig     *gowl_config;\n"
	"\n"
	"/*\n"
	" * gowl_config_init:\n"
	" *\n"
	" * Called after YAML config is loaded but before compositor starts.\n"
	" * Override or supplement YAML values here.\n"
	" * Return TRUE on success, FALSE to fall back to defaults.\n"
	" */\n"
	"G_MODULE_EXPORT gboolean\n"
	"gowl_config_init(void)\n"
	"{\n"
	"    /* Example: override border width */\n"
	"    g_object_set(gowl_config,\n"
	"        \"border-width\", 3,\n"
	"        \"mfact\", 0.55,\n"
	"        NULL);\n"
	"\n"
	"    return TRUE;\n"
	"}\n"
	"\n"
	"/*\n"
	" * gowl_config_ready: (optional)\n"
	" *\n"
	" * Called once after the compositor is fully started and the\n"
	" * Wayland display is ready to accept clients.  Use this to\n"
	" * spawn status bars, notification daemons, or other Wayland\n"
	" * clients that need a running compositor.\n"
	" */\n"
	"/* G_MODULE_EXPORT void\n"
	"gowl_config_ready(void)\n"
	"{\n"
	"} */\n";

/* --- --supervise helpers --- */

static volatile pid_t supervised_child = 0;

/* Async-signal-safe: pass the stop on to the compositor. */
static void
supervisor_forward_signal(int signo)
{
	if (supervised_child > 0)
		kill(supervised_child, signo);
}

/* The signals that mean the compositor crashed rather than was told to
 * stop. */
static gboolean
supervisor_is_crash(int signo)
{
	switch (signo) {
	case SIGSEGV:
	case SIGABRT:
	case SIGBUS:
	case SIGILL:
	case SIGFPE:
	case SIGTRAP:
	case SIGSYS:
		return TRUE;
	default:
		return FALSE;
	}
}

int
main(int argc, char *argv[])
{
	gboolean show_version = FALSE;
	gboolean debug_mode = FALSE;
	gboolean generate_yaml = FALSE;
	gboolean generate_c = FALSE;
	gboolean list_modules = FALSE;
	gboolean list_modules_ex = FALSE;
	gboolean no_c_config = FALSE;
	gboolean no_yaml_config = FALSE;
	gboolean recompile = FALSE;
	gboolean check_config = FALSE;
	gboolean supervise = FALSE;
	gchar *config_path = NULL;
	gchar *c_config_path = NULL;
	gchar *startup_cmd = NULL;
	gchar *modules_csv = NULL;
	GError *error = NULL;
	GowlConfig *config = NULL;
	GowlCompositor *compositor = NULL;
	GowlModuleManager *module_mgr = NULL;
	GowlConfigCompiler *compiler = NULL;
	GowlIpc *ipc = NULL;
	int ret = 0;

	GOptionEntry entries[] = {
		{ "version", 'v', 0, G_OPTION_ARG_NONE, &show_version,
			"Show version information", NULL },
		{ "debug", 'd', 0, G_OPTION_ARG_NONE, &debug_mode,
			"Enable debug logging", NULL },
		{ "generate-yaml-config", 0, 0, G_OPTION_ARG_NONE, &generate_yaml,
			"Print default YAML config to stdout", NULL },
		{ "generate-c-config", 0, 0, G_OPTION_ARG_NONE, &generate_c,
			"Print default C config template to stdout", NULL },
		{ "modules", 0, 0, G_OPTION_ARG_STRING, &modules_csv,
			"Comma-separated modules for config generation",
			"MOD1,MOD2" },
		{ "list-modules", 0, 0, G_OPTION_ARG_NONE, &list_modules,
			"List available modules with descriptions", NULL },
		{ "list-modules-ex", 0, 0, G_OPTION_ARG_NONE, &list_modules_ex,
		  "List available modules with the file each would load from", NULL },
		{ "config", 0, 0, G_OPTION_ARG_FILENAME, &config_path,
			"Override YAML config path", "PATH" },
		{ "c-config", 0, 0, G_OPTION_ARG_FILENAME, &c_config_path,
			"Override C config path", "PATH" },
		{ "no-c-config", 0, 0, G_OPTION_ARG_NONE, &no_c_config,
			"Skip C config compilation", NULL },
		{ "no-yaml-config", 0, 0, G_OPTION_ARG_NONE, &no_yaml_config,
			"Skip YAML config loading", NULL },
		{ "recompile", 0, 0, G_OPTION_ARG_NONE, &recompile,
			"Compile C config and exit", NULL },
		{ "supervise", 0, 0, G_OPTION_ARG_NONE, &supervise,
			"Run the compositor in a child and restart it if it "
			"crashes (up to 5 times a minute); the session stays up",
			NULL },
		{ "check-config", 0, 0, G_OPTION_ARG_NONE, &check_config,
			"Load the YAML config, report unknown keys and bad values, "
			"and exit non-zero if there were any", NULL },
		{ "startup", 's', 0, G_OPTION_ARG_STRING, &startup_cmd,
			"Startup command", "CMD" },
		{ NULL }
	};

	GOptionContext *opt_ctx;

	opt_ctx = g_option_context_new("- GObject Wayland Compositor");
	g_option_context_set_summary(opt_ctx,
		"Gowl - GObject Wayland Compositor\n"
		"A modular tiling Wayland compositor built on wlroots and GObject.");
	g_option_context_set_description(opt_ctx,
		"YAML configuration files are searched in this order:\n"
		"  1. --config PATH (command line override)\n"
		"  2. ./data/config.yaml (development)\n"
		"  3. ~/.config/gowl/config.yaml (user, recommended)\n"
		"  4. /etc/gowl/config.yaml (system-wide)\n"
		"  5. /usr/local/share/gowl/config.yaml (installation default)\n"
		"\n"
		"C configuration files are searched in this order:\n"
		"  1. --c-config PATH (command line override)\n"
		"  2. ~/.config/gowl/config.c\n"
		"  3. /etc/gowl/config.c\n"
		"  4. /usr/local/share/gowl/config.c\n"
		"  5. ./data/config.c (development fallback)\n"
		"\n"
		"Config precedence (lowest to highest):\n"
		"  Built-in defaults < YAML config < C config < CLI arguments\n"
		"\n"
		"Modules are loaded from, in order:\n"
		"  1. <exe-dir>/modules/ (development)\n"
		"  2. " GOWL_MODULEDIR " (installed)\n"
		"The first directory with a module wins.  --list-modules-ex\n"
		"shows which copy of each would load, and what it shadows.\n"
		"\n"
		"C config cache: $XDG_CACHE_HOME/gowl/ (compiled .so files)");
	g_option_context_add_main_entries(opt_ctx, entries, NULL);

	if (!g_option_context_parse(opt_ctx, &argc, &argv, &error)) {
		g_printerr("Error parsing options: %s\n", error->message);
		g_error_free(error);
		g_option_context_free(opt_ctx);
		return 1;
	}
	g_option_context_free(opt_ctx);

	/* --supervise: this process only watches.  The compositor runs in
	 * a child; a crash (a signal, or an exit that is not ours) is
	 * logged and the child started again, so the seat stays taken and
	 * a display manager does not see the session end.  Clients of the
	 * dead compositor are gone either way -- what survives is the
	 * login and the chance to look at the core dump -- and a child
	 * that keeps dying stops being restarted rather than looping. */
	if (supervise && !show_version && !check_config) {
		gint restarts = 0;
		gint64 window_start = g_get_monotonic_time();
		struct sigaction sa;

		/* A stop aimed at the supervisor (the session manager, a
		 * Ctrl-C) is passed to the compositor, whose clean exit then
		 * ends the supervisor too. */
		memset(&sa, 0, sizeof sa);
		sa.sa_handler = supervisor_forward_signal;
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGHUP, &sa, NULL);

		for (;;) {
			pid_t child = fork();
			int status = 0;

			if (child < 0) {
				g_printerr("gowl: --supervise: fork failed: %s\n",
				           g_strerror(errno));
				return 1;
			}
			if (child == 0) {
				/* the compositor: default signals, carry on below */
				sa.sa_handler = SIG_DFL;
				sigaction(SIGTERM, &sa, NULL);
				sigaction(SIGINT, &sa, NULL);
				sigaction(SIGHUP, &sa, NULL);
				break;
			}
			supervised_child = child;
			while (waitpid(child, &status, 0) < 0 && errno == EINTR)
				;
			supervised_child = 0;
			/* Only a crash is restarted.  A deliberate exit -- zero, a
			 * config it refused, a SIGTERM from the session manager --
			 * is the compositor's answer, and looping on it would turn
			 * a bad config into a runaway. */
			if (WIFEXITED(status))
				return WEXITSTATUS(status);
			if (WIFSIGNALED(status) && !supervisor_is_crash(WTERMSIG(status)))
				return 128 + WTERMSIG(status);
			g_printerr("gowl: compositor died with signal %d\n",
			           WTERMSIG(status));
			if (g_get_monotonic_time() - window_start > 60 * G_USEC_PER_SEC) {
				window_start = g_get_monotonic_time();
				restarts = 0;
			}
			if (++restarts > 5) {
				g_printerr("gowl: crashed %d times in a minute; "
				           "not restarting\n", restarts - 1);
				return 128 + WTERMSIG(status);
			}
			g_printerr("gowl: restarting the compositor (%d/5)\n",
			           restarts);
		}
	}

	/* Handle --version */
	if (show_version) {
		g_print("gowl %s\n", GOWL_VERSION_STRING);
		ret = 0;
		goto cleanup;
	}

	/* Handle --list-modules / --list-modules-ex */
	if (list_modules || list_modules_ex) {
		print_module_list(list_modules_ex);
		ret = 0;
		goto cleanup;
	}

	/* Handle --generate-yaml-config */
	if (generate_yaml) {
		if (modules_csv != NULL)
			generate_yaml_with_modules(modules_csv);
		else
			g_print("%s", default_yaml_config);
		ret = 0;
		goto cleanup;
	}

	/* Handle --generate-c-config */
	if (generate_c) {
		if (modules_csv != NULL)
			generate_c_with_modules(modules_csv);
		else
			g_print("%s", default_c_config);
		ret = 0;
		goto cleanup;
	}

	/* Handle --recompile */
	if (recompile) {
		g_autoptr(GowlConfigCompiler) compiler = NULL;
		g_autofree gchar *c_source = NULL;
		g_autofree gchar *so_path = NULL;

		compiler = gowl_config_compiler_new(&error);
		if (compiler == NULL) {
			g_printerr("Cannot create compiler: %s\n",
			           error->message);
			g_clear_error(&error);
			ret = 1;
			goto cleanup;
		}

		if (c_config_path != NULL) {
			c_source = g_strdup(c_config_path);
		} else {
			c_source = gowl_config_compiler_find_config(compiler);
		}

		if (c_source == NULL) {
			g_printerr("No config.c found\n");
			ret = 1;
			goto cleanup;
		}

		g_print("Compiling %s ...\n", c_source);

		so_path = gowl_config_compiler_compile(compiler,
		              c_source, TRUE, &error);
		if (so_path == NULL) {
			g_printerr("Compile failed: %s\n", error->message);
			g_clear_error(&error);
			ret = 1;
		} else {
			g_print("OK: %s\n", so_path);
		}

		goto cleanup;
	}

	/* Initialize logging (stderr first, re-init after config load) */
	gowl_log_init(debug_mode ? "debug" : "warning", NULL, FALSE);

	g_message("gowl %s starting...", GOWL_VERSION_STRING);

	/* Load configuration */
	config = gowl_config_new();
	gowl_config = config;

	if (!no_yaml_config) {
		if (config_path != NULL) {
			if (!gowl_config_load_yaml(config, config_path, &error)) {
				g_warning("Failed to load config from %s: %s",
					config_path, error->message);
				g_clear_error(&error);
			}
		} else {
			if (!gowl_config_load_yaml_from_search_path(config, &error)) {
				g_debug("No YAML config found, using defaults: %s",
					error->message);
				g_clear_error(&error);
			}
		}
	}

	/* --check-config: say what the load found and stop.  Warnings
	 * naming each key have already gone to stderr. */
	if (check_config) {
		guint problems = gowl_config_get_problem_count(config);

		if (problems == 0)
			g_print("config ok\n");
		else
			g_print("%u problem(s) in the config\n", problems);
		/* The process ends here; the config global stays valid for
		 * whatever runs at exit. */
		return problems == 0 ? 0 : 1;
	}

	/* Load C config if available */
	if (!no_c_config) {
		g_autofree gchar *c_source = NULL;
		g_autofree gchar *so_path = NULL;

		compiler = gowl_config_compiler_new(&error);
		if (compiler == NULL) {
			g_warning("Cannot create C config compiler: %s",
			          error->message);
			g_clear_error(&error);
		} else {
			/* Search for config.c */
			if (c_config_path != NULL) {
				c_source = g_strdup(c_config_path);
			} else {
				c_source = gowl_config_compiler_find_config(
				               compiler);
			}

			/* Compile and load if a config.c was found */
			if (c_source != NULL) {
				so_path = gowl_config_compiler_compile(
				              compiler, c_source, FALSE,
				              &error);
				if (so_path == NULL) {
					g_warning("C config compile failed: %s",
					          error->message);
					g_clear_error(&error);
				} else if (!gowl_config_compiler_load_and_apply(
				               compiler, so_path, &error)) {
					g_warning("C config load failed: %s",
					          error->message);
					g_clear_error(&error);
				} else {
					g_debug("C config loaded successfully");
				}
			}
		}
	}

	/* Re-initialize logging with config values (file + level).
	 * In debug mode: force debug level and truncate the log file
	 * so each session starts with a clean log.
	 */
	gowl_log_init(
		debug_mode ? "debug" : gowl_config_get_log_level(config),
		gowl_config_get_log_file(config),
		debug_mode);

	/* Initialize module manager and load modules */
	module_mgr = gowl_module_manager_new();

	/*
	 * Load only modules that are enabled in the YAML config.
	 *
	 * Build two search directories (dev first, then installed).
	 * For each module listed as "enabled: true" in the config,
	 * find its .so in the first directory that has it and load it.
	 * This prevents duplicates and respects the enabled flag.
	 */
	{
		/* The same path --list-modules reports, from the same function:
		 * a listing that does not match what would be loaded is worse
		 * than no listing. */
		g_auto(GStrv) search_dirs = gowl_module_search_dirs();
		gint n_dirs = search_dirs != NULL
			? (gint)g_strv_length(search_dirs) : 0;
		GHashTable *enabled_modules;
		GHashTableIter iter;
		gpointer key, value;

		/* Collect the set of module names with enabled: true */
		enabled_modules = gowl_config_get_all_module_configs(config);

		if (enabled_modules != NULL) {
			const gchar *defaults[] = { "tile", "monocle", "float" };
			guint d;
			/* Preserve the normal layouts for existing configurations.
			 * An explicit enabled:false still opts out of any one plugin. */
			for (d = 0; d < G_N_ELEMENTS(defaults); d++) {
				if (!g_hash_table_contains(enabled_modules, defaults[d])) {
					GHashTable *settings = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
					g_hash_table_insert(settings, g_strdup("enabled"), g_strdup("true"));
					g_hash_table_insert(enabled_modules, g_strdup(defaults[d]), settings);
				}
			}
			g_hash_table_iter_init(&iter, enabled_modules);
			while (g_hash_table_iter_next(&iter, &key, &value)) {
				const gchar *mod_name = (const gchar *)key;
				GHashTable *mod_cfg = (GHashTable *)value;
				const gchar *enabled_str;
				gboolean enabled;
				gboolean loaded;
				gint di;

				/* Check enabled flag; default to false if absent */
				enabled_str = (const gchar *)g_hash_table_lookup(
					mod_cfg, "enabled");
				enabled = (enabled_str != NULL &&
				           g_ascii_strcasecmp(enabled_str, "true") == 0);

				if (!enabled) {
					g_debug("Module '%s' is disabled, skipping", mod_name);
					continue;
				}

				/* Try each search directory in priority order */
				loaded = FALSE;
				for (di = 0; di < n_dirs && !loaded; di++) {
					g_autofree gchar *so_name = NULL;
					g_autofree gchar *so_path = NULL;
					GError *mod_err = NULL;

					so_name = g_strdup_printf("%s.so", mod_name);
					so_path = g_build_filename(
						search_dirs[di], so_name, NULL);

					if (!g_file_test(so_path, G_FILE_TEST_EXISTS))
						continue;

					if (gowl_module_manager_load_module(
					        module_mgr, so_path, &mod_err)) {
						g_message("Loaded module '%s' from %s",
						          mod_name, so_path);
						loaded = TRUE;
					} else {
						g_warning("Failed to load module '%s': %s",
						          so_path, mod_err->message);
						g_error_free(mod_err);
					}
				}

				if (!loaded)
					g_warning("Module '%s' is enabled but .so not found",
					          mod_name);
			}
		}

		/* Activate all loaded (enabled) modules */
		gowl_module_manager_activate_all(module_mgr);
	}

	/* Pass per-module YAML config to each loaded module.
	 * This iterates the actual GowlModule instances (not GowlModuleInfo)
	 * and calls gowl_module_configure() with the matching settings. */
	gowl_module_manager_configure_all(
		module_mgr,
		gowl_config_get_all_module_configs(config));

	/* Create compositor and wire up config + module manager */
	compositor = gowl_compositor_new();
	gowl_compositor = compositor;
	gowl_compositor_set_config(compositor, config);
	gowl_compositor_set_module_manager(compositor, module_mgr);

	/* Dump registered keybinds for diagnostics */
	{
		GArray *kb_arr = gowl_config_get_keybinds(config);
		guint kb_i;

		g_message("Registered %u keybind(s):", kb_arr ? kb_arr->len : 0);
		if (kb_arr != NULL) {
			for (kb_i = 0; kb_i < kb_arr->len; kb_i++) {
				GowlKeybindEntry *ent;
				g_autofree gchar *name = NULL;

				ent  = &g_array_index(kb_arr, GowlKeybindEntry, kb_i);
				name = gowl_keybind_to_string(ent->modifiers, ent->keysym);
				g_message("  [%u] %s -> action=%d mods=0x%x sym=0x%x arg=%s",
				          kb_i, name ? name : "???",
				          ent->action, ent->modifiers, ent->keysym,
				          ent->arg ? ent->arg : "(null)");
			}
		}
	}

	/* Start compositor (creates wl_display and event loop) */
	if (!gowl_compositor_start(compositor, &error)) {
		g_printerr("Failed to start compositor: %s\n", error->message);
		g_error_free(error);
		ret = 1;
		goto cleanup;
	}

	/* Create and start IPC server (needs compositor's event loop) */
	ipc = gowl_ipc_new(NULL);
	if (!gowl_ipc_start(ipc,
	                     gowl_compositor_get_event_loop(compositor),
	                     &error)
	    && g_error_matches(error, G_IO_ERROR,
	                       G_IO_ERROR_ADDRESS_IN_USE)) {
		/* Another gowl answers on the default socket: this is a
		 * nested or test gowl started from inside a session.  It gets
		 * a socket of its own, named for its Wayland display (unique
		 * in this runtime dir), and GOWL_SOCKET below points its
		 * children there. */
		const gchar *disp = gowl_compositor_get_socket_name(compositor);
		g_autofree gchar *path = NULL;

		g_clear_error(&error);
		g_clear_object(&ipc);
		path = g_strdup_printf("%s/gowl-%s.sock",
		                       g_get_user_runtime_dir(),
		                       disp != NULL ? disp : "nested");
		ipc = gowl_ipc_new(path);
		if (gowl_ipc_start(ipc,
		                   gowl_compositor_get_event_loop(compositor),
		                   &error))
			g_message("IPC: the default socket belongs to another "
			          "gowl; listening on %s", path);
	}
	if (ipc != NULL && error != NULL) {
		g_warning("Failed to start IPC: %s", error->message);
		g_clear_error(&error);
		/*
		 * GOWL_SOCKET may be the OUTER session's (a gowl started from
		 * one of its terminals inherits it), and unset, every client
		 * falls back to the default path -- the outer session's too.
		 * Either way this gowl's autostart, bar plugins and any
		 * gowl-msg run inside it would move, close and focus windows
		 * on the wrong desktop.  Point it at a path named for this
		 * gowl's display, where nothing listens: a client then fails
		 * to connect, which is the truth.  (Not the path that failed:
		 * when the default one's owner could not be probed it may
		 * still be the outer session's.)
		 */
		{
			const gchar *disp =
				gowl_compositor_get_socket_name(compositor);
			g_autofree gchar *none = g_strdup_printf(
				"%s/gowl-%s.sock", g_get_user_runtime_dir(),
				disp != NULL ? disp : "nested");

			g_setenv("GOWL_SOCKET", none, TRUE);
		}
		g_clear_object(&ipc);
	} else {
		gowl_compositor_set_ipc(compositor, ipc);
		/* Where the socket is, for everything the session starts
		 * from here on -- the same way WAYLAND_DISPLAY says where the
		 * display is.  Set before autostart and the config's ready
		 * callback spawn anything, alongside the compositor's own
		 * WAYLAND_DISPLAY, and read by gowl-msg and any client
		 * library ahead of the default path. */
		g_setenv("GOWL_SOCKET", gowl_ipc_get_socket_path(ipc), TRUE);
	}

	/* Dispatch C config ready callback (spawning, one-time setup) */
	gowl_config_compiler_dispatch_ready(compiler);

	/* Dispatch startup hooks */
	gowl_module_manager_dispatch_startup(module_mgr, compositor);

	/* Adopt every module layout into the registry now that modules are
	 * active, so `centeredmaster' and `fibonacci' become selectable by
	 * name.  Before the registry existed the module manager collected
	 * these and nothing read the array, so loading either did nothing. */
	{
		guint adopted = gowl_layout_adopt_providers(compositor);

		if (adopted > 0)
			g_message("gowl: %u module layout%s available",
			          adopted, adopted == 1 ? "" : "s");
	}

	/* Run startup command if specified */
	if (startup_cmd != NULL) {
		gint child_pid;

		if (!g_spawn_command_line_async(startup_cmd, &error)) {
			g_warning("Failed to run startup command '%s': %s",
				startup_cmd, error->message);
			g_clear_error(&error);
		} else {
			(void)child_pid;
		}
	}

	/* Run the main event loop */
	gowl_compositor_run(compositor);

	/* Dispatch shutdown hooks */
	gowl_module_manager_dispatch_shutdown(module_mgr, compositor);

cleanup:
	if (ipc != NULL)
		gowl_ipc_stop(ipc);
	g_clear_object(&ipc);
	g_clear_object(&compositor);
	g_clear_object(&module_mgr);
	g_clear_object(&compiler);
	g_clear_object(&config);
	g_free(config_path);
	g_free(c_config_path);
	g_free(startup_cmd);
	g_free(modules_csv);

	return ret;
}
