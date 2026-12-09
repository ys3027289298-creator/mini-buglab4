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
 * falshare 验收：八项判据逐条打印，全部通过才返回 0。
 *
 *   1. 四线程的耗时不超过单线程的四倍（每线程同样的次数）
 *   2. 每个计数器的值与线程加的次相符
 *   3. 四个计数器地址不在同一缓存行上
 *   4. 单次加不超过五纳秒
 *   5. 四线程各加一千万次之后总数正确
 *   6. 线程数从 2 改到 64 每一档都满足前三条
 *   7. 计数器按缓存行对齐之后耗时降到三倍以内
 *   8. 同一缓存行上放多个计数器时耗时明显上升
 *
 * 第 1/4/7/8 项依赖机器状态。ASan/TSan 插桩本身就是几倍开销，
 * 纳秒级读数没有意义：插桩构建只校验计数与布局（第 2/3/5/6 项），
 * 时间项不判；`-O2` 无插桩构建（make bench）校验全部八项。
 */

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define UNDER_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define UNDER_SANITIZER 1
#endif
#endif
#ifndef UNDER_SANITIZER
#define UNDER_SANITIZER 0
#endif

#define MAXTH 64
#if UNDER_SANITIZER
#define BIG_N 1000000L             /* 插桩下缩小规模，只做正确性 */
#define BULK_N 500000L
#define TIER_TOTAL 200000L
#define REPEAT 1
#else
#define BIG_N 20000000L            /* 单线程 20M：题面 2s 量级 */
#define BULK_N 10000000L           /* 第 5 项：每线程 10M */
#define TIER_TOTAL 20000000L       /* 第 6 项：每档总次数固定，均分给 t 个线程 */
#define REPEAT 3                   /* 时间项取多轮最小值，压掉调度抖动 */
#endif
#define NS_PER_INC_LIMIT 5.0
#define X4_RATIO_LIMIT 4.0         /* 四线程 / 单线程 */
#define ALIGNED_RATIO_LIMIT 3.0    /* 对齐后 / 单线程（第 7 项） */

static cnt_t G;
static int g_fail;

