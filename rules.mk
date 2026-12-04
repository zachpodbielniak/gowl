# rules.mk - Gowl Build Rules
# Pattern rules and common build recipes

# Wayland protocol headers (must be defined before use in dependency rules)
# ldconfig after a live install. Linux rebuilds its cache from ld.so.conf;
# FreeBSD's ldconfig run bare (or with a directory) *replaces* the loader
# hints with that list, dropping every directory ports registered (FFmpeg,
# gcc's runtime, ...) until the next boot -- -m merges LIBDIR in instead.
LDCONFIG = $(if $(filter FreeBSD,$(shell uname -s)),ldconfig -m $(LIBDIR),ldconfig)

PROTO_HDRS := \
	xdg-shell-protocol.h \
	wlr-layer-shell-unstable-v1-protocol.h \
	cursor-shape-v1-protocol.h \
	pointer-constraints-unstable-v1-protocol.h \
	color-management-v1-protocol.h \
	content-type-v1-protocol.h \
	tearing-control-v1-protocol.h \
	tablet-v2-protocol.h \
	ext-image-copy-capture-v1-protocol.h \
	ext-workspace-v1-protocol.h \
	wlr-output-power-management-unstable-v1-protocol.h \
	gowl-input-capture-v1-protocol.h

# All source objects depend on generated version header and protocol headers.
# barkit includes crispy.h, which includes the generated version header.
# Without this, a parallel build compiles that object before the header exists.
$(LIB_OBJS) $(MAIN_OBJ): src/gowl-version.h $(PROTO_HDRS) $(CRISPY_DIR)/src/crispy-version.h

# evdev key/button names for input-remap rules, generated from the
# kernel headers the compiler actually sees, so a key code added to the
# kernel is nameable the day it lands.  `#define KEY_X <number>' only:
# aliases (`#define KEY_MIN_INTERESTING KEY_MUTE') and the range and
# class markers are skipped.  Each entry names its macro rather than a
# number, so the preprocessor supplies the value and awk never has to
# read hex (strtonum is gawk-only; mawk is Ubuntu's awk).  Sorted by
# name so the table, and the reverse lookup, are stable.
EVDEV_NAMES_INC := gowl-evdev-names.inc
EVDEV_SKIP := KEY_MAX|KEY_CNT|BTN_MISC|BTN_MOUSE|BTN_JOYSTICK|BTN_GAMEPAD|BTN_DIGI|BTN_WHEEL|BTN_TRIGGER_HAPPY
$(EVDEV_NAMES_INC):
	echo '#include <linux/input-event-codes.h>' | $(CC) -dM -E - \
		| awk '$$1 == "#define" && $$2 ~ /^(KEY|BTN)_[A-Z0-9_]+$$/ \
		       && $$3 ~ /^(0x[0-9a-fA-F]+|[0-9]+)$$/ \
		       && $$2 !~ /^($(EVDEV_SKIP))$$/ { print $$2 }' \
		| LC_ALL=C sort -u \
		| awk '{ printf "\t{ \"%s\", %s },\n", $$1, $$1 }' > $@.tmp
	mv $@.tmp $@

$(OBJDIR)/boxed/gowl-input-remap-rule.o: $(EVDEV_NAMES_INC)

# Object file compilation
$(OBJDIR)/%.o: src/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/core/%.o: src/core/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/config/%.o: src/config/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/module/%.o: src/module/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/boxed/%.o: src/boxed/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/interfaces/%.o: src/interfaces/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/barkit/%.o: src/barkit/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/ipc/%.o: src/ipc/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/macro/%.o: src/macro/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/util/%.o: src/util/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/protocols/%.o: src/protocols/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Generated wayland-scanner private-code lives in the project root
# (alongside the *-protocol.h files it needs).  The LIB_SRCS entry
# is `ext-workspace-v1-protocol.c' (no src/ prefix), so route it to
# a dedicated pattern rule at the root.
$(OBJDIR)/ext-workspace-v1-protocol.o: ext-workspace-v1-protocol.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/gowl-input-capture-v1-protocol.o: gowl-input-capture-v1-protocol.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Bar source compilation
$(OBJDIR)/bar/%.o: src/bar/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(BAR_CFLAGS) -c $< -o $@

# Bar client-side protocol code generation
wlr-layer-shell-unstable-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		protocols/wlr-layer-shell-unstable-v1.xml $@

wlr-layer-shell-unstable-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		protocols/wlr-layer-shell-unstable-v1.xml $@

xdg-shell-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/stable/xdg-shell/xdg-shell.xml $@

# ext-session-lock, client side: for test-lock-input, which takes the
# session lock the way gowl-lock does in order to prove a lock client
# can be typed into.
ext-session-lock-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/staging/ext-session-lock/ext-session-lock-v1.xml $@

ext-session-lock-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/staging/ext-session-lock/ext-session-lock-v1.xml $@

$(OBJDIR)/tests/ext-session-lock-v1-protocol.o: ext-session-lock-v1-protocol.c ext-session-lock-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@

