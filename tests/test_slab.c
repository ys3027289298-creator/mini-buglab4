/*
 * slab 仓库回归测试：
 *   1. 原始冒烟场景（64B 区域 / 16B 对象）：正确边界下恰好切出 4 块，
 *      第 5 次 slab_get 返回 NULL，slab_used == 64（基线在这里越界）。
 *   2. 非整除 cap、对齐与指针范围、LIFO 复用与计数。
 *   3. 随机操作序列与软件 LIFO 模型逐拍差分（宽松 / 九成满两种初态）。
 *   4. 8 线程 x 20 万次并发取还，原子 owner 判重 + 魔数覆写校验。
 * 退出码 0 = 全部通过。
 */
#include "slab.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>

static int g_failures = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

static uint64_t xorshift64(uint64_t *st) {
    uint64_t x = *st;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    *st = x;
    return x;
}

/* ---------- 1+2：基础边界与复用 ---------- */
static void test_smoke_and_bounds(void) {
    _Alignas(16) static unsigned char mem[64];
    memset(mem, 0xCC, sizeof mem);
    slab_t s;
    slab_init(&s, mem, sizeof mem, 16);

    int got = 0;
    for (;;) {
        void *p = slab_get(&s);
        if (!p) break;
        memset(p, 0xAB, 16); /* 基线第 5 块会写到 mem+64 越界 */
        got++;
        if (got > 10) break;
    }
    printf("slab smoke: got=%d used=%zu cap=64 slots=%zu\n",
           got, slab_used(&s), slab_slots(&s));
    CHECK(got == 4, "smoke got=%d, want 4", got);
    CHECK(slab_used(&s) == 64, "smoke used=%zu, want 64", slab_used(&s));
    CHECK(slab_slots(&s) == 4, "slots=%zu want 4", slab_slots(&s));
    CHECK(slab_get(&s) == NULL, "exhausted pool must return NULL");
    slab_destroy(&s);

    /* cap 不被 obj 整除：cap=100, obj=16 -> 6 块，最后一块 [80,96) */
    unsigned char *big = aligned_alloc(16, 128);
    CHECK(big != NULL, "aligned_alloc failed");
    slab_t t;
    slab_init(&t, big, 100, 16);
    CHECK(slab_slots(&t) == 6, "non-divisible slots=%zu want 6", slab_slots(&t));
    void *ptrs[8];
    for (int i = 0; i < 6; i++) {
        ptrs[i] = slab_get(&t);
        CHECK(ptrs[i] != NULL, "slot %d get returned NULL", i);
        unsigned char *p = ptrs[i];
        CHECK(p >= big && p + 16 <= big + 100, "slot %d out of [mem,cap)", i);
        CHECK(((uintptr_t)p % 16) == 0, "slot %d misaligned", i);
    }
    CHECK(slab_get(&t) == NULL, "7th get must be NULL (6 slots)");
    CHECK(slab_used(&t) == 96, "used=%zu want 96", slab_used(&t));

    /* LIFO 复用：归还第 2 块后，下一次 get 应拿到同一块 */
    void *b = ptrs[1];
    slab_put(&t, b);
    void *c = slab_get(&t);
    CHECK(c == b, "LIFO reuse: got %p want %p", c, b);
    /* 非法归还不得破坏池 */
    slab_put(&t, (void *)big + 99);  /* 不在任何切片起点 */
    slab_put(&t, NULL);
    CHECK(slab_used(&t) == 96, "used after put/reget=%zu want 96", slab_used(&t));
    for (int i = 0; i < 6; i++) slab_put(&t, ptrs[i]);
    CHECK(slab_used(&t) == 0, "after all puts used=%zu want 0", slab_used(&t));
    slab_destroy(&t);
    free(big);
}

/* ---------- 3：随机差分模型 ---------- */
static void run_model_scenario(size_t cap, size_t obj, int near_full,
                               uint64_t seed, int steps) {
    unsigned char *mem = aligned_alloc(64, cap);
    CHECK(mem != NULL, "model mem alloc");
    slab_t s;
    slab_init(&s, mem, cap, obj);
    size_t N = slab_slots(&s);

    int *model_stack = malloc(N * sizeof(int));
    int *held_slot = malloc(N * sizeof(int));
    void **held_ptr = malloc(N * sizeof(void *));
    CHECK(model_stack && held_slot && held_ptr, "model arrays");
    int top = 0;
    for (size_t i = 0; i < N; i++) model_stack[top++] = (int)i;

    int nheld = 0;
    uint64_t rng = seed ? seed : 0x123456789abcdefULL;

    /* 初态：宽松 = 全空；接近满 = 预先借出 90% */
    int pre = near_full ? (int)(N * 9 / 10) : 0;
    for (int i = 0; i < pre; i++) {
        int expected = model_stack[--top];
        void *p = slab_get(&s);
        int actual = p ? (int)(((unsigned char *)p - mem) / obj) : -1;
        CHECK(actual == expected, "preload mismatch actual=%d expected=%d",
              actual, expected);
        held_slot[nheld] = actual;
        held_ptr[nheld] = p;
        nheld++;
    }

    for (int step = 0; step < steps; step++) {
        int do_get = (nheld == 0) || ((xorshift64(&rng) & 7) < 5);
        if (do_get) {
            int expected = top > 0 ? model_stack[--top] : -1;
            void *p = slab_get(&s);
            int actual = p ? (int)(((unsigned char *)p - mem) / obj) : -1;
            CHECK(actual == expected,
                  "step %d %s get actual=%d expected=%d (top=%d nheld=%d)",
                  step, near_full ? "full" : "loose", actual, expected, top, nheld);
            if (p) {
                held_slot[nheld] = actual;
                held_ptr[nheld] = p;
                nheld++;
            }
        } else {
            int pick = (int)(xorshift64(&rng) % (uint64_t)nheld);
            int slot = held_slot[pick];
            slab_put(&s, held_ptr[pick]);
            model_stack[top++] = slot;
            /* swap-remove */
            nheld--;
            held_slot[pick] = held_slot[nheld];
            held_ptr[pick] = held_ptr[nheld];
        }
    }

    /* 全部归还后计数归零；再做一次取还，确认场景结束后池仍可正常复用 */
    for (int i = 0; i < nheld; i++) slab_put(&s, held_ptr[i]);
    CHECK(slab_used(&s) == 0, "model scenario used=%zu want 0", slab_used(&s));
    void *p = slab_get(&s);
    CHECK(p != NULL, "post-scenario get should succeed");
    slab_put(&s, p);
    CHECK(slab_used(&s) == 0, "post-cycle used=%zu want 0", slab_used(&s));
    slab_destroy(&s);
    free(model_stack);
    free(held_slot);
    free(held_ptr);
    free(mem);
}

