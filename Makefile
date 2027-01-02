CC ?= cc
UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)
UPDATE_REPO ?= Balllvin/BS

SRCS := $(sort $(wildcard src/core/*.c src/net/*.c src/agent/*.c src/tools/*.c src/tui/*.c src/cli/*.c))
OBJS := $(SRCS:src/%.c=build/%.o)
LIB_SRCS := $(filter-out src/cli/cli.c,$(SRCS))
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

CFLAGS_BASE := -DBS_UPDATE_REPO='"$(UPDATE_REPO)"' -std=c11 -Wall -Wextra -Wshadow -Wno-unused-parameter -Isrc -Isrc/tools -Isrc/tui
CFLAGS_REL  := $(CFLAGS_BASE) -O3 $(LTO_FLAG) -ffunction-sections -fdata-sections -fomit-frame-pointer
CFLAGS_DBG  := $(CFLAGS_BASE) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
TEST_LIBS   := $(LTO_FLAG) -lm $(if $(filter Linux,$(UNAME_S)),-ldl -lpthread,-lpthread)

.PHONY: all clean test asan check-structure bench brand-check FORCE

all: build/bscode

build:
	mkdir -p build build/core build/net build/agent build/tools build/tui build/cli

FORCE:

build/update-repo: FORCE | build
	@printf '%s\n' '$(UPDATE_REPO)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

build/%.o: src/%.c $(HEADERS) build/update-repo Makefile | build
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_REL) -c $< -o $@

build/bscode: $(OBJS) | build
	$(CC) $(CFLAGS_REL) $(OBJS) -o $@ $(LDFLAGS_REL)
	@$(POST_LINK)
	@ls -lh build/bscode

check-structure:
	@python3 -c 'import sys; from pathlib import Path; src=Path("src"); req=("core","net","agent","tools","tui","cli"); sw=[p for p in Path(".").rglob("*.swift") if ".git" not in p.parts and "build" not in p.parts]; errs=[f"missing src/{d}" for d in req if not (src/d).is_dir()]; errs+=([] if not sw else [f"swift: {sw}"]); fs=sorted(list(src.rglob("*.c"))+list(src.rglob("*.h"))); errs+=(["no src files"] if not fs else [f"count {len(fs)}>48"] if len(fs)>48 else []); errs+=[f"{p}: {len(p.read_text().splitlines())}>500" for p in fs if len(p.read_text().splitlines())>500]; print("\n".join(errs) if errs else f"Structure check OK ({len(fs)} files, <=500 lines, 0 Swift)"); sys.exit(1 if errs else 0)'

test: check-structure $(LIB_OBJS) tests/test_bscode.c $(HEADERS) | build
	$(CC) $(CFLAGS_REL) -DBSCODE_TEST $(LIB_OBJS) tests/test_bscode.c -o build/test_bscode $(TEST_LIBS)
	./build/test_bscode

asan: $(LIB_SRCS) tests/test_bscode.c $(HEADERS) | build
	$(CC) $(CFLAGS_DBG) -DBSCODE_TEST $(LIB_SRCS) tests/test_bscode.c -o build/test_bscode_asan $(LDFLAGS_DBG)
	./build/test_bscode_asan

brand-check:
	node scripts/brand-check.mjs

clean:
	rm -rf build