# The two halves of a locked pointer.  Client-side code, for
# tests/test-pointer-lock.c: the constraint and the relative stream are
# one feature and a test of either alone proves nothing.
pointer-constraints-unstable-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml $@

pointer-constraints-unstable-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml $@

relative-pointer-unstable-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/relative-pointer/relative-pointer-unstable-v1.xml $@

relative-pointer-unstable-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/relative-pointer/relative-pointer-unstable-v1.xml $@

# text-input-v3, client side: the gabbrev test's always-focused text
# field, which sees what an expansion commits through the protocol.
text-input-unstable-v3-client-protocol.h:
	$(WAYLAND_SCANNER) client-header \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/text-input/text-input-unstable-v3.xml $@

text-input-unstable-v3-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/text-input/text-input-unstable-v3.xml $@

$(OBJDIR)/tests/text-input-unstable-v3-protocol.o: text-input-unstable-v3-protocol.c text-input-unstable-v3-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@

$(OBJDIR)/tests/pointer-constraints-unstable-v1-protocol.o: pointer-constraints-unstable-v1-protocol.c pointer-constraints-unstable-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@

$(OBJDIR)/tests/relative-pointer-unstable-v1-protocol.o: relative-pointer-unstable-v1-protocol.c relative-pointer-unstable-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@

# gowl's own input-capture protocol, client side: for
# test-input-capture-zones, which talks to the compositor the way
# xdg-desktop-portal-gowl does.  libgowl has the private code too, but
# wayland-scanner makes its interface tables hidden, so the test needs
# its own copy.
gowl-input-capture-v1-client-protocol.h: protocols/gowl-input-capture-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

$(OBJDIR)/tests/gowl-input-capture-v1-protocol.o: gowl-input-capture-v1-protocol.c gowl-input-capture-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@

$(OBJDIR)/tests/xdg-shell-protocol.o: xdg-shell-protocol.c xdg-shell-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -Wno-unused-parameter -c $< -o $@

xdg-shell-protocol.c:
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/stable/xdg-shell/xdg-shell.xml $@

# Bar protocol objects
$(OBJDIR)/bar/wlr-layer-shell-unstable-v1-protocol.o: wlr-layer-shell-unstable-v1-protocol.c wlr-layer-shell-unstable-v1-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(BAR_CFLAGS) -c $< -o $@

$(OBJDIR)/bar/xdg-shell-protocol.o: xdg-shell-protocol.c xdg-shell-client-protocol.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(BAR_CFLAGS) -c $< -o $@

# Bar sources depend on client-side protocol headers
$(BAR_OBJS): wlr-layer-shell-unstable-v1-client-protocol.h

# Bar executable linking
BAR_PROTO_OBJS := \
	$(OBJDIR)/bar/wlr-layer-shell-unstable-v1-protocol.o \
	$(OBJDIR)/bar/xdg-shell-protocol.o

$(OUTDIR)/gowlbar: $(BAR_OBJS) $(BAR_PROTO_OBJS) $(YAMLGLIB_OBJS) $(CRISPY_OBJS)
	@$(MKDIR_P) $(dir $@)
	$(CC) -o $@ $^ $(BAR_LDFLAGS) -rdynamic

# Test compilation
$(OBJDIR)/tests/%.o: tests/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(TEST_CFLAGS) -c $< -o $@

