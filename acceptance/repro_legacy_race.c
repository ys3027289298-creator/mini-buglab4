/*
 * 基线（c04d9ca 原样 refcount2）并发负对照：
 * 两个线程在 rc=1 时经屏障齐步同时 rc_put。旧实现对普通 int 做
 * 非原子“自减 + 判零”，丢失更新后两个线程都可能看到 0，于是
 * destroy 被调用两次（第二次回收时块可能已分给别人）。
 *
 * 回收回调对每轮的堆载荷 free：一旦发生双重回收，普通 glibc 会
 * 报 double free/损坏，ASan 会报 attempting double-free；
 * 用 TSan 编译则稳定报告 rc 上的数据竞争。
 *
 * 用 acceptance/buggy/legacy/refcount2.{h,c} 编译。
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <pthread.h>

#include "refcount2.h"

static _Atomic int g_reclaims;
static _Atomic void *g_payload;

static void on_reclaim(void *p) {
    (void)p;
    atomic_fetch_add_explicit(&g_reclaims, 1, memory_order_acq_rel);
    void *q = atomic_load_explicit(&g_payload, memory_order_acquire);
    free(q); /* 竞态双重回收时同一指针被 free 两次 */
}

typedef struct {
    rc_t *o;
    pthread_barrier_t *bar;
} worker_arg_t;

static void *worker_main(void *arg) {
    worker_arg_t *a = (worker_arg_t *)arg;
    (void)pthread_barrier_wait(a->bar); /* 齐步走，放大竞争窗口 */
    rc_put(a->o);
    return NULL;
}

int main(void) {
    setbuf(stdout, NULL);
    enum { ROUNDS = 4000 };

    int single = 0, double_reclaim = 0, zero_reclaim = 0;

    for (int r = 0; r < ROUNDS; r++) {
        atomic_store_explicit(&g_reclaims, 0, memory_order_relaxed);

        void *payload = malloc(64);
        if (!payload) {
            printf("legacy-race: malloc failed\n");
            return 2;
        }
        memset(payload, 0xAB, 64);
        atomic_store_explicit(&g_payload, payload, memory_order_release);

        rc_t o;
        rc_init(&o, on_reclaim); /* rc = 1：唯一引用，两个线程却各减一次 */

        pthread_barrier_t bar;
        if (pthread_barrier_init(&bar, NULL, 2) != 0) {
            printf("legacy-race: barrier init failed\n");
            return 2;
        }

        pthread_t t1, t2;
        worker_arg_t a = { &o, &bar };
        if (pthread_create(&t1, NULL, worker_main, &a) != 0 ||
            pthread_create(&t2, NULL, worker_main, &a) != 0) {
            printf("legacy-race: pthread_create failed\n");
            return 2;
        }
        pthread_join(t1, NULL);
        pthread_join(t2, NULL);
        pthread_barrier_destroy(&bar);

        int n = atomic_load_explicit(&g_reclaims, memory_order_acquire);
        if (n == 2) {
            double_reclaim++;
        } else if (n == 0) {
            zero_reclaim++;
        } else {
            single++;
        }
    }

    printf("LEGACY_RACE_SUMMARY rounds=%d single_reclaim=%d "
           "double_reclaim=%d zero_reclaim=%d\n",
           ROUNDS, single, double_reclaim, zero_reclaim);

    if (double_reclaim > 0) {
        printf("LEGACY_DOUBLE_RECLAIM_CONFIRMED: %d/%d rounds reclaimed "
               "twice under concurrent put\n", double_reclaim, ROUNDS);
        return 0;
    }
    printf("LEGACY_RACE_NO_DOUBLE_OBSERVED (scheduling-dependent; "
           "TSan data-race is the primary evidence)\n");
    return 0;
}
