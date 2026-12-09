CC ?= gcc
BASE ?= -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Iinclude -g -MMD
MODE ?= asan
ifeq ($(MODE),asan)
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
OPT := -O1
else ifeq ($(MODE),tsan)
SAN := -fsanitize=thread
OPT := -O1
else ifeq ($(MODE),release)
SAN :=
OPT := -O2
else
SAN :=
OPT := -O2
endif
CFLAGS := $(BASE) $(SAN) $(OPT)
LDFLAGS := $(SAN)
LDLIBS := -lpthread -lsqlite3

SRCS := $(wildcard src/*.c)
# 守护进程 main 不进测试链接
LIB_SRCS := $(filter-out src/walsrvd.c,$(SRCS))
OBJS := $(LIB_SRCS:src/%.c=build/$(MODE)/%.o)
TESTS := $(patsubst tests/test_%.c,build/$(MODE)/test_%,$(wildcard tests/test_*.c))
DAEMON := build/$(MODE)/walsrvd

all: $(TESTS) $(DAEMON)

build/$(MODE):
	mkdir -p build/$(MODE)

build/$(MODE)/%.o: src/%.c | build/$(MODE)
	$(CC) $(CFLAGS) -c $< -o $@

build/$(MODE)/test_%: tests/test_%.c $(OBJS) | build/$(MODE)
	$(CC) $(CFLAGS) $< $(OBJS) $(LDFLAGS) $(LDLIBS) -o $@

build/$(MODE)/walsrvd: src/walsrvd.c $(OBJS) | build/$(MODE)
	$(CC) $(CFLAGS) $< $(OBJS) $(LDFLAGS) $(LDLIBS) -o $@

run: all
	@for t in $(TESTS); do echo "== $$t"; ./$$t; echo "exit=$$?"; done

clean:
	rm -rf build

.PHONY: all run clean

-include $(wildcard build/*/*.d)