# Module compilation (generic rule)
$(OUTDIR)/modules/%.so: modules/%/*.c | $(OUTDIR)/modules
	@$(MKDIR_P) $(dir $@)
	$(CC) $(MODULE_CFLAGS) $(MODULE_LDFLAGS) -o $@ $^ $(LDFLAGS) -L$(OUTDIR) -lgowl

# yaml-glib dependency compilation (suppress warnings in vendored code)
$(OBJDIR)/deps/yaml-glib/src/%.o: $(YAMLGLIB_DIR)/src/%.c | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@

# crispy dependency compilation (suppress warnings in vendored code)
$(OBJDIR)/deps/crispy/src/interfaces/%.o: $(CRISPY_DIR)/src/interfaces/%.c $(CRISPY_DIR)/src/crispy-version.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@

$(OBJDIR)/deps/crispy/src/core/%.o: $(CRISPY_DIR)/src/core/%.c $(CRISPY_DIR)/src/crispy-version.h | $(OBJDIR)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@

# crispy version header generation
$(CRISPY_DIR)/src/crispy-version.h: $(CRISPY_DIR)/src/crispy-version.h.in
	sed \
		-e 's|@CRISPY_VERSION_MAJOR@|0|g' \
		-e 's|@CRISPY_VERSION_MINOR@|1|g' \
		-e 's|@CRISPY_VERSION_MICRO@|0|g' \
		-e 's|@CRISPY_VERSION@|0.1.0|g' \
		$< > $@

# Static library creation
$(OUTDIR)/$(LIB_STATIC): $(LIB_OBJS) $(YAMLGLIB_OBJS) $(CRISPY_OBJS)
	@$(MKDIR_P) $(dir $@)
	$(RM) $@
	$(AR) rcs $@ $^

# Shared library creation
$(OUTDIR)/$(LIB_SHARED_FULL): $(LIB_OBJS) $(YAMLGLIB_OBJS) $(CRISPY_OBJS)
	@$(MKDIR_P) $(dir $@)
	$(CC) $(LDFLAGS_SHARED) -o $@ $^ $(LDFLAGS)
	cd $(OUTDIR) && ln -sf $(LIB_SHARED_FULL) $(LIB_SHARED_MAJOR)
	cd $(OUTDIR) && ln -sf $(LIB_SHARED_MAJOR) $(LIB_SHARED)

# Executable linking
$(OUTDIR)/gowl: $(OBJDIR)/main.o $(OUTDIR)/$(LIB_SHARED_FULL)
	$(CC) -o $@ $(OBJDIR)/main.o -L$(OUTDIR) -lgowl $(LDFLAGS) -rdynamic -Wl,-rpath,'$$ORIGIN'

# Wayland protocol header generation rules
# wlroots headers include these via bare #include "...-protocol.h"
# so they must be on the include path. Generated into project root
# which is already covered by -I. in CFLAGS_INC.
xdg-shell-protocol.h:
	$(WAYLAND_SCANNER) server-header \
		$(WAYLAND_PROTOCOLS_DIR)/stable/xdg-shell/xdg-shell.xml $@

wlr-layer-shell-unstable-v1-protocol.h:
	$(WAYLAND_SCANNER) enum-header \
		protocols/wlr-layer-shell-unstable-v1.xml $@

cursor-shape-v1-protocol.h:
	$(WAYLAND_SCANNER) enum-header \
		$(WAYLAND_PROTOCOLS_DIR)/staging/cursor-shape/cursor-shape-v1.xml $@

# The next three exist for wlroots 0.19 ONLY, and their absence is
# invisible on a machine that also has 0.20 installed.
#
# 0.19's public headers pull generated protocol headers in by bare
# name -- wlr_pointer_constraints_v1.h does
# `#include "pointer-constraints-unstable-v1-protocol.h"' -- so every
# consumer has to run wayland-scanner over the XML itself.  0.20
# replaced those with `#include <wayland-protocols/...-enum.h>', a
# header wayland-protocols now installs, so the includes resolve with
# no generation step and these rules are dead weight there.
#
# gowl picks the newest wlroots present, so a developer box carrying
# both versions never compiles the 0.19 path.  This surfaced only on
# Fedora 43, which has 0.19 and nothing else:
#
#   wlr_pointer_constraints_v1.h:17:10: fatal error:
#       pointer-constraints-unstable-v1-protocol.h: No such file
#
# tests/test-protocol-headers.sh checks every INSTALLED wlroots
# version rather than the selected one, so the next such divergence
# fails here instead of in a container on a distro nobody builds on.
#
# server-header rather than enum-header because these headers name
# interface structs as well as enums.  Generating them under 0.20 is
# harmless -- nothing includes them there.
pointer-constraints-unstable-v1-protocol.h:
	$(WAYLAND_SCANNER) server-header \
		$(WAYLAND_PROTOCOLS_DIR)/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml $@

# The same 0.19 pattern for three staging protocols gowl gained
# afterwards: wlr_color_management_v1.h, wlr_content_type_v1.h and
# wlr_tearing_control_v1.h include their generated headers by bare
# name.  Without these rules Fedora 43's deps build failed in the first.
color-management-v1-protocol.h:
	$(WAYLAND_SCANNER) server-header \
		$(WAYLAND_PROTOCOLS_DIR)/staging/color-management/color-management-v1.xml $@

content-type-v1-protocol.h:
	$(WAYLAND_SCANNER) server-header \
		$(WAYLAND_PROTOCOLS_DIR)/staging/content-type/content-type-v1.xml $@

tearing-control-v1-protocol.h:
	$(WAYLAND_SCANNER) server-header \
		$(WAYLAND_PROTOCOLS_DIR)/staging/tearing-control/tearing-control-v1.xml $@

# tablet-v2 graduated from unstable/ to stable/ in wayland-protocols
# 1.41, under a different file name.  Take whichever this machine has
# rather than pinning a path that breaks on one side of that release.
TABLET_V2_XML := $(firstword $(wildcard \
	$(WAYLAND_PROTOCOLS_DIR)/stable/tablet/tablet-v2.xml \
	$(WAYLAND_PROTOCOLS_DIR)/unstable/tablet/tablet-unstable-v2.xml))

tablet-v2-protocol.h:
	$(WAYLAND_SCANNER) server-header $(TABLET_V2_XML) $@

ext-image-copy-capture-v1-protocol.h:
	$(WAYLAND_SCANNER) server-header \
		$(WAYLAND_PROTOCOLS_DIR)/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml $@

# ext-workspace-v1: staging protocol for workspace discovery /
# activation by external bars.  Generates BOTH a server header and
# the private-code dispatcher; consumed by gowl-ext-workspace.c.
ext-workspace-v1-protocol.h:
	$(WAYLAND_SCANNER) server-header \
		$(WAYLAND_PROTOCOLS_DIR)/staging/ext-workspace/ext-workspace-v1.xml $@

# wlr-output-power-management: wlroots's own header includes the
# generated server header by bare name on every version, so the XML
# vendored in protocols/ is run through the scanner here.
wlr-output-power-management-unstable-v1-protocol.h:
	$(WAYLAND_SCANNER) server-header \
		protocols/wlr-output-power-management-unstable-v1.xml $@

ext-workspace-v1-protocol.c: ext-workspace-v1-protocol.h
	$(WAYLAND_SCANNER) private-code \
		$(WAYLAND_PROTOCOLS_DIR)/staging/ext-workspace/ext-workspace-v1.xml $@

# gowl-input-capture-v1: gowl-private protocol for the InputCapture /
# RemoteDesktop portal backend.  Generates BOTH a server header and the
# private-code dispatcher from the in-tree XML; consumed by
# gowl-input-capture-protocol.c.
# The XML is a prerequisite, not just the recipe's argument.  Without it
# make only checks that the header EXISTS, so a protocol change -- a new
# request, a version bump -- silently never reaches the generated code and
# the failure surfaces as "no member named ..." in a file nobody edited.
gowl-input-capture-v1-protocol.h: protocols/gowl-input-capture-unstable-v1.xml
	$(WAYLAND_SCANNER) server-header $< $@

gowl-input-capture-v1-protocol.c: protocols/gowl-input-capture-unstable-v1.xml \
                                  gowl-input-capture-v1-protocol.h
	$(WAYLAND_SCANNER) private-code $< $@

# GIR generation
$(OUTDIR)/$(GIR_FILE): $(LIB_SRCS) $(LIB_HDRS) | $(OUTDIR)/$(LIB_SHARED_FULL)
	$(GIR_SCANNER) \
		--namespace=$(GIR_NAMESPACE) \
		--nsversion=$(GIR_VERSION) \
		--library=gowl \
		--library-path=$(OUTDIR) \
		--include=GLib-2.0 \
		--include=GObject-2.0 \
		--include=Gio-2.0 \
		--pkg=glib-2.0 \
		--pkg=gobject-2.0 \
		--pkg=gio-2.0 \
		--output=$@ \
		--warn-all \
		$(GIR_CPPFLAGS) \
		-Isrc \
		$(LIB_HDRS) $(LIB_SRCS)

# Typelib compilation
$(OUTDIR)/$(TYPELIB_FILE): $(OUTDIR)/$(GIR_FILE)
	$(GIR_COMPILER) --output=$@ $<

# Development include symlink for C config compilation
# Creates $(BUILDDIR)/include/gowl -> src/ so that
# #include <gowl/gowl.h> resolves during development
$(BUILDDIR):
	@$(MKDIR_P) $(BUILDDIR)

$(BUILDDIR)/include/gowl: | $(BUILDDIR)
	@$(MKDIR_P) $(BUILDDIR)/include
	@ln -sfn $(CURDIR)/src $(BUILDDIR)/include/gowl

# Directory creation
$(OBJDIR): | $(BUILDDIR)/include/gowl
	@$(MKDIR_P) $(OBJDIR)
	@$(MKDIR_P) $(OBJDIR)/core
	@$(MKDIR_P) $(OBJDIR)/config
	@$(MKDIR_P) $(OBJDIR)/module
	@$(MKDIR_P) $(OBJDIR)/boxed
	@$(MKDIR_P) $(OBJDIR)/interfaces
	@$(MKDIR_P) $(OBJDIR)/ipc
	@$(MKDIR_P) $(OBJDIR)/util
	@$(MKDIR_P) $(OBJDIR)/bar
	@$(MKDIR_P) $(OBJDIR)/bar/interfaces
	@$(MKDIR_P) $(OBJDIR)/tests
	@$(MKDIR_P) $(OBJDIR)/deps/yaml-glib/src
	@$(MKDIR_P) $(OBJDIR)/deps/crispy/src/interfaces
	@$(MKDIR_P) $(OBJDIR)/deps/crispy/src/core

$(OUTDIR):
	@$(MKDIR_P) $(OUTDIR)

$(OUTDIR)/modules:
	@$(MKDIR_P) $(OUTDIR)/modules

# pkg-config file generation
$(OUTDIR)/gowl.pc: gowl.pc.in | $(OUTDIR)
	sed \
		-e 's|@PREFIX@|$(PREFIX)|g' \
		-e 's|@LIBDIR@|$(LIBDIR)|g' \
		-e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' \
		-e 's|@VERSION@|$(VERSION)|g' \
		-e 's|@WLROOTS_PC@|$(WLROOTS_PC)|g' \
		-e 's|@XWAYLAND_PC@|$(GOWL_PC_XWAYLAND)|g' \
		$< > $@

# Version header generation.  config.mk is a prerequisite because the
# version lives there: without it a bump left the old header in place,
# and every file including it warned that the -D on its command line
# redefined GOWL_VERSION_MICRO.
src/gowl-version.h: src/gowl-version.h.in config.mk
	sed \
		-e 's|@GOWL_VERSION_MAJOR@|$(VERSION_MAJOR)|g' \
		-e 's|@GOWL_VERSION_MINOR@|$(VERSION_MINOR)|g' \
		-e 's|@GOWL_VERSION_MICRO@|$(VERSION_MICRO)|g' \
		-e 's|@GOWL_VERSION@|$(VERSION)|g' \
		$< > $@

# Clean rules
.PHONY: clean clean-all
clean:
	rm -rf $(BUILDDIR)/$(BUILD_TYPE)
	rm -f $(EVDEV_NAMES_INC)
	rm -f src/gowl-version.h
	rm -f $(CRISPY_DIR)/src/crispy-version.h
	rm -f $(PROTO_HDRS)
	rm -f wlr-layer-shell-unstable-v1-client-protocol.h
	rm -f wlr-layer-shell-unstable-v1-protocol.c
	rm -f xdg-shell-client-protocol.h
	rm -f xdg-shell-protocol.c

clean-all:
	rm -rf $(BUILDDIR)
	rm -f $(EVDEV_NAMES_INC)
	rm -f src/gowl-version.h
	rm -f $(CRISPY_DIR)/src/crispy-version.h
	rm -f $(PROTO_HDRS)
	rm -f wlr-layer-shell-unstable-v1-client-protocol.h
	rm -f wlr-layer-shell-unstable-v1-protocol.c
	rm -f xdg-shell-client-protocol.h
	rm -f xdg-shell-protocol.c

# Installation rules
.PHONY: install install-lib install-bin install-bar install-bar-configs install-headers install-pc install-gir install-modules install-mcp install-portal install-desktop install-systemd install-pam uninstall-pam

install: install-lib install-bin install-bar install-bar-configs install-headers install-pc install-desktop install-systemd install-pam
ifeq ($(BUILD_GIR),1)
install: install-gir
endif
ifeq ($(BUILD_MODULES),1)
install: install-modules
endif
ifeq ($(MCP_AVAILABLE),1)
install: install-mcp
endif
ifeq ($(LIBEIS_AVAILABLE),1)
install: install-portal
endif

install-bin: $(OBJDIR)/main.o $(OUTDIR)/$(LIB_SHARED_FULL)
	$(MKDIR_P) $(DESTDIR)$(BINDIR)
	$(CC) -o $(DESTDIR)$(BINDIR)/gowl $(OBJDIR)/main.o \
		-L$(OUTDIR) -lgowl $(LDFLAGS) -rdynamic \
		-Wl,-rpath,$(LIBDIR)
	chmod 755 $(DESTDIR)$(BINDIR)/gowl
	$(INSTALL_PROGRAM) $(OUTDIR)/gowl-msg $(DESTDIR)$(BINDIR)/gowl-msg
	@# The sticker manager window, when GTK4 and libadwaita were there.
	@if [ -x "$(OUTDIR)/gowl-sticker-manager" ]; then \
		$(INSTALL_PROGRAM) $(OUTDIR)/gowl-sticker-manager \
			$(DESTDIR)$(BINDIR)/gowl-sticker-manager; \
	fi
	@# The emoji finder's command line.
	@if [ -x "$(OUTDIR)/gowl-emoji" ]; then \
		$(INSTALL_PROGRAM) $(OUTDIR)/gowl-emoji \
			$(DESTDIR)$(BINDIR)/gowl-emoji; \
	fi
	@# The sticker library's command line, when libarchive was there.
	@if [ -x "$(OUTDIR)/gowl-sticker" ]; then \
		$(INSTALL_PROGRAM) $(OUTDIR)/gowl-sticker \
			$(DESTDIR)$(BINDIR)/gowl-sticker; \
	fi
	@# The macro module's default voice-command: a bash script, so
	@# nothing to build -- recorder and whisper.cpp are found at run time.
	$(INSTALL_PROGRAM) tools/gowl-stt/gowl-stt $(DESTDIR)$(BINDIR)/gowl-stt
	@# The lock, when there was PAM to build it against.  Its absence is
	@# not an error: the compositor falls back to the built-in module.
	@if [ -x "$(OUTDIR)/gowl-lock" ]; then \
		$(INSTALL_PROGRAM) $(OUTDIR)/gowl-lock \
			$(DESTDIR)$(BINDIR)/gowl-lock; \
		echo "  Installed gowl-lock"; \
	fi

# The PAM service the lock authenticates against.  Without it PAM falls
# back to "other", which on most systems denies everything -- so the
# password would never be accepted and the screen could not be unlocked
# at all.  Never overwrites an existing file: a user who has tuned their
# own stack (a fingerprint reader, a hardware key) must keep it.
install-pam:
	@src=data/gowl-screenlock.pam; dst="$(DESTDIR)$(SYSCONFDIR)/pam.d/gowl"; \
	if [ -e "$$dst" ]; then \
		echo "  PAM profile $$dst already present, leaving it"; \
	elif [ -n "$(DESTDIR)" ] || [ "`id -u`" = 0 ] \
	     || [ -w "$(SYSCONFDIR)/pam.d" ]; then \
		$(MKDIR_P) "$(DESTDIR)$(SYSCONFDIR)/pam.d" && \
		$(INSTALL_DATA) "$$src" "$$dst" && \
		echo "  Installed the gowl PAM profile -> $$dst"; \
	else \
		echo "  Skipped $$dst (need root); run: sudo make install-pam"; \
	fi

uninstall-pam:
	rm -f $(DESTDIR)$(SYSCONFDIR)/pam.d/gowl

install-lib: $(OUTDIR)/$(LIB_STATIC) $(OUTDIR)/$(LIB_SHARED_FULL)
	$(MKDIR_P) $(DESTDIR)$(LIBDIR)
	$(INSTALL_DATA) $(OUTDIR)/$(LIB_STATIC) $(DESTDIR)$(LIBDIR)/
	$(INSTALL_DATA) $(OUTDIR)/$(LIB_SHARED_FULL) $(DESTDIR)$(LIBDIR)/
	cd $(DESTDIR)$(LIBDIR) && ln -sf $(LIB_SHARED_FULL) $(LIB_SHARED_MAJOR)
	cd $(DESTDIR)$(LIBDIR) && ln -sf $(LIB_SHARED_MAJOR) $(LIB_SHARED)
	@if [ -z "$(DESTDIR)" ] && command -v ldconfig >/dev/null 2>&1; then \
		echo "  Running ldconfig..."; \
		$(LDCONFIG) || true; \
	fi

install-headers:
	$(MKDIR_P) $(DESTDIR)$(INCLUDEDIR)/gowl
	$(INSTALL_DATA) src/gowl.h $(DESTDIR)$(INCLUDEDIR)/gowl/
	$(INSTALL_DATA) src/gowl-types.h $(DESTDIR)$(INCLUDEDIR)/gowl/
	$(INSTALL_DATA) src/gowl-enums.h $(DESTDIR)$(INCLUDEDIR)/gowl/
	$(INSTALL_DATA) src/gowl-version.h $(DESTDIR)$(INCLUDEDIR)/gowl/
	@# One loop over every source subdirectory rather than a line
	@# apiece.  Two reasons, both learned the hard way:
	@#
	@#   * A directory that no longer has headers -- src/layout, whose
	@#     layouts became modules -- made `install src/layout/*.h' fail
	@#     on the unexpanded glob, and install-headers died there.
	@#     Every directory listed AFTER it was therefore never
	@#     installed: src/ipc and src/util silently went missing from
	@#     /usr/include/gowl for as long as the rule existed.
	@#   * A new subdirectory used to need its own two lines.  src/fx
	@#     and src/barkit did not get them, so a bar plugin built
	@#     against an INSTALLED gowl could not find gowl/barkit/*.h --
	@#     which is the whole contract a plugin compiles against.
	@#
	@# Empty directories are skipped, so this stays correct whether or
	@# not a given subdirectory has headers today.
	@set -e; \
	for d in $(HEADER_SUBDIRS); do \
		set -- src/$$d/*.h; \
		[ -e "$$1" ] || continue; \
		$(MKDIR_P) $(DESTDIR)$(INCLUDEDIR)/gowl/$$d; \
		$(INSTALL_DATA) "$$@" $(DESTDIR)$(INCLUDEDIR)/gowl/$$d/; \
	done

install-pc: $(OUTDIR)/gowl.pc
	$(MKDIR_P) $(DESTDIR)$(PKGCONFIGDIR)
	$(INSTALL_DATA) $(OUTDIR)/gowl.pc $(DESTDIR)$(PKGCONFIGDIR)/

install-gir: $(OUTDIR)/$(GIR_FILE) $(OUTDIR)/$(TYPELIB_FILE)
	$(MKDIR_P) $(DESTDIR)$(GIRDIR)
	$(MKDIR_P) $(DESTDIR)$(TYPELIBDIR)
	$(INSTALL_DATA) $(OUTDIR)/$(GIR_FILE) $(DESTDIR)$(GIRDIR)/
	$(INSTALL_DATA) $(OUTDIR)/$(TYPELIB_FILE) $(DESTDIR)$(TYPELIBDIR)/

install-desktop:
	$(MKDIR_P) $(DESTDIR)$(DATADIR)/wayland-sessions
	$(INSTALL_DATA) data/gowl.desktop $(DESTDIR)$(DATADIR)/wayland-sessions/
	$(MKDIR_P) $(DESTDIR)$(DATADIR)/icons/hicolor/256x256/apps
	$(INSTALL_DATA) data/logo-256.png $(DESTDIR)$(DATADIR)/icons/hicolor/256x256/apps/gowl.png
	$(MKDIR_P) $(DESTDIR)$(DATADIR)/gowl
	$(INSTALL_DATA) data/default-config.yaml $(DESTDIR)$(DATADIR)/gowl/default-config.yaml
	$(INSTALL_DATA) data/menu.yaml $(DESTDIR)$(DATADIR)/gowl/menu.yaml
	$(MKDIR_P) $(DESTDIR)$(SYSCONFDIR)/gowl
	@if [ ! -f $(DESTDIR)$(SYSCONFDIR)/gowl/config.yaml ]; then \
		$(INSTALL_DATA) data/default-config.yaml $(DESTDIR)$(SYSCONFDIR)/gowl/config.yaml; \
	fi

install-systemd:
	$(MKDIR_P) $(DESTDIR)$(SYSTEMD_USERUNITDIR)
	$(INSTALL_DATA) data/gowl-session.target $(DESTDIR)$(SYSTEMD_USERUNITDIR)/

install-modules:
	$(MKDIR_P) $(DESTDIR)$(MODULEDIR)
	@for mod in $(OUTDIR)/modules/*.so; do \
		if [ -f "$$mod" ]; then \
			$(INSTALL_DATA) "$$mod" $(DESTDIR)$(MODULEDIR)/; \
		fi \
	done

install-bar: $(OUTDIR)/gowlbar
	$(MKDIR_P) $(DESTDIR)$(BINDIR)
	$(INSTALL_PROGRAM) $(OUTDIR)/gowlbar $(DESTDIR)$(BINDIR)/gowlbar
	$(MKDIR_P) $(DESTDIR)$(BAR_MODULEDIR)

install-mcp: $(OUTDIR)/gowl-mcp
	$(MKDIR_P) $(DESTDIR)$(BINDIR)
	$(INSTALL_PROGRAM) $(OUTDIR)/gowl-mcp $(DESTDIR)$(BINDIR)/gowl-mcp

# InputCapture/RemoteDesktop portal backend: the binary, its .portal
# registration, the routing portals.conf, and the D-Bus .service so
# xdg-desktop-portal can activate it.  The .service @BINDIR@ is expanded
# at install time.
install-portal: $(OUTDIR)/xdg-desktop-portal-gowl
	$(MKDIR_P) $(DESTDIR)$(BINDIR)
	$(INSTALL_PROGRAM) $(OUTDIR)/xdg-desktop-portal-gowl \
		$(DESTDIR)$(BINDIR)/xdg-desktop-portal-gowl
	$(MKDIR_P) $(DESTDIR)$(DATADIR)/xdg-desktop-portal/portals
	$(INSTALL_DATA) data/gowl.portal \
		$(DESTDIR)$(DATADIR)/xdg-desktop-portal/portals/gowl.portal
	$(MKDIR_P) $(DESTDIR)$(DATADIR)/xdg-desktop-portal
	$(INSTALL_DATA) data/gowl-portals.conf \
		$(DESTDIR)$(DATADIR)/xdg-desktop-portal/gowl-portals.conf
	$(MKDIR_P) $(DESTDIR)$(DATADIR)/dbus-1/services
	sed 's|@BINDIR@|$(BINDIR)|g' \
		data/org.freedesktop.impl.portal.desktop.gowl.service.in \
		> $(DESTDIR)$(DATADIR)/dbus-1/services/org.freedesktop.impl.portal.desktop.gowl.service

install-bar-configs:
	$(MKDIR_P) $(DESTDIR)$(DATADIR)/gowl
	$(INSTALL_DATA) data/default-bar.yaml $(DESTDIR)$(DATADIR)/gowl/default-bar.yaml
	$(INSTALL_DATA) data/example-bar.c $(DESTDIR)$(DATADIR)/gowl/example-bar.c
	$(INSTALL_DATA) data/example-input-remap.yaml $(DESTDIR)$(DATADIR)/gowl/example-input-remap.yaml
	$(INSTALL_DATA) data/example-input-remap.c $(DESTDIR)$(DATADIR)/gowl/example-input-remap.c
	@# The example macros go where a bare `macro-run NAME' finds them:
	@# $(DATADIR)/gowl/macros is on the macro module's search path.
	$(MKDIR_P) $(DESTDIR)$(DATADIR)/gowl/macros
	for f in data/macros/*.c; do \
		$(INSTALL_DATA) "$$f" $(DESTDIR)$(DATADIR)/gowl/macros/ || exit 1; \
	done

# Agent skills: skills/<name>/SKILL.md bundles teaching an agent to use
# gowl (`/gowl-msg': the IPC socket and the wire protocol).  Per-user, so
# not part of `install' and needing neither a build nor root.  Copied by
# default, so the installed skill survives this checkout moving; with
# SKILLS_LINK=1 each is a symlink to the checkout, so an edit here is live.
# A skill directory already there is replaced only if it is ours: one
# with the same SKILL.md name, or a symlink into this tree.
SKILLS_SRC_DIR := skills
SKILLS := $(notdir $(patsubst %/,%,$(dir $(wildcard $(SKILLS_SRC_DIR)/*/SKILL.md))))

