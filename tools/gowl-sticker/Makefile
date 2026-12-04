# Makefile - gowl-sticker, the sticker library's command line.
#
# Links libgowl for the library (src/stickers) and libarchive for zips.
# libarchive is this program's alone: libgowl, and so the compositor
# and cmacs, never link it.
CC ?= gcc
CSTD = -std=gnu89

OUTDIR ?= .
LIBDIR ?= $(OUTDIR)
SRCDIR ?= ../../src
YAMLGLIB_DIR ?= ../../deps/yaml-glib

PKG_DEPS = glib-2.0 gobject-2.0 gio-2.0 gio-unix-2.0 json-glib-1.0 libarchive
PKG_CFLAGS = $(shell pkg-config --cflags $(PKG_DEPS))
PKG_LIBS = $(shell pkg-config --libs $(PKG_DEPS))
VERSION ?= 0.0.0

SRC = gowl-sticker.c sticker-archive.c
HDR = sticker-archive.h
OUT = $(OUTDIR)/gowl-sticker

all: $(OUT)

$(OUT): $(SRC) $(HDR) $(wildcard $(SRCDIR)/stickers/*.h)
	$(CC) $(CSTD) -Wall -Wextra -Wno-unused-parameter $(EXTRA_CFLAGS) \
	    -DGOWL_VERSION='"$(VERSION)"' -I$(SRCDIR) -I$(YAMLGLIB_DIR)/src \
	    $(PKG_CFLAGS) -o $@ $(SRC) -L$(LIBDIR) -lgowl \
	    -Wl,-rpath,$(abspath $(LIBDIR)) $(PKG_LIBS)

clean:
	rm -f $(OUT)

.PHONY: all clean
