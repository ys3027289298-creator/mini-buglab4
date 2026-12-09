/*
 * 基线（git c04d9ca 的 src/bitmap2.c）并发缺陷复现 —— 负对照。
 *
 * 编译：
 *   gcc -std=c11 -g -fsanitize=thread -Iacceptance/buggy/legacy \
 *       acceptance/repro_legacy_race.c acceptance/buggy/legacy/bitmap2.c \
 *       -lpthread -o repro_legacy_race
 *   然后 setarch x86_64 -R ./repro_legacy_race
 *
 * 基线 bmap_alloc 在共享 64 位字上做“读 -> ctz(~w) -> w |= 位”的
 * 不可分割事务，没有做同步；两个线程可同时读到同一个零位、都置一、
 * 都返回同一个下标。TSan 会直接报 data race（写 b->w）。
 *
 * 同时用原子所有权表统计“同一位被两个同时存活的调用方拿到”的次数。
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>

#include "bitmap2.h"

#define THREADS 8
#define OPS     200000

static bmap_t g_b;
static _Atomic int g_owner[BMBITS];
static _Atomic long g_dup;
static _Atomic long g_oob;
static _Atomic long g_spurious;

static void *worker(void *arg) {
    (void)arg;
    for (int i = 0; i < OPS; ++i) {
        int x = bmap_alloc(&g_b);
        if (x < 0) { atomic_fetch_add(&g_spurious, 1); continue; }
        if (x < 0 || x >= BMBITS) { atomic_fetch_add(&g_oob, 1); continue; }
        if (atomic_exchange(&g_owner[x], 1) != 0) {
            atomic_fetch_add(&g_dup, 1);
            /* 别停留太久，否则基线会迅速填满 */
        }
        atomic_store(&g_owner[x], 0);
        bmap_free(&g_b, x);
    }
    return NULL;
}

int main(void) {
    setbuf(stdout, NULL);
    bmap_init(&g_b);
    for (int i = 0; i < BMBITS; ++i) atomic_init(&g_owner[i], 0);

    pthread_t th[THREADS];
    for (int i = 0; i < THREADS; ++i) pthread_create(&th[i], NULL, worker, NULL);
    for (int i = 0; i < THREADS; ++i) pthread_join(th[i], NULL);

    printf("baseline race: threads=%d ops=%d dup=%ld oob=%ld spurious_full=%ld\n",
           THREADS, THREADS * OPS, (long)g_dup, (long)g_oob,
           (long)g_spurious);
    return (atomic_load(&g_dup) > 0 || atomic_load(&g_oob) > 0) ? 1 : 0;
}
