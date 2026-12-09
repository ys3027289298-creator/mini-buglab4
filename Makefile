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

# logrot 验收标准 5：单次滚动 <= 80ns。必须 -O2 无插桩构建，
# 基准程序自带 80ns 闸门，超标时退出码非零。
BENCH_LOGROT := build/bench_logrot
bench-logrot: $(BENCH_LOGROT)
	./$(BENCH_LOGROT)

$(BENCH_LOGROT): tests/bench_logrot.c src/logrot.c include/logrot.h | build/$(MODE)
	$(CC) -O2 -DNDEBUG -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Iinclude \
		tests/bench_logrot.c src/logrot.c -o $@

clean:
	rm -rf build

-include $(wildcard build/*/*.d)

.PHONY: all run clean bench-logrot
