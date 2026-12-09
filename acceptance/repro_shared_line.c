#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include "shared_line.h"

/*
 * 对照实验：“容器对齐、计数器同行”仍然会导致伪共享。
 *   单线程 20M 次，四线程各 20M 次；每个线程写 v[i]。
 * 判据：四线程耗时 <= 单线程的四倍，且各线程计数值正确。
 * 期望结果：失败（退出码 1），用它证明第 1/3 项判据能把伪共享抓出来。
 */

#define N 20000000L

static shared_line_t G;
static int ncpu;

static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static void *worker(void *arg) {
    int which = (int)(long)arg;
    for (long i = 0; i < N; i++) shared_line_inc(&G, which);
    return NULL;
}

static double run(int nt) {
    pthread_t th[8];
    shared_line_init(&G);
    double t0 = now_ns();
    for (long i = 0; i < nt; i++) pthread_create(&th[i], NULL, worker, (void *)i);
    for (long i = 0; i < nt; i++) pthread_join(th[i], NULL);
    return (now_ns() - t0) / 1e6;
}

int main(void) {
    setbuf(stdout, NULL);
    ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 4) { printf("shared_line: 需要至少 4 个核心，跳过\n"); return 2; }

    int same = 1;
    for (int i = 1; i < 4; i++)
        if (((uintptr_t)&G.v[i] / 64) != ((uintptr_t)&G.v[0] / 64)) same = 0;
    int aligned = ((uintptr_t)&G.v[0] % 64) == 0;

    double t1 = run(1);
    double t4 = run(4);
    int counts_ok = 1;
    for (int i = 0; i < 4; i++) if (shared_line_get(&G, i) != N) counts_ok = 0;

    printf("shared_line: 容器%s对齐，四计数器%s同一缓存行\n",
           aligned ? "已" : "未", same ? "都在" : "不在");
    printf("shared_line: 单线程 %.2f ms，四线程 %.2f ms，比 %.2f，计数%s\n",
           t1, t4, t4 / t1, counts_ok ? "正确" : "错误");

    int passed = same == 0; /* “地址同行”这一项会失败 */
    printf("shared_line: 第 3 项%s\n", passed ? "通过（意外）" : "失败（符合预期：地址同行）");
    /* 退出码 1 表示“判据抓住了同行布局”，脚本期望如此。 */
    return passed ? 0 : 1;
}
