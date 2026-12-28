CC ?= gcc
CFLAGS = -std=c11 -Os -Wall -Wextra -Werror -D_XOPEN_SOURCE=700 -D_DEFAULT_SOURCE -Isrc -ffunction-sections -fdata-sections
DEPFLAGS = -MMD -MP
LDFLAGS = -Wl,--gc-sections
LDLIBS = -lncursesw -lcrypto -lm

# Use AddressSanitizer + UndefinedBehaviorSanitizer (including float-cast-overflow)
# for unit tests when the toolchain supports compiling and linking them;
# otherwise fall back to plain.
SAN_FLAGS = -fsanitize=address,undefined,float-cast-overflow
SANITIZE ?= $(shell printf 'int main(void){return 0;}\n' | $(CC) -x c - $(SAN_FLAGS) -o /dev/null >/dev/null 2>&1 && echo 1 || echo 0)
ifeq ($(SANITIZE),1)
TEST_SAN_FLAGS = $(SAN_FLAGS) -fno-omit-frame-pointer -g
else
TEST_SAN_FLAGS =
endif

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

.PHONY: all test clean

all: mtrtool

mtrtool: $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@ $(LDFLAGS) -Wl,-s $(LDLIBS)

build/obj/%.o: src/%.c | build/obj
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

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

test: $(TEST_BIN) $(TEST_MTRTOOL) mtrtool
	./$(TEST_BIN)

clean:
	rm -rf build mtrtool

-include $(OBJS:.o=.d) $(TEST_OBJS:.o=.d)
