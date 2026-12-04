# gowl

<p align="center">
  <img src="data/logo.png" alt="gowl logo" width="200">
</p>

A GObject-based Wayland compositor built on wlroots (0.19 or 0.20). Gowl takes inspiration from dwl and dwm, reimagining their tiling window management philosophy with a full GObject architecture. Rather than a direct port, gowl provides a modular, introspectable compositor with a plugin architecture based on GModule and GObject interfaces.

## Features

- **GObject type system** -- Every compositor object is a proper GObject with properties, signals, and introspection support.
- **Dual configuration** -- YAML config for declarative settings, C config for full programmatic control. Both can be used simultaneously.
- **Module/plugin system** -- Extend the compositor via shared object plugins that subclass `GowlModule` and implement any combination of 18 GObject interfaces.
- **18 hook interfaces** -- Layout, keybind, mouse, client decorator, focus policy, IPC, tag management, gap provider, bar provider, scratchpad, swallow, sticky, cursor, startup/shutdown, and more.
- **Priority-based dispatch** -- Module events are dispatched in priority order with both consumable and broadcast semantics.
- **wlroots 0.19 / 0.20** -- Builds against either; newest present wins, override with `make WLROOTS=0.19`. 0.20 adds per-window screencast capture.
- **XWayland support** -- Optional X11 client compatibility (compile-time toggle).
- **GObject Introspection** -- Optional GIR/typelib generation for language bindings.
- **Layouts** -- tile (with optional vsplit), monocle, float, and a niri-style **scrolling** column layout, each implemented as a separate plugin. Layout selection and scroll offsets are remembered per tag view.
- **Animations** -- springy window pops, squeezing exits, coordinated position/size transitions, and a settling jiggle after dragging. Configurable easing and jiggle strength.
- **Screencast capture** -- Monitor capture (all versions) and per-window capture (wlroots 0.20+) for `xdg-desktop-portal-wlr`, behind the `GowlCaptureProvider` interface.
- **InputCapture / RemoteDesktop** -- Native freedesktop portal backends (`xdg-desktop-portal-gowl`, libeis EIS server) so deskflow / input-leap software-KVM works under gowl. See [docs/input-capture.org](docs/input-capture.org).
- **Session lock** -- ext-session-lock-v1 support.
- **Layer shell** -- wlr-layer-shell for panels, bars, and overlays.
- **Pointer lock** -- pointer-constraints-v1 and relative-pointer-v1, so FPS games, VM consoles and RDP/VNC clients can hide the cursor and read raw motion instead of absolute position.
- **Graphics tablets** -- tablet-v2 with pressure, tilt, distance and rotation for clients that speak it (GTK3/GTK4 do), and pointer emulation for everything else, so a pen works everywhere.
- **Gamma control** -- wlr-gamma-control-v1, so `gammastep` / `wlsunset` can warm the screen at night.
- **Built-in config compiler** -- Auto-compiles C config files at startup.

## Quick Build

### Dependencies (Fedora)

```bash
sudo dnf install -y \
    gcc make pkg-config \
    glib2-devel gobject-introspection-devel json-glib-devel \
    wayland-devel wayland-protocols-devel wlroots-devel \
    libxkbcommon-devel libinput-devel libyaml-devel \
    libxcb-devel xcb-util-wm-devel
```

Or: `make install-deps`

### Build

```bash
make
```

Debug build: `make DEBUG=1`

Run tests: `make test`

Install: `make install`

## Usage

```bash
# Run the compositor
gowl

# Run with debug logging
gowl --debug

# Run with a custom config
gowl --config ~/.config/gowl/config.yaml

# Run with a startup command
gowl -s waybar

# Generate a default YAML config
gowl --generate-yaml-config > ~/.config/gowl/config.yaml
gowl --check-config            # unknown keys and bad values, exit 1 on any
gowl --supervise               # restart the compositor after a crash, keep the session
gowl-msg clients | jq .        # the IPC socket; see docs/ipc.org
gowl-msg -d                    # the wire protocol (JSON-RPC) for programs
gowl-msg -c windows.list mine=true
make install-skills            # the /gowl-msg agent skill, to ~/.claude/skills

# Generate a default C config
gowl --generate-c-config > ~/.config/gowl/config.c
```

## Configuration

Window animations are provided by the optional `animation.so` plugin.
Standalone Gowl enables them only with `modules.animation.enabled: true`
in YAML (or generate a config with `--modules animation`). CMacs loads
this module by default. Existing `animation-*` settings keep their names
and behavior.

