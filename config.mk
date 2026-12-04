# config.mk - Gowl Configuration
# GObject Wayland Compositor
#
# This file contains all configurable build options.
# Override any variable on the command line:
#   make DEBUG=1
#   make PREFIX=/usr/local

# Version
VERSION_MAJOR := 0
VERSION_MINOR := 7
VERSION_MICRO := 0
VERSION := $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_MICRO)

# Installation directories
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
# Auto-detect lib vs lib64.  NOT `test -d /usr/lib64': that directory
# exists on Ubuntu (a real directory holding only the loader) and on Arch
# (a symlink to lib), so the old test answered lib64 on two distros whose
# pkg-config searches /usr/lib/pkgconfig and never /usr/lib64/pkgconfig.
# Every .pc we installed there was invisible, which is how cad-glib's
# `pkg-config --exists crispy' probe silently answered no on Ubuntu.
# gcc's own multi-os directory is the authoritative answer: ../lib64 on
# Fedora/RHEL/SUSE, ../lib on Debian/Ubuntu/Arch.  The old test survives
# as the fallback for a toolchain that cannot answer.
# Override with: make LIBDIR=...
LIBSUFFIX_DETECTED := $(shell if [ "$$(cc -print-multi-os-directory 2>/dev/null)" = ../lib64 ]; then echo lib64; elif cc -print-multi-os-directory >/dev/null 2>&1; then echo lib; elif [ -d /usr/lib64 ]; then echo lib64; else echo lib; fi)
LIBSUFFIX ?= $(LIBSUFFIX_DETECTED)
LIBDIR ?= $(PREFIX)/$(LIBSUFFIX)
INCLUDEDIR ?= $(PREFIX)/include

# Source subdirectories whose headers are part of the installed public
# API.  install-headers walks this list and skips any that has no .h
# today, so adding a subsystem means adding one word here -- and
# forgetting to is what left src/fx and src/barkit uninstalled.
HEADER_SUBDIRS := core boxed config menu module interfaces ipc tray util \
                  barkit fx protocols macro gabbrev hotkey stickers emoji
DATADIR ?= $(PREFIX)/share
# Where `make install-skills' puts the agent skills under skills/: the
# per-user skills directory Claude Code (and anything reading the same
# layout) loads from.
SKILLS_DIR ?= $(HOME)/.claude/skills
PKGCONFIGDIR ?= $(LIBDIR)/pkgconfig
GIRDIR ?= $(DATADIR)/gir-1.0
TYPELIBDIR ?= $(LIBDIR)/girepository-1.0
MODULEDIR ?= $(LIBDIR)/gowl/modules
BAR_MODULEDIR ?= $(LIBDIR)/gowlbar/modules
SYSCONFDIR ?= /etc
# systemd user unit dir.  The user manager scans /usr/lib/systemd/user
# and /usr/local/lib/systemd/user (plus ~/.config/systemd/user and
# /etc/systemd/user), so honouring PREFIX lands gowl-session.target in a
# scanned dir for both PREFIX=/usr and PREFIX=/usr/local installs.
SYSTEMD_USERUNITDIR ?= $(PREFIX)/lib/systemd/user

# Build directories
BUILDDIR := build
OBJDIR_DEBUG := $(BUILDDIR)/debug/obj
OBJDIR_RELEASE := $(BUILDDIR)/release/obj
BINDIR_DEBUG := $(BUILDDIR)/debug
BINDIR_RELEASE := $(BUILDDIR)/release

# Build options (0 or 1)
DEBUG ?= 0
ASAN ?= 0
BUILD_GIR ?= 0
BUILD_TESTS ?= 1
BUILD_MODULES ?= 1
BUILD_XWAYLAND ?= 1
MCP ?= 0

# Select build directories based on DEBUG
ifeq ($(DEBUG),1)
    OBJDIR := $(OBJDIR_DEBUG)
    OUTDIR := $(BINDIR_DEBUG)
    BUILD_TYPE := debug
else
    OBJDIR := $(OBJDIR_RELEASE)
    OUTDIR := $(BINDIR_RELEASE)
    BUILD_TYPE := release
endif

# Compiler and tools
CC := gcc
AR := ar
PKG_CONFIG ?= pkg-config
GIR_SCANNER ?= g-ir-scanner
GIR_COMPILER ?= g-ir-compiler
WAYLAND_SCANNER ?= $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner 2>/dev/null || echo wayland-scanner)
INSTALL := install
INSTALL_PROGRAM := $(INSTALL) -m 755
INSTALL_DATA := $(INSTALL) -m 644
MKDIR_P := mkdir -p

