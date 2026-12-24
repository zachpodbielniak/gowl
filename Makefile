# Makefile - Gowl (GObject Wayland Compositor)
# A GObject-based Wayland compositor with modular extensibility
#
# Usage:
#   make           - Build all (lib, gowl, modules)
#   make lib       - Build static and shared libraries
#   make gowl      - Build the gowl executable
#   make gir       - Generate GIR/typelib for introspection
#   make modules   - Build all modules
#   make test      - Run the test suite
#   make install   - Install to PREFIX
#   make clean     - Clean build artifacts
#   make DEBUG=1   - Build with debug symbols
#   make ASAN=1    - Build with AddressSanitizer

.DEFAULT_GOAL := all
.PHONY: all lib gowl-bin gir modules test deps check-deps install-deps

# Include configuration
include config.mk

# Check dependencies before anything else (skip for bootstrap targets)
SKIP_DEP_CHECK_GOALS := install-deps install-debug-session help show-config check-deps clean install-skills uninstall-skills
ifeq ($(filter $(SKIP_DEP_CHECK_GOALS),$(MAKECMDGOALS)),)
$(foreach dep,$(DEPS_REQUIRED),$(call check_dep,$(dep)))
$(foreach dep,$(BAR_DEPS),$(call check_dep,$(dep)))
endif

# Source files - Library
LIB_SRCS := \
	src/gowl-enums.c \
	src/boxed/gowl-geometry.c \
	src/boxed/gowl-color.c \
	src/boxed/gowl-palette.c \
	src/boxed/gowl-key-combo.c \
	src/boxed/gowl-tag-mask.c \
	src/boxed/gowl-gaps.c \
	src/boxed/gowl-border-spec.c \
	src/boxed/gowl-rule.c \
	src/boxed/gowl-output-mode.c \
	src/boxed/gowl-process-info.c \
	src/boxed/gowl-capture-result.c \
	src/boxed/gowl-focus-token.c \
	src/boxed/gowl-workspace-id.c \
	src/boxed/gowl-capture-source.c \
	src/boxed/gowl-input-zone.c \
	src/boxed/gowl-input-barrier.c \
	src/boxed/gowl-input-remap-rule.c \
	src/boxed/gowl-input-remap-analog.c \
	src/boxed/gowl-broadcast.c \
	src/module/gowl-module.c \
	src/module/gowl-module-manager.c \
	src/module/gowl-module-info.c \
	src/interfaces/gowl-layout-provider.c \
	src/interfaces/gowl-keybind-handler.c \
	src/interfaces/gowl-mouse-handler.c \
	src/interfaces/gowl-gesture-handler.c \
	src/interfaces/gowl-client-decorator.c \
	src/interfaces/gowl-client-placer.c \
	src/interfaces/gowl-focus-policy.c \
	src/interfaces/gowl-monitor-configurator.c \
	src/interfaces/gowl-rule-provider.c \
	src/interfaces/gowl-startup-handler.c \
	src/interfaces/gowl-shutdown-handler.c \
	src/interfaces/gowl-ipc-handler.c \
	src/interfaces/gowl-tag-manager.c \
	src/interfaces/gowl-gap-provider.c \
	src/interfaces/gowl-bar-provider.c \
	src/interfaces/gowl-scratchpad-handler.c \
	src/interfaces/gowl-dropdown-provider.c \
	src/interfaces/gowl-swallow-handler.c \
	src/interfaces/gowl-sticky-handler.c \
	src/interfaces/gowl-cursor-provider.c \
	src/interfaces/gowl-wallpaper-provider.c \
	src/interfaces/gowl-lock-handler.c \
	src/interfaces/gowl-screenshot-provider.c \
	src/interfaces/gowl-recording-provider.c \
	src/interfaces/gowl-prefix-key-policy.c \
	src/interfaces/gowl-session-provider.c \
	src/interfaces/gowl-embed-renderer.c \
	src/interfaces/gowl-workspace-provider.c \
	src/interfaces/gowl-capture-provider.c \
	src/interfaces/gowl-input-remapper.c \
	src/interfaces/gowl-input-observer.c \
	src/barkit/gowl-bar-theme.c \
	src/barkit/gowl-bar-icon.c \
	src/barkit/gowl-bar-json.c \
	src/barkit/gowl-bar-panel.c \
	src/barkit/gowl-bar-panel-render.c \
	src/barkit/gowl-bar-entry.c \
	src/barkit/gowl-bar-toast.c \
	src/barkit/gowl-bar-layout.c \
	src/barkit/gowl-bar-guard.c \
	src/barkit/gowl-bar-host.c \
	src/barkit/gowl-bar-plugin.c \
	src/barkit/gowl-bar-plugin-proxy.c \
	src/barkit/gowl-bar-registry.c \
	src/config/gowl-config.c \
	src/config/gowl-config-compiler.c \
	src/config/gowl-keybind.c \
	src/ipc/gowl-ipc.c \
	src/ipc/gowl-ipc-core.c \
	src/ipc/gowl-ipc-methods.c \
	src/util/gowl-log.c \
	src/util/gowl-easing.c \
	src/util/gowl-backdrop-plan.c \
	src/util/gowl-fx-optout.c \
	src/util/gowl-fault-guard.c \
	src/util/gowl-subprocess.c \
	src/util/gowl-filter.c \
	src/tray/gowl-tray.c \
	src/menu/gowl-menu.c \
	src/fx/gowl-fx-gl.c \
	src/fx/gowl-fx-capture.c \
	src/fx/gowl-fx-sheet.c \
	src/fx/gowl-fx-glass.c \
	src/fx/gowl-fx-water.c \
	src/fx/gowl-fx-rain.c \
	src/fx/gowl-fx-fizz.c \
	src/fx/gowl-fx-soap.c \
	src/fx/gowl-fx-embers.c \
	src/fx/gowl-fx-submerged.c \
	src/fx/gowl-fx-dew.c \
	src/fx/gowl-fx-leaves.c \
	src/fx/gowl-fx-snow.c \
	src/fx/gowl-fx-backdrop-host.c \
	src/fx/gowl-fx-bokeh.c \
	src/fx/gowl-fx-crt.c \
	src/fx/gowl-fx-pq.c \
	src/fx/gowl-fx-blend.c \
	src/fx/gowl-fx-mesh.c \
	src/fx/gowl-fx-transition.c \
	src/fx/gowl-fx-shards.c \
	src/util/gowl-systemd.c \
	src/util/gowl-wayland-socket.c \
	src/util/gowl-wallpaper-scale.c \
	src/util/gowl-capture-scale.c \
	src/core/gowl-compositor.c \
	src/core/gowl-tag-transition.c \
	src/core/gowl-capture-wlroots.c \
	src/core/gowl-input-capture.c \
	src/core/gowl-input-recorder.c \
	src/core/gowl-frame-sink.c \
	src/core/gowl-lid-policy.c \
	src/core/gowl-tablet.c \
	src/core/gowl-layout-registry.c \
	src/core/gowl-effects.c \
	src/interfaces/gowl-scene-effect.c \
	src/core/gowl-focus-rules.c \
	src/core/gowl-pointer-confine.c \
	src/core/gowl-overlay-layout.c \
	src/core/gowl-monitor.c \
	src/core/gowl-client.c \
	src/core/gowl-seat.c \
	src/core/gowl-app-class.c \
	src/core/gowl-file-transfer.c \
	src/core/gowl-keyboard-group.c \
	src/core/gowl-cursor.c \
	src/core/gowl-layer-surface.c \
	src/core/gowl-bar.c \
	src/core/gowl-session-lock.c \
	src/core/gowl-idle-manager.c \
	src/core/gowl-logind.c \
	src/core/gowl-edid.c \
	src/core/gowl-output-power.c \
	src/core/gowl-security-context.c \
	src/core/gowl-shortcuts-inhibit.c \
	src/core/gowl-foreign-toplevel.c \
	src/core/gowl-text-input.c \
	src/core/gowl-input-config.c \
	src/core/gowl-input-remap-core.c \
	src/core/gowl-input-remap-pad.c \
	src/core/gowl-client-input.c \
	src/core/gowl-stage.c \
	src/core/gowl-xwayland-sync.c \
	src/macro/gowl-macro.c \
	src/gabbrev/gowl-gabbrev.c \
	src/stickers/gowl-sticker-image.c \
	src/stickers/gowl-sticker-manifest.c \
	src/stickers/gowl-sticker.c \
	src/stickers/gowl-sticker-store.c \
	src/emoji/gowl-emoji.c \
	src/hotkey/gowl-hotkey.c \
	src/hotkey/gowl-hotkey-spec.c \
	src/core/gowl-decor.c \
	src/core/gowl-static-prefix-key-policy.c \
	src/core/gowl-session-default.c \
	src/core/gowl-workspace.c \
	src/core/gowl-frame-workspace-manager.c \
	src/core/gowl-cairo-embed-renderer.c \
	src/core/gowl-gl-embed-renderer.c \
	src/core/gowl-mirror.c \
	src/protocols/gowl-ext-workspace.c \
	src/protocols/gowl-input-capture-protocol.c

