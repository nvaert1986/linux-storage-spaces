# SPDX-License-Identifier: GPL-2.0-only
#
# linux-storage-spaces top-level Makefile.
#
#   make lib      the userspace library (build/libsspaces.a)
#   make tools    sspaces-info
#   make test     unit tests on synthetic images (invented data)
#   make fuzz     libFuzzer harnesses (clang), FUZZ_TIME seconds each
#                 (default 30)
#   make itest    the lab pools of spec 000 ($LAB_CACHE_DIR/spaces)
#                 against Windows' view (spec 001)
#   make itest-read  every lab space read in full and its file system
#                 checked against the manifest (spec 002; linux-refs
#                 tools from REFS_DIR, default ~/Projects/linux-refs)
#   make itest-nbd  sspaces-export end to end with qemu-img and qemu-io
#   make itest-check  sspaces-check on every lab pool and on damaged copies
#   make itest-table  the dm table round trip: parsed by the shared engine,
#                 read through it, equal to the library's read
#   make itest-kernel  dm-sspaces in QEMU VMs (KERNEL_BUILD: a folder made
#                 by tests/kernel/build-kernel.sh), every lab pool against
#                 the library's read; takes the VM lock shared
#   make kmod     the kernel target dm-sspaces.ko (KDIR=..., default the
#                 running kernel's build tree; never loaded on the host)
#   make quality  checkpatch --strict on every source file (the kernel
#                 code without the userspace exceptions)
#   make install  the tools and their manual pages (PREFIX, default
#                 /usr/local; DESTDIR for packages); the kernel target is
#                 built and installed separately (make kmod, or DKMS)
#   make clean

# the release version: include/sspaces.h (SSPACES_VERSION) is its one source
VERSION := $(shell sed -n 's/^\#define SSPACES_VERSION[[:space:]]*"\(.*\)"/\1/p' include/sspaces.h)
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
MANDIR ?= $(PREFIX)/share/man
CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Wshadow \
	-Wstrict-prototypes -Wmissing-prototypes -Wpointer-arith -Wvla \
	-Iinclude -Ilib -Idm