# C standard and dialect
CSTD := -std=gnu89

# Base compiler flags
CFLAGS_BASE := $(CSTD) -Wall -Wextra -Wno-unused-parameter
CFLAGS_BASE += -fPIC
CFLAGS_BASE += -DGOWL_VERSION=\"$(VERSION)\"
CFLAGS_BASE += -DGOWL_VERSION_MAJOR=$(VERSION_MAJOR)
CFLAGS_BASE += -DGOWL_VERSION_MINOR=$(VERSION_MINOR)
CFLAGS_BASE += -DGOWL_VERSION_MICRO=$(VERSION_MICRO)
CFLAGS_BASE += -DGOWL_MODULEDIR=\"$(MODULEDIR)\"
CFLAGS_BASE += -DGOWL_SYSCONFDIR=\"$(SYSCONFDIR)\"
CFLAGS_BASE += -DGOWL_DATADIR=\"$(DATADIR)\"
CFLAGS_BASE += -DWLR_USE_UNSTABLE
CFLAGS_BASE += -DG_LOG_USE_STRUCTURED
CFLAGS_BASE += -DG_LOG_DOMAIN=\"gowl\"
CFLAGS_BASE += -DGOWL_DEV_INCLUDE_DIR=\"$(CURDIR)/$(BUILDDIR)/include\"
# Where this tree's own data lives, for a binary running out of it.
# `data/menu.yaml' cannot be found by a relative path: the process that
# looks for it is not always gowl -- under `cmacs --gowl' the working
# directory is the EDITOR's tree, and the menu then silently has
# nothing in it.  Same reasoning as GOWL_DEV_INCLUDE_DIR above.
CFLAGS_BASE += -DGOWL_DEV_DATADIR=\"$(CURDIR)/data\"

# Debug/Release flags
ifeq ($(DEBUG),1)
    CFLAGS_BUILD := -g -O0 -DDEBUG
    ifeq ($(ASAN),1)
        CFLAGS_BUILD += -fsanitize=address -fsanitize=undefined
        LDFLAGS_ASAN := -fsanitize=address -fsanitize=undefined
    endif
else
    CFLAGS_BUILD := -O2 -DNDEBUG
endif

# wlroots version selection.
#
# gowl supports wlroots 0.19 and 0.20.  They ship as parallel, ABI-
# incompatible pkg-config modules (wlroots-0.19 / wlroots-0.20), so a
# build links exactly one -- chosen here at build time.  The newest one
# present on the system wins by default (0.20 unlocks per-window
# screencast capture; 0.19 is monitor-only).  Override explicitly with
#   make WLROOTS=0.19
# e.g. on Fedora 42/43 where only 0.19 exists, or to force 0.19 on a
# host that also has 0.20.  See docs/building.org.
#
# WLROOTS holds the chosen minor series ("0.19" or "0.20").  The code
# sees it as GOWL_WLROOTS_VERSION_{MAJOR,MINOR} plus the convenience
# macro GOWL_HAVE_WLROOTS_0_20 (1 when >= 0.20); see gowl-wlroots-compat.h.
WLROOTS ?= $(strip \
    $(if $(shell $(PKG_CONFIG) --exists wlroots-0.20 && echo y),0.20,\
    $(if $(shell $(PKG_CONFIG) --exists wlroots-0.19 && echo y),0.19,\
    none)))

ifeq ($(WLROOTS),none)
$(error No supported wlroots found (need wlroots-0.20 or wlroots-0.19 \
pkg-config module).  On Fedora install wlroots0.19-devel or wlroots-devel; \
on Ubuntu 24.04 build wlroots from source -- see docs/building.org)
endif

WLROOTS_PC      := wlroots-$(WLROOTS)
WLROOTS_MAJOR   := $(word 1,$(subst ., ,$(WLROOTS)))
WLROOTS_MINOR   := $(word 2,$(subst ., ,$(WLROOTS)))

CFLAGS_BASE += -DGOWL_WLROOTS_VERSION_MAJOR=$(WLROOTS_MAJOR)
CFLAGS_BASE += -DGOWL_WLROOTS_VERSION_MINOR=$(WLROOTS_MINOR)

