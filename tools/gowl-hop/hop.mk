# gowl-hop: the live-migrating Wayland proxy (docs/hop.org).
#
# Included by gowl's top-level Makefile so the tool's rules live with
# the tool.  Standalone binary (links no libgowl), built by its own
# Makefile like xdg-desktop-portal-gowl.  Every source and header is a
# prerequisite, so a change to any of them rebuilds the binary the
# tests then run (a list that named a few files once let the portal's
# tests run against old code).

.PHONY: gowl-hop install-hop
all: gowl-hop
test: gowl-hop
install: install-hop

gowl-hop: $(OUTDIR)/gowl-hop

HOP_SOURCES := $(filter-out %-protocol.c tools/gowl-hop/hop-proto-table.c, \
	$(wildcard tools/gowl-hop/*.c tools/gowl-hop/*.h)) \
	tools/gowl-hop/Makefile tests/hop-test-client.c \
	tests/hop-x11-test-client.c

# One sub-make builds both: the proxy and the test client it is
# tested with share the scanner output.
$(OUTDIR)/gowl-hop $(OUTDIR)/hop-test-client: $(HOP_SOURCES) | $(OUTDIR)
	$(MAKE) -C tools/gowl-hop OUTDIR=$(abspath $(OUTDIR))

# The end-to-end test runs two private headless compositors, the proxy
# and the test client as separate processes.
$(OUTDIR)/test-hop: $(OUTDIR)/gowl-hop $(OUTDIR)/hop-test-client $(OUTDIR)/gowl
$(OUTDIR)/test-hop: TEST_LDFLAGS += $(shell $(PKG_CONFIG) --libs gio-unix-2.0 json-glib-1.0 cairo)
$(OBJDIR)/tests/test-hop.o: TEST_CFLAGS += $(shell $(PKG_CONFIG) --cflags gio-unix-2.0 json-glib-1.0 cairo) \
	-DGOWL_HOP_TEST_BIN_DIR='"$(abspath $(OUTDIR))"'

install-hop: $(OUTDIR)/gowl-hop
	$(MKDIR_P) $(DESTDIR)$(BINDIR)
	$(INSTALL_PROGRAM) $(OUTDIR)/gowl-hop $(DESTDIR)$(BINDIR)/gowl-hop
