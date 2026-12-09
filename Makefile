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

build/bench:
	mkdir -p build/bench

run: all
	@for t in $(TESTS); do echo "== $$t"; ./$$t; echo "exit=$$?"; done

# lockfree：纳秒级延迟/百万次压测验收（见 acceptance/run_acceptance.sh）
build/bench/lockfree_accept: acceptance/lockfree_accept.c src/lockfree.c include/lockfree.h | build/bench
	$(CC) -O2 $(BASE) acceptance/lockfree_accept.c src/lockfree.c -o $@

lockfree-bench: build/bench/lockfree_accept
	./build/bench/lockfree_accept lat

# 一键验收：全部硬指标 + 基线负对照 + ASan/UBSan/TSan（退出码 0 = 全过）
lockfree-accept:
	bash acceptance/run_acceptance.sh

clean:
	rm -rf build

-include $(wildcard build/*/*.d)

.PHONY: all run clean lockfree-bench lockfree-accept