# Required dependencies
DEPS_REQUIRED := glib-2.0 gobject-2.0 gio-2.0 gmodule-2.0
DEPS_REQUIRED += $(WLROOTS_PC) wayland-server wayland-protocols
DEPS_REQUIRED += xkbcommon libinput
# pangocairo joins cairo because the bar kit (src/barkit) lives in
# libgowl: panels, toasts and every plugin's label are laid out with
# Pango, and the kit has to be linkable by both the compositor and a
# standalone bar client.
DEPS_REQUIRED += yaml-0.1 json-glib-1.0 cairo pangocairo egl gl glesv2
# gdk-pixbuf loads a themed icon into a cairo surface for barkit
# (src/barkit/gowl-bar-icon.c).  It is an image LOADER, not a
# renderer: the rule against a rendering-engine dependency is about
# libregnum/graylib/raylib and is unaffected.  The bar and wallpaper
# modules already needed it; it moved here when the icon lookup did,
# so the bar and the menu share one copy instead of carrying two.
DEPS_REQUIRED += gdk-pixbuf-2.0
# gio-unix for GDesktopAppInfo: the floating desktop's dock reads a
# desktop entry's StartupWMClass and Terminal keys, which plain GAppInfo
# does not expose.  It ships in the same package as gio itself
# (glib2-devel, libglib2.0-dev, glib2), so this asks for nothing new.
DEPS_REQUIRED += gio-unix-2.0

# Optional XWayland dependencies
#
# Two independent things must both be true, and testing only the second is how
# this broke on Ubuntu 24.04.  xcb/xcb-icccm are gowl's OWN X11-side deps and
# say nothing about whether wlroots itself was built with XWayland.  Debian and
# Ubuntu ship wlroots with XWayland disabled while xcb is present as usual, so
# the old test defined -DGOWL_HAVE_XWAYLAND=1 and the link then failed on every
# wlr_xwayland_* symbol.  Arch enables it, which is why it built there and the
# difference looked like a gowl bug rather than a wlroots build option.
#
# wlroots advertises the answer in its own pkg-config file as have_xwayland
# (the string "true" or "false").  Older wlroots defines no such variable, so
# fall back to the WLR_HAS_XWAYLAND define in wlr/config.h, which predates it.
ifeq ($(BUILD_XWAYLAND),1)
DEPS_XWAYLAND := xcb xcb-icccm
XWAYLAND_XCB := $(shell $(PKG_CONFIG) --exists $(DEPS_XWAYLAND) 2>/dev/null && echo 1 || echo 0)

WLROOTS_XWAYLAND_PC := $(shell $(PKG_CONFIG) --variable=have_xwayland $(WLROOTS_PC) 2>/dev/null)
ifeq ($(WLROOTS_XWAYLAND_PC),true)
WLROOTS_HAS_XWAYLAND := 1
else ifeq ($(WLROOTS_XWAYLAND_PC),false)
WLROOTS_HAS_XWAYLAND := 0
else
# No have_xwayland variable: read the header wlroots installs.  The include
# directory comes from pkg-config rather than being guessed, because the
# versioned path (wlroots-0.19/) differs per distro and per version.
WLROOTS_INCDIRS := $(patsubst -I%,%,$(filter -I%,$(shell $(PKG_CONFIG) --cflags-only-I $(WLROOTS_PC) 2>/dev/null)))
WLROOTS_HAS_XWAYLAND := $(shell for d in $(WLROOTS_INCDIRS) /usr/include; do \
	if [ -f "$$d/wlr/config.h" ] && \
	   grep -qE '^[[:space:]]*#define[[:space:]]+WLR_HAS_XWAYLAND[[:space:]]+1' "$$d/wlr/config.h"; then \
		echo 1; exit 0; \
	fi; \
done; echo 0)
endif

ifeq ($(XWAYLAND_XCB)$(WLROOTS_HAS_XWAYLAND),11)
XWAYLAND_AVAILABLE := 1
else
XWAYLAND_AVAILABLE := 0
endif

# Optional on top of XWayland: xcb-xinput, for the X11 delivery sync
# (src/core/gowl-xwayland-sync.c).  Delivering a key to a background X11
# window means moving X input focus and knowing the key has been
# processed before moving it back; an XI2 raw-key event is that proof.
# Without the library the sync falls back to a fixed settle delay, which
# works on an idle machine and races on a busy one -- so it is optional
# rather than a reason to lose XWayland altogether.
DEPS_XWAYLAND_SYNC := xcb-xinput
XWAYLAND_SYNC_AVAILABLE := $(shell $(PKG_CONFIG) --exists $(DEPS_XWAYLAND_SYNC) 2>/dev/null && echo 1 || echo 0)
else
XWAYLAND_XCB := 0
WLROOTS_HAS_XWAYLAND := 0
XWAYLAND_AVAILABLE := 0
XWAYLAND_SYNC_AVAILABLE := 0
endif

