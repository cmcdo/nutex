CC = cc
CFLAGS = -O2
# HarfBuzz shapes the OpenType fonts of a Unicode document and subsets them for the PDF
HARFBUZZ_CFLAGS := $(shell pkg-config --cflags harfbuzz harfbuzz-subset)
HARFBUZZ_LIBS := $(shell pkg-config --libs harfbuzz harfbuzz-subset)
CPPFLAGS = $(HARFBUZZ_CFLAGS)
LDFLAGS =
LDLIBS = -lm -lz -lpthread -lcurl -llzma $(HARFBUZZ_LIBS)
PREFIX = /usr/local

SOURCES = $(wildcard engine/tex/*.c)
HEADERS = $(wildcard engine/tex/*.h)

# NuTeX's Biber is the library of nutex-biber (Artistic License 2.0), a git submodule at biber/.
NUTEX_BIBER_DIR ?= biber
ifeq ($(wildcard $(NUTEX_BIBER_DIR)/Makefile),)
$(error $(NUTEX_BIBER_DIR)/ is empty: run `git submodule update --init` (or clone with `--recursive`))
endif
BIBER_SOURCES = $(wildcard $(NUTEX_BIBER_DIR)/src/*.c) $(wildcard $(NUTEX_BIBER_DIR)/src/*.h) $(NUTEX_BIBER_DIR)/Makefile
BIBER_LIB = $(NUTEX_BIBER_DIR)/libnutexbiber.a
CPPFLAGS += -I$(NUTEX_BIBER_DIR)/src

.PHONY: all install clean
all: nutex

$(BIBER_LIB): $(BIBER_SOURCES)
	$(MAKE) -C $(NUTEX_BIBER_DIR) CC="$(CC)" libnutexbiber.a

nutex: Makefile $(SOURCES) $(HEADERS) $(BIBER_LIB)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic $(LDFLAGS) -o $@ $(SOURCES) $(BIBER_LIB) $(LDLIBS)

install: nutex
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 755 nutex "$(DESTDIR)$(PREFIX)/bin/nutex"

clean:
	rm -f nutex
	$(MAKE) -C $(NUTEX_BIBER_DIR) clean