# Header files (for GIR scanner and installation)
LIB_HDRS := \
	src/gowl.h \
	src/gowl-types.h \
	src/gowl-enums.h \
	src/gowl-version.h \
	src/boxed/gowl-geometry.h \
	src/boxed/gowl-color.h \
	src/boxed/gowl-palette.h \
	src/boxed/gowl-key-combo.h \
	src/boxed/gowl-tag-mask.h \
	src/boxed/gowl-gaps.h \
	src/boxed/gowl-border-spec.h \
	src/boxed/gowl-rule.h \
	src/boxed/gowl-output-mode.h \
	src/boxed/gowl-process-info.h \
	src/boxed/gowl-focus-token.h \
	src/boxed/gowl-workspace-id.h \
	src/boxed/gowl-input-remap-rule.h \
	src/boxed/gowl-broadcast.h \
	src/barkit/gowl-barkit-types.h \
	src/barkit/gowl-bar-theme.h \
	src/barkit/gowl-bar-icon.h \
	src/barkit/gowl-bar-json.h \
	src/barkit/gowl-bar-panel.h \
	src/barkit/gowl-bar-panel-render.h \
	src/barkit/gowl-bar-entry.h \
	src/barkit/gowl-bar-toast.h \
	src/barkit/gowl-bar-layout.h \
	src/barkit/gowl-bar-guard.h \
	src/barkit/gowl-bar-host.h \
	src/barkit/gowl-bar-plugin.h \
	src/barkit/gowl-bar-plugin-proxy.h \
	src/barkit/gowl-bar-registry.h \
	src/module/gowl-module.h \
	src/module/gowl-module-manager.h \
	src/module/gowl-module-info.h \
	src/interfaces/gowl-layout-provider.h \
	src/interfaces/gowl-keybind-handler.h \
	src/interfaces/gowl-mouse-handler.h \
	src/interfaces/gowl-client-decorator.h \
	src/interfaces/gowl-scene-effect.h \
	src/interfaces/gowl-client-placer.h \
	src/interfaces/gowl-focus-policy.h \
	src/interfaces/gowl-monitor-configurator.h \
	src/interfaces/gowl-rule-provider.h \
	src/interfaces/gowl-startup-handler.h \
	src/interfaces/gowl-shutdown-handler.h \
	src/interfaces/gowl-ipc-handler.h \
	src/interfaces/gowl-tag-manager.h \
	src/interfaces/gowl-gap-provider.h \
	src/interfaces/gowl-bar-provider.h \
	src/interfaces/gowl-scratchpad-handler.h \
	src/interfaces/gowl-dropdown-provider.h \
	src/interfaces/gowl-swallow-handler.h \
	src/interfaces/gowl-sticky-handler.h \
	src/interfaces/gowl-cursor-provider.h \
	src/interfaces/gowl-wallpaper-provider.h \
	src/interfaces/gowl-lock-handler.h \
	src/interfaces/gowl-prefix-key-policy.h \
	src/interfaces/gowl-gesture-handler.h \
	src/interfaces/gowl-session-provider.h \
	src/interfaces/gowl-embed-renderer.h \
	src/interfaces/gowl-workspace-provider.h \
	src/interfaces/gowl-input-remapper.h \
	src/interfaces/gowl-input-observer.h \
	src/macro/gowl-macro.h \
	src/gabbrev/gowl-gabbrev.h \
	src/stickers/gowl-sticker-image.h \
	src/stickers/gowl-sticker-manifest.h \
	src/stickers/gowl-sticker.h \
	src/stickers/gowl-sticker-store.h \
	src/emoji/gowl-emoji.h \
	src/hotkey/gowl-hotkey.h \
	src/config/gowl-config.h \
	src/config/gowl-config-compiler.h \
	src/config/gowl-keybind.h \
	src/ipc/gowl-ipc.h \
	src/util/gowl-log.h \
	src/util/gowl-easing.h \
	src/util/gowl-fault-guard.h \
	src/util/gowl-subprocess.h \
	src/util/gowl-key-claims.h \
	src/util/gowl-filter.h \
	src/fx/gowl-fx.h \
	src/fx/gowl-fx-transition.h \
	src/tray/gowl-tray.h \
	src/menu/gowl-menu.h \
	src/util/gowl-systemd.h \
	src/util/gowl-wayland-socket.h \
	src/core/gowl-compositor.h \
	src/core/gowl-monitor.h \
	src/core/gowl-client.h \
	src/core/gowl-seat.h \
	src/core/gowl-app-class.h \
	src/core/gowl-file-transfer.h \
	src/core/gowl-keyboard-group.h \
	src/core/gowl-cursor.h \
	src/core/gowl-layer-surface.h \
	src/core/gowl-bar.h \
	src/core/gowl-session-lock.h \
	src/core/gowl-idle-manager.h \
	src/core/gowl-logind.h \
	src/core/gowl-edid.h \
	src/core/gowl-decor.h \
	src/core/gowl-static-prefix-key-policy.h \
	src/core/gowl-session-default.h \
	src/core/gowl-workspace.h \
	src/core/gowl-frame-workspace-manager.h \
	src/core/gowl-cairo-embed-renderer.h \
	src/core/gowl-gl-embed-renderer.h \
	src/core/gowl-mirror.h \
	src/protocols/gowl-ext-workspace.h

# yaml-glib sources (built-in dependency)
# Discovered, not listed.  A hand-picked list is fine while the copy is
# the submodule pinned beside it and silently wrong the moment
# YAMLGLIB_DIR points at a newer one: current yaml-glib grew a writer and
# a comment index, and the link failed on their symbols with nothing to
# say they were new files.
YAMLGLIB_SRCS := $(wildcard $(YAMLGLIB_DIR)/src/*.c)

# crispy sources (built-in dependency for C config compilation)
# Likewise discovered, minus two CLI-only files: main.c is crispy's entry
# point, and crispy-repl.c pulls in readline, which a compositor has no
# business linking for a REPL it never opens.  crispy's own LIB_SRCS has
# both; gowl wants the library without the front end.
#
# A future crispy file with an external dependency fails at link with its
# undefined symbols -- loudly, and naming the file.  That is the intended
# trade against a list that silently misses new sources.
CRISPY_SRCS := $(filter-out %/main.c %/crispy-repl.c, \
	$(wildcard $(CRISPY_DIR)/src/interfaces/*.c) \
	$(wildcard $(CRISPY_DIR)/src/core/*.c))

# Test sources
TEST_SRCS := $(wildcard tests/test-*.c)
# test-portal-eis-zones compiles the portal's EIS server, which needs libeis.
ifneq ($(LIBEIS_AVAILABLE),1)
TEST_SRCS := $(filter-out tests/test-portal-eis-zones.c,$(TEST_SRCS))
endif
# test-stickers-archive compiles gowl-sticker's archive code, which needs
# libarchive; without it there is no gowl-sticker to test either.
ifneq ($(shell $(PKG_CONFIG) --exists libarchive && echo 1),1)
TEST_SRCS := $(filter-out tests/test-stickers-archive.c,$(TEST_SRCS))
endif

# Source-level guard scripts.  These assert invariants no unit test can
# reach -- "this wlroots call has exactly one call site", "gowl links no
# rendering engine" -- and run before the compiled tests so a structural
# regression fails fast.
TEST_GUARDS := $(sort $(wildcard tests/test-*.sh))

# Module directories
MODULE_DIRS := $(wildcard modules/*/)
ifneq ($(MCP_AVAILABLE),1)
MODULE_DIRS := $(filter-out modules/mcp/,$(MODULE_DIRS))
endif

# Bar source files (standalone Wayland client)
BAR_SRCS := \
	src/bar/gowlbar-main.c \
	src/bar/gowlbar-app.c \
	src/bar/gowlbar-output.c \
	src/bar/gowlbar-config.c \
	src/bar/gowlbar-config-compiler.c \
	src/bar/gowlbar-widget.c \
	src/bar/gowlbar-ipc.c \
	src/bar/gowlbar-tag-widget.c \
	src/bar/gowlbar-layout-widget.c \
	src/bar/gowlbar-title-widget.c \
	src/bar/gowlbar-status-widget.c \
	src/bar/gowlbar-module.c \
	src/bar/gowlbar-module-manager.c \
	src/bar/interfaces/gowlbar-widget-provider.c \
	src/bar/interfaces/gowlbar-status-provider.c \
	src/bar/interfaces/gowlbar-click-handler.c \
	src/bar/interfaces/gowlbar-startup-handler.c \
	src/bar/interfaces/gowlbar-shutdown-handler.c

# Object files
LIB_OBJS := $(patsubst src/%.c,$(OBJDIR)/%.o,$(LIB_SRCS))

# Generated wayland-scanner private-code objects live at project
# root and need a dedicated path in the object tree.  Their
# dependency on the matching `-protocol.h' is already declared via
# the $(PROTO_HDRS) rule above.
LIB_OBJS += $(OBJDIR)/ext-workspace-v1-protocol.o
LIB_OBJS += $(OBJDIR)/gowl-input-capture-v1-protocol.o

# Keyed on the DIR variables, so an overridden (possibly absolute) path
# still lands its objects in the same place under OBJDIR.
YAMLGLIB_OBJS := $(patsubst $(YAMLGLIB_DIR)/%.c,$(OBJDIR)/deps/yaml-glib/%.o,$(YAMLGLIB_SRCS))
CRISPY_OBJS := $(patsubst $(CRISPY_DIR)/%.c,$(OBJDIR)/deps/crispy/%.o,$(CRISPY_SRCS))
MAIN_OBJ := $(OBJDIR)/main.o
BAR_OBJS := $(patsubst src/bar/%.c,$(OBJDIR)/bar/%.o,$(BAR_SRCS))
TEST_OBJS := $(patsubst tests/%.c,$(OBJDIR)/tests/%.o,$(TEST_SRCS))
TEST_BINS := $(patsubst tests/%.c,$(OUTDIR)/%,$(TEST_SRCS))

# Include build rules
include rules.mk

# Build the bar executable
bar: deps $(OUTDIR)/gowlbar

# Default target
all: deps lib gowl-bin bar
ifeq ($(BUILD_MODULES),1)
all: modules
endif
ifeq ($(BUILD_GIR),1)
all: gir
endif
ifeq ($(MCP_AVAILABLE),1)
all: gowl-mcp
endif
all: gowl-msg
all: gowl-lock

# gowl-hop, the live-migrating proxy: its rules live with it.
include tools/gowl-hop/hop.mk

# gowl-lock: the screen lock, as a program of its own -- what i3lock is
# to i3.  Links no libgowl: a Wayland client holding the session through
# ext-session-lock-v1, so the desktop stays hidden even if it crashes.
# Built only where PAM's headers are, since a lock that cannot
# authenticate is not one.
.PHONY: gowl-lock
gowl-lock: $(OUTDIR)/gowl-lock

$(OUTDIR)/gowl-lock: tools/gowl-lock/main.c \
                     tools/gowl-lock/lock-wayland.c \
                     tools/gowl-lock/lock-render.c \
                     tools/gowl-lock/lock-pam.c \
                     src/util/gowl-wallpaper-scale.c \
                     | $(OUTDIR)
	@if [ -f /usr/include/security/pam_appl.h ]; then \
		$(MAKE) -C tools/gowl-lock OUTDIR=$(abspath $(OUTDIR)) \
			SRCDIR=$(abspath src); \
	else \
		echo "skipping gowl-lock: pam-devel is not installed"; \
	fi

# gowl-msg: the socket's command-line client.  GLib and json-glib only; links no
# libgowl, so it can be installed on a machine that only drives gowl
# from outside.
.PHONY: gowl-msg
gowl-msg: $(OUTDIR)/gowl-msg

$(OUTDIR)/gowl-msg: tools/gowl-msg/gowl-msg.c | $(OUTDIR)
	$(MAKE) -C tools/gowl-msg OUTDIR=$(abspath $(OUTDIR))
ifeq ($(LIBEIS_AVAILABLE),1)
all: xdg-desktop-portal-gowl
endif

# gowl-sticker: the sticker library's command line (import/export of
# libresticker zips, authoring).  Links libgowl and libarchive; built
# when libarchive is there, skipped with a note otherwise -- the
# library, the menu and the stickers module do not need it.
.PHONY: gowl-sticker
gowl-sticker: $(OUTDIR)/gowl-sticker

$(OUTDIR)/gowl-sticker: tools/gowl-sticker/gowl-sticker.c \
                        tools/gowl-sticker/sticker-archive.c \
                        tools/gowl-sticker/sticker-archive.h \
                        $(OUTDIR)/$(LIB_SHARED_FULL) | $(OUTDIR)
	@if $(PKG_CONFIG) --exists libarchive; then \
		$(MAKE) -C tools/gowl-sticker OUTDIR=$(abspath $(OUTDIR)) \
			SRCDIR=$(abspath src) YAMLGLIB_DIR=$(abspath $(YAMLGLIB_DIR)) \
			VERSION=$(VERSION); \
	else \
		echo "skipping gowl-sticker: libarchive-devel is not installed"; \
	fi
all: gowl-sticker

# gowl-emoji: find emoji (search, groups, recents shared with the menu
# and cmacs) and insert one through the emoji module.  Links libgowl
# only, so it is always built.
.PHONY: gowl-emoji
gowl-emoji: $(OUTDIR)/gowl-emoji

