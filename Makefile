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

# 部分 WSL2/新内核上 ThreadSanitizer 与 ASLR 的内存映射冲突，
# 直接启动会以 “unexpected memory mapping” 崩溃；用 setarch -R
# 关闭该进程的地址随机化即可。环境没有 setarch 时不加包装。
RUN_WRAP :=
ifeq ($(MODE),tsan)
RUN_WRAP := $(shell command -v setarch >/dev/null 2>&1 && printf 'setarch -R')
endif

SRCS := $(wildcard src/*.c)
OBJS := $(SRCS:src/%.c=build/$(MODE)/%.o)
TESTS := $(patsubst tests/test_%.c,build/$(MODE)/test_%,$(wildcard tests/test_*.c))
BENCH := build/bench/falshare_bench

all: $(TESTS)

build/$(MODE):
	mkdir -p build/$(MODE)

build/$(MODE)/%.o: src/%.c | build/$(MODE)
	$(CC) $(CFLAGS) -c $< -o $@

build/$(MODE)/test_%: tests/test_%.c $(OBJS) | build/$(MODE)
	$(CC) $(CFLAGS) $< $(OBJS) $(LDFLAGS) -lpthread -o $@

# 性能基准不挂 sanitizer，避免插桩影响纳秒级读数
build/bench:
	mkdir -p build/bench

$(BENCH): bench/falshare_bench.c src/falshare.c include/falshare.h | build/bench
	$(CC) -O2 $(BASE) $< src/falshare.c -lpthread -o $@

bench: $(BENCH)
	./$(BENCH)

run: all
	@for t in $(TESTS); do echo "== $$t"; $(RUN_WRAP) ./$$t; echo "exit=$$?"; done

clean:
	rm -rf build

-include $(wildcard build/*/*.d)

.PHONY: all run bench clean
