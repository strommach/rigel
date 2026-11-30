# Rigel (rig) - Zero-dependency portable C99 grep library & CLI

CC       ?= cc
AR       ?= ar
PREFIX   ?= /usr/local
BINDIR   ?= $(PREFIX)/bin
LIBDIR   ?= $(PREFIX)/lib
INCDIR   ?= $(PREFIX)/include

CFLAGS   ?= -O3 -DNDEBUG
WARN     := -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes
STD      := -std=c99
CPPFLAGS := -Iinclude -Isrc
LDFLAGS  ?=

UNAME_S := $(shell uname -s 2>/dev/null || echo Unknown)
ifeq ($(UNAME_S),Darwin)
    SHLIB_EXT   := dylib
    SHLIB_FLAGS := -dynamiclib -install_name @rpath/librigel.dylib
else
    SHLIB_EXT   := so
    SHLIB_FLAGS := -shared
endif

CORE_SRCS := src/rigel_literal.c src/rigel_regex.c src/rigel_core.c
FS_SRCS   := src/rigel_fs.c
CLI_SRCS  := src/main.c

LIB_SRCS  := $(CORE_SRCS) $(FS_SRCS)
LIB_OBJS  := $(patsubst src/%.c,build/%.o,$(LIB_SRCS))
PIC_OBJS  := $(patsubst src/%.c,build/%.pic.o,$(LIB_SRCS))
CLI_OBJS  := $(patsubst src/%.c,build/%.o,$(CLI_SRCS))

TARGET_BIN   := rig
TARGET_STATIC := librigel.a
TARGET_SHARED := librigel.$(SHLIB_EXT)

.PHONY: all lib shared debug test bench examples install uninstall clean

all: $(TARGET_BIN) $(TARGET_STATIC)

lib: $(TARGET_STATIC)

shared: $(TARGET_SHARED)

debug: CFLAGS := -O0 -g3 -DRIGEL_DEBUG -fsanitize=address,undefined
debug: LDFLAGS += -fsanitize=address,undefined
debug: clean all test

build:
	@mkdir -p build

build/%.o: src/%.c | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

build/%.pic.o: src/%.c | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(CPPFLAGS) -fPIC -DRIGEL_BUILDING_SHARED -c $< -o $@

$(TARGET_STATIC): $(LIB_OBJS)
	$(AR) rcs $@ $^

$(TARGET_SHARED): $(PIC_OBJS)
	$(CC) $(SHLIB_FLAGS) $(LDFLAGS) $^ -o $@

$(TARGET_BIN): $(CLI_OBJS) $(TARGET_STATIC)
	$(CC) $(CFLAGS) $(LDFLAGS) $(CLI_OBJS) $(TARGET_STATIC) -o $@

tests/test_core: tests/test_core.c $(TARGET_STATIC)
	$(CC) $(STD) $(WARN) $(CFLAGS) $(CPPFLAGS) tests/test_core.c $(TARGET_STATIC) $(LDFLAGS) -o $@

tests/bench: tests/bench.c $(TARGET_STATIC)
	$(CC) $(STD) $(WARN) $(CFLAGS) $(CPPFLAGS) tests/bench.c $(TARGET_STATIC) $(LDFLAGS) -o $@

examples/embed_c: examples/embed_c.c $(TARGET_STATIC)
	$(CC) $(STD) $(WARN) $(CFLAGS) $(CPPFLAGS) examples/embed_c.c $(TARGET_STATIC) $(LDFLAGS) -o $@

test: tests/test_core $(TARGET_BIN)
	./tests/test_core
	sh ./tests/test_cli.sh ./$(TARGET_BIN)

bench: tests/bench
	./tests/bench

examples: examples/embed_c $(TARGET_SHARED)
	./examples/embed_c

install: $(TARGET_BIN) $(TARGET_STATIC) $(TARGET_SHARED)
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(LIBDIR) $(DESTDIR)$(INCDIR)
	install -m 755 $(TARGET_BIN) $(DESTDIR)$(BINDIR)/$(TARGET_BIN)
	install -m 644 $(TARGET_STATIC) $(DESTDIR)$(LIBDIR)/$(TARGET_STATIC)
	install -m 755 $(TARGET_SHARED) $(DESTDIR)$(LIBDIR)/$(TARGET_SHARED)
	install -m 644 include/rigel.h $(DESTDIR)$(INCDIR)/rigel.h
	install -m 644 include/rigel_fs.h $(DESTDIR)$(INCDIR)/rigel_fs.h

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET_BIN)
	rm -f $(DESTDIR)$(LIBDIR)/$(TARGET_STATIC)
	rm -f $(DESTDIR)$(LIBDIR)/$(TARGET_SHARED)
	rm -f $(DESTDIR)$(INCDIR)/rigel.h
	rm -f $(DESTDIR)$(INCDIR)/rigel_fs.h

clean:
	rm -rf build $(TARGET_BIN) $(TARGET_STATIC) librigel.so librigel.dylib \
	       tests/test_core tests/bench examples/embed_c
