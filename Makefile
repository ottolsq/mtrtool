CC ?= gcc
# Explicit hardening flags: Ubuntu 24.04 gcc 13.3 already enables these by
# default (stack protector strong, _FORTIFY_SOURCE=3, PIE, RELRO+BIND_NOW,
# non-executable stack); pinning them keeps other toolchains/configurations
# from silently dropping them. Inspect with readelf/checksec after building.
HARDEN_CFLAGS = -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3 -fPIE
HARDEN_LDFLAGS = -pie -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack
# DT_RELR packed relative relocations (saves ~28 KiB). Runtime loader needs
# glibc >= 2.36 (Ubuntu 24.04 has 2.39); linking needs binutils >= 2.38.
# Build with NO_DT_RELR=1 when targeting older glibc systems.
ifeq ($(NO_DT_RELR),1)
RELOC_LDFLAGS =
else
RELOC_LDFLAGS = -Wl,-z,pack-relative-relocs
endif
CFLAGS = -std=c11 -Os -Wall -Wextra -Werror -D_XOPEN_SOURCE=700 -D_DEFAULT_SOURCE -Isrc -ffunction-sections -fdata-sections $(HARDEN_CFLAGS)
DEPFLAGS = -MMD -MP
LDFLAGS = -Wl,--gc-sections $(HARDEN_LDFLAGS) $(RELOC_LDFLAGS)
LDLIBS = -lncursesw -lcrypto -lm
# Release-only LTO keeps the stripped binary within the 350,000 B budget after
# the 0.5.9 durability fixes (test objects keep their plain sanitizer build).
RELEASE_LTO = -flto=auto

# Use AddressSanitizer + UndefinedBehaviorSanitizer (including float-cast-overflow)
# for unit tests when the toolchain supports compiling and linking them;
# otherwise fall back to plain.
SAN_FLAGS = -fsanitize=address,undefined,float-cast-overflow

SRCS := $(wildcard src/*.c)
LIB_SRCS := $(filter-out src/main.c,$(SRCS))
OBJS := $(patsubst src/%.c,build/obj/%.o,$(SRCS))
TEST_LIB_OBJS := $(patsubst src/%.c,build/test_obj/%.o,$(LIB_SRCS))
TEST_MAIN_OBJ := build/test_obj/main.o
TEST_UNIT_OBJ := build/test_obj/test_unit.o
TEST_OBJS := $(TEST_LIB_OBJS) $(TEST_UNIT_OBJ)
TEST_BIN := build/test_unit
TEST_MTRTOOL := build/mtrtool_test
# Test-only environment hooks and path overrides are compiled only into the
# instrumented test binary; the production ./mtrtool never defines this macro.
TEST_BUILD_FLAGS := -DMTRTOOL_TEST_HOOKS -DMTRTOOL_TEST_BIN=\"build/mtrtool_test\"

# Sanitizer auto-detection is lazy: only test targets evaluate the compiler
# probe. Documentation checks, release builds and clean never invoke $(CC)
# for probing (avoids compiler/core-dump issues in read-only or restricted
# environments where the toolchain probe itself may abort).
ifeq ($(SANITIZE),)
ifneq ($(filter test $(TEST_BIN) $(TEST_MTRTOOL),$(MAKECMDGOALS)),)
SANITIZE := $(shell printf 'int main(void){return 0;}\n' | $(CC) -x c - $(SAN_FLAGS) -o /dev/null >/dev/null 2>&1 && echo 1 || echo 0)
endif
endif
ifeq ($(SANITIZE),1)
TEST_SAN_FLAGS = $(SAN_FLAGS) -fno-omit-frame-pointer -g
else
TEST_SAN_FLAGS =
endif

.PHONY: all test clean check-docs

all: mtrtool

mtrtool: $(OBJS)
	$(CC) $(CFLAGS) $(RELEASE_LTO) $(OBJS) -o $@ $(LDFLAGS) -Wl,-s $(LDLIBS)

build/obj/%.o: src/%.c | build/obj
	$(CC) $(CFLAGS) $(RELEASE_LTO) $(DEPFLAGS) -c $< -o $@

build/obj:
	mkdir -p $@

$(TEST_BIN): $(TEST_OBJS)
	$(CC) $(CFLAGS) $(TEST_SAN_FLAGS) $(TEST_OBJS) -o $@ $(LDFLAGS) $(LDLIBS)

$(TEST_MTRTOOL): $(TEST_LIB_OBJS) $(TEST_MAIN_OBJ)
	$(CC) $(CFLAGS) $(TEST_BUILD_FLAGS) $(TEST_SAN_FLAGS) $(TEST_LIB_OBJS) $(TEST_MAIN_OBJ) -o $@ $(LDFLAGS) $(LDLIBS)

build/test_obj/%.o: src/%.c | build/test_obj
	$(CC) $(CFLAGS) $(TEST_BUILD_FLAGS) $(TEST_SAN_FLAGS) $(DEPFLAGS) -c $< -o $@

build/test_obj/test_unit.o: tests/test_unit.c | build/test_obj
	$(CC) $(CFLAGS) $(TEST_BUILD_FLAGS) $(TEST_SAN_FLAGS) $(DEPFLAGS) -c $< -o $@

build/test_obj:
	mkdir -p $@

check-docs:
	python3 scripts/check_docs.py

test: check-docs $(TEST_BIN) $(TEST_MTRTOOL) mtrtool
	./$(TEST_BIN)

clean:
	rm -rf build mtrtool

-include $(OBJS:.o=.d) $(TEST_OBJS:.o=.d) $(TEST_MAIN_OBJ:.o=.d)
