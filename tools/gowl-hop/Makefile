# gowl-hop -- live-migrating Wayland proxy.
#
# Standalone binary (links no libgowl): a Wayland SERVER to the
# application and a Wayland CLIENT of whichever compositor the
# application is on.  GLib, json-glib and libwayland only.
#
# Two generated layers:
#   - wayland-scanner `private-code' for every protocol: the
#     `struct wl_interface' descriptions libwayland marshals with
#     (the core protocol's come from libwayland itself);
#   - hop-gen (in this directory, GMarkupParser) over the same XML:
#     what each message means for a rebuild -- destructor, creates an
#     object, setter slot -- which `struct wl_interface' does not carry.
#
# The parent Makefile calls this with OUTDIR set; `make' here alone
# builds into this directory.

CC ?= gcc
CSTD = -std=gnu89
WARN = -Wall -Wextra

PKG_DEPS = glib-2.0 gio-2.0 gio-unix-2.0 json-glib-1.0 \
           wayland-server wayland-client
PKG_CFLAGS = $(shell pkg-config --cflags $(PKG_DEPS))
PKG_LIBS = $(shell pkg-config --libs $(PKG_DEPS))
GEN_CFLAGS = $(shell pkg-config --cflags glib-2.0)
GEN_LIBS = $(shell pkg-config --libs glib-2.0)

WAYLAND_SCANNER = $(shell pkg-config --variable=wayland_scanner wayland-scanner 2>/dev/null || echo wayland-scanner)
WL_XML = $(shell pkg-config --variable=pkgdatadir wayland-scanner)/wayland.xml
WP_DIR = $(shell pkg-config --variable=pkgdatadir wayland-protocols)

OUTDIR ?= .

# Every protocol gowl-hop knows.  Knowing one is not offering it: the
# allow list in hop-policy.c decides that.  cursor-shape names tablet
# tools, so tablet-v2 is here for its interface structs only.
PROTO_XML = \
	$(WP_DIR)/stable/xdg-shell/xdg-shell.xml \
	$(WP_DIR)/stable/viewporter/viewporter.xml \
	$(WP_DIR)/stable/presentation-time/presentation-time.xml \
	$(WP_DIR)/stable/linux-dmabuf/linux-dmabuf-v1.xml \
	$(WP_DIR)/stable/tablet/tablet-v2.xml \
	$(WP_DIR)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml \
	$(WP_DIR)/unstable/xdg-output/xdg-output-unstable-v1.xml \
	$(WP_DIR)/unstable/relative-pointer/relative-pointer-unstable-v1.xml \
	$(WP_DIR)/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml \
	$(WP_DIR)/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml \
	$(WP_DIR)/unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml \
	$(WP_DIR)/unstable/primary-selection/primary-selection-unstable-v1.xml \
	$(WP_DIR)/unstable/text-input/text-input-unstable-v3.xml \
	$(WP_DIR)/staging/fractional-scale/fractional-scale-v1.xml \
	$(WP_DIR)/staging/single-pixel-buffer/single-pixel-buffer-v1.xml \
	$(WP_DIR)/staging/cursor-shape/cursor-shape-v1.xml \
	$(WP_DIR)/staging/xdg-activation/xdg-activation-v1.xml \
	$(WP_DIR)/staging/content-type/content-type-v1.xml \
	$(WP_DIR)/staging/tearing-control/tearing-control-v1.xml \
	$(WP_DIR)/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml

PROTO_C = $(patsubst %.xml,%-protocol.c,$(notdir $(PROTO_XML)))
PROTO_O = $(PROTO_C:.c=.o)

SRCS = main.c hop-args.c hop-object.c hop-conn.c hop-server.c hop-policy.c \
       hop-hooks.c hop-migrate.c hop-control.c hop-inhibit.c hop-x11.c
OBJS = $(SRCS:.c=.o) hop-proto-table.o $(PROTO_O)
HDRS = hop.h hop-proto.h linux-dmabuf-v1-client-protocol.h \
       keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h
OUT = $(OUTDIR)/gowl-hop

