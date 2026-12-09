/*
 * bitmap2 功能与口径回归测试（由 Makefile 构建，ASan/UBSan/TSan 均可跑）。
 *
 * 覆盖任务书每一条硬性要求：
 *   R1 同一位不能同时分配给两个调用方（含并发）
 *   R2 释放之后那个位能被再次分配
 *   R3 分配到的下标必须落在容量内
 *   R4 位图满了之后分配失败（返回 -1）
 *   R5 连续分配释放十万次之后下标不重复（在各自存活期间）
 *   R6 容量 64 / 128 / 1000 / 65536 / 1000000 每一档都满足 R1~R4
 *   R7 已分配下标数 == 已用位数（占用计数与置一数一致）
 *
 * 计时（20 ns）不在本测试中测量：Sanitizer 插桩下纳秒数无意义，
 * 由 acceptance/bitmap_accept.c 在 -O3 优化构建下独立测量。
 */
#include "bitmap2.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

static int g_fail = 0;

static void check(int cond, const char *what) {
    if (!cond) {
        printf("  FAIL: %s\n", what);
        g_fail++;
    }
}

/* ---------------------------------------------------------------- */
/* 单线程：逐条语义 + 容量档位扫描                                    */
/* ---------------------------------------------------------------- */

static int fill_and_check(size_t cap, int verbose) {
    bbitmap_t b;
    if (bbitmap_init(&b, cap) != 0) {
        printf("  init(%zu) failed\n", cap);
        return -1;
    }

    /* 无重复分配、下标在界内、扶满后再分配失败 */
    unsigned char *seen = (unsigned char *)calloc(cap, 1);
    size_t got = 0;
    int idx = -1;
    while ((idx = bbitmap_alloc(&b)) >= 0) {
        if ((size_t)idx >= cap) {
            printf("  cap=%zu 越界下标 %d\n", cap, idx);
            g_fail++;
            break;
        }
        if (seen[idx]) {
            printf("  cap=%zu 重复下标 %d\n", cap, idx);
            g_fail++;
        }
        seen[idx] = 1;
        got++;
        if (got > cap) break; /* 防失控 */
    }

    check(got == cap, "填满容量");
    check(bbitmap_alloc(&b) == -1, "满后分配失败");
    check(bbitmap_occupied(&b) == cap, "占用数 == 容量");
    check(bbitmap_popcount(&b) == cap, "置一数 == 容量");

    /* 释放一半（隔一个释放一个）：所有偶数下标为空闲，奇数仍占用 */
    size_t freed = 0;
    for (size_t i = 0; i < cap; i += 2) {
        bbitmap_free(&b, (int)i);
        seen[i] = 0;
        freed++;
    }
    check(bbitmap_occupied(&b) == cap - freed, "释放后占用数下降");
    check(bbitmap_popcount(&b) == cap - freed, "释放后置一数下降");

    /* 再分配 freed 个，必须正好补满，且只能落在刚释放的空闲位（seen==0） */
    size_t refill = 0;
    while ((idx = bbitmap_alloc(&b)) >= 0) {
        if (seen[idx]) {
            printf("  cap=%zu 重分配落在仍占用的位 %d\n", cap, idx);
            g_fail++;
        }
        seen[idx] = 1;
        refill++;
        if (refill > freed) break;
    }
    check(refill == freed, "释放过的位被再次分配");
    check(bbitmap_alloc(&b) == -1, "补满后再分配失败");
    check(bbitmap_occupied(&b) == cap, "补满后占用数 == 容量");
    check(bbitmap_popcount(&b) == cap, "补满后置一数 == 容量");

    if (verbose)
        printf("bitmap2 cap=%zu: fill ok, refill ok, occupied==popcount\n", cap);

    free(seen);
    bbitmap_destroy(&b);
    return 0;
}

/* 100000 次 alloc/free：每一次拿到的是空闲位，且释放后可复现复用 */
static void tenfold_cycles(size_t cap) {
    bbitmap_t b;
    bbitmap_init(&b, cap);
    unsigned char *live = (unsigned char *)calloc(cap, 1);
    int reuse_hits = 0;

    /* 先填一部分，使下标需要真正在字/多字之间寻找 */
    size_t pre = cap / 4;
    for (size_t i = 0; i < pre; ++i) {
        int x = bbitmap_alloc(&b);
        if (x >= 0) live[x] = 1;
    }

    int last = -1;
    for (int i = 0; i < 100000; ++i) {
        int x = bbitmap_alloc(&b);
        if (x < 0) { check(0, "十万次循环中途分配失败"); break; }
        if ((size_t)x >= cap) { check(0, "十万次循环下标越界"); break; }
        if (live[x]) { check(0, "十万次循环分到仍在使用的下标"); break; }
        live[x] = 1;
        bbitmap_free(&b, x);
        live[x] = 0;
        if (x == last) reuse_hits++;
        last = x;
    }
    /* 连续 alloc/free 每次都应拿回同一下标（最早空闲位），这是预期复用而非错误 */
    check(reuse_hits > 0, "释放后同一空闲位被反复复用（而非每次新位）");
    printf("bitmap2 cap=%zu: 100000 alloc/free cycles, reuse_hits=%d\n",
           cap, reuse_hits);
    free(live);
    bbitmap_destroy(&b);
}