# Optional MCP dependencies (requires mcp-glib submodule at deps/mcp-glib)
ifeq ($(MCP),1)
DEPS_MCP := libsoup-3.0 libdex-1 libpng
MCP_AVAILABLE := $(shell $(PKG_CONFIG) --exists $(DEPS_MCP) 2>/dev/null && echo 1 || echo 0)
else
MCP_AVAILABLE := 0
endif

# Optional libdecor dependency (window decorations for nested sessions)
DEPS_LIBDECOR := libdecor-0
LIBDECOR_AVAILABLE := $(shell $(PKG_CONFIG) --exists $(DEPS_LIBDECOR) 2>/dev/null && echo 1 || echo 0)

# Optional libeis dependency (EIS server for the InputCapture/RemoteDesktop
# portal backend).  Only gates the standalone xdg-desktop-portal-gowl tool;
# libgowl itself never links libeis (the compositor stays D-Bus/EIS-free and
# speaks the gowl-input-capture Wayland protocol to the portal binary).
DEPS_LIBEIS := libeis-1.0
LIBEIS_AVAILABLE := $(shell $(PKG_CONFIG) --exists $(DEPS_LIBEIS) 2>/dev/null && echo 1 || echo 0)

# Wayland protocols directory
WAYLAND_PROTOCOLS_DIR := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols 2>/dev/null)

# Check for required dependencies
define check_dep
$(if $(shell $(PKG_CONFIG) --exists $(1) && echo yes),,$(error Missing dependency: $(1)))
endef

# Get flags from pkg-config
CFLAGS_DEPS := $(shell $(PKG_CONFIG) --cflags $(DEPS_REQUIRED) 2>/dev/null)
LDFLAGS_DEPS := $(shell $(PKG_CONFIG) --libs $(DEPS_REQUIRED) 2>/dev/null)

# Add XWayland flags if available
ifeq ($(XWAYLAND_AVAILABLE),1)
    CFLAGS_BASE += -DGOWL_HAVE_XWAYLAND=1
    CFLAGS_DEPS += $(shell $(PKG_CONFIG) --cflags $(DEPS_XWAYLAND) 2>/dev/null)
    LDFLAGS_DEPS += $(shell $(PKG_CONFIG) --libs $(DEPS_XWAYLAND) 2>/dev/null)
    GOWL_PC_XWAYLAND := $(DEPS_XWAYLAND)
ifeq ($(XWAYLAND_SYNC_AVAILABLE),1)
    GOWL_PC_XWAYLAND += $(DEPS_XWAYLAND_SYNC)
    CFLAGS_BASE += -DGOWL_HAVE_XWAYLAND_SYNC=1
    CFLAGS_DEPS += $(shell $(PKG_CONFIG) --cflags $(DEPS_XWAYLAND_SYNC) 2>/dev/null)
    LDFLAGS_DEPS += $(shell $(PKG_CONFIG) --libs $(DEPS_XWAYLAND_SYNC) 2>/dev/null)
endif
endif

# Game controllers as input-remap sources, and virtual pads as outputs
# (src/core/gowl-input-remap-pad.c, modules/inputremap/gowl-inputremap-
# vpad.c).  Needs the kernel's evdev and uinput headers and inotify --
# Linux.  A system without them (FreeBSD's evdev lives elsewhere and has
# no inotify) builds the rest of the input remapper unchanged; the
# controller entry points compile to no-ops.  `make EVDEV_PADS=0' turns
# it off by hand.
EVDEV_PADS ?= $(shell printf '\043include <linux/input.h>\n\043include <linux/uinput.h>\n\043include <sys/inotify.h>\nint main(void) { return EVIOCGRAB != 0 && UI_DEV_SETUP != 0 && IN_CLOEXEC != 0 ? 0 : 1; }\n' \
	| $(CC) -x c -fsyntax-only - 2>/dev/null && echo 1 || echo 0)
ifeq ($(EVDEV_PADS),1)
    CFLAGS_BASE += -DGOWL_HAVE_EVDEV_PADS=1
endif

