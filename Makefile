# msi-ambilight
#
# Build:          make
# Install:        make install
# Remove:         make uninstall
# Regen protocol: make regen-protocol   (only needed if the XML changes)
#
# Override locations with: make install PREFIX=/usr/local

PREFIX     ?= $(HOME)/.local
BINDIR     ?= $(PREFIX)/bin
APPDIR     ?= $(PREFIX)/share/applications
CONFIGDIR  ?= $(HOME)/.config/msi-ambilight

CC         ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS     ?= -O2 -Wall -Wextra

# pkg-config is optional: fall back to plain linker flags.
HAVE_PKG_CONFIG := $(shell command -v $(PKG_CONFIG) 2>/dev/null)
ifneq ($(HAVE_PKG_CONFIG),)
WAYLAND_CFLAGS := $(shell $(PKG_CONFIG) --cflags wayland-client 2>/dev/null)
WAYLAND_LIBS   := $(shell $(PKG_CONFIG) --libs wayland-client 2>/dev/null)
endif
ifeq ($(strip $(WAYLAND_LIBS)),)
WAYLAND_CFLAGS :=
WAYLAND_LIBS   := -lwayland-client
endif

CPPFLAGS += $(WAYLAND_CFLAGS)
LDLIBS   += $(WAYLAND_LIBS) -lpthread -lm

BIN := msi-ambilight
SRC := src/ambilight.c src/wlr-screencopy-protocol.c
HDR := src/wlr-screencopy-client.h
XML := src/wlr-screencopy-unstable-v1.xml

.PHONY: all build clean distclean install uninstall regen-protocol

all: build

build: $(BIN)

# The generated Wayland bindings are committed, so a normal build does not
# need wayland-scanner.
$(BIN): $(SRC) $(HDR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $(SRC) $(LDLIBS)

regen-protocol:
	wayland-scanner client-header $(XML) $(HDR)
	wayland-scanner private-code  $(XML) src/wlr-screencopy-protocol.c

install: build
	install -d "$(BINDIR)" "$(APPDIR)" "$(CONFIGDIR)"
	install -m 755 $(BIN) "$(BINDIR)/$(BIN)"
	install -m 755 scripts/msi-ambilight-toggle "$(BINDIR)/msi-ambilight-toggle"
	sed 's|@EXEC@|$(BINDIR)/msi-ambilight-toggle|' \
		data/msi-ambilight.desktop.in > "$(APPDIR)/msi-ambilight.desktop"
	@if [ ! -f "$(CONFIGDIR)/config" ]; then \
		install -m 644 config/config.example "$(CONFIGDIR)/config"; \
		echo "Installed default config: $(CONFIGDIR)/config"; \
	fi
	@command -v update-desktop-database >/dev/null 2>&1 && \
		update-desktop-database "$(APPDIR)" || true
	@echo "Installed. Toggle with: $(BINDIR)/msi-ambilight-toggle"

uninstall:
	rm -f "$(BINDIR)/$(BIN)" "$(BINDIR)/msi-ambilight-toggle"
	rm -f "$(APPDIR)/msi-ambilight.desktop"
	@command -v update-desktop-database >/dev/null 2>&1 && \
		update-desktop-database "$(APPDIR)" || true
	@echo "Removed. Your config was kept at $(CONFIGDIR)/config"

clean:
	rm -f $(BIN)

distclean: clean
	rm -f $(HDR) src/wlr-screencopy-protocol.c