# The test client: a plain xdg-shell client that draws a known colour,
# records what it is typed, and checks round-trip ordering.  Built here
# because the GTest in tests/test-hop.c drives it.
TEST_CLIENT = $(OUTDIR)/hop-test-client
TEST_CLIENT_SRC = ../../tests/hop-test-client.c
TEST_CLIENT_HDRS = xdg-shell-client-protocol.h
TEST_CLIENT_OBJS = xdg-shell-protocol.o
TEST_CLIENT_LIBS = $(shell pkg-config --libs wayland-client xkbcommon) -lrt
TEST_CLIENT_CFLAGS = $(shell pkg-config --cflags wayland-client xkbcommon)
# The GPU half (--dmabuf, --syncobj) needs GBM and libdrm; without them
# the client builds without it and the GPU tests skip.
HAVE_GBM := $(shell pkg-config --exists gbm libdrm && echo 1 || echo 0)
ifeq ($(HAVE_GBM),1)
TEST_CLIENT_HDRS += linux-dmabuf-v1-client-protocol.h \
                    linux-drm-syncobj-v1-client-protocol.h
TEST_CLIENT_OBJS += linux-dmabuf-v1-protocol.o linux-drm-syncobj-v1-protocol.o
TEST_CLIENT_LIBS += $(shell pkg-config --libs gbm libdrm)
TEST_CLIENT_CFLAGS += $(shell pkg-config --cflags gbm libdrm) -DHOP_TEST_GPU=1
endif

# The X11 one (run --x11): an Xlib window with the same colour.
# Without libX11 it is not built and the X11 test skips.
X11_TEST_CLIENT = $(OUTDIR)/hop-x11-test-client
X11_TEST_CLIENT_SRC = ../../tests/hop-x11-test-client.c
HAVE_X11 := $(shell pkg-config --exists x11 && echo 1 || echo 0)

all: $(OUT) $(TEST_CLIENT)
ifeq ($(HAVE_X11),1)
all: $(X11_TEST_CLIENT)
endif

vpath %.xml $(sort $(dir $(PROTO_XML)))

%-protocol.c: %.xml
	$(WAYLAND_SCANNER) private-code $< $@

xdg-shell-client-protocol.h: $(WP_DIR)/stable/xdg-shell/xdg-shell.xml
	$(WAYLAND_SCANNER) client-header $< $@

keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h: $(WP_DIR)/unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

linux-dmabuf-v1-client-protocol.h: $(WP_DIR)/stable/linux-dmabuf/linux-dmabuf-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

linux-drm-syncobj-v1-client-protocol.h: $(WP_DIR)/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

hop-gen: hop-gen.c
	$(CC) $(CSTD) $(WARN) $(GEN_CFLAGS) -o $@ $< $(GEN_LIBS)

hop-proto-table.c: hop-gen $(PROTO_XML)
	./hop-gen $@ $(WL_XML) $(PROTO_XML)

hop-proto-table.o: hop-proto-table.c hop-proto.h
	$(CC) $(CSTD) $(WARN) -I. $(PKG_CFLAGS) -c $< -o $@

%-protocol.o: %-protocol.c
	$(CC) $(CSTD) $(WARN) -I. $(PKG_CFLAGS) -c $< -o $@

$(SRCS:.c=.o): %.o: %.c $(HDRS)
	$(CC) $(CSTD) $(WARN) -I. $(PKG_CFLAGS) -c $< -o $@

$(OUT): $(OBJS)
	$(CC) $(CSTD) -o $@ $(OBJS) $(PKG_LIBS)

$(TEST_CLIENT): $(TEST_CLIENT_SRC) $(TEST_CLIENT_HDRS) $(TEST_CLIENT_OBJS)
	$(CC) $(CSTD) $(WARN) -I. $(TEST_CLIENT_CFLAGS) -o $@ \
	    $(TEST_CLIENT_SRC) $(TEST_CLIENT_OBJS) $(TEST_CLIENT_LIBS)

$(X11_TEST_CLIENT): $(X11_TEST_CLIENT_SRC)
	$(CC) $(CSTD) $(WARN) $(shell pkg-config --cflags x11) -o $@ \
	    $(X11_TEST_CLIENT_SRC) $(shell pkg-config --libs x11)

clean:
	rm -f $(OBJS) $(PROTO_C) hop-proto-table.c hop-gen \
	    xdg-shell-client-protocol.h linux-dmabuf-v1-client-protocol.h \
	    linux-drm-syncobj-v1-client-protocol.h \
	    keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h \
	    $(OUT) $(TEST_CLIENT) $(X11_TEST_CLIENT)

.PHONY: all clean