Five more optional plugins add the visual effects, each enabled the same
way (`modules.<name>.enabled: true` in YAML) and each loaded by CMacs by
default:

| Plugin | What it does | Settings |
|--------|--------------|----------|
| `cube` | A tag switch turns the desktop as one side of a solid, one turn per tag crossed, showing each tag on the way past. Three fingers turn it by hand. | `cube-*` |
| `expo` | Every tag at once, as a grid of live thumbnails, with the camera pulling back out of the one you are on. Four-finger swipe, or `ipc_command expo`. | `expo-*` |
| `switcher` | Alt-tab as a strip of live window previews, in focus order. Hold Super or Alt and tap Tab. | `switcher-*` |
| `magnifier` | Hold the modifier and scroll to magnify the whole output around the pointer. | `magnifier-*` |
| `blur` | Frosted glass behind translucent windows, and soft drop shadows under all of them. | `blur-*`, `shadow-*` |

They run alongside `animation.so` and each other rather than instead of
them: gowl dispatches each scene-effect hook per event, so window motion
is unchanged with any combination loaded. All five borrow the GLES2
renderer's context rather than adding one, and under any other renderer
they stand down and the desktop behaves as it did without them.

`wallpaper.so` gained per-tag wallpapers in the same release:
`wallpaper` is still the picture every tag uses, `wallpaper-tags`
overrides it for individual tags, and `wallpaper-fade` cross-fades
between them.

Gowl supports two configuration methods:

### YAML Config

Declarative configuration in `~/.config/gowl/config.yaml`. Covers appearance, layout, keybinds, rules, autostart, monitor settings, and module configuration.

Window rules may also be split one file per application into `~/.config/gowl/rules.d/`, loaded in sorted order after the main config; a fragment that fails to parse is skipped rather than failing the load.

Generate a default config:

```bash
mkdir -p ~/.config/gowl
gowl --generate-yaml-config > ~/.config/gowl/config.yaml
```

### C Config

Full programmatic configuration in `~/.config/gowl/config.c`. Auto-compiled to a shared object at startup. Has access to the full gowl C API via `g_object_set()`, `gowl_config_add_keybind()`, and `gowl_config_add_rule()`.

Generate a default config:

```bash
gowl --generate-c-config > ~/.config/gowl/config.c
```

C config runs after YAML config, so it can override any YAML values.

See [docs/configuration.org](docs/configuration.org) for the full configuration reference.

## Module System

Modules are `.so` plugins that subclass `GowlModule` and implement one or more of 18 GObject interfaces to hook into compositor events. Each module exports a `gowl_module_register()` function that returns its GType.

Screen sharing: `xdg-desktop-portal-gowl` serves `ScreenCast` as well as `InputCapture`/`RemoteDesktop`, so a video call can share **one window** rather than a whole output — `ext-image-capture-source-v1` makes a toplevel an addressable capture source, which `wlr-screencopy` (and so `xdg-desktop-portal-wlr`) cannot do. Needs PipeWire; falls back to portal-wlr when it is missing.

Bundled modules include: autostart, notifyd (an org.freedesktop.Notifications daemon for standalone sessions), vanitygaps, pertag, scratchpad, swallow, movestack, fibonacci, centeredmaster, and IPC.

The **menu** is one card listing everything the session can be told to do — power, audio, network, layouts, backdrops, and the applications on the machine — opened with `Super+space` and driven by typing. Its tree is data, in `menu.yaml`, overlaid by `~/.config/gowl/menu.yaml`; a row is a keybind without a key, so anything bindable can be put in it. Opt in with `modules.menu.enabled: true`. See [the menu](docs/configuration.org) in the configuration reference.

**Stickers** — a sticker library compatible with libresticker (the Android sticker keyboard): import its pack zips, make packs of your own, and paste a sticker into any window from `Super+space` (`;name` searches). Terminals and anything you name only get a copy. `gowl-sticker` manages the library from a shell and `gowl-sticker-manager` in a GTK4 window. Opt-in (`modules.stickers.enabled`). See [docs/stickers.org](docs/stickers.org).

**Emoji** — every Unicode emoji built in, with CLDR keywords, plus your own kaomoji and symbols from `~/.config/gowl/emoji.yaml`: `Super+space`, then `:fire` (or `:` alone for the ones you used last), types it into any window, terminals included. A skin-tone preference, favourites, and recents shared with `gowl-emoji` (search, list, insert from a shell) and cmacs. Opt-in (`modules.emoji.enabled`). See [docs/emoji.org](docs/emoji.org).