/* ---------- 4：多线程独占 ---------- */
#define T_THREADS 8
#define OPS_PER_THREAD 200000

typedef struct {
    slab_t *s;
    unsigned char *mem;
    size_t obj;
    size_t nslots;
    int tid;
    uint64_t dup;
    uint64_t corrupt;
    _Atomic int *owner;
} worker_arg_t;

static void *worker_main(void *arg) {
    worker_arg_t *a = (worker_arg_t *)arg;
    uint64_t dup = 0, corrupt = 0;
    for (uint64_t i = 0; i < OPS_PER_THREAD; i++) {
        void *p = slab_get(a->s);
        if (!p) {
            sched_yield();
            continue;
        }
        size_t slot = ((unsigned char *)p - a->mem) / a->obj;
        int prev = atomic_exchange(&a->owner[slot], a->tid + 1);
        if (prev != 0) dup++;

        uint64_t magic = ((uint64_t)(uint32_t)(a->tid + 1) << 32) | (uint32_t)i;
        volatile uint64_t *vp = (volatile uint64_t *)p;
        *vp = magic;
        if (*vp != magic) corrupt++;

        atomic_store(&a->owner[slot], 0);
        slab_put(a->s, p);
    }
    a->dup = dup;
    a->corrupt = corrupt;
    return NULL;
}

static void test_threaded_exclusivity(void) {
    const size_t cap = 1 << 20, obj = 64;
    unsigned char *mem = aligned_alloc(64, cap);
    CHECK(mem != NULL, "thread mem alloc");
    slab_t s;
    slab_init(&s, mem, cap, obj);
    size_t N = slab_slots(&s);
    _Atomic int *owner = calloc(N, sizeof(_Atomic int));
    CHECK(owner != NULL, "owner alloc");

    pthread_t th[T_THREADS];
    worker_arg_t args[T_THREADS];
    for (int t = 0; t < T_THREADS; t++) {
        args[t] = (worker_arg_t){&s, mem, obj, N, t, 0, 0, owner};
        int rc = pthread_create(&th[t], NULL, worker_main, &args[t]);
        CHECK(rc == 0, "pthread_create t=%d rc=%d", t, rc);
    }
    uint64_t total_dup = 0, total_corrupt = 0;
    for (int t = 0; t < T_THREADS; t++) {
        pthread_join(th[t], NULL);
        total_dup += args[t].dup;
        total_corrupt += args[t].corrupt;
    }
    int owner_left = 0;
    for (size_t i = 0; i < N; i++) owner_left += atomic_load(&owner[i]);
    printf("slab threaded: threads=%d ops=%d dup=%llu corrupt=%llu "
           "used=%zu owner_left=%d\n",
           T_THREADS, T_THREADS * OPS_PER_THREAD,
           (unsigned long long)total_dup, (unsigned long long)total_corrupt,
           slab_used(&s), owner_left);
    CHECK(total_dup == 0, "concurrent duplicate returns: %llu",
         (unsigned long long)total_dup);
    CHECK(total_corrupt == 0, "stamp corruption: %llu",
         (unsigned long long)total_corrupt);
    CHECK(slab_used(&s) == 0, "threaded used=%zu want 0", slab_used(&s));
    CHECK(owner_left == 0, "owner oracle leftover=%d", owner_left);

    slab_destroy(&s);
    free(owner);
    free(mem);
}

int main(void) {
    setbuf(stdout, NULL);
    test_smoke_and_bounds();
    run_model_scenario(1 << 16, 32, 0, 0x1111, 300000);
    run_model_scenario(1 << 16, 32, 1, 0x2222, 300000);
    test_threaded_exclusivity();

    if (g_failures != 0) {
        printf("test_slab: FAILED (%d checks)\n", g_failures);
        return 1;
    }
    printf("test_slab: ALL CHECKS PASSED\n");
    return 0;
}
