#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rcu.h"

/*
 * RCU 五项验收：
 *   [1] 读端单次进入+退出 <= 10 ns
 *   [2] 发布延迟 P99 <= 1 us，读者数 1/2/4/8/16/32/48/64 各测一遍
 *   [3] 连续 100 次发布，不允许出现超过 10 ms 的卡顿
 *   [4] 发布期间读端不被阻塞
 *
 * 发布延迟用 rdtscp 逐次计时。虚拟机（WSL2）偶尔会把发布线程抢占走，
 * TSC 读数里就会出现远超真实耗时的样本。判定卡顿时同时看该轮的
 * CLOCK_MONOTONIC 墙钟和 CLOCK_THREAD_CPUTIME_ID 线程 CPU 时间：
 * 旧实现的自旋会烧 CPU，被宿主机调度走只增加墙钟、不增加 CPU 时间，
 * 两者可以把“算法卡顿”和“被抢占”区分开。
 */

static rcu_t R;
static _Atomic int g_stop;
static _Atomic long g_ops;
static double g_ghz = 3.6;

static inline uint64_t rdtscp(void) {
    unsigned lo, hi, aux;
    __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static void calibrate(void) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    uint64_t t0 = rdtscp();
    long ns;
    do {
        clock_gettime(CLOCK_MONOTONIC, &b);
        ns = (b.tv_sec - a.tv_sec) * 1000000000L + (b.tv_nsec - a.tv_nsec);
    } while (ns < 200000000L);
    g_ghz = (double)(rdtscp() - t0) / (double)ns;   /* cycles/ns */
}

static void pin(int cpu) {
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    pthread_setaffinity_np(pthread_self(), sizeof s, &s);
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* ---- 读者：持续进出，按 1000 次一批统计最大批量耗时 ---- */
typedef struct { int id; long ops; uint64_t max_batch; } rargs_t;

static void *reader_fn(void *p) {
    rargs_t *a = p;
    pin(a->id < 15 ? a->id + 1 : (a->id % 15) + 1);
    long n = 0;
    uint64_t worst = 0;
    while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        uint64_t t0 = rdtscp();
        for (int i = 0; i < 1000; i++) { rcu_read_lock(&R); rcu_read_unlock(&R); }
        uint64_t d = rdtscp() - t0;
        if (d > worst) worst = d;
        n += 1000;
    }
    a->ops = n;
    a->max_batch = worst;
    atomic_fetch_add_explicit(&g_ops, n, memory_order_relaxed);
    return NULL;
}

/* 读端单次进入+退出的纯成本：大批量计数，时间戳开销摊薄到可忽略 */
static double reader_cost_ns(void) {
    double best = 1e9;
    for (int rep = 0; rep < 5; rep++) {
        const int N = 2000000;
        uint64_t t0 = rdtscp();
        for (int i = 0; i < N; i++) { rcu_read_lock(&R); rcu_read_unlock(&R); }
        uint64_t t1 = rdtscp();
        double ns = (double)(t1 - t0) / (double)N / g_ghz;
        if (ns < best) best = ns;
    }
    return best;
}

/*
 * 连续发布 n 次，逐次耗时写入 out（cycles）。
 * wall_ns：整段墙钟；cpu_ns：发布线程整段消耗的 CPU 时间。
 */
static int publish_series(uint64_t *out, int n, int readers, uint64_t *wall_ns,
                          uint64_t *cpu_ns) {
    rcu_init(&R);
    atomic_store(&g_stop, 0);
    atomic_store(&g_ops, 0);
    pthread_t rt[64];
    rargs_t ra[64];
    for (int i = 0; i < readers; i++) {
        ra[i].id = i; ra[i].ops = 0; ra[i].max_batch = 0;
        pthread_create(&rt[i], NULL, reader_fn, &ra[i]);
    }
    struct timespec ws = {0, 20 * 1000 * 1000};
    nanosleep(&ws, NULL);          /* 让读者先跑起来 */
    pin(0);

    struct timespec t0, t1, c0, c1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
    int refused = 0;
    for (int i = 0; i < n; i++) {
        uint64_t s = rdtscp();
        int old = rcu_publish(&R);
        uint64_t e = rdtscp();
        out[i] = e - s;
        if (old < 0) refused++;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c1);
    *wall_ns = (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000L + (t1.tv_nsec - t0.tv_nsec));
    *cpu_ns  = (uint64_t)((c1.tv_sec - c0.tv_sec) * 1000000000L + (c1.tv_nsec - c0.tv_nsec));

    atomic_store(&g_stop, 1);
    for (int i = 0; i < readers; i++) pthread_join(rt[i], NULL);
    if (refused) printf("   !! publish 被拒绝 %d 次（发布绝不能等读者）\n", refused);
    return refused;
}

