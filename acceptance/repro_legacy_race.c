/*
 * 基线 slab 并发缺陷复现（配合 TSan 与 acceptance/buggy/legacy/slab.c）：
 * 基线 slab_get 对 s->used 的读、边界判断与 `s->used += obj` 是无同步的
 * 读-改-写。8 个线程在池接近满的大区域上紧调用，TSan 应报告
 * `WARNING: ThreadSanitizer: data race`（src 即 legacy/slab.c 的 used）；
 * 驱动侧另统计跨线程拿到同一指针的次数（题面“同一个块返回两次”）。
 * 本程序只记录指针、不解引用返回块，避免越界写造成无关崩溃。
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include "slab.h"

#define T 8
#define ITER 100000

static slab_t g_s;
static unsigned char *g_mem;
static size_t g_cap, g_obj;
static void **g_ptrs[T];
static long g_n[T];

static void *worker(void *arg) {
    long tid = (long)arg;
    void **mine = malloc((size_t)ITER * sizeof(void *));
    long n = 0;
    for (long i = 0; i < ITER; i++) {
        void *p = slab_get(&g_s);
        if (p) mine[n++] = p;
    }
    g_ptrs[tid] = mine;
    g_n[tid] = n;
    return NULL;
}

static int cmp_ptr(const void *a, const void *b) {
    void *x = *(void *const *)a, *y = *(void *const *)b;
    return (x > y) - (x < y);
}

int main(void) {
    setbuf(stdout, NULL);
    g_cap = 1u << 20;
    g_obj = 64;
    g_mem = malloc(g_cap);
    slab_init(&g_s, g_mem, g_cap, g_obj);

    pthread_t th[T];
    for (long t = 0; t < T; t++) pthread_create(&th[t], NULL, worker, (void *)t);
    for (int t = 0; t < T; t++) pthread_join(th[t], NULL);

    long total = 0;
    for (int t = 0; t < T; t++) total += g_n[t];
    void **all = malloc((size_t)total * sizeof(void *));
    long k = 0;
    for (int t = 0; t < T; t++) {
        for (long i = 0; i < g_n[t]; i++) all[k++] = g_ptrs[t][i];
        free(g_ptrs[t]);
    }
    qsort(all, (size_t)total, sizeof(void *), cmp_ptr);

    long duplicates = 0;
    long oob = 0;
    unsigned char *end = g_mem + g_cap;
    for (long i = 0; i < total; i++) {
        unsigned char *p = all[i];
        if (p < g_mem || p >= end) oob++;
        if (i > 0 && all[i] == all[i - 1]) {
            duplicates++;
            if (duplicates <= 10)
                printf("LEGACY_DUP: same pointer %p returned to two callers\n", (void *)p);
        }
    }
    printf("LEGACY_RACE_SUMMARY: threads=%d collected=%ld duplicate_returns=%ld "
           "out_of_region=%ld\n", T, total, duplicates, oob);
    printf("LEGACY_RACE_EVIDENCE: inspect ThreadSanitizer data-race report on "
           "legacy/slab.c used\n");
    free(all);
    free(g_mem);
    return 0;
}