.PHONY: install-skills uninstall-skills
install-skills:
	@test -n "$(SKILLS)" || { echo "no skills under $(SKILLS_SRC_DIR)/"; exit 1; }
	$(MKDIR_P) $(DESTDIR)$(SKILLS_DIR)
	@for s in $(SKILLS); do \
		dst="$(DESTDIR)$(SKILLS_DIR)/$$s"; \
		if [ -L "$$dst" ]; then \
			rm -f "$$dst" || exit 1; \
		elif [ -e "$$dst" ]; then \
			if ! grep -qx "name: $$s" "$$dst/SKILL.md" 2>/dev/null; then \
				echo "$$dst exists and is not this skill; leaving it"; \
				exit 1; \
			fi; \
			rm -rf "$$dst" || exit 1; \
		fi; \
		if [ "$(SKILLS_LINK)" = "1" ]; then \
			ln -s "$(abspath $(SKILLS_SRC_DIR))/$$s" "$$dst" || exit 1; \
			echo "  linked    $$dst -> $(abspath $(SKILLS_SRC_DIR))/$$s"; \
		else \
			cp -R "$(SKILLS_SRC_DIR)/$$s" "$$dst" || exit 1; \
			chmod -R u+rwX,go+rX "$$dst" || exit 1; \
			echo "  installed $$dst"; \
		fi; \
	done

