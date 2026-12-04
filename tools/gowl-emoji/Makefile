# Makefile - gowl-emoji, find emoji and insert one under gowl.
#
# Links libgowl for the emoji index (src/emoji).  No dependency of its
# own beyond what libgowl already needs.
CC ?= gcc
CSTD = -std=gnu89

OUTDIR ?= .
LIBDIR ?= $(OUTDIR)
SRCDIR ?= ../../src
YAMLGLIB_DIR ?= ../../deps/yaml-glib

PKG_DEPS = glib-2.0 gobject-2.0 gio-2.0 gio-unix-2.0 json-glib-1.0
PKG_CFLAGS = $(shell pkg-config --cflags $(PKG_DEPS))
PKG_LIBS = $(shell pkg-config --libs $(PKG_DEPS))

SRC = gowl-emoji.c
OUT = $(OUTDIR)/gowl-emoji

all: $(OUT)

$(OUT): $(SRC) $(wildcard $(SRCDIR)/emoji/*.h)
	$(CC) $(CSTD) -Wall -Wextra -Wno-unused-parameter $(EXTRA_CFLAGS) \
	    -I$(SRCDIR) -I$(YAMLGLIB_DIR)/src \
	    $(PKG_CFLAGS) -o $@ $(SRC) -L$(LIBDIR) -lgowl \
	    -Wl,-rpath,$(abspath $(LIBDIR)) $(PKG_LIBS)

clean:
	rm -f $(OUT)

.PHONY: all clean