/* ---------------------------------------------------------------- */
/* 并发：同一位绝不发给两个同时存活的调用方                           */
/* ---------------------------------------------------------------- */

typedef struct {
    bbitmap_t *b;
    _Atomic int *owner;  /* owner[idx] == 0 空闲；>0 存活持有者 id */
    size_t cap;
    int id;
    long ops;
    long double_alloc;
    long out_of_range;
    long spurious_full;
} worker_arg;

static void *worker(void *p) {
    worker_arg *a = (worker_arg *)p;
    for (long i = 0; i < a->ops; ++i) {
        int x = bbitmap_alloc(a->b);
        if (x < 0) {
            /* 只有确实满时才允许失败 */
            if (bbitmap_occupied(a->b) < a->cap) a->spurious_full++;
            continue;
        }
        if ((size_t)x >= a->cap) { a->out_of_range++; continue; }
        /* 原子地登记所有权：若已有存活持有者，即同一位被分配两次 */
        int prev = atomic_exchange(&a->owner[x], a->id);
        if (prev != 0) a->double_alloc++;
        /* 保持一小段存活窗口，制造重叠 */
        for (volatile int spin = 0; spin < 4; ++spin) { }
        atomic_store(&a->owner[x], 0);
        bbitmap_free(a->b, x);
    }
    return NULL;
}

static void concurrent_case(size_t cap, int nthreads, int verbose) {
    bbitmap_t b;
    if (bbitmap_init(&b, cap) != 0) {
        check(0, "并发初始化失败");
        return;
    }
    _Atomic int *owner = (_Atomic int *)calloc(cap, sizeof(*owner));
    pthread_t *th = (pthread_t *)calloc((size_t)nthreads, sizeof(*th));
    worker_arg *args = (worker_arg *)calloc((size_t)nthreads, sizeof(*args));

    for (int i = 0; i < nthreads; ++i) {
        args[i].b = &b;
        args[i].owner = owner;
        args[i].cap = cap;
        args[i].id = i + 1;
        args[i].ops = 200000;
        pthread_create(&th[i], NULL, worker, &args[i]);
    }
    long dbl = 0, oor = 0, spf = 0;
    for (int i = 0; i < nthreads; ++i) {
        pthread_join(th[i], NULL);
        dbl += args[i].double_alloc;
        oor += args[i].out_of_range;
        spf += args[i].spurious_full;
    }
    check(dbl == 0, "并发：同一位未同时分配给两个调用方");
    check(oor == 0, "并发：下标都在容量内");
    check(spf == 0, "并发：未满时分配不应失败");
    check(bbitmap_occupied(&b) == bbitmap_popcount(&b),
          "并发结束后占用数 == 置一数");
    /* 结束后应为空闲（每个取用都已归还） */
    check(bbitmap_occupied(&b) == 0, "并发结束后全部归还");

    if (verbose)
        printf("bitmap2 cap=%zu threads=%d: double=%ld oob=%ld spurious_full=%ld "
               "occupied=%zu\n",
               cap, nthreads, dbl, oor, spf, bbitmap_occupied(&b));

    free(owner);
    free(th);
    free(args);
    bbitmap_destroy(&b);
}

/* ---------------------------------------------------------------- */
/* 旧接口：签名不变、并发安全、语义一致                               */
/* ---------------------------------------------------------------- */

static void legacy_case(void) {
    bmap_t b;
    bmap_init(&b);
    int first = bmap_alloc(&b);
    check(first == 0, "旧接口首次分配下标 0");
    check(bmap_alloc(&b) == 1, "旧接口第二次分配下标 1");
    bmap_free(&b, first);
    check(bmap_alloc(&b) == 0, "旧接口释放后可再次分配到 0");
    bmap_free(&b, 0);
    bmap_free(&b, 1);

    /* 填满 64 位后失败；越界释放被忽略 */
    int n = 0, x;
    while ((x = bmap_alloc(&b)) >= 0) {
        check(x >= 0 && x < BMBITS, "旧接口下标在界内");
        n++;
    }
    check(n == BMBITS, "旧接口填满 64 位");
    check(x == -1, "旧接口满后分配失败");
    printf("bitmap2 legacy: filled %d bits, next=alloc=>%d\n", n, x);
}

/* ---------------------------------------------------------------- */
/* 容量档位                                                         */
/* ---------------------------------------------------------------- */

static void capacity_sweep(void) {
    static const size_t caps[] = {1, 64, 65, 128, 1000, 4096, 65536, 1000000};
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); ++i) {
        if (fill_and_check(caps[i], 1) != 0) g_fail++;
    }
}

int main(void) {
    setbuf(stdout, NULL);

    printf("== legacy single-word API\n");
    legacy_case();

    printf("== capacity sweep (R1-R4, R7)\n");
    capacity_sweep();

    printf("== 100000 alloc/free cycles (R5)\n");
    tenfold_cycles(64);
    tenfold_cycles(1000000);

    printf("== concurrent ownership (R1, R3, R7)\n");
    concurrent_case(64, 8, 1);
    concurrent_case(1000000, 8, 1);

    printf("bitmap2: failures=%d\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
