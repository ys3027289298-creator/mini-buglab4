#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include "falshare.h"      /* 修复后的 cnt_t */
#include "legacy_cnt.h"    /* c04d9ca 原始实现 */

/*
 * 复现 c04d9ca 的事故并与修复实现对照。
 *
 * 同一台机器、同一次数（四线程各 20M），分别跑：
 *   legacy：四个 long 紧挨在同一条缓存行（原实现）
 *   fixed ：每个计数器独占一条缓存行（现实现）
 * 判据：
 *   - legacy 的四个计数器地址都在同一缓存行；
 *   - legacy 四线程耗时 / fixed 四线程耗时 >= 2.0（伪造共享开销显著）。
 *
 * 直接比较同一进程里的两套布局，避免把机器负载波动算到其中一边。
 * 退出码 0 表示“事故已复现且被抓住”，非零表示未复现（脚本判失败）。
 */

#define N 20000000L

static legacy_cnt_t L;
static cnt_t *Fp;
static int ncpu;

static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static void *legacy_worker(void *arg) {
    int which = (int)(long)arg;
    for (long i = 0; i < N; i++) legacy_cnt_inc(&L, which);
    return NULL;
}

static void *fixed_worker(void *arg) {
    int which = (int)(long)arg;
    for (long i = 0; i < N; i++) cnt_inc(Fp, which);
    return NULL;
}

static double run(int nt, int legacy) {
    pthread_t th[8];
    if (legacy) legacy_cnt_init(&L);
    else cnt_init(Fp);
    double t0 = now_ns();
    for (long i = 0; i < nt; i++)
        pthread_create(&th[i], NULL, legacy ? legacy_worker : fixed_worker, (void *)i);
    for (long i = 0; i < nt; i++) pthread_join(th[i], NULL);
    return (now_ns() - t0) / 1e6;
}

int main(void) {
    setbuf(stdout, NULL);
    ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 4) {
        printf("repro: 需要至少 4 个核心（当前 %d），跳过\n", ncpu);
        return 2;
    }
    Fp = cnt_new();
    if (!Fp) { printf("repro: 分配对齐计数器失败\n"); return 1; }

    /* 布局：legacy 四计数器同行；fixed 四计数器各占一行。 */
    const long *lp[4] = {&L.a, &L.b, &L.c, &L.d};
    int legacy_same = 1;
    for (int i = 1; i < 4; i++)
        if (((uintptr_t)lp[i] / CNT_CACHELINE) != ((uintptr_t)lp[0] / CNT_CACHELINE))
            legacy_same = 0;
    int fixed_same = 0;
    for (int i = 0; i < 4; i++)
        for (int k = i + 1; k < 4; k++)
            if (((uintptr_t)cnt_addr(Fp, i) / CNT_CACHELINE) ==
                ((uintptr_t)cnt_addr(Fp, k) / CNT_CACHELINE))
                fixed_same++;

    printf("repro: legacy 四计数器%s同一缓存行；fixed 同行对数 %d\n",
           legacy_same ? "都在" : "不在", fixed_same);

    /* 各跑三轮取最小；两次实现交替测量，抵消负载漂移。 */
    double l4 = 1e30, f4 = 1e30, l1 = 1e30, f1 = 1e30;
    for (int r = 0; r < 3; r++) {
        double a = run(1, 1); if (a < l1) l1 = a;
        double b = run(1, 0); if (b < f1) f1 = b;
        double c = run(4, 1); if (c < l4) l4 = c;
        double d = run(4, 0); if (d < f4) f4 = d;
    }

    printf("repro: 单线程 20M：legacy %.2f ms，fixed %.2f ms\n", l1, f1);
    printf("repro: 四线程各 20M：legacy %.2f ms，fixed %.2f ms，比值 %.2fx\n",
           l4, f4, l4 / f4);
    printf("repro: legacy 计数器 a=%ld b=%ld c=%ld d=%ld\n",
           legacy_cnt_get(&L, 0), legacy_cnt_get(&L, 1),
           legacy_cnt_get(&L, 2), legacy_cnt_get(&L, 3));
    int fixed_counts_ok = 1;
    for (int i = 0; i < 4; i++) if (cnt_get(Fp, i) != N) fixed_counts_ok = 0;
    printf("repro: fixed 计数器 %s\n", fixed_counts_ok ? "各自等于 20M" : "不正确");

    int caught = legacy_same && fixed_same == 0 && (l4 >= f4 * 2.0);
    printf("repro: %s\n", caught ? "事故复现成功（同行布局显著更慢）"
                                 : "未复现（机器/负载异常）");
    cnt_delete(Fp);
    return caught ? 0 : 1;
}