# Add libdecor flags if available
ifeq ($(LIBDECOR_AVAILABLE),1)
    CFLAGS_BASE += -DGOWL_HAVE_LIBDECOR=1
    CFLAGS_DEPS += $(shell $(PKG_CONFIG) --cflags $(DEPS_LIBDECOR) 2>/dev/null)
    LDFLAGS_DEPS += $(shell $(PKG_CONFIG) --libs $(DEPS_LIBDECOR) 2>/dev/null)
endif

# Include paths
# Where the vendored yaml-glib and crispy come from.
#
# gowl compiles both straight into libgowl.a rather than linking their
# archives, so an embedder that also ships them ends up with two copies
# of every yaml_* and crispy_* symbol in one binary and picks between
# them with `ar d'.  cmacs does exactly that.  Set these on the make
# command line to point at the embedder's canonical checkout:
#
#   make YAMLGLIB_DIR=/path/to/yaml-glib CRISPY_DIR=/path/to/crispy
#
# `?=' so a bare `make' in a standalone clone still uses the submodules.
YAMLGLIB_DIR ?= deps/yaml-glib
CRISPY_DIR   ?= deps/crispy

# Say so when either checkout is empty, before a compile does.  Inside
# cmacs the nested submodules are deliberately left uninitialised (cmacs
# passes its own copies), so a bare `make -C deps/gowl modules' there
# used to stop on `yaml-glib.h: No such file or directory' -- which reads
# as a missing system package, not a missing make variable.  Goals that
# compile nothing (clean, help) are let through.
GOWL_NO_SOURCE_GOALS := clean distclean help install-skills uninstall-skills
ifneq ($(filter-out $(GOWL_NO_SOURCE_GOALS),$(or $(MAKECMDGOALS),all)),)
ifeq ($(wildcard $(YAMLGLIB_DIR)/src/yaml-glib.h),)
$(error YAMLGLIB_DIR=$(YAMLGLIB_DIR) has no src/yaml-glib.h: run `git submodule update --init deps/yaml-glib deps/crispy', or pass YAMLGLIB_DIR=... CRISPY_DIR=... (inside cmacs: `just gowl-modules'))
endif
ifeq ($(wildcard $(CRISPY_DIR)/src/crispy.h),)
$(error CRISPY_DIR=$(CRISPY_DIR) has no src/crispy.h: run `git submodule update --init deps/yaml-glib deps/crispy', or pass YAMLGLIB_DIR=... CRISPY_DIR=... (inside cmacs: `just gowl-modules'))
endif
endif

CFLAGS_INC := -I. -Isrc -I$(YAMLGLIB_DIR)/src -I$(CRISPY_DIR)/src

# Combine all CFLAGS
# Header dependency tracking.  -MMD writes a .d file next to each .o
# listing the headers it included; -MP adds phantom targets so a deleted
# header doesn't wedge the build.  The Makefile already does
# `-include $(LIB_OBJS:.o=.d)`, so editing a shared header (e.g.
# gowl-core-private.h) now correctly recompiles every dependent TU --
# without this, gowl-client.o could keep a stale sizeof(GowlClient) while
# gowl-compositor.o saw the new one, corrupting the heap (see the
# cmacs AGENTS.md "make may not relink" hazard).
DEPFLAGS := -MMD -MP

CFLAGS := $(CFLAGS_BASE) $(CFLAGS_BUILD) $(CFLAGS_INC) $(CFLAGS_DEPS) $(DEPFLAGS)

# POSIX timers (timer_create, used by the fault guard) are in librt on the
# BSDs; glibc folded librt into libc in 2.34.
ifneq ($(filter FreeBSD DragonFly NetBSD OpenBSD,$(shell uname -s)),)
    LDFLAGS_DEPS += -lrt
endif

# Linker flags
LDFLAGS := $(LDFLAGS_DEPS) $(LDFLAGS_ASAN)
LDFLAGS_SHARED := -shared -Wl,-soname,libgowl.so.$(VERSION_MAJOR)

# Library names
LIB_NAME := gowl
LIB_STATIC := lib$(LIB_NAME).a
LIB_SHARED := lib$(LIB_NAME).so
LIB_SHARED_FULL := lib$(LIB_NAME).so.$(VERSION)
LIB_SHARED_MAJOR := lib$(LIB_NAME).so.$(VERSION_MAJOR)

# GIR settings
GIR_NAMESPACE := Gowl
GIR_VERSION := $(VERSION_MAJOR).$(VERSION_MINOR)
GIR_FILE := $(GIR_NAMESPACE)-$(GIR_VERSION).gir
TYPELIB_FILE := $(GIR_NAMESPACE)-$(GIR_VERSION).typelib

# g-ir-scanner runs its own cpp pass over the public headers, so it needs the
# same include dirs and defines the compiler gets: the barkit headers pull in
# cairo.h, and every wlroots header #errors out without -DWLR_USE_UNSTABLE.
# Only -I/-D survive the filter -- the scanner chokes on flags like -pthread.
GIR_CPPFLAGS := $(filter -I% -D%,$(CFLAGS_BASE) $(CFLAGS_INC) $(CFLAGS_DEPS))

# Test framework
TEST_CFLAGS := $(CFLAGS) $(shell $(PKG_CONFIG) --cflags glib-2.0)
TEST_LDFLAGS := $(LDFLAGS) -L$(OUTDIR) -lgowl -Wl,-rpath,$(OUTDIR)

# Module flags
MODULE_CFLAGS_INC := -I$(CURDIR) -I$(CURDIR)/src -I$(abspath $(YAMLGLIB_DIR))/src -I$(abspath $(CRISPY_DIR))/src
MODULE_CFLAGS := $(CFLAGS_BASE) $(CFLAGS_BUILD) $(MODULE_CFLAGS_INC) $(CFLAGS_DEPS)
MODULE_LDFLAGS := -shared -fPIC

# Bar dependencies (standalone Wayland client)
BAR_DEPS := glib-2.0 gobject-2.0 gio-2.0 gmodule-2.0 wayland-client pangocairo yaml-0.1 json-glib-1.0
BAR_CFLAGS_DEPS := $(shell $(PKG_CONFIG) --cflags $(BAR_DEPS) 2>/dev/null)
BAR_LDFLAGS_DEPS := $(shell $(PKG_CONFIG) --libs $(BAR_DEPS) 2>/dev/null)

# Bar compiler flags
BAR_CFLAGS := $(CSTD) -Wall -Wextra -Wno-unused-parameter -fPIC
BAR_CFLAGS += -DGOWL_VERSION=\"$(VERSION)\"
BAR_CFLAGS += -DGOWL_SYSCONFDIR=\"$(SYSCONFDIR)\"
BAR_CFLAGS += -DGOWL_DATADIR=\"$(DATADIR)\"
BAR_CFLAGS += -DGOWLBAR_MODULEDIR=\"$(BAR_MODULEDIR)\"
BAR_CFLAGS += -DGOWL_DEV_INCLUDE_DIR=\"$(CURDIR)/$(BUILDDIR)/include\"
BAR_CFLAGS += $(CFLAGS_BUILD)
BAR_CFLAGS += -I. -Isrc/bar -I$(YAMLGLIB_DIR)/src -I$(CRISPY_DIR)/src
BAR_CFLAGS += $(BAR_CFLAGS_DEPS)

BAR_LDFLAGS := $(BAR_LDFLAGS_DEPS) $(LDFLAGS_ASAN)

# Print configuration
.PHONY: show-config
show-config:
	@echo "Gowl Build Configuration"
	@echo "========================"
	@echo "Version:         $(VERSION)"
	@echo "Build type:      $(BUILD_TYPE)"
	@echo "Compiler:        $(CC)"
	@echo "CFLAGS:          $(CFLAGS)"
	@echo "LDFLAGS:         $(LDFLAGS)"
	@echo "PREFIX:          $(PREFIX)"
	@echo "LIBDIR:          $(LIBDIR)"
	@echo "MODULEDIR:       $(MODULEDIR)"
	@echo "DEBUG:           $(DEBUG)"
	@echo "ASAN:            $(ASAN)"
	@echo "BUILD_GIR:       $(BUILD_GIR)"
	@echo "BUILD_TESTS:     $(BUILD_TESTS)"
	@echo "BUILD_MODULES:   $(BUILD_MODULES)"
	@echo "BUILD_XWAYLAND:  $(BUILD_XWAYLAND)"
	@echo "XWAYLAND_AVAILABLE: $(XWAYLAND_AVAILABLE)"
	@echo "  wlroots has xwayland: $(WLROOTS_HAS_XWAYLAND)"
	@echo "  xcb + xcb-icccm:      $(XWAYLAND_XCB)"
	@echo "  xcb-xinput (sync):    $(XWAYLAND_SYNC_AVAILABLE)"
	@echo "MCP:             $(MCP)"
	@echo "MCP_AVAILABLE:   $(MCP_AVAILABLE)"
	@echo "LIBDECOR_AVAILABLE: $(LIBDECOR_AVAILABLE)"
