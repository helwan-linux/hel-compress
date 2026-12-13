# Helwan Compress - build system
PREFIX  ?= /usr/local
DESTDIR ?=
BINDIR  ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share

CC      ?= gcc
CFLAGS  ?= -O2 -g
WARN    := -Wall -Wextra -Wformat=2 -Wshadow -Wno-unused-parameter -Wno-format-nonliteral
override CFLAGS += -std=gnu11 -D_FILE_OFFSET_BITS=64 -fstack-protector-strong $(WARN) -Iinclude
# distros (makepkg, dpkg-buildflags) already set _FORTIFY_SOURCE; only add it when they did not
ifeq ($(findstring FORTIFY_SOURCE,$(CFLAGS)),)
override CFLAGS += -D_FORTIFY_SOURCE=2
endif
LDFLAGS ?=

PKGS_CORE := libzstd liblzma libsodium libarchive zlib
HAVE_BROTLI := $(shell pkg-config --exists libbrotlienc libbrotlidec && echo yes)
ifeq ($(HAVE_BROTLI),yes)
PKGS_CORE += libbrotlienc libbrotlidec
CFLAGS += -DHELC_HAVE_BROTLI
endif
CORE_CFLAGS := $(shell pkg-config --cflags $(PKGS_CORE))
CORE_LIBS   := $(shell pkg-config --libs $(PKGS_CORE)) -lbz2 -lpthread

HAVE_GTK := $(shell pkg-config --exists gtk+-3.0 && echo yes)
GTK_CFLAGS := $(shell pkg-config --cflags gtk+-3.0 2>/dev/null)
GTK_LIBS   := $(shell pkg-config --libs gtk+-3.0 2>/dev/null)

ICON_SIZES := 16 22 24 32 48 64 96 128 256 512
BUILD := build
LIB_SRC := util codec format fsx pipeline create extract foreign formats writer seal ext brotli vol recovery update charset exclude
LIB_OBJ := $(LIB_SRC:%=$(BUILD)/%.o)
CLI_OBJ := $(BUILD)/main.o $(BUILD)/lang_manager.o $(BUILD)/utils.o $(BUILD)/i18n.o
GUI_OBJ := $(BUILD)/gui.o $(BUILD)/i18n.o $(BUILD)/utils.o

TARGETS := $(BUILD)/hel-compress
ifeq ($(HAVE_GTK),yes)
TARGETS += $(BUILD)/hel-gui
endif

all: $(TARGETS)
	@if [ "$(HAVE_GTK)" != yes ]; then echo "note: GTK3 not found, GUI not built (CLI only)"; fi

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.c src/internal.h src/i18n.h src/lang_manager.h include/helc.h | $(BUILD)
	$(CC) $(CFLAGS) $(CORE_CFLAGS) -c $< -o $@

$(BUILD)/gui.o: src/gui.c include/helc.h src/i18n.h | $(BUILD)
	$(CC) $(CFLAGS) $(GTK_CFLAGS) -c $< -o $@

$(BUILD)/libhelc.a: $(LIB_OBJ)
	ar rcs $@ $^

$(BUILD)/hel-compress: $(CLI_OBJ) $(BUILD)/libhelc.a
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(CLI_OBJ) $(BUILD)/libhelc.a $(CORE_LIBS)

$(BUILD)/hel-gui: $(GUI_OBJ) $(BUILD)/libhelc.a
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(GUI_OBJ) $(BUILD)/libhelc.a $(CORE_LIBS) $(GTK_LIBS)

$(BUILD)/test_main: tests/test_main.c $(BUILD)/libhelc.a src/internal.h
	$(CC) $(CFLAGS) $(CORE_CFLAGS) -Isrc -o $@ tests/test_main.c $(BUILD)/libhelc.a $(CORE_LIBS)

test: $(BUILD)/test_main $(BUILD)/hel-compress
	$(BUILD)/test_main
	sh tests/cli_test.sh $(BUILD)/hel-compress
	sh tests/fm_test.sh $(BUILD)/hel-compress integration/hel-fm-action
	sh tests/formats_test.sh $(BUILD)/hel-compress
	sh tests/modify_test.sh $(BUILD)/hel-compress
	sh tests/icons_test.sh integration/hel-compress-icons
	sh tests/charset_test.sh $(BUILD)/hel-compress
	sh tests/exclude_test.sh $(BUILD)/hel-compress
	sh tests/edit_test.sh $(BUILD)/hel-compress
	sh tests/recovery2_test.sh $(BUILD)/hel-compress
	sh tests/reference_test.sh $(BUILD)/hel-compress tools/hc_reference.py

# sanitizer builds: make sanitize SAN=address,undefined  (or SAN=thread)
SAN ?= address,undefined
sanitize:
	$(MAKE) BUILD=build-san CFLAGS="-O1 -g -fsanitize=$(SAN) -fno-omit-frame-pointer" LDFLAGS="-fsanitize=$(SAN)" build-san/test_main
	build-san/test_main