B := build
LIB_SRC := $(wildcard lib/*.c) dm/sspaces_core.c
LIB_OBJ := $(patsubst %.c,$(B)/obj/%.o,$(notdir $(LIB_SRC)))
TOOLS := sspaces-info sspaces-export sspaces-check sspaces-setup
TESTS := $(patsubst tests/unit/%.c,%,$(filter-out tests/unit/build.c,$(wildcard tests/unit/*_test.c)))
FUZZERS := $(patsubst fuzz/%.c,%,$(wildcard fuzz/fuzz_*.c))
FUZZ_CC ?= clang
FUZZ_TIME ?= 30
LAB_CACHE_DIR ?= /mnt/vm/linux-storage-spaces/cache
CHECKPATCH ?= $(shell command -v checkpatch.pl 2>/dev/null || \
	echo /usr/src/linux/scripts/checkpatch.pl)
# userspace code: C11 integer types in the public header, no kernel
# attribute macros, libFuzzer's entry point name, the test harness macros
CHECKPATCH_IGNORE := SPDX_LICENSE_TAG,NEW_TYPEDEFS,PREFER_KERNEL_TYPES,$\
	PREFER_DEFINED_ATTRIBUTE_MACRO,CAMELCASE,MACRO_WITH_FLOW_CONTROL

KDIR ?= /lib/modules/$(shell uname -r)/build

.PHONY: itest-kernel
.PHONY: all lib tools test fuzz kmod itest itest-read itest-nbd itest-check itest-table \
	quality install clean
all: lib tools test

lib: $(B)/libsspaces.a
tools: $(addprefix $(B)/,$(TOOLS))

$(B)/obj/%.o: lib/%.c include/sspaces.h lib/sspaces_int.h dm/sspaces_core.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(B)/obj/%.o: dm/%.c dm/sspaces_core.h dm/sspaces_env.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(B)/libsspaces.a: $(LIB_OBJ)
	ar rcs $@ $^

$(B)/%: tools/%.c $(B)/libsspaces.a
	$(CC) $(CFLAGS) -o $@ $< $(B)/libsspaces.a

$(B)/tests/%: tests/unit/%.c tests/unit/build.c tests/unit/build.h \
		tests/unit/test.h $(B)/libsspaces.a
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Itests/unit -o $@ $< tests/unit/build.c \
		$(B)/libsspaces.a

test: $(addprefix $(B)/tests/,$(TESTS))
	@set -e; for t in $^; do $$t; done

$(B)/fuzz/%: fuzz/%.c $(LIB_SRC) include/sspaces.h lib/sspaces_int.h \
		dm/sspaces_core.h fuzz/coverage-ignore.txt
	@mkdir -p $(dir $@)
	$(FUZZ_CC) -std=gnu11 -D_GNU_SOURCE -g -O1 -Iinclude -Ilib -Idm \
		-fsanitize=fuzzer,address,undefined \
		-fsanitize-coverage-ignorelist=fuzz/coverage-ignore.txt \
		-o $@ $< $(LIB_SRC)

fuzz: $(addprefix $(B)/fuzz/,$(FUZZERS))
	@set -e; for f in $(FUZZERS); do mkdir -p $(B)/corpus/$$f; \
		$(B)/fuzz/$$f -max_total_time=$(FUZZ_TIME) $(B)/corpus/$$f \
		fuzz/corpus/$$f 2>&1 | tail -3; done

itest: tools
	LAB_CACHE_DIR=$(LAB_CACHE_DIR) tests/lab/itest.sh $(B)

$(B)/readspace: tests/lab/readspace.c $(B)/libsspaces.a
	$(CC) $(CFLAGS) -o $@ $< $(B)/libsspaces.a

itest-read: $(B)/readspace
	LAB_CACHE_DIR=$(LAB_CACHE_DIR) tests/lab/itest-read.sh $(B)

itest-nbd: tools $(B)/readspace
	LAB_CACHE_DIR=$(LAB_CACHE_DIR) tests/lab/itest-nbd.sh $(B)

itest-check: tools
	LAB_CACHE_DIR=$(LAB_CACHE_DIR) tests/lab/itest-check.sh $(B)

KERNEL_BUILD ?= /mnt/vm/linux-storage-spaces/kernels/build/6.18.64-module

itest-kernel: $(B)/readspace
	LAB_CACHE_DIR=$(LAB_CACHE_DIR) tests/lab/itest-kernel.sh $(B) \
		$(KERNEL_BUILD)

itest-table: $(B)/readspace
	LAB_CACHE_DIR=$(LAB_CACHE_DIR) tests/lab/itest-table.sh $(B)

kmod:
	$(MAKE) -C $(KDIR) M=$(CURDIR)/dm modules

quality:
	$(CHECKPATCH) --strict --no-tree --show-types -q --ignore \
		$(CHECKPATCH_IGNORE) -f include/*.h lib/*.[ch] tools/*.c \
		dm/sspaces_env.h \
		tests/unit/*.[ch] tests/lab/*.c tests/kernel/*.c fuzz/*.c
	$(CHECKPATCH) --strict --no-tree --show-types -q --ignore \
		SPDX_LICENSE_TAG -f dm/sspaces_core.[ch] dm/dm-sspaces-target.c \
		dm/sspaces_core_kunit.c

install: tools
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(MANDIR)/man8
	install -m 0755 $(addprefix $(B)/,$(TOOLS)) $(DESTDIR)$(BINDIR)/
	install -m 0644 $(addprefix man/,$(addsuffix .8,$(TOOLS))) \
		$(DESTDIR)$(MANDIR)/man8/

clean:
	rm -rf $(B)
	rm -f dm/*.o dm/*.ko dm/*.mod dm/*.mod.c dm/.*.cmd dm/modules.order \
		dm/Module.symvers
