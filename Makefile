CC ?= cc
UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

SRCS := src/cli.c src/agent.c src/util.c src/zstd_wrap.c src/tls_http.c \
        src/config.c src/guard.c src/sandbox.c src/sessions.c \
        src/tools.c src/mcp.c src/llm.c src/update.c \
        src/peerd.c src/peers.c src/tui.c
OBJS := $(SRCS:src/%.c=build/%.o)
LIB_SRCS := $(filter-out src/cli.c,$(SRCS))
LIB_OBJS := $(LIB_SRCS:src/%.c=build/%.o)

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

CFLAGS_BASE := -std=c11 -Wall -Wextra -Wshadow -Wno-unused-parameter -Isrc
CFLAGS_REL  := $(CFLAGS_BASE) -Os $(LTO_FLAG) -ffunction-sections -fdata-sections -fomit-frame-pointer
CFLAGS_DBG  := $(CFLAGS_BASE) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer

.PHONY: all clean test asan bench brand-check

all: build/bscode

build:
	mkdir -p build

build/%.o: src/%.c src/bs.h | build
	$(CC) $(CFLAGS_REL) -c $< -o $@

build/bscode: $(OBJS) | build
	$(CC) $(CFLAGS_REL) $(OBJS) -o $@ $(LDFLAGS_REL)
	@$(POST_LINK)
	@ls -lh build/bscode

test: $(LIB_SRCS) tests/test_bscode.c src/bs.h | build
	$(CC) $(CFLAGS_BASE) -O2 -DBSCODE_TEST $(LIB_SRCS) tests/test_bscode.c -o build/test_bscode -lm $(if $(filter Linux,$(UNAME_S)),-ldl -lpthread,-lpthread)
	./build/test_bscode

asan: $(LIB_SRCS) tests/test_bscode.c src/bs.h | build
	$(CC) $(CFLAGS_DBG) -DBSCODE_TEST $(LIB_SRCS) tests/test_bscode.c -o build/test_bscode_asan $(LDFLAGS_DBG)
	./build/test_bscode_asan

brand-check:
	node scripts/brand-check.mjs

clean:
	rm -rf build
