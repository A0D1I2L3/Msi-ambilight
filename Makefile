# msi-ambilight
#
#   make                 build the core library, Wayland backend and CLI
#   make core            build only the display-server-independent core
#   make test            run the core test suite
#   sudo make install    system-wide install under /usr/local
#   make install-user    per-user install under ~/.local
#   make install-core    install only the core library and header
#   make uninstall       remove an install with the same PREFIX
#   make install-udev    install the hidraw permission rule (needs root)
#   make regen-protocol  regenerate Wayland bindings if the XML changes
#
# Override locations with PREFIX=/somewhere, DESTDIR=/staging, etc.

VERSION      := 1.0.0
SO_VERSION   := 1

PREFIX       ?= /usr/local
EXEC_PREFIX  ?= $(PREFIX)
BINDIR       ?= $(EXEC_PREFIX)/bin
LIBDIR       ?= $(EXEC_PREFIX)/lib
INCLUDEDIR   ?= $(PREFIX)/include
PKGCONFIGDIR ?= $(LIBDIR)/pkgconfig
DATADIR      ?= $(PREFIX)/share
APPDIR       ?= $(DATADIR)/applications
DOCDIR       ?= $(DATADIR)/doc/msi-ambilight
CONFIGDIR    ?= $(HOME)/.config/msi-ambilight
UDEVRULESDIR ?= /etc/udev/rules.d
DESTDIR      ?=

CC           ?= cc
AR           ?= ar
PKG_CONFIG   ?= pkg-config
CFLAGS       ?= -O2 -std=c11 -Wall -Wextra -Wpedantic
CPPFLAGS     += -Iinclude -Isrc
INSTALL      ?= install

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

LDLIBS += $(WAYLAND_LIBS) -lm

BUILD            := build
CORE_LIB         := $(BUILD)/libmsi-ambilight.a
CORE_SHLIB_FULL  := $(BUILD)/libmsi-ambilight.so.$(VERSION)
CORE_SHLIB_NAME  := $(BUILD)/libmsi-ambilight.so.$(SO_VERSION)
CORE_SHLIB_LINK  := $(BUILD)/libmsi-ambilight.so
WAYLAND_LIB      := $(BUILD)/libmsi-ambilight-wayland.a
WAYLAND_SHLIB_FULL := $(BUILD)/libmsi-ambilight-wayland.so.$(VERSION)
WAYLAND_SHLIB_NAME := $(BUILD)/libmsi-ambilight-wayland.so.$(SO_VERSION)
WAYLAND_SHLIB_LINK := $(BUILD)/libmsi-ambilight-wayland.so
BIN              := $(BUILD)/msi-ambilight
TEST             := $(BUILD)/test_core

CORE_SOURCES    := src/msi_ambilight.c
WAYLAND_SOURCES := src/capture_wlr.c src/wlr-screencopy-protocol.c
CORE_OBJECTS    := $(CORE_SOURCES:src/%.c=$(BUILD)/%.o)
WAYLAND_OBJECTS := $(WAYLAND_SOURCES:src/%.c=$(BUILD)/%.o)
CLI_OBJECTS     := $(BUILD)/cli.o
TEST_OBJECTS    := $(BUILD)/test_core.o
HEADERS         := include/msi_ambilight.h include/msi_ambilight_wayland.h \
                   src/wlr-screencopy-client.h
XML             := src/wlr-screencopy-unstable-v1.xml

.PHONY: all build core wayland lib shared test check clean distclean \
        install install-core install-user uninstall install-udev \
        uninstall-udev regen-protocol

all: $(CORE_LIB) $(CORE_SHLIB_FULL) $(WAYLAND_LIB) $(WAYLAND_SHLIB_FULL) $(BIN)

build: all

core: $(CORE_LIB) $(CORE_SHLIB_FULL)

wayland: $(WAYLAND_LIB) $(WAYLAND_SHLIB_FULL)

lib: core wayland

shared: $(CORE_SHLIB_FULL) $(WAYLAND_SHLIB_FULL)

$(BUILD)/%.o: src/%.c $(HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WAYLAND_CFLAGS) -fPIC -c -o $@ $<

