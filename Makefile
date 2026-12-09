CC ?= gcc
BASE ?= -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Iinclude -g -MMD
MODE ?= asan
ifeq ($(MODE),asan)
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
else ifeq ($(MODE),tsan)
SAN := -fsanitize=thread
else
SAN :=
endif
CFLAGS := $(BASE) $(SAN)
LDFLAGS := $(SAN)

SRCS := $(wildcard src/*.c)
OBJS := $(SRCS:src/%.c=build/$(MODE)/%.o)
TESTS := $(patsubst tests/test_%.c,build/$(MODE)/test_%,$(wildcard tests/test_*.c))

all: $(TESTS)

build/$(MODE):
	mkdir -p build/$(MODE)

build/$(MODE)/%.o: src/%.c | build/$(MODE)
	$(CC) $(CFLAGS) -c $< -o $@

build/$(MODE)/test_%: tests/test_%.c $(OBJS) | build/$(MODE)
	$(CC) $(CFLAGS) $< $(OBJS) $(LDFLAGS) -lpthread -o $@

run: all
	@for t in $(TESTS); do echo "== $$t"; ./$$t; echo "exit=$$?"; done

# 验收程序：原生构建（纳秒计时不受 sanitizer 干扰）与 ASan 构建（越界读即中止）
ACCEPT_NATIVE := build/native/accept_pagecache build/native/repro_legacy
ACCEPT_ASAN   := build/asan/accept_pagecache build/asan/repro_legacy

build/native:
	mkdir -p build/native

build/native/pagecache.o: src/pagecache.c | build/native
	$(CC) $(BASE) -c $< -o $@

build/native/accept_pagecache: acceptance/accept_pagecache.c build/native/pagecache.o | build/native
	$(CC) $(BASE) $^ -lpthread -o $@

build/native/repro_legacy: acceptance/repro_legacy.c | build/native
	$(CC) $(BASE) $< -o $@

build/asan/accept_pagecache: acceptance/accept_pagecache.c build/asan/pagecache.o | build/asan
	$(CC) $(CFLAGS) $^ -lpthread -o $@

build/asan/repro_legacy: acceptance/repro_legacy.c | build/asan
	$(CC) $(CFLAGS) $< -o $@

accept: $(ACCEPT_NATIVE) $(ACCEPT_ASAN)
	@echo "== native acceptance"; ./build/native/accept_pagecache
	@echo "== ASan acceptance"; ./build/asan/accept_pagecache

repro: $(ACCEPT_ASAN) build/native/repro_legacy
	@echo "== legacy bug, plain build"; ./build/native/repro_legacy; \
	echo "exit=$$?"; \
	echo "== legacy bug, ASan build (aborts on OOB read)"; \
	./build/asan/repro_legacy; echo "exit=$$?"

clean:
	rm -rf build

-include $(wildcard build/*/*.d)

.PHONY: all run accept repro clean
