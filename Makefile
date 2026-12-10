CC ?= cc
UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

SRCS := $(sort $(wildcard src/core/*.c src/net/*.c src/agent/*.c src/tools/*.c src/tui/*.c src/cli/*.c))
OBJS := $(SRCS:src/%.c=build/%.o)
LIB_SRCS := $(filter-out src/cli/cli_main.c,$(SRCS))
LIB_OBJS := $(LIB_SRCS:src/%.c=build/%.o)
HEADERS := $(wildcard src/*.h src/*/*.h)

ifeq ($(UNAME_S),Darwin)
  LTO_FLAG    := -flto
  LDFLAGS_REL := $(LTO_FLAG) -Wl,-dead_strip -lm -lpthread
  LDFLAGS_DBG := -fsanitize=address,undefined -lm -lpthread
  POST_LINK   := strip -x build/bscode && (if [ "$(UNAME_M)" = "arm64" ]; then codesign -s - -f build/bscode; else codesign -s - -f build/bscode 2>/dev/null || true; fi)
else
  LTO_FLAG    := -flto=auto
  LDFLAGS_REL := $(LTO_FLAG) -Wl,--gc-sections -s -lm -ldl -lpthread
  LDFLAGS_DBG := -fsanitize=address,undefined -lm -ldl -lpthread
  POST_LINK   := true
endif

CFLAGS_BASE := -std=c11 -Wall -Wextra -Wshadow -Wno-unused-parameter -Isrc -Isrc/tools -Isrc/tui
CFLAGS_REL  := $(CFLAGS_BASE) -Os $(LTO_FLAG) -ffunction-sections -fdata-sections -fomit-frame-pointer
CFLAGS_DBG  := $(CFLAGS_BASE) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
TEST_LIBS   := -lm $(if $(filter Linux,$(UNAME_S)),-ldl -lpthread,-lpthread)

.PHONY: all clean test asan check-structure bench brand-check

all: build/bscode

build:
	mkdir -p build build/core build/net build/agent build/tools build/tui build/cli

build/%.o: src/%.c $(HEADERS) | build
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_REL) -c $< -o $@

build/bscode: $(OBJS) | build
	$(CC) $(CFLAGS_REL) $(OBJS) -o $@ $(LDFLAGS_REL)
	@$(POST_LINK)
	@ls -lh build/bscode

check-structure:
	python3 scripts/check_structure.py

test: check-structure $(LIB_SRCS) tests/test_bscode.c tests/test_bgjobs.c tests/test_screen.c tests/test_markdown.c $(HEADERS) | build
	$(CC) $(CFLAGS_BASE) -O2 -DBSCODE_TEST $(LIB_SRCS) tests/test_bscode.c -o build/test_bscode $(TEST_LIBS)
	./build/test_bscode
	$(CC) $(CFLAGS_BASE) -O2 $(LIB_SRCS) tests/test_bgjobs.c -o build/test_bgjobs $(TEST_LIBS)
	./build/test_bgjobs
	$(CC) $(CFLAGS_BASE) -O2 $(LIB_SRCS) tests/test_screen.c -o build/test_screen $(TEST_LIBS)
	./build/test_screen
	$(CC) $(CFLAGS_BASE) -O2 $(LIB_SRCS) tests/test_markdown.c -o build/test_markdown $(TEST_LIBS)
	./build/test_markdown

asan: $(LIB_SRCS) tests/test_bscode.c $(HEADERS) | build
	$(CC) $(CFLAGS_DBG) -DBSCODE_TEST $(LIB_SRCS) tests/test_bscode.c -o build/test_bscode_asan $(LDFLAGS_DBG)
	./build/test_bscode_asan

brand-check:
	node scripts/brand-check.mjs

clean:
	rm -rf build