$(OUTDIR)/gowl-emoji: tools/gowl-emoji/gowl-emoji.c \
                      $(wildcard src/emoji/*.h) \
                      $(OUTDIR)/$(LIB_SHARED_FULL) | $(OUTDIR)
	$(MAKE) -C tools/gowl-emoji OUTDIR=$(abspath $(OUTDIR)) \
		SRCDIR=$(abspath src) YAMLGLIB_DIR=$(abspath $(YAMLGLIB_DIR))
all: gowl-emoji

# gowl-sticker-manager: the GTK4 window over the sticker library, for a
# session without cmacs.  Built when gtk4, libadwaita and libarchive are
# all there; skipped with a note otherwise.
.PHONY: gowl-sticker-manager
gowl-sticker-manager: $(OUTDIR)/gowl-sticker-manager

$(OUTDIR)/gowl-sticker-manager: apps/sticker-manager/gowl-sticker-manager.c \
                                tools/gowl-sticker/sticker-archive.c \
                                $(OUTDIR)/$(LIB_SHARED_FULL) | $(OUTDIR)
	@if $(PKG_CONFIG) --exists gtk4 libadwaita-1 libarchive; then \
		$(MAKE) -C apps/sticker-manager OUTDIR=$(abspath $(OUTDIR)) \
			SRCDIR=$(abspath src) TOOLDIR=$(abspath tools/gowl-sticker) \
			YAMLGLIB_DIR=$(abspath $(YAMLGLIB_DIR)) VERSION=$(VERSION); \
	else \
		echo "skipping gowl-sticker-manager: needs gtk4-devel, libadwaita-devel and libarchive-devel"; \
	fi
all: gowl-sticker-manager

# Build dependencies (yaml-glib, crispy)
deps: $(YAMLGLIB_OBJS) $(CRISPY_OBJS)

# Build the library
lib: src/gowl-version.h $(OUTDIR)/$(LIB_STATIC) $(OUTDIR)/$(LIB_SHARED_FULL) $(OUTDIR)/gowl.pc

# Build the executable
gowl-bin: lib $(OUTDIR)/gowl

# Build GIR/typelib
gir: $(OUTDIR)/$(GIR_FILE) $(OUTDIR)/$(TYPELIB_FILE)

# Build gowl-mcp relay binary (only if MCP=1)
ifeq ($(MCP_AVAILABLE),1)
.PHONY: gowl-mcp
gowl-mcp: $(OUTDIR)/gowl-mcp

$(OUTDIR)/gowl-mcp: tools/gowl-mcp/gowl-mcp.c | $(OUTDIR)
	$(MAKE) -C tools/gowl-mcp OUTDIR=$(abspath $(OUTDIR))
endif

# xdg-desktop-portal-gowl: InputCapture, RemoteDesktop, Screenshot and
# ScreenCast portal backend.  Standalone binary (links no libgowl); built
# only when libeis is present.
#
# Every source and header is a prerequisite.  The list used to name four
# files, so a change to the ScreenCast half never rebuilt the binary and
# the portal tests ran against whatever was built last -- passing, against
# old code.  The tests are prerequisites of `test' for the same reason.
ifeq ($(LIBEIS_AVAILABLE),1)
.PHONY: xdg-desktop-portal-gowl
xdg-desktop-portal-gowl: $(OUTDIR)/xdg-desktop-portal-gowl
test: xdg-desktop-portal-gowl

PORTAL_SOURCES := $(filter-out %-protocol.c %-client-protocol.h, \
	$(wildcard tools/xdg-desktop-portal-gowl/*.c \
	           tools/xdg-desktop-portal-gowl/*.h)) \
	tools/xdg-desktop-portal-gowl/Makefile

$(OUTDIR)/xdg-desktop-portal-gowl: $(PORTAL_SOURCES) | $(OUTDIR)
	$(MAKE) -C tools/xdg-desktop-portal-gowl OUTDIR=$(abspath $(OUTDIR))
endif

# Build all modules
modules: lib $(OUTDIR)/modules
	@for dir in $(MODULE_DIRS); do \
		if [ -d "$$dir" ] && [ -f "$$dir/Makefile" ]; then \
			echo "Building module: $$(basename $$dir)"; \
			$(MAKE) -C "$$dir" -f Makefile -f ../dependencies.mk \
				OUTDIR=$(abspath $(OUTDIR)/modules) \
				LIBDIR=$(abspath $(OUTDIR)) \
				WLROOTS_PC=$(WLROOTS_PC) \
				CFLAGS="$(MODULE_CFLAGS)" \
				LDFLAGS="$(MODULE_LDFLAGS) -Wl,-rpath,$(abspath $(OUTDIR))" || exit $$?; \
		fi \
	done

# Build and run tests.
#
# `modules' is a prerequisite, not an assumption.  A dozen tests load
# real module .so files, and only four of those have a rule here that
# can build one -- the rest merely NAME the .so as a prerequisite, so an
# existing but stale file counted as up to date.  Change a field in
# struct _GowlMonitor and every module still on disk has the old
# offsets: test-tabbed read layout_symbol out of the middle of another
# field and failed with "[T]" != "[T2]", which reads as a layout bug and
# is an ABI mismatch.  modules/dependencies.mk already knows each module
# must rebuild when the core headers or libgowl change; this is what
# makes the test run ask.
ifeq ($(BUILD_MODULES),1)
test: modules
endif
test: lib $(TEST_BINS)
	@echo "Running source guards..."
	@for guard in $(TEST_GUARDS); do \
		sh $$guard || exit 1; \
	done
	@echo "Running tests..."
	@failed=0; \
	for test in $(TEST_BINS); do \
		echo "  Running $$(basename $$test)..."; \
		if LD_LIBRARY_PATH=$(OUTDIR) $$test; then \
			echo "    PASS"; \
		else \
			echo "    FAIL"; \
			failed=$$((failed + 1)); \
		fi \
	done; \
	if [ $$failed -gt 0 ]; then \
		echo "$$failed test(s) failed"; \
		exit 1; \
	else \
		echo "All tests passed"; \
	fi

# Build the actual plugin for animation tests; libgowl contains no engine.
$(OUTDIR)/modules/animation.so: $(filter-out $(OUTDIR)/modules/animation.so,$(wildcard modules/animation/*)) $(OUTDIR)/$(LIB_SHARED_FULL) | $(OUTDIR)/modules
	$(MAKE) -C modules/animation OUTDIR=$(abspath $(OUTDIR)/modules) LIBDIR=$(abspath $(OUTDIR)) WLROOTS_PC=$(WLROOTS_PC) CFLAGS="$(MODULE_CFLAGS)" LDFLAGS="$(MODULE_LDFLAGS) -Wl,-rpath,$(abspath $(OUTDIR))"

# The cube's GL path is only testable against a real renderer, and the
# renderer only exists at run time -- so the test links the plugin itself
# rather than a copy of its objects.
$(OUTDIR)/modules/cube.so: $(filter-out $(OUTDIR)/modules/cube.so,$(wildcard modules/cube/*)) $(OUTDIR)/$(LIB_SHARED_FULL) | $(OUTDIR)/modules
	$(MAKE) -C modules/cube OUTDIR=$(abspath $(OUTDIR)/modules) LIBDIR=$(abspath $(OUTDIR)) WLROOTS_PC=$(WLROOTS_PC) CFLAGS="$(MODULE_CFLAGS)" LDFLAGS="$(MODULE_LDFLAGS) -Wl,-rpath,$(abspath $(OUTDIR))"

$(OUTDIR)/test-cube-render: $(OUTDIR)/modules/cube.so
$(OUTDIR)/test-cube-render: TEST_LDFLAGS += -L$(OUTDIR)/modules -l:cube.so -Wl,-rpath,$(abspath $(OUTDIR)/modules)


$(OUTDIR)/test-animation $(OUTDIR)/test-animation-scene: $(OUTDIR)/modules/animation.so
$(OUTDIR)/test-animation $(OUTDIR)/test-animation-scene: TEST_LDFLAGS += -L$(OUTDIR)/modules -l:animation.so -Wl,-rpath,$(abspath $(OUTDIR)/modules)
$(OBJDIR)/tests/test-animation-scene.o: TEST_CFLAGS += -DGOWL_TEST_ANIMATION_MODULE='"$(abspath $(OUTDIR)/modules/animation.so)"'

# Build individual test binaries
$(OUTDIR)/test-animation-scene: TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs pixman-1)

# test-ipc speaks to the headless compositor's socket as a plain client.
$(OUTDIR)/test-ipc: TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs gio-unix-2.0 json-glib-1.0)
$(OBJDIR)/tests/test-ipc.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags gio-unix-2.0 json-glib-1.0)
# test-gowl-msg runs the real gowl-msg against a socket that never answers.
$(OUTDIR)/test-gowl-msg: $(OUTDIR)/gowl-msg
$(OUTDIR)/test-gowl-msg: TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs gio-unix-2.0)
$(OBJDIR)/tests/test-gowl-msg.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags gio-unix-2.0) -DGOWL_TEST_GOWL_MSG='"$(abspath $(OUTDIR)/gowl-msg)"'
$(OBJDIR)/tests/test-file-transfer.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags gio-unix-2.0)
$(OUTDIR)/test-file-transfer: TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs gio-unix-2.0)

# test-protocols connects a real Wayland client to the headless
# compositor to read its registry.
# The fullscreen test drives a real xdg-shell toplevel, so it links the
# client-side protocol code as well.
$(OUTDIR)/test-protocols: $(OBJDIR)/bar/xdg-shell-protocol.o
$(OBJDIR)/tests/test-protocols.o: xdg-shell-client-protocol.h

# test-ext-workspace is a bar: a raw ext-workspace-v1 client on the
# test's own thread.  The interfaces come from the same private code
# libgowl is built with; only the client header is generated for it.
$(OUTDIR)/test-ext-workspace: $(OBJDIR)/ext-workspace-v1-protocol.o
$(OBJDIR)/tests/test-ext-workspace.o: ext-workspace-v1-client-protocol.h
$(OUTDIR)/test-ext-workspace: TEST_LDFLAGS += $(OBJDIR)/ext-workspace-v1-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-ext-workspace.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
ext-workspace-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/staging/ext-workspace/ext-workspace-v1.xml $@

# test-lock-input is a real ext-session-lock-v1 client in a headless
# compositor: it takes the lock and has to receive an injected key.
# The screenlock module is the other kind of lock it is tried against.
$(OUTDIR)/test-lock-input: $(OBJDIR)/tests/ext-session-lock-v1-protocol.o $(OUTDIR)/modules/screenlock.so
$(OBJDIR)/tests/test-lock-input.o: ext-session-lock-v1-client-protocol.h
$(OUTDIR)/test-lock-input: TEST_LDFLAGS += $(OBJDIR)/tests/ext-session-lock-v1-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-lock-input.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client) -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

# test-capture-lock is a screen-share client in a headless compositor:
# it captures a window over ext-image-copy-capture, the session locks,
# and the share has to be stopped (gowl#387 / VENTURE #387).  The three
# capture protocols' client code is generated for the test alone.
CAPTURE_LOCK_XML_DIR := $(WAYLAND_PROTOCOLS_DIR)/staging
CAPTURE_LOCK_PROTO := $(OBJDIR)/tests/xdg-shell-protocol.o \
                      $(OBJDIR)/tests/ext-foreign-toplevel-list-v1-protocol.o \
                      $(OBJDIR)/tests/ext-image-capture-source-v1-protocol.o \
                      $(OBJDIR)/tests/ext-image-copy-capture-v1-protocol.o
$(OUTDIR)/test-capture-lock: $(CAPTURE_LOCK_PROTO)
$(OBJDIR)/tests/test-capture-lock.o: xdg-shell-client-protocol.h \
                                     ext-foreign-toplevel-list-v1-client-protocol.h \
                                     ext-image-capture-source-v1-client-protocol.h \
                                     ext-image-copy-capture-v1-client-protocol.h
$(OUTDIR)/test-capture-lock: TEST_LDFLAGS += $(CAPTURE_LOCK_PROTO) $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-capture-lock.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
ext-foreign-toplevel-list-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header $(CAPTURE_LOCK_XML_DIR)/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml $@
ext-foreign-toplevel-list-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code $(CAPTURE_LOCK_XML_DIR)/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml $@
ext-image-capture-source-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header $(CAPTURE_LOCK_XML_DIR)/ext-image-capture-source/ext-image-capture-source-v1.xml $@
ext-image-capture-source-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code $(CAPTURE_LOCK_XML_DIR)/ext-image-capture-source/ext-image-capture-source-v1.xml $@
ext-image-copy-capture-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header $(CAPTURE_LOCK_XML_DIR)/ext-image-copy-capture/ext-image-copy-capture-v1.xml $@
ext-image-copy-capture-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code $(CAPTURE_LOCK_XML_DIR)/ext-image-copy-capture/ext-image-copy-capture-v1.xml $@
$(OBJDIR)/tests/ext-%-v1-protocol.o: ext-%-v1-protocol.c ext-%-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@

# test-input-capture-zones is the portal's side of the capture protocol:
# a real client that watches the zones while outputs rotate and hotplug.
$(OUTDIR)/test-input-capture-zones: $(OBJDIR)/tests/gowl-input-capture-v1-protocol.o
$(OBJDIR)/tests/test-input-capture-zones.o: gowl-input-capture-v1-client-protocol.h
$(OUTDIR)/test-input-capture-zones: TEST_LDFLAGS += $(OBJDIR)/tests/gowl-input-capture-v1-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-input-capture-zones.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)

# test-portal-eis-zones includes the portal's portal-eis.c directly.
$(OBJDIR)/tests/test-portal-eis-zones.o: tools/xdg-desktop-portal-gowl/portal-eis.c tools/xdg-desktop-portal-gowl/portal-eis.h
$(OBJDIR)/tests/test-portal-eis-zones.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags libeis-1.0 xkbcommon gio-unix-2.0) \
	$(shell $(PKG_CONFIG) --atleast-version=1.6 libeis-1.0 && echo -DGOWL_HAVE_EIS_SEAT_DEVICE_REQUESTED=1)
$(OUTDIR)/test-portal-eis-zones: TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs libeis-1.0 xkbcommon gio-unix-2.0)

# test-pointer-lock is a real pointer-constraints client: it maps a
# toplevel, locks the pointer and counts what the compositor sends.
POINTER_LOCK_PROTO := $(OBJDIR)/tests/pointer-constraints-unstable-v1-protocol.o \
                      $(OBJDIR)/tests/relative-pointer-unstable-v1-protocol.o \
                      $(OBJDIR)/tests/xdg-shell-protocol.o
$(OUTDIR)/test-pointer-lock: $(POINTER_LOCK_PROTO)
$(OBJDIR)/tests/test-pointer-lock.o: pointer-constraints-unstable-v1-client-protocol.h \
                                     relative-pointer-unstable-v1-client-protocol.h \
                                     xdg-shell-client-protocol.h
$(OUTDIR)/test-pointer-lock: TEST_LDFLAGS += $(POINTER_LOCK_PROTO) $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-pointer-lock.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
# test-pointer-confine-live drives the compositor's own confinement
# against the same kind of client, and loads the real windowrules
# module for the `confine-pointer' rule.
$(OUTDIR)/test-pointer-confine-live: $(POINTER_LOCK_PROTO) $(OUTDIR)/modules/windowrules.so
$(OBJDIR)/tests/test-pointer-confine-live.o: pointer-constraints-unstable-v1-client-protocol.h \
                                             relative-pointer-unstable-v1-client-protocol.h \
                                             xdg-shell-client-protocol.h
$(OUTDIR)/test-pointer-confine-live: TEST_LDFLAGS += $(POINTER_LOCK_PROTO) $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-pointer-confine-live.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client) \
	-DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
# test-macro-targeted-key is a real client too: two toplevels and a
# keyboard, to see which window a targeted key actually reaches.
# test-macro-examples runs the shipped macros against the same client.
$(OUTDIR)/test-macro-targeted-key $(OUTDIR)/test-macro-examples: $(OBJDIR)/tests/xdg-shell-protocol.o
$(OBJDIR)/tests/test-macro-targeted-key.o $(OBJDIR)/tests/test-macro-examples.o: xdg-shell-client-protocol.h tests/macro-test-client.h
$(OUTDIR)/test-macro-targeted-key $(OUTDIR)/test-macro-examples: TEST_LDFLAGS += $(OBJDIR)/tests/xdg-shell-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-macro-targeted-key.o $(OBJDIR)/tests/test-macro-examples.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
# test-seat-injection is the same client, recording the modifiers, the
# locks and the keymap every synthetic key arrived under.
$(OUTDIR)/test-seat-injection: $(OBJDIR)/tests/xdg-shell-protocol.o
$(OBJDIR)/tests/test-seat-injection.o: xdg-shell-client-protocol.h tests/macro-test-client.h
$(OUTDIR)/test-seat-injection: TEST_LDFLAGS += $(OBJDIR)/tests/xdg-shell-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-seat-injection.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
# test-broadcast-delivery: the same client (now also recording clicks),
# three toplevels, a keyboard and a pointer plugged in through the
# backend, and the real broadcast.so.
$(OUTDIR)/test-broadcast-delivery: $(OBJDIR)/tests/xdg-shell-protocol.o $(OUTDIR)/modules/broadcast.so
$(OBJDIR)/tests/test-broadcast-delivery.o: xdg-shell-client-protocol.h tests/macro-test-client.h
$(OUTDIR)/test-broadcast-delivery: TEST_LDFLAGS += $(OBJDIR)/tests/xdg-shell-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-broadcast-delivery.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client) -DGOWL_TEST_BROADCAST_MODULE='"$(abspath $(OUTDIR)/modules/broadcast.so)"'
# test-ipc-rpc: the wire protocol against two real toplevels (the macro
# rig's client) and a socket connection from the test process.
# It loads the real macro.so for the module commands refused while
# locked.
$(OUTDIR)/test-ipc-rpc: $(OBJDIR)/tests/xdg-shell-protocol.o $(OUTDIR)/modules/macro.so
$(OBJDIR)/tests/test-ipc-rpc.o: xdg-shell-client-protocol.h tests/macro-test-client.h
$(OUTDIR)/test-ipc-rpc: TEST_LDFLAGS += $(OBJDIR)/tests/xdg-shell-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client gio-unix-2.0 json-glib-1.0)
$(OBJDIR)/tests/test-ipc-rpc.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client gio-unix-2.0 json-glib-1.0) -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
# test-ipc-selection: window.selection and the deferred answer it rides
# on, against the macro rig's client with a text-input-v3 field that
# reports its text and content type.
IPC_SELECTION_TEST_PROTO := $(OBJDIR)/tests/xdg-shell-protocol.o $(OBJDIR)/tests/text-input-unstable-v3-protocol.o
$(OUTDIR)/test-ipc-selection: $(IPC_SELECTION_TEST_PROTO)
$(OBJDIR)/tests/test-ipc-selection.o: xdg-shell-client-protocol.h text-input-unstable-v3-client-protocol.h tests/macro-test-client.h
$(OUTDIR)/test-ipc-selection: TEST_LDFLAGS += $(IPC_SELECTION_TEST_PROTO) $(shell $(PKG_CONFIG) --libs wayland-client gio-unix-2.0 json-glib-1.0)
$(OBJDIR)/tests/test-ipc-selection.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client gio-unix-2.0 json-glib-1.0)
$(OUTDIR)/test-protocols: TEST_LDFLAGS += $(OBJDIR)/bar/xdg-shell-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-protocols.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)

# test-x11-popup-focus is a real X11 client under the compositor's own
# Xwayland: it maps a toplevel and an override-redirect menu over it,
# drives the pointer onto the menu, and asks the X server who has the
# keyboard.  test-x11-unmanaged-decoration flips windows' override-
# redirect bit around map and unmap with roundcorners loaded.
# test-x11-clipboard copies both ways across a lazy Xwayland restart
# (about fifteen seconds: it waits out Xwayland's idle exit).  Without
# xcb they build as a skip.
X11_TESTS := $(OUTDIR)/test-x11-popup-focus $(OUTDIR)/test-x11-windows $(OUTDIR)/test-x11-unmanaged-decoration $(OUTDIR)/test-broadcast-x11 $(OUTDIR)/test-x11-clipboard
X11_TEST_OBJS := $(OBJDIR)/tests/test-x11-popup-focus.o $(OBJDIR)/tests/test-x11-windows.o $(OBJDIR)/tests/test-x11-unmanaged-decoration.o $(OBJDIR)/tests/test-broadcast-x11.o $(OBJDIR)/tests/test-x11-clipboard.o
$(X11_TEST_OBJS): tests/x11-rig.h
# test-broadcast-x11 also loads the real broadcast.so.
$(OUTDIR)/test-broadcast-x11: $(OUTDIR)/modules/broadcast.so
$(OBJDIR)/tests/test-broadcast-x11.o: TEST_CFLAGS += -DGOWL_TEST_BROADCAST_MODULE='"$(abspath $(OUTDIR)/modules/broadcast.so)"'
ifeq ($(XWAYLAND_AVAILABLE),1)
$(X11_TESTS): TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs xcb xcb-icccm)
$(X11_TEST_OBJS): TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags xcb xcb-icccm)
endif

$(OUTDIR)/test-%: $(OBJDIR)/tests/test-%.o $(OUTDIR)/$(LIB_SHARED_FULL)
	$(CC) -o $@ $< $(TEST_LDFLAGS)

# Check dependencies
check-deps:
	@echo "Checking dependencies..."
	@for dep in $(DEPS_REQUIRED); do \
		if $(PKG_CONFIG) --exists $$dep; then \
			ver=$$($(PKG_CONFIG) --modversion $$dep 2>/dev/null); \
			echo "  $$dep: OK ($$ver)"; \
		else \
			echo "  $$dep: MISSING"; \
		fi \
	done
	@echo ""
	@echo "Optional dependencies (XWayland):"
	@for dep in xcb xcb-icccm; do \
		if $(PKG_CONFIG) --exists $$dep; then \
			ver=$$($(PKG_CONFIG) --modversion $$dep 2>/dev/null); \
			echo "  $$dep: OK ($$ver)"; \
		else \
			echo "  $$dep: MISSING"; \
		fi \
	done
	@echo ""
	@echo "Optional dependencies (MCP=1):"
	@for dep in libsoup-3.0 libdex-1 libpng; do \
		if $(PKG_CONFIG) --exists $$dep; then \
			ver=$$($(PKG_CONFIG) --modversion $$dep 2>/dev/null); \
			echo "  $$dep: OK ($$ver)"; \
		else \
			echo "  $$dep: MISSING"; \
		fi \
	done

# Fedora package names for MCP dependencies
FEDORA_DEPS_MCP := libsoup3-devel libdex-devel libpng-devel

# Install dependencies (Fedora 41+)
install-deps:
	@echo "Installing gowl dependencies (Fedora)..."
	sudo dnf install -y \
		gcc make pkg-config \
		glib2-devel \
		json-glib-devel \
		wayland-devel \
		wayland-protocols-devel \
		wlroots-devel \
		libxkbcommon-devel \
		libinput-devel \
		libyaml-devel \
		gobject-introspection-devel \
		libxcb-devel \
		xcb-util-wm-devel \
		xorg-x11-server-Xwayland \
		libdrm-devel \
		pixman-devel \
		pango-devel \
		cairo-devel \
		pam-devel \
		gdk-pixbuf2-devel \
		libasan libubsan \
		libdecor-devel \
		libeis-devel \
		$(if $(filter 1,$(MCP)),$(FEDORA_DEPS_MCP))

# Install a debug .desktop session file pointing at the local debug build
.PHONY: install-debug-session
install-debug-session: $(OUTDIR)/gowl
	@echo "Installing debug session file..."
	@$(MKDIR_P) $(DESTDIR)$(DATADIR)/wayland-sessions
	@printf '%s\n' \
		'[Desktop Entry]' \
		'Name=Gowl (Debug)' \
		'Comment=Gowl debug build from $(CURDIR)' \
		'Exec=$(CURDIR)/build/debug/gowl --debug' \
		'Type=Application' \
		'Icon=gowl' \
		'DesktopNames=gowl' \
		> $(DESTDIR)$(DATADIR)/wayland-sessions/gowl-debug.desktop
	@echo "Installed: $(DESTDIR)$(DATADIR)/wayland-sessions/gowl-debug.desktop"
	@echo "  Exec: $(CURDIR)/build/debug/gowl --debug"

# emoji-data: regenerate the compiled-in emoji table
# (src/emoji/gowl-emoji-data.inc) from the vendored Unicode files under
# data/emoji.  The output is checked in; tests/test-emoji-data.sh fails
# when it no longer matches its inputs.
.PHONY: emoji-data
emoji-data:
	tools/gowl-emoji-gen.sh

# Help target
.PHONY: help
help:
	@echo "Gowl - GObject Wayland Compositor"
	@echo ""
	@echo "Build targets:"
	@echo "  all          - Build library, executable, bar, and modules (default)"
	@echo "  lib          - Build static and shared libraries"
	@echo "  gowl-bin     - Build the gowl executable"
	@echo "  bar          - Build the gowlbar status bar"
	@echo "  gir          - Generate GObject Introspection data"
	@echo "  emoji-data   - Regenerate the emoji table from data/emoji"
	@echo "  modules      - Build all modules"
	@echo "  test         - Build and run the test suite"
	@echo "  install      - Install to PREFIX ($(PREFIX))"
	@echo "  uninstall    - Remove installed files"
	@echo "  install-skills   - Install the agent skills (skills/*) to SKILLS_DIR"
	@echo "                     ($(SKILLS_DIR)); SKILLS_LINK=1 symlinks instead"
	@echo "  uninstall-skills - Remove them again"
	@echo "  clean        - Remove build artifacts"
	@echo "  clean-all    - Remove all build directories"
	@echo ""
	@echo "Build options (set on command line):"
	@echo "  DEBUG=1          - Enable debug build"
	@echo "  ASAN=1           - Enable AddressSanitizer"
	@echo "  PREFIX=path      - Set installation prefix"
	@echo "  BUILD_GIR=0      - Disable GIR generation"
	@echo "  BUILD_TESTS=0    - Disable test building"
	@echo "  BUILD_XWAYLAND=0 - Disable XWayland support"
	@echo "  MCP=1            - Enable MCP server module (AI compositor control)"
	@echo ""
	@echo "Utility targets:"
	@echo "  check-deps            - Check for required dependencies"
	@echo "  install-deps          - Install dependencies (Fedora dnf)"
	@echo "  install-debug-session - Install a .desktop session file for the local debug build"
	@echo "  show-config           - Show current build configuration"
	@echo "  help                  - Show this help message"

# Dependency tracking
# Which copy the vendored objects under OBJDIR were built from.
#
# Object paths are fixed regardless of YAMLGLIB_DIR / CRISPY_DIR, so switching copies leaves
# objects -- and .d files -- describing the other one.  A stale .d naming
# a source that no longer exists makes make fail during graph
# construction with "No rule to make target", before any recipe could
# have cleaned it up.  Hence a parse-time check rather than a rule:
# `-include' of the .d files happens at parse time too, and this has to
# win that race.
_yaml-glib_stamp := $(OBJDIR)/deps/.yaml-glib-dir
_yaml-glib_prev := $(shell cat $(_yaml-glib_stamp) 2>/dev/null)
ifneq ($(_yaml-glib_prev),$(YAMLGLIB_DIR))
$(shell rm -rf $(OBJDIR)/deps/yaml-glib)
$(shell mkdir -p $(dir $(_yaml-glib_stamp)) && printf '%s' '$(YAMLGLIB_DIR)' > $(_yaml-glib_stamp))
endif

_crispy_stamp := $(OBJDIR)/deps/.crispy-dir
_crispy_prev := $(shell cat $(_crispy_stamp) 2>/dev/null)
ifneq ($(_crispy_prev),$(CRISPY_DIR))
$(shell rm -rf $(OBJDIR)/deps/crispy)
$(shell mkdir -p $(dir $(_crispy_stamp)) && printf '%s' '$(CRISPY_DIR)' > $(_crispy_stamp))
endif

-include $(LIB_OBJS:.o=.d)
-include $(MAIN_OBJ:.o=.d)
# Test objects too.  Without this a test that #includes a pure translation
# unit from a module -- test-cube.c does, so the planner can be checked
# without loading a plugin -- keeps its stale object after that unit
# changes, and reports the OLD behaviour as passing.
-include $(TEST_OBJS:.o=.d)

# ... and the objects have to survive to be compared against those
# dependencies.  make treats them as intermediate and deletes them after
# linking, which throws away the very timestamps the .d files describe.
.PRECIOUS: $(OBJDIR)/tests/%.o

$(OUTDIR)/modules/tile.so $(OUTDIR)/modules/monocle.so $(OUTDIR)/modules/float.so $(OUTDIR)/modules/scrolling.so $(OUTDIR)/modules/centeredmaster.so $(OUTDIR)/modules/fibonacci.so: $(OUTDIR)/$(LIB_SHARED_FULL) | $(OUTDIR)/modules
	$(MAKE) -C modules/$(basename $(notdir $@)) OUTDIR=$(abspath $(OUTDIR)/modules) LIBDIR=$(abspath $(OUTDIR)) WLROOTS_PC=$(WLROOTS_PC) CFLAGS="$(MODULE_CFLAGS)" LDFLAGS="$(MODULE_LDFLAGS) -Wl,-rpath,$(abspath $(OUTDIR))"
$(OUTDIR)/test-layout: $(addprefix $(OUTDIR)/modules/,tile.so monocle.so float.so scrolling.so)
$(OUTDIR)/test-layout: TEST_LDFLAGS += -L$(OUTDIR)/modules -l:tile.so -l:monocle.so -l:float.so -Wl,-rpath,$(abspath $(OUTDIR)/modules)
# The tile tests stub gowl_compositor_place_client() (placement needs a
# scene); exported, so tile.so binds to the stub instead of libgowl's.
$(OUTDIR)/test-layout: TEST_LDFLAGS += -Wl,--export-dynamic

# The bar module's configuration is asserted against the real module:
# it loads and configures without a compositor, so what a given
# configuration actually produces is testable here.
$(OUTDIR)/test-bar-module: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-module.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"'
# Bar slots (pushed bar items) through the same module, the same way.
$(OUTDIR)/test-bar-slots: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-slots.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"'
$(OUTDIR)/test-tray-menu-panel: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-tray-menu-panel.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"'

# The scratchpad module against the real .so, the same way: membership,
# commands and settings need no started compositor, so what each command
# does is asserted here rather than by logging in and pressing keys.
$(OUTDIR)/test-scratchpad-module: $(OUTDIR)/modules/scratchpad.so
$(OBJDIR)/tests/test-scratchpad-module.o: TEST_CFLAGS += -DGOWL_TEST_SCRATCHPAD_MODULE='"$(abspath $(OUTDIR)/modules/scratchpad.so)"'
$(OBJDIR)/tests/test-stickers-archive.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags libarchive json-glib-1.0) -Itools/gowl-sticker
$(OBJDIR)/tests/test-stickers-archive.o: tools/gowl-sticker/sticker-archive.c tools/gowl-sticker/sticker-archive.h
$(OUTDIR)/test-stickers-archive: TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs libarchive json-glib-1.0)
$(OUTDIR)/test-stickers-module: $(OUTDIR)/modules/stickers.so
$(OBJDIR)/tests/test-stickers-module.o: TEST_CFLAGS += -DGOWL_TEST_STICKERS_MODULE='"$(abspath $(OUTDIR)/modules/stickers.so)"'
$(OUTDIR)/test-emoji-module: $(OUTDIR)/modules/emoji.so
$(OBJDIR)/tests/test-emoji-module.o: TEST_CFLAGS += -DGOWL_TEST_EMOJI_MODULE='"$(abspath $(OUTDIR)/modules/emoji.so)"'

# Per-device input remapping against the real module in a headless
# compositor: software keyboards and pointers plugged into the backend,
# keys pressed on the device itself, outputs watched where the pipeline
# ends.  Its own Makefile builds it (json-glib, wayland-server).
$(OUTDIR)/test-input-remap-claim: $(OUTDIR)/modules/inputremap.so $(OUTDIR)/modules/clipboard.so
$(OUTDIR)/test-clipboard-history: $(OUTDIR)/modules/clipboard.so
$(OBJDIR)/tests/test-clipboard-history.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
$(OBJDIR)/tests/test-input-remap-claim.o: TEST_CFLAGS += -DGOWL_TEST_INPUTREMAP_MODULE='"$(abspath $(OUTDIR)/modules/inputremap.so)"' -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
# Game controllers end to end: a uinput source pad read by the core, a
# keypad driving a uinput virtual pad through the real module.  Skips
# itself where /dev/uinput is not writable.
$(OUTDIR)/test-input-remap-gamepad: $(OUTDIR)/modules/inputremap.so
$(OBJDIR)/tests/test-input-remap-gamepad.o: TEST_CFLAGS += -DGOWL_TEST_INPUTREMAP_MODULE='"$(abspath $(OUTDIR)/modules/inputremap.so)"'
# The engine test includes the module's pure rule engine directly.
$(OBJDIR)/tests/test-input-remap-engine.o: modules/inputremap/gowl-inputremap-engine.c modules/inputremap/gowl-inputremap-engine.h
# An interactive resize paced to the client: a real Wayland client that
# can hold its acks, against a headless compositor.
$(OUTDIR)/test-interactive-resize: $(OBJDIR)/tests/xdg-shell-protocol.o
$(OBJDIR)/tests/test-interactive-resize.o: xdg-shell-client-protocol.h
$(OUTDIR)/test-interactive-resize: TEST_LDFLAGS += $(OBJDIR)/tests/xdg-shell-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-interactive-resize.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
# The pointer's grabs (implicit, move/resize, a window's own move
# request, a drop) with real xdg clients that hold a wl_pointer.
# It drives a pen too, and one of its windows binds tablet-v2.
# It also owns the clipboard three ways (wl_data_device, primary
# selection, wlr data-control) for the selection-owner queries.
POINTER_GRAB_PROTO := $(OBJDIR)/tests/xdg-shell-protocol.o \
                      $(OBJDIR)/tests/tablet-unstable-v2-protocol.o \
                      $(OBJDIR)/tests/primary-selection-unstable-v1-protocol.o \
                      $(OBJDIR)/tests/wlr-data-control-unstable-v1-protocol.o
$(OUTDIR)/test-pointer-grab: $(POINTER_GRAB_PROTO)
$(OBJDIR)/tests/test-pointer-grab.o: xdg-shell-client-protocol.h tablet-unstable-v2-client-protocol.h \
                                     primary-selection-unstable-v1-client-protocol.h \
                                     wlr-data-control-unstable-v1-client-protocol.h
$(OUTDIR)/test-pointer-grab: TEST_LDFLAGS += $(POINTER_GRAB_PROTO) $(shell $(PKG_CONFIG) --libs wayland-client)
primary-selection-unstable-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/primary-selection/primary-selection-unstable-v1.xml $@
primary-selection-unstable-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/primary-selection/primary-selection-unstable-v1.xml $@
$(OBJDIR)/tests/primary-selection-unstable-v1-protocol.o: primary-selection-unstable-v1-protocol.c primary-selection-unstable-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@
# wlr-data-control is vendored in protocols/, as wlr-layer-shell is.
wlr-data-control-unstable-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		protocols/wlr-data-control-unstable-v1.xml $@
wlr-data-control-unstable-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		protocols/wlr-data-control-unstable-v1.xml $@
$(OBJDIR)/tests/wlr-data-control-unstable-v1-protocol.o: wlr-data-control-unstable-v1-protocol.c wlr-data-control-unstable-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@
tablet-unstable-v2-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/tablet/tablet-unstable-v2.xml $@
tablet-unstable-v2-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/tablet/tablet-unstable-v2.xml $@
$(OBJDIR)/tests/tablet-unstable-v2-protocol.o: tablet-unstable-v2-protocol.c tablet-unstable-v2-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@
$(OBJDIR)/tests/test-pointer-grab.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
# A sandboxed client (wp_security_context_v1, as Flatpak makes one)
# against the global filter.
$(OUTDIR)/test-security-context: $(OBJDIR)/tests/security-context-v1-protocol.o
$(OBJDIR)/tests/test-security-context.o: security-context-v1-client-protocol.h
$(OUTDIR)/test-security-context: TEST_LDFLAGS += $(OBJDIR)/tests/security-context-v1-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-security-context.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
security-context-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/staging/security-context/security-context-v1.xml $@
security-context-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/staging/security-context/security-context-v1.xml $@
$(OBJDIR)/tests/security-context-v1-protocol.o: security-context-v1-protocol.c security-context-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@
# test-swallow: the real swallow.so, the macro rig's client as the
# terminal and hop-test-client, spawned by the test, as its child.
$(OUTDIR)/test-swallow: $(OBJDIR)/tests/xdg-shell-protocol.o $(OUTDIR)/modules/swallow.so $(OUTDIR)/hop-test-client
$(OBJDIR)/tests/test-swallow.o: xdg-shell-client-protocol.h tests/macro-test-client.h
$(OUTDIR)/test-swallow: TEST_LDFLAGS += $(OBJDIR)/tests/xdg-shell-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-swallow.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client) -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"' -DGOWL_TEST_BIN_DIR='"$(abspath $(OUTDIR))"'
# test-floatdesk-drag: a real client dragged on a floating desktop with
# the real floatdesk.so.
$(OUTDIR)/test-floatdesk-drag: $(OBJDIR)/tests/xdg-shell-protocol.o $(OUTDIR)/modules/floatdesk.so
$(OBJDIR)/tests/test-floatdesk-drag.o: xdg-shell-client-protocol.h tests/macro-test-client.h
$(OUTDIR)/test-floatdesk-drag: TEST_LDFLAGS += $(OBJDIR)/tests/xdg-shell-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-floatdesk-drag.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client) -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
# test-recording-window: a WINDOW recording whose window closes, with
# the real recording.so and the macro rig's client.
$(OUTDIR)/test-recording-window: $(OBJDIR)/tests/xdg-shell-protocol.o $(OUTDIR)/modules/recording.so
$(OBJDIR)/tests/test-recording-window.o: xdg-shell-client-protocol.h tests/macro-test-client.h
$(OUTDIR)/test-recording-window: TEST_LDFLAGS += $(OBJDIR)/tests/xdg-shell-protocol.o $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-recording-window.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client) -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
# test-lifecycle: windows, layer surfaces, outputs and the lock coming
# and going, with a real client on the test's own thread (xdg-shell,
# layer-shell, ext-session-lock) and the IPC called in process.
LIFECYCLE_PROTO := $(OBJDIR)/tests/xdg-shell-protocol.o \
                   $(OBJDIR)/tests/wlr-layer-shell-unstable-v1-protocol.o \
                   $(OBJDIR)/tests/ext-session-lock-v1-protocol.o
$(OUTDIR)/test-lifecycle: $(LIFECYCLE_PROTO)
$(OBJDIR)/tests/test-lifecycle.o: xdg-shell-client-protocol.h \
                                  wlr-layer-shell-unstable-v1-client-protocol.h \
                                  ext-session-lock-v1-client-protocol.h
$(OUTDIR)/test-lifecycle: TEST_LDFLAGS += $(LIFECYCLE_PROTO) $(shell $(PKG_CONFIG) --libs wayland-client json-glib-1.0)
$(OBJDIR)/tests/test-lifecycle.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client json-glib-1.0)
# The tabbed strip and the scrolling layout's minimum size are checked
# against the real modules.
$(OUTDIR)/test-lifecycle: $(OUTDIR)/modules/tabbed.so $(OUTDIR)/modules/scrolling.so
$(OBJDIR)/tests/test-lifecycle.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
$(OBJDIR)/tests/wlr-layer-shell-unstable-v1-protocol.o: wlr-layer-shell-unstable-v1-protocol.c wlr-layer-shell-unstable-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@
# test-surfaces: client surface lifecycle -- decorations, popups
# (offset, reposition, destroyed unshown), xdg-activation tokens and
# layer-surface focus and signals -- with a real client on the test's
# own thread.
SURFACES_PROTO := $(OBJDIR)/tests/xdg-shell-protocol.o \
                  $(OBJDIR)/tests/wlr-layer-shell-unstable-v1-protocol.o \
                  $(OBJDIR)/tests/xdg-decoration-unstable-v1-protocol.o \
                  $(OBJDIR)/tests/xdg-activation-v1-protocol.o
$(OUTDIR)/test-surfaces: $(SURFACES_PROTO)
$(OBJDIR)/tests/test-surfaces.o: xdg-shell-client-protocol.h \
                                 wlr-layer-shell-unstable-v1-client-protocol.h \
                                 xdg-decoration-unstable-v1-client-protocol.h \
                                 xdg-activation-v1-client-protocol.h
$(OUTDIR)/test-surfaces: TEST_LDFLAGS += $(SURFACES_PROTO) $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-surfaces.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
xdg-decoration-unstable-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml $@
xdg-decoration-unstable-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml $@
$(OBJDIR)/tests/xdg-decoration-unstable-v1-protocol.o: xdg-decoration-unstable-v1-protocol.c xdg-decoration-unstable-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@
xdg-activation-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/staging/xdg-activation/xdg-activation-v1.xml $@
xdg-activation-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/staging/xdg-activation/xdg-activation-v1.xml $@
$(OBJDIR)/tests/xdg-activation-v1-protocol.o: xdg-activation-v1-protocol.c xdg-activation-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@
# test-stage also takes an idle inhibitor (a staged window's must not
# count), so it links the idle-inhibit client code.
STAGE_PROTO := $(OBJDIR)/tests/xdg-shell-protocol.o \
               $(OBJDIR)/tests/idle-inhibit-unstable-v1-protocol.o
$(OUTDIR)/test-stage: $(STAGE_PROTO)
$(OBJDIR)/tests/test-stage.o: xdg-shell-client-protocol.h \
                              idle-inhibit-unstable-v1-client-protocol.h
$(OUTDIR)/test-stage: TEST_LDFLAGS += $(STAGE_PROTO) $(shell $(PKG_CONFIG) --libs wayland-client)
$(OBJDIR)/tests/test-stage.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client)
idle-inhibit-unstable-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml $@
idle-inhibit-unstable-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml $@
$(OBJDIR)/tests/idle-inhibit-unstable-v1-protocol.o: idle-inhibit-unstable-v1-protocol.c idle-inhibit-unstable-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@
# The floating desktop's state machine, file format, placement and app
# catalog, compiled straight into the test the way the remap engine is:
# no compositor, every transition driven from a plain struct.
$(OBJDIR)/tests/test-floatdesk-state.o: $(wildcard modules/floatdesk/gowl-floatdesk-state.* modules/floatdesk/gowl-floatdesk-apps.*)
# The same module against a headless compositor: fabricated windows, the
# real floatdesk.so and tile.so, the mode entered and left through the
# commands and the layout cycle.  place_client is interposed (see the
# file), hence --export-dynamic.
$(OUTDIR)/test-floatdesk-module: $(OUTDIR)/modules/tile.so $(OUTDIR)/modules/floatdesk.so
$(OUTDIR)/test-floatdesk-module: TEST_LDFLAGS += -Wl,--export-dynamic
$(OBJDIR)/tests/test-floatdesk-module.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
$(OBJDIR)/tests/test-floatdesk-module.o: $(wildcard modules/floatdesk/gowl-floatdesk-state.*)

# test-windowrules-reload: the module's per-window state across a module
# reload and a config reload; loads the real windowrules.so.
$(OUTDIR)/test-windowrules-reload: $(OUTDIR)/modules/windowrules.so
$(OUTDIR)/test-windowrules-reload: TEST_LDFLAGS += -Wl,--export-dynamic
$(OBJDIR)/tests/test-windowrules-reload.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
# The broadcast config test compiles the shipped C example, which
# includes <gowl/gowl.h> the way a user's config.c does.
$(OBJDIR)/tests/test-broadcast-config.o: data/example-broadcast.c
$(OBJDIR)/tests/test-broadcast-config.o: TEST_CFLAGS += -I$(abspath $(BUILDDIR)/include)
# The broadcast routing engine is pure too; its test includes it.
$(OBJDIR)/tests/test-broadcast-engine.o: modules/broadcast/gowl-broadcast-engine.c modules/broadcast/gowl-broadcast-engine.h

# The text expander's pure halves -- the loader, the matcher, the
# renderer -- are included by their tests, like the broadcast engine.
GABBREV_PURE := $(wildcard modules/gabbrev/gowl-gabbrev-*.c modules/gabbrev/gowl-gabbrev-*.h)
$(OBJDIR)/tests/test-gabbrev-model.o $(OBJDIR)/tests/test-gabbrev-engine.o $(OBJDIR)/tests/test-gabbrev-render.o $(OBJDIR)/tests/test-gabbrev-stats.o $(OBJDIR)/tests/test-gabbrev-learn.o: $(GABBREV_PURE)
$(OBJDIR)/tests/test-gabbrev-model.o $(OBJDIR)/tests/test-gabbrev-engine.o $(OBJDIR)/tests/test-gabbrev-render.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags json-glib-1.0) -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/gabbrev)"'
$(OUTDIR)/test-gabbrev-model $(OUTDIR)/test-gabbrev-engine $(OUTDIR)/test-gabbrev-render: TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs json-glib-1.0)
# The config test compiles the shipped C example, which includes
# <gowl/gowl.h> the way a user's config.c does.
$(OBJDIR)/tests/test-gabbrev-config.o: data/example-gabbrev.c
$(OBJDIR)/tests/test-gabbrev-config.o: TEST_CFLAGS += -I$(abspath $(BUILDDIR)/include)
# The module end to end: the real gabbrev.so in a headless compositor,
# a keyboard plugged in through the backend, and a client recording
# every key the expansion types.
# The text-input-v3 client half is a text field that is always focused,
# for the commit backend; the clipboard module is there to prove an
# expansion's paste never reaches the history.
GABBREV_TEST_PROTO := $(OBJDIR)/tests/xdg-shell-protocol.o $(OBJDIR)/tests/text-input-unstable-v3-protocol.o
$(OUTDIR)/test-gabbrev-module: $(GABBREV_TEST_PROTO) $(OUTDIR)/modules/gabbrev.so $(OUTDIR)/modules/macro.so $(OUTDIR)/modules/clipboard.so
$(OBJDIR)/tests/test-gabbrev-module.o: xdg-shell-client-protocol.h text-input-unstable-v3-client-protocol.h tests/macro-test-client.h
$(OUTDIR)/test-gabbrev-module: TEST_LDFLAGS += $(GABBREV_TEST_PROTO) $(shell $(PKG_CONFIG) --libs wayland-client json-glib-1.0)
$(OBJDIR)/tests/test-gabbrev-module.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client json-glib-1.0) -DGOWL_TEST_GABBREV_MODULE='"$(abspath $(OUTDIR)/modules/gabbrev.so)"' -DGOWL_TEST_MACRO_MODULE='"$(abspath $(OUTDIR)/modules/macro.so)"' -DGOWL_TEST_CLIPBOARD_MODULE='"$(abspath $(OUTDIR)/modules/clipboard.so)"'

# The hotkey module's pure halves -- the model (YAML), the engine (what
# a key means), the Send parser, the hotstring translator -- are included
# by their tests, like gabbrev's.
HOTKEY_PURE := $(wildcard modules/hotkey/gowl-hotkey-model.* modules/hotkey/gowl-hotkey-engine.* modules/hotkey/gowl-hotkey-send.* modules/hotkey/gowl-hotkey-hotstring.*)
HOTKEY_PURE_TESTS := test-hotkey-engine test-hotkey-send test-hotkey-model test-hotkey-hotstring test-hotkey-config
$(patsubst %,$(OBJDIR)/tests/%.o,$(HOTKEY_PURE_TESTS)): $(HOTKEY_PURE)
$(patsubst %,$(OBJDIR)/tests/%.o,$(HOTKEY_PURE_TESTS)): TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags json-glib-1.0) -DGOWL_TEST_DATA='"$(abspath data)"' -DGOWL_TEST_DOCS='"$(abspath docs)"'
$(patsubst %,$(OUTDIR)/%,$(HOTKEY_PURE_TESTS)): TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs json-glib-1.0)
# The config test compiles the shipped C example, which includes
# <gowl/gowl.h> the way a user's config.c does.
$(OBJDIR)/tests/test-hotkey-config.o: data/example-hotkey.c
$(OBJDIR)/tests/test-hotkey-config.o: TEST_CFLAGS += -I$(abspath $(BUILDDIR)/include)

# The hotkey module end to end: the real hotkey.so, with gabbrev.so
# (hotstrings) and macro.so (macro actions), in a headless compositor with
# a keyboard and a pointer plugged in through the backend and a client
# recording every key that reaches it.
HOTKEY_TEST_PROTO := $(OBJDIR)/tests/xdg-shell-protocol.o
$(OUTDIR)/test-hotkey-module: $(HOTKEY_TEST_PROTO) $(OUTDIR)/modules/hotkey.so $(OUTDIR)/modules/gabbrev.so $(OUTDIR)/modules/macro.so
$(OBJDIR)/tests/test-hotkey-module.o: xdg-shell-client-protocol.h tests/macro-test-client.h
$(OUTDIR)/test-hotkey-module: TEST_LDFLAGS += $(HOTKEY_TEST_PROTO) $(shell $(PKG_CONFIG) --libs wayland-client json-glib-1.0)
$(OBJDIR)/tests/test-hotkey-module.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags wayland-client json-glib-1.0) -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"' -DGOWL_TEST_DATA='"$(abspath data)"'

# Macros.  The loader test includes the loader directly and compiles
# real macro files with crispy against this build's headers, so it
# needs the same dev include dir the module is given.  The runner and
# example tests load the real macro.so in a headless compositor.
$(OBJDIR)/tests/test-macro-loader.o: modules/macro/gowl-macro-loader.c modules/macro/gowl-macro-loader.h
# The filter language is pure GLib: its test includes the engine.
$(OBJDIR)/tests/test-macro-filter.o: modules/macro/gowl-macro-filter.c modules/macro/gowl-macro-filter.h src/util/gowl-filter.h
# So are the recorder's translator and the voice matcher.
$(OBJDIR)/tests/test-macro-record.o: modules/macro/gowl-macro-record.c modules/macro/gowl-macro-record.h
$(OBJDIR)/tests/test-macro-voice.o: modules/macro/gowl-macro-voice.c modules/macro/gowl-macro-voice.h
$(OBJDIR)/tests/test-macro-loader.o: TEST_CFLAGS += -DGOWL_MACRO_DEV_INCLUDE='"$(abspath $(BUILDDIR)/include)"'
$(OUTDIR)/test-macro-runner $(OUTDIR)/test-macro-examples: $(OUTDIR)/modules/macro.so $(OUTDIR)/modules/inputremap.so
$(OUTDIR)/test-macro-runner: $(OUTDIR)/modules/clipboard.so
# The new MCP tools, spoken to over the MCP socket of the real module.
$(OUTDIR)/test-mcp-grab: $(OUTDIR)/modules/macro.so $(OUTDIR)/modules/screenshot.so $(OUTDIR)/modules/clipboard.so
$(OBJDIR)/tests/test-mcp-grab.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"' $(shell $(PKG_CONFIG) --cflags gio-unix-2.0)
# OCR and the colour picker against the real screenshot module.
$(OUTDIR)/test-screengrab: $(OUTDIR)/modules/screenshot.so
$(OBJDIR)/tests/test-screengrab.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
$(OUTDIR)/modules/screenshot.so: $(wildcard modules/screenshot/*.c)
$(OUTDIR)/test-macro-examples: $(OUTDIR)/modules/tile.so $(OUTDIR)/modules/monocle.so
$(OBJDIR)/tests/test-macro-runner.o: TEST_CFLAGS += -DGOWL_TEST_MENU_FILE='"$(abspath data/menu.yaml)"'
$(OBJDIR)/tests/test-macro-runner.o $(OBJDIR)/tests/test-macro-examples.o: TEST_CFLAGS += -DGOWL_TEST_MACRO_MODULE='"$(abspath $(OUTDIR)/modules/macro.so)"' -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"' -DGOWL_TEST_MACRO_EXAMPLES='"$(abspath data/macros)"' -DGOWL_MACRO_DEV_INCLUDE='"$(abspath $(BUILDDIR)/include)"' $(shell $(PKG_CONFIG) --cflags gio-unix-2.0)
$(OUTDIR)/modules/macro.so: $(wildcard modules/macro/*.c modules/macro/*.h)

# A GPU reset in a headless compositor, then again with the real modules
# that draw scene buffers of their own loaded, to see each one redraw.
# Each is built by its own Makefile, as `modules' builds it: the generic
# rule knows nothing of the wallpaper's gdk-pixbuf or the lock's PAM.
$(OUTDIR)/modules/wallpaper.so: $(wildcard modules/wallpaper/*.c)
$(OUTDIR)/modules/screenlock.so: $(wildcard modules/screenlock/*.c)
$(OUTDIR)/modules/roundcorners.so: $(wildcard modules/roundcorners/*.c)
$(OUTDIR)/modules/blur.so: $(wildcard modules/blur/*.c modules/blur/*.h)
$(OUTDIR)/modules/liquidglass.so: $(wildcard modules/liquidglass/*.c modules/liquidglass/*.h)
$(OUTDIR)/modules/liquidwater.so: $(wildcard modules/liquidwater/*.c modules/liquidwater/*.h)
$(OUTDIR)/modules/liquidrain.so: $(wildcard modules/liquidrain/*.c modules/liquidrain/*.h)
$(OUTDIR)/modules/fizz.so: $(wildcard modules/fizz/*.c modules/fizz/*.h)
$(OUTDIR)/modules/leaves.so: $(wildcard modules/leaves/*.c modules/leaves/*.h)
$(OUTDIR)/modules/snow.so: $(wildcard modules/snow/*.c modules/snow/*.h)
$(OUTDIR)/modules/hints.so: $(wildcard modules/hints/*.c modules/hints/*.h)
$(OUTDIR)/modules/soapfilm.so: $(wildcard modules/soapfilm/*.c modules/soapfilm/*.h)
$(OUTDIR)/modules/embers.so: $(wildcard modules/embers/*.c modules/embers/*.h)
$(OUTDIR)/modules/submerged.so: $(wildcard modules/submerged/*.c modules/submerged/*.h)
$(OUTDIR)/modules/dew.so: $(wildcard modules/dew/*.c modules/dew/*.h)
$(OUTDIR)/modules/crt.so: $(wildcard modules/crt/*.c modules/crt/*.h)
# The bar joined this list when the tray widget did: resolving a themed
# icon name needs gdk-pixbuf, which is exactly the kind of dependency the
# generic rule is documented as not knowing about.
$(OUTDIR)/modules/bar.so: $(wildcard modules/bar/*.c modules/bar/*.h)
# And the menu, for pangocairo: it draws through barkit, which is
# Pango, and the generic rule links neither.
$(OUTDIR)/modules/menu.so: $(wildcard modules/menu/*.c modules/menu/*.h)
# The input remapper: its engine is a second file, and it links
# json-glib and wayland-server, neither of which the generic rule does.
$(OUTDIR)/modules/inputremap.so: $(wildcard modules/inputremap/*.c modules/inputremap/*.h)
$(OUTDIR)/modules/broadcast.so: $(wildcard modules/broadcast/*.c modules/broadcast/*.h)
# The text expander: five files, json-glib, crispy for `c' variables.
$(OUTDIR)/modules/gabbrev.so: $(wildcard modules/gabbrev/*.c modules/gabbrev/*.h)
# AutoHotkey for gowl: eight files, json-glib, gio (D-Bus), crispy for C.
$(OUTDIR)/modules/hotkey.so: $(wildcard modules/hotkey/*.c modules/hotkey/*.h)
$(OUTDIR)/modules/wallpaper.so $(OUTDIR)/modules/screenlock.so $(OUTDIR)/modules/roundcorners.so $(OUTDIR)/modules/blur.so $(OUTDIR)/modules/liquidglass.so $(OUTDIR)/modules/liquidwater.so $(OUTDIR)/modules/liquidrain.so $(OUTDIR)/modules/fizz.so $(OUTDIR)/modules/leaves.so $(OUTDIR)/modules/snow.so $(OUTDIR)/modules/hints.so $(OUTDIR)/modules/soapfilm.so $(OUTDIR)/modules/embers.so $(OUTDIR)/modules/submerged.so $(OUTDIR)/modules/dew.so $(OUTDIR)/modules/crt.so $(OUTDIR)/modules/bar.so $(OUTDIR)/modules/menu.so $(OUTDIR)/modules/inputremap.so $(OUTDIR)/modules/broadcast.so $(OUTDIR)/modules/gabbrev.so $(OUTDIR)/modules/hotkey.so $(OUTDIR)/modules/macro.so: $(OUTDIR)/$(LIB_SHARED_FULL) | $(OUTDIR)/modules
	$(MAKE) -C modules/$(basename $(notdir $@)) OUTDIR=$(abspath $(OUTDIR)/modules) LIBDIR=$(abspath $(OUTDIR)) WLROOTS_PC=$(WLROOTS_PC) CFLAGS="$(MODULE_CFLAGS)" LDFLAGS="$(MODULE_LDFLAGS) -Wl,-rpath,$(abspath $(OUTDIR))"
$(OUTDIR)/test-gpu-reset: $(addprefix $(OUTDIR)/modules/,wallpaper.so screenlock.so roundcorners.so)
$(OBJDIR)/tests/test-gpu-reset.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

# The roundcorners decorator against its real .so: on a bare wlr_scene,
# and under X11 windows whose override-redirect bit changes (SteamVR).
$(OUTDIR)/test-roundcorners $(OUTDIR)/test-x11-unmanaged-decoration: $(OUTDIR)/modules/roundcorners.so
$(OBJDIR)/tests/test-roundcorners.o $(OBJDIR)/tests/test-x11-unmanaged-decoration.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

# The blur module's shadow and backdrop against the real .so, in a
# headless compositor drawing with GLES2: a window whose effects are reset
# while its tree stays -- into the scratchpad and out -- must not keep them,
# and a window the animation module resizes, claiming the placement, must
# still have them follow it; again with the rounded borders, which draw the
# frame through the decorator instead.
$(OUTDIR)/test-blur-nodes: $(addprefix $(OUTDIR)/modules/,blur.so liquidglass.so liquidwater.so liquidrain.so fizz.so leaves.so snow.so soapfilm.so embers.so submerged.so dew.so animation.so roundcorners.so)
$(OBJDIR)/tests/test-blur-nodes.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

# The tube against the real .so in a headless compositor: a sheet parked
# over the whole output must not stop the scene below it asking to be
# drawn, and must not keep the output awake once nothing is moving.
# The tag transitions.  test-transition-render opens every module in the
# build's module directory and checks each transition it finds against
# the seam rule on a real GPU (it skips without a render node); the
# modules it checks are listed here so they are built first.
TRANSITION_MODULES := slide fade zoom iris flip pagecurl carousel sphere burn ripple pixelate glitch melt shatter explode implode
$(OUTDIR)/test-transition-render: $(patsubst %,$(OUTDIR)/modules/%.so,$(TRANSITION_MODULES))
$(OUTDIR)/test-transition-render: TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs cairo gmodule-2.0)
$(OBJDIR)/tests/test-transition-render.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags cairo) -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

$(OUTDIR)/test-crt-frames: $(OUTDIR)/modules/crt.so
$(OBJDIR)/tests/test-crt-frames.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

# Everything cmacs --gowl loads, started under a headless compositor and
# released after it, the way main() tears down: the manager's dispose
# deactivates each module with the compositor already gone.  The same
# list as cmacs_modules[] in the test.
TEARDOWN_MODULES := wallpaper tile monocle float scrolling animation cube \
	expo switcher magnifier blur liquidglass liquidwater liquidrain \
	fizz leaves snow hints soapfilm embers submerged dew crt \
	layout-indicator alpha \
	vanitygaps roundcorners windowrules dropdown scratchpad screenshot \
	osd clipboard bar menu gabbrev stickers hotkey $(TRANSITION_MODULES)
$(OUTDIR)/test-compositor-teardown: $(patsubst %,$(OUTDIR)/modules/%.so,$(TEARDOWN_MODULES))
$(OBJDIR)/tests/test-compositor-teardown.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

# The menu model reads the shipped tree, which is the one thing about
# it that cannot be checked by reading the code.
$(OUTDIR)/test-menu-render: $(OUTDIR)/modules/menu.so
$(OBJDIR)/tests/test-menu-render.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
$(OUTDIR)/test-menu-module: $(OUTDIR)/modules/menu.so
$(OBJDIR)/tests/test-menu-module.o: TEST_CFLAGS += -DGOWL_TEST_MENU_MODULE='"$(abspath $(OUTDIR)/modules/menu.so)"'
$(OBJDIR)/tests/test-menu.o: TEST_CFLAGS += -DGOWL_TEST_MENU_FILE='"$(abspath data/menu.yaml)"'

$(OBJDIR)/tests/test-layout.o: TEST_CFLAGS += -DGOWL_TEST_LAYOUT_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

# The bar module against the real .so in a headless compositor with two
# outputs, with a plugin compiled from a `.c' file at test time: a
# widget is told which screen each draw is for, and told nothing in a
# poll.
# Taking a window out of the tiling and back, driven through the keybind
# action: the half that gets forgotten is re-arranging the windows that
# are LEFT, and a test on the flag alone cannot see it.
$(OUTDIR)/test-float-toggle: $(OUTDIR)/modules/tile.so
$(OUTDIR)/test-float-toggle: TEST_LDFLAGS += -Wl,--export-dynamic
$(OBJDIR)/tests/test-float-toggle.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

# A floating window pushed behind the tiling, driven through the keybind
# actions: the layer is the feature (the FLOAT layer is above the whole
# TILE layer, so ordering alone cannot express it) and surviving a
# re-tile is the half that gets forgotten.
$(OUTDIR)/test-window-below: $(OUTDIR)/modules/tile.so
$(OUTDIR)/test-window-below: TEST_LDFLAGS += -Wl,--export-dynamic
$(OBJDIR)/tests/test-window-below.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

# The hint overlay against the real .so in a headless compositor with two
# outputs: the labels have to depend on where a window IS and on nothing
# else, which is invisible in a screenshot and is the whole feature.
$(OUTDIR)/test-hints: $(OUTDIR)/modules/hints.so
$(OBJDIR)/tests/test-hints.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

$(OUTDIR)/test-bar-monitor: $(OUTDIR)/modules/bar.so
$(OUTDIR)/test-bar-entry-panel: $(OUTDIR)/modules/bar.so
$(OUTDIR)/test-bar-panel-scroll: $(OUTDIR)/modules/bar.so
# The extended widget set: each test loads the real bar.so through
# tests/bar-widget-harness.h and reads fixtures from tests/fixtures/bar.
$(OUTDIR)/test-bar-tvremote: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-tvremote.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-devservices: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-devservices.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-webmail: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-webmail.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-translate: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-translate.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-keywheel: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-keywheel.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-ai-rewrite: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-ai-rewrite.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-meeting-notes: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-meeting-notes.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-netshares: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-netshares.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-ai-assistant: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-ai-assistant.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-wow-gold: $(OUTDIR)/modules/bar.so
# The text-expansion widget, fed the gabbrev module's replies as JSON.
$(OUTDIR)/test-bar-gabbrev: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-gabbrev.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"'
$(OBJDIR)/tests/test-bar-wow-gold.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-cpu-activity: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-cpu-activity.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"' -DGOWL_TEST_FIXTURES='"$(abspath tests/fixtures/bar)"'
$(OUTDIR)/test-bar-ai: $(OUTDIR)/modules/bar.so
$(OBJDIR)/tests/test-bar-ai.o: TEST_CFLAGS += -DGOWL_TEST_BAR_MODULE='"$(abspath $(OUTDIR)/modules/bar.so)"'
$(OBJDIR)/tests/test-bar-entry-panel.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
$(OBJDIR)/tests/test-bar-panel-scroll.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
$(OBJDIR)/tests/test-bar-monitor.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

# The wallpaper against the real .so in a headless compositor, with
# outputs plugged and unplugged underneath it.
$(OUTDIR)/test-wallpaper-hotplug: $(OUTDIR)/modules/wallpaper.so
$(OBJDIR)/tests/test-wallpaper-hotplug.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

$(OUTDIR)/test-notifyd: $(OUTDIR)/modules/notifyd.so $(OUTDIR)/modules/bar.so
$(OUTDIR)/test-tabbed: $(addprefix $(OUTDIR)/modules/,tabbed.so bstack.so deck.so grid.so mirrortile.so columns.so)
$(OUTDIR)/test-tabbed: TEST_LDFLAGS += -Wl,--export-dynamic
$(OBJDIR)/tests/test-tabbed.o: TEST_CFLAGS += -DGOWL_TEST_LAYOUT_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
$(OBJDIR)/tests/test-notifyd.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'

$(OUTDIR)/test-layout-orientation: $(addprefix $(OUTDIR)/modules/,tile.so monocle.so scrolling.so centeredmaster.so fibonacci.so)
$(OUTDIR)/test-layout-orientation: TEST_LDFLAGS += -Wl,--export-dynamic
$(OBJDIR)/tests/test-layout-orientation.o: TEST_CFLAGS += -DGOWL_TEST_LAYOUT_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
# Defines libinput's configuration calls itself; they must win over
# libinput.so's for libgowl's calls into it.
$(OUTDIR)/test-touchpad-defaults: TEST_LDFLAGS += -Wl,--export-dynamic
$(OUTDIR)/test-layout-hotplug: $(addprefix $(OUTDIR)/modules/,tile.so scrolling.so)
$(OUTDIR)/test-layout-hotplug: TEST_LDFLAGS += -Wl,--export-dynamic
$(OBJDIR)/tests/test-layout-hotplug.o: TEST_CFLAGS += -DGOWL_TEST_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
$(OUTDIR)/test-scroll-portrait: $(OUTDIR)/modules/scrolling.so
$(OUTDIR)/test-scroll-portrait: TEST_LDFLAGS += -Wl,--export-dynamic
$(OBJDIR)/tests/test-scroll-portrait.o: TEST_CFLAGS += -DGOWL_TEST_LAYOUT_MODULE_DIR='"$(abspath $(OUTDIR)/modules)"'