install: all
	install -Dm755 $(BUILD)/hel-compress $(DESTDIR)$(BINDIR)/hel-compress
	if [ -f $(BUILD)/hel-gui ]; then \
	  install -Dm755 $(BUILD)/hel-gui $(DESTDIR)$(BINDIR)/hel-gui; \
	  install -Dm644 hel-compress.desktop $(DESTDIR)$(DATADIR)/applications/hel-compress.desktop; \
	fi
	# one icon for every archive type: the MIME override maps each archive type to the hel-compress icon
	install -Dm644 hel-compress.xml $(DESTDIR)$(DATADIR)/mime/packages/hel-compress.xml
	for s in $(ICON_SIZES); do \
	  install -Dm644 icons/hicolor/$${s}x$${s}/hel-compress.png $(DESTDIR)$(DATADIR)/icons/hicolor/$${s}x$${s}/apps/hel-compress.png; \
	done
	install -Dm755 integration/hel-fm-action $(DESTDIR)$(BINDIR)/hel-fm-action
	# themes that ship package-x-generic would hide the hicolor icon: add ours next to their MIME icons
	install -Dm755 integration/hel-compress-icons $(DESTDIR)$(BINDIR)/hel-compress-icons
	install -Dm644 integration/hel-compress-icons.hook $(DESTDIR)$(PREFIX)/share/libalpm/hooks/90-hel-compress-icons.hook
	install -Dm644 integration/hel-compress-default.hook $(DESTDIR)$(PREFIX)/share/libalpm/hooks/91-hel-compress-default.hook
	install -Dm644 integration/hel-compress-icons-remove.hook $(DESTDIR)$(PREFIX)/share/libalpm/hooks/10-hel-compress-icons-remove.hook
	for f in integration/nemo/*.nemo_action; do \
	  install -Dm644 $$f $(DESTDIR)$(DATADIR)/nemo/actions/$$(basename $$f); \
	done
	install -Dm755 integration/hel-compress-set-default $(DESTDIR)$(BINDIR)/hel-compress-set-default
	install -Dm755 integration/hel-compress-fm-setup $(DESTDIR)$(BINDIR)/hel-compress-fm-setup
	install -Dm644 integration/dolphin/hel-compress-dolphin.desktop $(DESTDIR)$(PREFIX)/share/kio/servicemenus/hel-compress.desktop
	install -Dm644 integration/libfm/hel-compress-libfm.desktop $(DESTDIR)$(DATADIR)/file-manager/actions/hel-compress.desktop
	install -Dm644 include/helc.h $(DESTDIR)$(PREFIX)/include/helc.h
	install -Dm644 docs/FORMAT.md $(DESTDIR)$(DATADIR)/doc/hel-compress/FORMAT.md
ifeq ($(DESTDIR),)
	-update-mime-database $(DATADIR)/mime 2>/dev/null
	-update-desktop-database -q $(DATADIR)/applications 2>/dev/null
	-gtk-update-icon-cache -q -t -f $(DATADIR)/icons/hicolor 2>/dev/null
	-$(BINDIR)/hel-compress-icons 2>/dev/null
	-$(BINDIR)/hel-compress-set-default 2>/dev/null
	@echo "Restart Nemo to see the new context-menu entries and icons:  nemo -q"
endif

uninstall:
	-$(DESTDIR)$(BINDIR)/hel-compress-icons --restore 2>/dev/null
	-$(DESTDIR)$(BINDIR)/hel-compress-set-default --restore 2>/dev/null
	rm -f $(DESTDIR)$(BINDIR)/hel-compress $(DESTDIR)$(BINDIR)/hel-gui $(DESTDIR)$(BINDIR)/hel-fm-action \
	      $(DESTDIR)$(BINDIR)/hel-compress-icons $(DESTDIR)$(BINDIR)/hel-compress-set-default $(DESTDIR)$(BINDIR)/hel-compress-fm-setup \
	      $(DESTDIR)$(PREFIX)/share/kio/servicemenus/hel-compress.desktop $(DESTDIR)$(DATADIR)/file-manager/actions/hel-compress.desktop \
	      $(DESTDIR)$(PREFIX)/share/libalpm/hooks/90-hel-compress-icons.hook \
	      $(DESTDIR)$(PREFIX)/share/libalpm/hooks/10-hel-compress-icons-remove.hook $(DESTDIR)$(PREFIX)/share/libalpm/hooks/91-hel-compress-default.hook \
	      $(DESTDIR)$(DATADIR)/nemo/actions/hel-compress-*.nemo_action \
	      $(DESTDIR)$(DATADIR)/applications/hel-compress.desktop \
	      $(DESTDIR)$(DATADIR)/mime/packages/hel-compress.xml \
	      $(foreach s,$(ICON_SIZES),$(DESTDIR)$(DATADIR)/icons/hicolor/$(s)x$(s)/apps/hel-compress.png) \
	      $(DESTDIR)$(PREFIX)/include/helc.h

clean:
	rm -rf build build-san

.PHONY: all test sanitize install uninstall clean