static void check(int ok, const char *what) {
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

/* 只在插桩构建里被调用；-O2 构建里编译为空，统一写法避免重复 #if。 */
#if UNDER_SANITIZER
static void skip(const char *what) {
    printf("  [SKIP] %s（插桩构建不做时间判据）\n", what);
}
#else
#define skip(what) ((void)(what))
#endif

static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

typedef struct {
    int which;
    long n;
    int packed;
    double cpu_ns;
} job_t;

static void *worker(void *arg) {
    job_t *j = (job_t *)arg;
    struct timespec c0, c1;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
    if (j->packed) {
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

typedef struct {
    double wall_ms;   /* 墙钟 */
    double cpu_ms;    /* 各线程 CPU 时间之和 */
} meas_t;

/*
 * 跑 nthreads 个线程、每个 n 次。
 * packed=1 时改用同一缓存行布局的对照计数器（与 G 同址重叠，单独重置）。
 * 以“最后一次”运行的结果为准，调用方紧接着读计数。
 */
static meas_t run_once(int nthreads, long n, int packed) {
    pthread_t th[MAXTH];
    job_t jobs[MAXTH];
    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);

    if (nthreads > MAXTH) nthreads = MAXTH;
    if (packed) cnt_packed_init((cnt_packed_t *)(void *)&G);
    else cnt_init(&G);

    meas_t m = {0, 0};
    double t0 = now_ns();
    for (int i = 0; i < nthreads; i++) {
        jobs[i].which = i;
        jobs[i].n = n;
        jobs[i].packed = packed;
        jobs[i].cpu_ns = 0;
        /* 让各线程尽量落在不同核心；最终由调度器决定，不影响正确性。 */
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(i % ncpu, &set);
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setaffinity_np(&at, sizeof(set), &set);
        pthread_create(&th[i], &at, worker, &jobs[i]);
        pthread_attr_destroy(&at);
    }
    for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
    double t1 = now_ns();
    m.wall_ms = (t1 - t0) / 1e6;
    for (int i = 0; i < nthreads; i++) m.cpu_ms += jobs[i].cpu_ns / 1e6;
    return m;
}

static meas_t run_best(int nthreads, long n, int packed, int reps) {
    meas_t best = run_once(nthreads, n, packed);
    for (int r = 1; r < reps; r++) {
        meas_t m = run_once(nthreads, n, packed);
        if (m.wall_ms < best.wall_ms) best.wall_ms = m.wall_ms;
        if (m.cpu_ms < best.cpu_ms) best.cpu_ms = m.cpu_ms;
    }
    return best; /* 最后一次 run_once 已清好 G，调用方直接读值 */
}

int main(void) {
    setbuf(stdout, NULL);
    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    printf("falshare 验收开始（%d 核，%s构建）\n", ncpu,
           UNDER_SANITIZER ? "插桩" : "-O2 无插桩");

    /* ---- 布局：第 3 项 ---- */
    cnt_init(&G);
    const long *addr[MAXTH];
    for (int i = 0; i < MAXTH; i++) addr[i] = cnt_addr(&G, i);
    check(addr[0] != NULL && addr[MAXTH - 1] != NULL, "0..63 号计数器地址可取");
    int same_line = 0;
    for (int i = 0; i < MAXTH; i++)
        for (int k = i + 1; k < MAXTH; k++)
            if (((uintptr_t)addr[i] / CNT_CACHELINE) == ((uintptr_t)addr[k] / CNT_CACHELINE))
                same_line++;
    check(same_line == 0, "64 个计数器两两不落在同一缓存行");
    check(((uintptr_t)addr[0] % CNT_CACHELINE) == 0, "0 号计数器地址按缓存行对齐");
    int stride_ok = 1;
    for (int i = 1; i < MAXTH; i++)
        if ((uintptr_t)addr[i] - (uintptr_t)addr[i - 1] != CNT_CACHELINE) stride_ok = 0;
    check(stride_ok, "相邻计数器地址差恰为一条缓存行");

    /* 原实现只有 a/b/c/d 四个槽位，下标 4 及以上的写全落进 d；
     * 新实现 64 个独立槽位，下标 0..63 都是合法槽位，越界（>=64 或 <0）
     * 必须不修改任何计数器。 */
    for (int i = 0; i < 4; i++) cnt_inc(&G, i);
    cnt_inc(&G, MAXTH - 1);
    cnt_inc(&G, MAXTH);     /* 越界上沿 */
    cnt_inc(&G, -1);        /* 越界下沿 */
    int oob_ok = 1;
    for (int i = 0; i < 4; i++) if (cnt_get(&G, i) != 1) oob_ok = 0;
    if (cnt_get(&G, MAXTH - 1) != 1) oob_ok = 0;
    for (int i = 4; i < MAXTH - 1; i++) if (cnt_get(&G, i) != 0) oob_ok = 0;
    check(oob_ok, "越界下标不修改任何计数器，合法槽位互不影响");

    /* ---- 单线程基准（第 1、4 项基准） ---- */
    meas_t m1 = run_best(1, BIG_N, 0, REPEAT);
    /* ---- 四线程，每线程同样次数（第 1 项） ---- */
    meas_t m4 = run_best(4, BIG_N, 0, REPEAT);
    double per_ns_single = m1.wall_ms * 1e6 / (double)BIG_N;
    double per_ns_4 = m4.wall_ms * 1e6 / (double)BIG_N;

    printf("  单线程 1x%ld: %.2f ms（%.3f ns/次）\n", BIG_N, m1.wall_ms, per_ns_single);
    printf("  四线程 4x%ld: %.2f ms（每线程 %.3f ns/次），耗时比 %.2f\n",
           BIG_N, m4.wall_ms, per_ns_4, m4.wall_ms / m1.wall_ms);
#if UNDER_SANITIZER
    skip("四线程耗时不超过单线程的四倍");
    skip("单次加不超过 5 ns");
#else
    check(m4.wall_ms <= m1.wall_ms * X4_RATIO_LIMIT, "四线程耗时不超过单线程的四倍");
    check(per_ns_single <= NS_PER_INC_LIMIT, "单次加不超过 5 ns");
#endif

    /* ---- 第 2 项：每个计数器的值与线程加的次相符 ---- */
    int each_ok = 1;
    for (int i = 0; i < 4; i++) if (cnt_get(&G, i) != BIG_N) each_ok = 0;
    for (int i = 4; i < MAXTH; i++) if (cnt_get(&G, i) != 0) each_ok = 0;
    check(each_ok, "每个计数器的值分别等于该线程加的次，未用槽位保持为零");
    long got = 0;
    for (int i = 0; i < 4; i++) got += cnt_get(&G, i);
    printf("  四线程各加 %ld 次，四计数器之和 %ld\n", BIG_N, got);
    check(got == 4 * BIG_N, "四线程各加相同次数后总数正确（四计数器之和 = 4 倍单线程次数）");

    /* ---- 第 5 项：四线程各 10M 之后总数正确 ---- */
    (void)run_best(4, BULK_N, 0, REPEAT);
    long total10 = 0;
    for (int i = 0; i < 4; i++) total10 += cnt_get(&G, i);
    check(total10 == 4 * BULK_N, "四线程各加一千万次之后总数正确（= 4 x 10M）");

    /* ---- 第 6 项：线程数 2..64 每一档 ----
     * 每档总次数固定（TIER_TOTAL），均分给 t 个线程。
     * 时间判据看“各线程 CPU 时间之和”：伪共享时缓存行来回迁移，
     * CPU 时间随线程数暴涨；隔离后基本持平。用 CPU 时间而不是墙钟，
     * 是为了不把 64 线程跑在 16 核上的分时排队算到伪共享头上。 */
    int counts_layout_ok = 1;
#if !UNDER_SANITIZER
    int cpu_time_ok = 1;
#endif
    for (int t = 2; t <= MAXTH; t *= 2) {
        long per = TIER_TOTAL / t;
#if UNDER_SANITIZER
        per = TIER_TOTAL;
#endif
        meas_t m = run_best(t, per, 0, REPEAT);
        int counts_ok = 1;
        for (int i = 0; i < t; i++) if (cnt_get(&G, i) != per) counts_ok = 0;
        for (int i = t; i < MAXTH; i++) if (cnt_get(&G, i) != 0) counts_ok = 0;
        int layout_ok = 1;
        for (int i = 0; i < t; i++)
            for (int k = i + 1; k < t; k++)
                if (((uintptr_t)addr[i] / CNT_CACHELINE) == ((uintptr_t)addr[k] / CNT_CACHELINE))
                    layout_ok = 0;
#if UNDER_SANITIZER
        printf("  线程 %2d: 每线程 %ld 次，墙钟 %.2f ms，计数%s，布局%s\n", t, per,
               m.wall_ms, counts_ok ? "正确" : "错误", layout_ok ? "隔离" : "共享");
#else
        /* 理想 CPU 时间 = 本档总次数 × 单线程每次耗时 */
        double expect_ms = per_ns_single * (double)per * t / 1e6;
        double cpu_ratio = m.cpu_ms / expect_ms;
        int tier_time_ok = cpu_ratio <= X4_RATIO_LIMIT;
        if (!tier_time_ok) cpu_time_ok = 0;
        printf("  线程 %2d: 每线程 %ld 次，墙钟 %.2f ms，CPU 合计 %.2f ms（理想 %.2f，比 %.2f）%s，计数%s，布局%s\n",
               t, per, m.wall_ms, m.cpu_ms, expect_ms, cpu_ratio,
               tier_time_ok ? "OK" : "超限", counts_ok ? "正确" : "错误",
               layout_ok ? "隔离" : "共享");
#endif
        if (!(counts_ok && layout_ok)) counts_layout_ok = 0;
    }
#if UNDER_SANITIZER
    check(counts_layout_ok, "线程数 2..64 每一档：计数正确、布局隔离");
#else
    check(counts_layout_ok && cpu_time_ok,
          "线程数 2..64 每一档：计数正确、布局隔离、CPU 耗时不超过理想四倍");
#endif

    /* ---- 第 7、8 项：对齐布局 vs 同一缓存行布局 ---- */
    meas_t mp = run_best(4, BIG_N, 1, REPEAT);
    meas_t ma = run_best(4, BIG_N, 0, REPEAT);
    printf("  对齐布局   4x%ld: %.2f ms（第 1 项对照值 %.2f）\n", BIG_N, ma.wall_ms, m4.wall_ms);
    printf("  同一缓存行 4x%ld: %.2f ms，相对对齐布局 %.2fx\n", BIG_N, mp.wall_ms,
           mp.wall_ms / ma.wall_ms);
#if UNDER_SANITIZER
    skip("按缓存行对齐后耗时降到单线程三倍以内");
    skip("同一缓存行上放多个计数器时耗时明显上升");
#else
    check(ma.wall_ms <= m1.wall_ms * ALIGNED_RATIO_LIMIT,
          "按缓存行对齐后耗时降到单线程三倍以内");
    check(mp.wall_ms > ma.wall_ms * 1.5,
          "同一缓存行上放多个计数器时耗时明显上升（> 1.5x）");
#endif

    printf("%s\n", g_fail ? "RESULT: FAIL" : "RESULT: PASS");
    return g_fail ? 1 : 0;
}