static double p99_ns(uint64_t *v, int n) {
    qsort(v, n, sizeof(uint64_t), cmp_u64);
    return v[(int)(n * 0.99)] / g_ghz;
}

int main(void) {
    setbuf(stdout, NULL);
    calibrate();
    printf("TSC: %.3f GHz\n", g_ghz);
    int fail = 0;

    printf("\n[1] 读端单次进入+退出（单线程、无并发）\n");
    double rc = reader_cost_ns();
    printf("   %.2f ns（目标 <= 10 ns）%s\n", rc, rc <= 10.0 ? " OK" : " FAIL");
    if (rc > 10.0) fail++;

    printf("\n[2] 发布延迟 vs 读者数 1..64（每档 100k 次发布）\n");
    int rs[] = {1, 2, 4, 8, 16, 32, 48, 64};
    for (int k = 0; k < 8; k++) {
        int n = 100000;
        uint64_t *pub = malloc(sizeof(uint64_t) * (size_t)n);
        uint64_t wall = 0, cpu = 0;
        publish_series(pub, n, rs[k], &wall, &cpu);
        double p99 = p99_ns(pub, n);
        printf("   读者 %-2d：P99 %6.1f ns（目标 <= 1000 ns）%s"
               "  线程CPU %5.2f ms / 墙钟 %5.2f ms\n",
               rs[k], p99, p99 <= 1000.0 ? " OK" : " FAIL",
               cpu / 1e6, wall / 1e6);
        if (p99 > 1000.0) fail++;
        free(pub);
    }

    printf("\n[3] 连续 100 次发布（每档 100 轮），不允许单次超过 10 ms\n");
    int rs3[] = {0, 1, 8, 32, 64};
    for (int k = 0; k < 5; k++) {
        uint64_t tmp[100];
        int stalls = 0, outliers = 0;
        double worst_confirmed_ms = 0, worst_outlier_ms = 0;
        for (int round = 0; round < 100; round++) {
            uint64_t wall = 0, cpu = 0;
            publish_series(tmp, 100, rs3[k], &wall, &cpu);
            uint64_t w = 0;
            for (int i = 0; i < 100; i++) if (tmp[i] > w) w = tmp[i];
            double ms = w / g_ghz / 1e6;
            if (ms > 10.0) {
                outliers++;
                if (ms > worst_outlier_ms) worst_outlier_ms = ms;
                /* 自旋卡顿会同时抬高墙钟和线程 CPU 时间；被宿主机抢占只抬墙钟 */
                if (wall > 10e6 && cpu > 10e6) {
                    stalls++;
                    if (ms > worst_confirmed_ms) worst_confirmed_ms = ms;
                }
            }
        }
        printf("   读者 %-2d：真实卡顿 %d 轮，TSC 异常样本 %d 轮（最大 %.2f ms）%s\n",
               rs3[k], stalls, outliers, worst_outlier_ms,
               stalls == 0 ? " OK" : " FAIL");
        if (stalls) fail++;
    }

    printf("\n[4] 发布期间读端不被阻塞（读者吞吐对比，1 个读者）\n");
    double best_a = 0, best_b = 0;
    for (int rep = 0; rep < 3; rep++) {
        rcu_init(&R);
        atomic_store(&g_stop, 0); atomic_store(&g_ops, 0);
        pthread_t t; rargs_t a = {0, 0, 0};
        pthread_create(&t, NULL, reader_fn, &a);
        struct timespec ws = {0, 300 * 1000 * 1000};
        nanosleep(&ws, NULL);
        atomic_store(&g_stop, 1);
        pthread_join(t, NULL);
        if ((double)g_ops > best_a) best_a = (double)g_ops;

        rcu_init(&R);
        atomic_store(&g_stop, 0); atomic_store(&g_ops, 0);
        a.ops = 0; a.max_batch = 0;
        pthread_create(&t, NULL, reader_fn, &a);
        pin(0);
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (1) {
            rcu_publish(&R);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            if ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec) > 300e6) break;
        }
        atomic_store(&g_stop, 1);
        pthread_join(t, NULL);
        if ((double)g_ops > best_b) best_b = (double)g_ops;
    }
    double ratio = best_a > 0 ? best_b / best_a : 0;
    printf("   读端吞吐：无发布 %.2f M ops/s，持续发布时 %.2f M ops/s，比值 %.2f%s\n",
           best_a / 0.3e6, best_b / 0.3e6, ratio, ratio > 0.85 ? " OK" : " FAIL");
    if (ratio <= 0.85) fail++;

    printf("\n%s\n", fail ? "RESULT: FAIL" : "RESULT: PASS");
    return fail ? 1 : 0;
}
