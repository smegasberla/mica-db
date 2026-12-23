# MicaDB - build system
#
#   make                 release build: static + shared library and the CLI
#   make debug           debug build (-O0 -g, assertions on)
#   make static          libmica.a only
#   make shared          libmica.so only
#   make cli             the mica command line tool
#   make test            build and run the test suite
#   make sanitize        run the test suite under ASan + UBSan
#   make bench           build and run the benchmarks
#   make example         build and run the example application
#   make check-both      build and test with gcc and clang
#   make install         install into $(PREFIX) (default /usr/local)
#   make uninstall       remove what `make install` installed
#   make clean
#
# Nothing outside the C standard library and POSIX is required.

CC      ?= cc
AR      ?= ar
PREFIX  ?= /usr/local
BUILD   ?= release

UNAME_S := $(shell uname -s)

# ---- warnings: strict, but not noisy enough to hide real problems --------
WARN := -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes \
        -Wmissing-prototypes -Wpointer-arith -Wwrite-strings -Wformat=2 \
        -Wredundant-decls -Wvla

ifeq ($(BUILD),debug)
  OPT := -O0 -g3 -fno-omit-frame-pointer
else
  OPT := -O2 -g
endif

STD  := -std=c11
DEFS := -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE=1
INCS := -Iinclude -Isrc

CFLAGS  ?= $(STD) $(OPT) $(WARN) $(DEFS) $(INCS)
LDFLAGS ?=
LDLIBS  ?= -lpthread

ifeq ($(UNAME_S),Darwin)
  SHARED_EXT := dylib
  SHARED_FLAGS := -dynamiclib
else
  SHARED_EXT := so
  SHARED_FLAGS := -shared
endif

BUILD_DIR := build/$(BUILD)
OBJ_DIR   := $(BUILD_DIR)/obj

LIB_SRCS := \
  src/platform/mica_platform.c \
  src/document/mica_value.c \
  src/document/mica_codec.c \
  src/document/mica_json.c \
  src/storage/mica_pager.c \
  src/storage/mica_wal.c \
  src/storage/mica_btree.c \
  src/storage/mica_compact.c \
  src/collection/mica_catalog.c \
  src/core/mica_db.c \
  src/query/mica_query.c \
  src/diagnostics/mica_integrity.c \
  src/backup/mica_backup.c

LIB_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(LIB_SRCS))
STATIC_LIB := $(BUILD_DIR)/libmica.a
SHARED_LIB := $(BUILD_DIR)/libmica.$(SHARED_EXT)

TEST_SRCS := $(wildcard tests/*.c)
TEST_BIN  := $(BUILD_DIR)/mica_test
BENCH_BIN := $(BUILD_DIR)/mica_bench
CLI_BIN   := $(BUILD_DIR)/mica
EXAMPLE_BIN := $(BUILD_DIR)/example

.PHONY: all debug release static shared cli test sanitize bench example \
        check-both install clean help

all: static shared cli

debug:
	$(MAKE) BUILD=debug all

release:
	$(MAKE) BUILD=release all

static: $(STATIC_LIB)
shared: $(SHARED_LIB)
cli: $(CLI_BIN)

$(OBJ_DIR)/%.o: %.c include/mica.h src/mica_internal.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC -c $< -o $@

$(STATIC_LIB): $(LIB_OBJS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $(LIB_OBJS)

$(SHARED_LIB): $(LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(SHARED_FLAGS) -o $@ $(LIB_OBJS) $(LDFLAGS) $(LDLIBS)

$(CLI_BIN): src/cli/mica_cli.c $(STATIC_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ src/cli/mica_cli.c $(STATIC_LIB) $(LDFLAGS) $(LDLIBS)

# The test suite needs the fault injection hooks, so it links a second copy
# of the library built with -DMICA_FAULT_INJECTION.
FI_OBJ_DIR := $(BUILD_DIR)/obj-fi
FI_LIB     := $(BUILD_DIR)/libmica-fi.a
FI_OBJS    := $(patsubst %.c,$(FI_OBJ_DIR)/%.o,$(LIB_SRCS))

$(FI_OBJ_DIR)/%.o: %.c include/mica.h src/mica_internal.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC -DMICA_FAULT_INJECTION -c $< -o $@

$(FI_LIB): $(FI_OBJS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $(FI_OBJS)

$(TEST_BIN): $(TEST_SRCS) $(FI_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DMICA_FAULT_INJECTION -Itests -o $@ $(TEST_SRCS) $(FI_LIB) \
	    $(LDFLAGS) $(LDLIBS)

$(BENCH_BIN): benchmarks/mica_bench.c $(STATIC_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ benchmarks/mica_bench.c $(STATIC_LIB) $(LDFLAGS) $(LDLIBS)

$(EXAMPLE_BIN): examples/example.c $(STATIC_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ examples/example.c $(STATIC_LIB) $(LDFLAGS) $(LDLIBS)

test: $(TEST_BIN)
	$(TEST_BIN)

sanitize:
	$(MAKE) BUILD=debug CFLAGS="$(STD) -O1 -g $(WARN) $(DEFS) $(INCS) \
	    -fsanitize=address,undefined -fno-omit-frame-pointer" \
	    LDFLAGS="-fsanitize=address,undefined" test

bench: $(BENCH_BIN)
	$(BENCH_BIN)

example: $(EXAMPLE_BIN)
	$(EXAMPLE_BIN)

# Build and test with both compilers when they are available.
check-both:
	@for cc in gcc clang; do \
	  if command -v $$cc >/dev/null 2>&1; then \
	    echo "=== $$cc ==="; \
	    $(MAKE) clean >/dev/null; \
	    $(MAKE) CC=$$cc test || exit 1; \
	  else \
	    echo "=== $$cc not installed, skipping ==="; \
	  fi; \
	done

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/lib/libmica.a \
	      $(DESTDIR)$(PREFIX)/lib/libmica.$(SHARED_EXT) \
	      $(DESTDIR)$(PREFIX)/include/mica.h \
	      $(DESTDIR)$(PREFIX)/bin/mica

install: static shared
	install -d $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/bin
	install -m 644 $(STATIC_LIB) $(DESTDIR)$(PREFIX)/lib/
	install -m 755 $(SHARED_LIB) $(DESTDIR)$(PREFIX)/lib/
	install -m 644 include/mica.h $(DESTDIR)$(PREFIX)/include/
	install -m 755 $(CLI_BIN) $(DESTDIR)$(PREFIX)/bin/

clean:
	rm -rf build

help:
	@sed -n '1,30p' Makefile
