CC ?= gcc
CFLAGS = -std=c11 -Os -Wall -Wextra -Werror -D_XOPEN_SOURCE=700 -D_DEFAULT_SOURCE -Isrc -ffunction-sections -fdata-sections
DEPFLAGS = -MMD -MP
LDFLAGS = -Wl,--gc-sections
LDLIBS = -lncursesw -lcrypto -lm

# Use AddressSanitizer + UndefinedBehaviorSanitizer for unit tests when the
# toolchain supports compiling and linking them; otherwise fall back to plain.
SANITIZE ?= $(shell printf 'int main(void){return 0;}\n' | $(CC) -x c - -fsanitize=address,undefined -o /dev/null >/dev/null 2>&1 && echo 1 || echo 0)
ifeq ($(SANITIZE),1)
TEST_SAN_FLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer -g
else
TEST_SAN_FLAGS =
endif

SRCS := $(wildcard src/*.c)
LIB_SRCS := $(filter-out src/main.c,$(SRCS))
OBJS := $(patsubst src/%.c,build/obj/%.o,$(SRCS))
TEST_OBJS := $(patsubst src/%.c,build/test_obj/%.o,$(LIB_SRCS)) build/test_obj/test_unit.o
TEST_BIN := build/test_unit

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

build/test_obj/%.o: src/%.c | build/test_obj
	$(CC) $(CFLAGS) $(TEST_SAN_FLAGS) $(DEPFLAGS) -c $< -o $@

build/test_obj/test_unit.o: tests/test_unit.c | build/test_obj
	$(CC) $(CFLAGS) $(TEST_SAN_FLAGS) $(DEPFLAGS) -c $< -o $@

build/test_obj:
	mkdir -p $@

test: $(TEST_BIN) mtrtool
	./$(TEST_BIN)

clean:
	rm -rf build mtrtool

-include $(OBJS:.o=.d) $(TEST_OBJS:.o=.d)