uninstall-skills:
	@for s in $(SKILLS); do \
		dst="$(DESTDIR)$(SKILLS_DIR)/$$s"; \
		if [ -L "$$dst" ] || grep -qx "name: $$s" "$$dst/SKILL.md" 2>/dev/null; then \
			rm -rf "$$dst" && echo "  removed   $$dst" || exit 1; \
		fi; \
	done

# Uninstall
.PHONY: uninstall
uninstall:
	rm -f $(DESTDIR)$(BINDIR)/gowl
	rm -f $(DESTDIR)$(BINDIR)/gowlbar
	rm -f $(DESTDIR)$(BINDIR)/gowl-mcp
	rm -f $(DESTDIR)$(BINDIR)/gowl-msg
	rm -f $(DESTDIR)$(BINDIR)/gowl-sticker
	rm -f $(DESTDIR)$(BINDIR)/gowl-emoji
	rm -f $(DESTDIR)$(BINDIR)/gowl-sticker-manager
	rm -f $(DESTDIR)$(BINDIR)/gowl-stt
	rm -f $(DESTDIR)$(BINDIR)/gowl-lock
	rm -f $(DESTDIR)$(BINDIR)/xdg-desktop-portal-gowl
	rm -f $(DESTDIR)$(DATADIR)/xdg-desktop-portal/portals/gowl.portal
	rm -f $(DESTDIR)$(DATADIR)/xdg-desktop-portal/gowl-portals.conf
	rm -f $(DESTDIR)$(DATADIR)/dbus-1/services/org.freedesktop.impl.portal.desktop.gowl.service
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_STATIC)
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_SHARED_FULL)
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_SHARED_MAJOR)
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_SHARED)
	rm -rf $(DESTDIR)$(INCLUDEDIR)/gowl
	rm -f $(DESTDIR)$(PKGCONFIGDIR)/gowl.pc
	rm -f $(DESTDIR)$(GIRDIR)/$(GIR_FILE)
	rm -f $(DESTDIR)$(TYPELIBDIR)/$(TYPELIB_FILE)
	rm -rf $(DESTDIR)$(MODULEDIR)
	rm -rf $(DESTDIR)$(BAR_MODULEDIR)
	rm -f $(DESTDIR)$(DATADIR)/gowl/default-bar.yaml
	rm -f $(DESTDIR)$(DATADIR)/gowl/menu.yaml
	rm -f $(DESTDIR)$(DATADIR)/gowl/example-bar.c
	rm -f $(DESTDIR)$(DATADIR)/gowl/example-input-remap.yaml
	rm -f $(DESTDIR)$(DATADIR)/gowl/example-input-remap.c
	for f in data/macros/*.c; do \
		rm -f $(DESTDIR)$(DATADIR)/gowl/macros/$$(basename "$$f"); \
	done
	-rmdir $(DESTDIR)$(DATADIR)/gowl/macros 2>/dev/null
	rm -f $(DESTDIR)$(DATADIR)/wayland-sessions/gowl.desktop
	rm -f $(DESTDIR)$(DATADIR)/wayland-sessions/gowl-debug.desktop
	rm -f $(DESTDIR)$(DATADIR)/icons/hicolor/256x256/apps/gowl.png

# Always out of date, so the stamps above are re-evaluated every run.
.PHONY: FORCE
FORCE:
