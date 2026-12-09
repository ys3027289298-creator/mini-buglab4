#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "falshare.h"

/*
 * falshare 基准：按线程数 1..64 量墙钟与每线程 CPU 时间，
 * 并同一缓存行布局对照。输出一行可读报告和一段 JSON（最后一个参数
 * 为 --json 时只输出 JSON），供 acceptance/run_acceptance.sh 落盘。
 *
 * 每次运行前重置计数器；以最后一次运行的计数为准。
 */

#define MAXTH 64
#define REPS 3

static cnt_t G;
static int g_packed;

typedef struct { int which; long n; double cpu_ns; } job_t;

static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static void *worker(void *arg) {
    job_t *j = (job_t *)arg;
    struct timespec c0, c1;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
    if (g_packed) {
        cnt_packed_t *pk = (cnt_packed_t *)(void *)&G;
        for (long i = 0; i < j->n; i++) cnt_packed_inc(pk, j->which);
    } else {
        for (long i = 0; i < j->n; i++) cnt_inc(&G, j->which);
    }
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c1);
    j->cpu_ns = (double)(c1.tv_sec - c0.tv_sec) * 1e9 +
                (double)(c1.tv_nsec - c0.tv_nsec);
    return NULL;
}

typedef struct { double wall_ms, cpu_ms, per_inc_ns; } meas_t;

static meas_t run_once(int nt, long per, int packed) {
    pthread_t th[MAXTH];
    job_t jobs[MAXTH];
    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);

    if (nt > MAXTH) nt = MAXTH;
    if (packed) cnt_packed_init((cnt_packed_t *)(void *)&G);
    else cnt_init(&G);
    g_packed = packed;

    meas_t m = {0, 0, 0};
    double t0 = now_ns();
    for (int i = 0; i < nt; i++) {
        jobs[i].which = i;
        jobs[i].n = per;
        jobs[i].cpu_ns = 0;
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(i % ncpu, &set);
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setaffinity_np(&at, sizeof(set), &set);
        pthread_create(&th[i], &at, worker, &jobs[i]);
        pthread_attr_destroy(&at);
    }
    for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);
    m.wall_ms = (now_ns() - t0) / 1e6;
    for (int i = 0; i < nt; i++) m.cpu_ms += jobs[i].cpu_ns / 1e6;
    m.per_inc_ns = m.wall_ms * 1e6 / (double)per / (double)nt;
    g_packed = 0;
    return m;
}

static meas_t run_best(int nt, long per, int packed) {
    meas_t best = run_once(nt, per, packed);
    for (int r = 1; r < REPS; r++) {
        meas_t m = run_once(nt, per, packed);
        if (m.wall_ms < best.wall_ms) best = m;
    }
    return best;
}

int main(int argc, char **argv) {
    int json = argc > 1 && strcmp(argv[1], "--json") == 0;
    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    /* 每一档总次数固定，单线程 20M；核心数越少，单档越小以免跑太久。 */
    long total = 20000000L;
    if (ncpu < 8) total = 8000000L;

    if (!json) {
        setbuf(stdout, NULL);
        printf("falshare bench（%d 核，每档总次数 %ld，取 %d 轮最小值）\n", ncpu, total, REPS);
        printf("%4s %10s %10s %12s %10s %10s\n",
               "线程", "每线程次数", "墙钟ms", "CPU合计ms", "比单线程", "ns/次");
    }

    meas_t base = run_best(1, total, 0);
    if (!json) printf("%4d %10ld %10.2f %12.2f %10.2f %10.3f\n", 1, total,
                      base.wall_ms, base.cpu_ms, 1.0, base.per_inc_ns);

    int first = 1;
    if (json) printf("{\"cores\":%d,\"total\":%ld,\"repeat\":%d,\"tiers\":[", ncpu, total, REPS);
    for (int t = 1; t <= MAXTH; t *= 2) {
        long per = total / t;
        if (per < 1) per = 1;
        meas_t m = t == 1 ? base : run_best(t, per, 0);
        double ratio = m.wall_ms / base.wall_ms;
        double cpu_ideal = base.per_inc_ns * (double)per * t / 1e6;
        double cpu_ratio = m.cpu_ms / cpu_ideal;
        int counts_ok = 1;
        for (int i = 0; i < t; i++)
            if (cnt_get(&G, i) != per) counts_ok = 0;
        int layout_ok = 1;
        for (int i = 0; i < t; i++)
            for (int k = i + 1; k < t; k++)
                if (((uintptr_t)cnt_addr(&G, i) / CNT_CACHELINE) ==
                    ((uintptr_t)cnt_addr(&G, k) / CNT_CACHELINE))
                    layout_ok = 0;
        if (json) {
            printf("%s{\"threads\":%d,\"per_thread\":%ld,\"wall_ms\":%.3f,"
                   "\"cpu_ms\":%.3f,\"wall_ratio\":%.2f,\"cpu_ratio\":%.2f,"
                   "\"ns_per_inc\":%.3f,\"counts_ok\":%s,\"layout_ok\":%s}",
                   first ? "" : ",", t, per, m.wall_ms, m.cpu_ms, ratio, cpu_ratio,
                   m.per_inc_ns, counts_ok ? "true" : "false",
                   layout_ok ? "true" : "false");
            first = 0;
        } else if (t > 1) { /* t == 1 已在表头上一行打印 */
            printf("%4d %10ld %10.2f %12.2f %10.2f %10.3f\n", t, per, m.wall_ms,
                   m.cpu_ms, ratio, m.per_inc_ns);
        }
    }

    /* 同一缓存行布局对照：4 线程、每线程 total/4 次。 */
    long per4 = total / 4;
    meas_t packed = run_best(4, per4, 1);
    meas_t aligned = run_best(4, per4, 0);
    double packed_ratio = packed.wall_ms / aligned.wall_ms;
    if (json) {
        printf("],\"packed_vs_aligned\":{\"aligned_wall_ms\":%.3f,"
               "\"packed_wall_ms\":%.3f,\"ratio\":%.2f}}\n",
               aligned.wall_ms, packed.wall_ms, packed_ratio);
    } else {
        printf("同一缓存行对照 4x%ld: 对齐 %.2f ms，未对齐 %.2f ms，比值 %.2fx\n",
               per4, aligned.wall_ms, packed.wall_ms, packed_ratio);
    }
    return 0;
}