$(BUILD)/test_core.o: tests/test_core.c include/msi_ambilight.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

$(CORE_LIB): $(CORE_OBJECTS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(WAYLAND_LIB): $(WAYLAND_OBJECTS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(CORE_SHLIB_FULL): $(CORE_OBJECTS)
	@mkdir -p $(dir $@)
	$(CC) -shared -Wl,-soname,libmsi-ambilight.so.$(SO_VERSION) \
		-o $@ $(CORE_OBJECTS) -lm
	ln -sf $(notdir $@) $(CORE_SHLIB_NAME)
	ln -sf $(notdir $(CORE_SHLIB_NAME)) $(CORE_SHLIB_LINK)

$(WAYLAND_SHLIB_FULL): $(WAYLAND_OBJECTS) $(CORE_SHLIB_FULL)
	@mkdir -p $(dir $@)
	$(CC) -shared -Wl,-soname,libmsi-ambilight-wayland.so.$(SO_VERSION) \
		-o $@ $(WAYLAND_OBJECTS) -L$(BUILD) -lmsi-ambilight $(WAYLAND_LIBS)
	ln -sf $(notdir $@) $(WAYLAND_SHLIB_NAME)
	ln -sf $(notdir $(WAYLAND_SHLIB_NAME)) $(WAYLAND_SHLIB_LINK)

$(BIN): $(CLI_OBJECTS) $(CORE_LIB) $(WAYLAND_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(CLI_OBJECTS) $(WAYLAND_LIB) $(CORE_LIB) $(LDLIBS)

$(TEST): $(TEST_OBJECTS) $(CORE_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(TEST_OBJECTS) $(CORE_LIB) -lm

test check: $(TEST) $(BIN)
	./$(TEST)
	./$(BIN) --version
	./$(BIN) --help >/dev/null

regen-protocol:
	wayland-scanner client-header $(XML) src/wlr-screencopy-client.h
	wayland-scanner private-code  $(XML) src/wlr-screencopy-protocol.c

install: all
	$(INSTALL) -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(LIBDIR)" \
		"$(DESTDIR)$(INCLUDEDIR)" "$(DESTDIR)$(PKGCONFIGDIR)" \
		"$(DESTDIR)$(APPDIR)" "$(DESTDIR)$(DOCDIR)"
	$(INSTALL) -m 755 "$(BIN)" "$(DESTDIR)$(BINDIR)/msi-ambilight"
	ln -sf msi-ambilight "$(DESTDIR)$(BINDIR)/msi-ambilight-toggle"
	$(INSTALL) -m 644 "$(CORE_LIB)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.a"
	$(INSTALL) -m 755 "$(CORE_SHLIB_FULL)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.so.$(VERSION)"
	ln -sf "libmsi-ambilight.so.$(VERSION)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.so.$(SO_VERSION)"
	ln -sf "libmsi-ambilight.so.$(SO_VERSION)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.so"
	$(INSTALL) -m 644 "$(WAYLAND_LIB)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight-wayland.a"
	$(INSTALL) -m 755 "$(WAYLAND_SHLIB_FULL)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight-wayland.so.$(VERSION)"
	ln -sf "libmsi-ambilight-wayland.so.$(VERSION)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight-wayland.so.$(SO_VERSION)"
	ln -sf "libmsi-ambilight-wayland.so.$(SO_VERSION)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight-wayland.so"
	$(INSTALL) -m 644 include/msi_ambilight.h include/msi_ambilight_wayland.h \
		"$(DESTDIR)$(INCLUDEDIR)/"
	sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@VERSION@|$(VERSION)|g' \
		data/msi-ambilight.pc.in \
		> "$(DESTDIR)$(PKGCONFIGDIR)/msi-ambilight.pc"
	sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@VERSION@|$(VERSION)|g' \
		data/msi-ambilight-wayland.pc.in \
		> "$(DESTDIR)$(PKGCONFIGDIR)/msi-ambilight-wayland.pc"
	sed 's|@EXEC@|$(BINDIR)/msi-ambilight toggle|' \
		data/msi-ambilight.desktop.in \
		> "$(DESTDIR)$(APPDIR)/msi-ambilight.desktop"
	$(INSTALL) -m 644 README.md LICENSE config/config.example \
		data/60-msi-ambilight.rules "$(DESTDIR)$(DOCDIR)/"
	@if [ -z "$(DESTDIR)" ] && [ ! -f "$(CONFIGDIR)/config" ]; then \
		$(INSTALL) -d "$(CONFIGDIR)"; \
		$(INSTALL) -m 644 config/config.example "$(CONFIGDIR)/config"; \
		echo "Installed default config: $(CONFIGDIR)/config"; \
	fi
	@if [ -z "$(DESTDIR)" ] && command -v update-desktop-database >/dev/null 2>&1; then \
		update-desktop-database "$(APPDIR)"; \
	fi
	@echo "Installed. Try: $(BINDIR)/msi-ambilight-toggle"
	@echo "Core library: pkg-config --cflags --libs msi-ambilight"
	@echo "Wayland capture: pkg-config --cflags --libs msi-ambilight-wayland"

install-core: core
	$(INSTALL) -d "$(DESTDIR)$(LIBDIR)" "$(DESTDIR)$(INCLUDEDIR)" \
		"$(DESTDIR)$(PKGCONFIGDIR)"
	$(INSTALL) -m 644 "$(CORE_LIB)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.a"
	$(INSTALL) -m 755 "$(CORE_SHLIB_FULL)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.so.$(VERSION)"
	ln -sf "libmsi-ambilight.so.$(VERSION)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.so.$(SO_VERSION)"
	ln -sf "libmsi-ambilight.so.$(SO_VERSION)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.so"
	$(INSTALL) -m 644 include/msi_ambilight.h \
		"$(DESTDIR)$(INCLUDEDIR)/msi_ambilight.h"
	sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@VERSION@|$(VERSION)|g' \
		data/msi-ambilight.pc.in \
		> "$(DESTDIR)$(PKGCONFIGDIR)/msi-ambilight.pc"

install-user:
	$(MAKE) install PREFIX="$(HOME)/.local" \
		CONFIGDIR="$(HOME)/.config/msi-ambilight"

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/msi-ambilight" \
		"$(DESTDIR)$(BINDIR)/msi-ambilight-toggle" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.a" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.so" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.so.$(SO_VERSION)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight.so.$(VERSION)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight-wayland.a" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight-wayland.so" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight-wayland.so.$(SO_VERSION)" \
		"$(DESTDIR)$(LIBDIR)/libmsi-ambilight-wayland.so.$(VERSION)" \
		"$(DESTDIR)$(INCLUDEDIR)/msi_ambilight.h" \
		"$(DESTDIR)$(INCLUDEDIR)/msi_ambilight_wayland.h" \
		"$(DESTDIR)$(PKGCONFIGDIR)/msi-ambilight.pc" \
		"$(DESTDIR)$(PKGCONFIGDIR)/msi-ambilight-wayland.pc" \
		"$(DESTDIR)$(APPDIR)/msi-ambilight.desktop"
	rm -rf "$(DESTDIR)$(DOCDIR)"
	@if [ -z "$(DESTDIR)" ] && command -v update-desktop-database >/dev/null 2>&1; then \
		update-desktop-database "$(APPDIR)"; \
	fi
	@echo "Removed. Your config was kept at $(CONFIGDIR)/config"

install-udev:
	$(INSTALL) -d "$(DESTDIR)$(UDEVRULESDIR)"
	$(INSTALL) -m 644 data/60-msi-ambilight.rules \
		"$(DESTDIR)$(UDEVRULESDIR)/60-msi-ambilight.rules"
	@if [ -z "$(DESTDIR)" ]; then \
		command -v udevadm >/dev/null 2>&1 && \
			udevadm control --reload && \
			udevadm trigger --subsystem-match=hidraw || true; \
	fi

uninstall-udev:
	rm -f "$(DESTDIR)$(UDEVRULESDIR)/60-msi-ambilight.rules"
	@if [ -z "$(DESTDIR)" ]; then \
		command -v udevadm >/dev/null 2>&1 && \
			udevadm control --reload && \
			udevadm trigger --subsystem-match=hidraw || true; \
	fi

clean:
	rm -rf "$(BUILD)"

distclean: clean