`make install` puts modules in `$(LIBDIR)/gowl/modules/`, and a development build loads them from `build/release/modules/`. A module is only loaded when it is set `enabled: true` under `modules:` in the YAML config. There is no per-user module directory; per-user compositor code belongs in `~/.config/gowl/config.c`.

See [docs/modules.org](docs/modules.org) for the module development guide.

## Status Bar

The bar is a host for **widget plugins**. Two bars (top and bottom), each with left/centre/right regions and a centre anchor so one widget stays dead centre. Widgets that can tell whether they apply to a host hide themselves there -- no battery widget on a desktop, no Tailscale widget where Tailscale is not installed, and a Join button where it is but no tailnet has been joined -- so the shipped layout is usable unconfigured. Clicking a widget opens its **dropdown panel** -- sliders, toggles, lists, graphs, a calendar -- which the plugin describes and the bar renders, hit-tests, scrolls and navigates. **Toasts** are drawn above fullscreen windows, and a toast can name a panel, so a notification is one click from the thing that resolves it.

Plugins load from `~/.config/gowl/bar-plugins/` as a compiled `.so` **or as a plain `.c` file**, compiled on demand through crispy -- no build system, no install step, and `gowl bar-plugin-reload` to pick up an edit without restarting. Every colour is a palette role, so one `palette:` setting restyles the bar, its panels, its toasts and every third-party widget in it.

Plugins run inside the compositor, so a fault in one is caught by a signal guard, quarantined and reported rather than taking the session down; a load that kills the session anyway is journalled and held back on the next start. See [docs/bar.org](docs/bar.org), and `data/example-bar-plugin.c` for a complete worked plugin.

## Macros

A **macro** is a small C file that drives the compositor -- sort a tag's windows alphabetically, type a command into the terminal while you keep working in the browser, send every window of one app to the current tag, put the desktop back the way it was this morning. Macros compile on demand through crispy and run in-process, from a keybind, `gowl-msg macro-run NAME`, D-Bus, MCP, a compositor event, a timer, or a foot pedal through the input remapper. Edit the file and run it again: the new code runs.

Every macro runs under the same kind of signal guard as bar plugins, plus a watchdog: a crash or a runaway loop is unwound, logged, notified and held back until you clear it, and the session carries on. A macro that knows it is long raises its own time budget, or runs on a worker thread where it may sleep. Opt in with `modules.macro.enabled: true`; 25 commented examples ship in `data/macros/` and are installed on the search path. See [docs/macros.org](docs/macros.org).

Or do not write one: **Super+Alt+r** records what you do next and writes it out as `last-recording.c` (Super+Alt+Shift+r replays it), and **Super+Alt+m** runs a macro when you say its name, transcribed by whisper.cpp through `gowl-stt`. The screenshot module's region select also reads text (**Super+Alt+Shift+s**, tesseract) and picks colours (**Super+Alt+c**), and **Super+Alt+v** opens the clipboard history in the menu, where its entries never show up in a search.

## Documentation

- [docs/architecture.org](docs/architecture.org) -- Type hierarchy, module system, interface dispatch, config system.
- [docs/building.org](docs/building.org) -- Dependencies, build commands, build options.
- [docs/configuration.org](docs/configuration.org) -- YAML and C configuration reference.
- [docs/modules.org](docs/modules.org) -- Module development guide with examples.
- [docs/bar.org](docs/bar.org) -- The status bar: widgets, dropdown panels, toasts, and writing a bar plugin.
- [docs/macros.org](docs/macros.org) -- Macros: writing them, running them, containment, triggers, examples and use cases.
- [docs/input-remap.org](docs/input-remap.org) -- Per-device key, button and wheel remapping.
- [docs/broadcast.org](docs/broadcast.org) -- Input broadcasting for multiboxing: keys and clicks repeated into the other windows of a team (opt-in).
- [docs/emoji.org](docs/emoji.org) -- Emoji: `:name` in the menu, the emoji module, your own entries, skin tone, shared recents, `gowl-emoji` (opt-in).
- [docs/gabbrev.org](docs/gabbrev.org) -- Text expansion: espanso-compatible triggers, variables, app-specific profiles, grab-and-rewrite, usage counts, phrase learning, live reload, text-input-v3 commits (opt-in).

## License

Copyright (C) 2026 Zach Podbielniak

This program is free software: you can redistribute it and/or modify it under the terms of the GNU Affero General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version.

See [LICENSE](LICENSE) for the full license text.
