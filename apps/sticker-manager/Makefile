# Makefile - gowl-sticker-manager, a GTK4 window over the sticker library.
#
# For gowl without cmacs (cmacs has M-x cmacs-stickers).  Links libgowl,
# GTK4, libadwaita, and libarchive through gowl-sticker's archive code,
# compiled in so a zip dropped on the window imports the same way
# `gowl-sticker import' does.
CC ?= gcc
# GTK4's headers need C99 (inline functions, mixed declarations), so
# this one program is not gnu89 like the rest of gowl.
CSTD = -std=gnu11

OUTDIR ?= .
LIBDIR ?= $(OUTDIR)
SRCDIR ?= ../../src
TOOLDIR ?= ../../tools/gowl-sticker
YAMLGLIB_DIR ?= ../../deps/yaml-glib

PKG_DEPS = gtk4 libadwaita-1 json-glib-1.0 libarchive
PKG_CFLAGS = $(shell pkg-config --cflags $(PKG_DEPS))
PKG_LIBS = $(shell pkg-config --libs $(PKG_DEPS))
VERSION ?= 0.0.0

SRC = gowl-sticker-manager.c $(TOOLDIR)/sticker-archive.c
OUT = $(OUTDIR)/gowl-sticker-manager

all: $(OUT)

$(OUT): $(SRC) $(TOOLDIR)/sticker-archive.h $(wildcard $(SRCDIR)/stickers/*.h)
	$(CC) $(CSTD) -Wall -Wextra -Wno-unused-parameter $(EXTRA_CFLAGS) \
	    -DGOWL_VERSION='"$(VERSION)"' -I$(SRCDIR) -I$(TOOLDIR) \
	    -I$(YAMLGLIB_DIR)/src $(PKG_CFLAGS) -o $@ $(SRC) -L$(LIBDIR) -lgowl \
	    -Wl,-rpath,$(abspath $(LIBDIR)) $(PKG_LIBS)

clean:
	rm -f $(OUT)

.PHONY: all clean
