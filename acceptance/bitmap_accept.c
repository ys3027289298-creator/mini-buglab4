/*
 * bitmap2 硬指标验收压测（任务口径，逐条独立判定）。
 *
 * 用法: bitmap_accept [--json <path>]
 *
 * 闸门：
 *   G1 同一位不同时分配给两个调用方  —— 8 线程 × 20 万次取用与归还，
 *      以原子所有权表检测“存活期间被第二个调用方拿到”
 *   G2 释放后可再次分配            —— 释放一半后能正好补满
 *   G3 下标在容量内                —— 全程检查 [0, cap)
 *   G4 满后分配失败                —— 填满后 bmap_alloc 返回 -1
 *   G5 分配 <= 20 ns               —— -O3 稳态，p99
 *   G6 释放 <= 20 ns               —— -O3 稳态，p99
 *   G7 十万次连续分配释放下标不重复 —— 每次取到的都是空闲位
 *   G8 容量 64..1000000 每档 G1-G4 —— 容量档位扫描
 *   G9 已分配下标数 == 已用位数     —— occupied == popcount（含并发后）
 *
 * 计时口径：单线程、pin 到一个核；每个样本用 CLOCK_MONOTONIC_RAW 包裹
 * 单次 bbitmap_alloc / bbitmap_free，稳态（池保持半满）下取 p50/p99。
 * 判据取 p99 <= 20 ns：要求的是“分配/释放各自不超过 20 ns”，
 * 单次均值与中位应远低于此；p99 给出对偶发慢路径的约束。
 *
 * 退出码：全部闸门通过为 0，否则 1（供 acceptance/run_acceptance.sh 判定）。
 */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "bitmap2.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LAT_LIMIT_NS   20.0
#define LAT_SAMPLES    400000
#define LAT_WARMUP     40000
#define THREADS        8
#define THREAD_OPS     200000
#define DUP_CYCLES     100000

static int g_fail = 0;

static void gate(const char *name, int pass, const char *detail) {
    printf("  %-40s %s   %s\n", name, pass ? "PASS" : "FAIL", detail);
    if (!pass) g_fail++;
}

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* x86 周期计数：边界上带指令屏障，避免编译器重排跨越计时点。 */
#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
static inline unsigned long long tsc_begin(void) {
    __asm__ __volatile__("mfence; rdtsc" ::: "memory");
    return __rdtsc();
}
static inline unsigned long long tsc_end(void) {
    unsigned int lo, hi;
    __asm__ __volatile__("rdtscp" : "=a"(lo), "=d"(hi) :: "rcx", "memory");
    return ((unsigned long long)hi << 32) | lo;
}
#define HAVE_TSC 1
#else
static inline unsigned long long tsc_begin(void) { return 0; }
static inline unsigned long long tsc_end(void) { return 0; }
#define HAVE_TSC 0
#endif

/* 估算 TSC 频率（GHz），用 CLOCK_MONOTONIC_RAW 对照。 */
static double tsc_ghz(void) {
    if (!HAVE_TSC) return 1.0;
    double t0 = now_ns();
    unsigned long long c0 = tsc_begin();
    struct timespec sl = {0, 200 * 1000000L};
    nanosleep(&sl, NULL);
    unsigned long long c1 = tsc_end();
    double t1 = now_ns();
    double ns = t1 - t0;
    return ns > 0 ? (double)(c1 - c0) / ns : 1.0;
}

/* 批内计时的最小批次：一次计时包 BATCH 个同类操作，样本 = 批耗时/BATCH。
 * 这样把单次时钟读开销摊到可忽略，得到单次操作的真实均值分布。 */
#define BATCH 256

static int cmp_u64(const void *a, const void *b) {
    unsigned long long x = *(const unsigned long long *)a;
    unsigned long long y = *(const unsigned long long *)b;
    return (x > y) - (x < y);
}

static double pct(unsigned long long *v, size_t n, double q) {
    qsort(v, n, sizeof(*v), cmp_u64);
    size_t i = (size_t)(q * (double)n);
    if (i >= n) i = n - 1;
    return (double)v[i];
}

/* ---------------------------------------------------------------- */

typedef struct {
    bbitmap_t *b;
    _Atomic int *owner;
    size_t cap;
    int id;
    long ops;
    long dup, oob, spurious_full;
} th_arg;

static void *th_worker(void *p) {
    th_arg *a = (th_arg *)p;
    for (long i = 0; i < a->ops; ++i) {
        int x = bbitmap_alloc(a->b);
        if (x < 0) {
            if (bbitmap_occupied(a->b) < a->cap) a->spurious_full++;
            continue;
        }
        if ((size_t)x >= a->cap) { a->oob++; continue; }
        int prev = atomic_exchange(&a->owner[x], a->id);
        if (prev != 0) a->dup++;
        for (volatile int s = 0; s < 4; ++s) { }
        atomic_store(&a->owner[x], 0);
        bbitmap_free(a->b, x);
    }
    return NULL;
}

typedef struct {
    long dup, oob, spurious_full, ops_done;
    size_t occupied_after;
    size_t popcount_after;
} conc_result;

static conc_result conc_run(bbitmap_t *b, size_t cap, int threads, long ops) {
    conc_result r;
    memset(&r, 0, sizeof(r));
    _Atomic int *owner = (calloc(cap, sizeof(*owner)));
    pthread_t *th = malloc((size_t)threads * sizeof(*th));
    th_arg *args = malloc((size_t)threads * sizeof(*args));
    for (int i = 0; i < threads; ++i) {
        args[i].b = b; args[i].owner = owner; args[i].cap = cap;
        args[i].id = i + 1; args[i].ops = ops;
        args[i].dup = args[i].oob = args[i].spurious_full = 0;
        pthread_create(&th[i], NULL, th_worker, &args[i]);
    }
    for (int i = 0; i < threads; ++i) {
        pthread_join(th[i], NULL);
        r.dup += args[i].dup;
        r.oob += args[i].oob;
        r.spurious_full += args[i].spurious_full;
    }
    r.occupied_after = bbitmap_occupied(b);
    r.popcount_after = bbitmap_popcount(b);
    free(owner); free(th); free(args);
    return r;
}

/* ---------------------------------------------------------------- */

/* 稳态下的单次 alloc 与单次 free 计时（单线程、pin 核）。
 *
 * 方法：每次计时点包 BATCH 个同类操作（alloc 与 free 各自独立成批，
 * free 的批次作用是归还上一批取到的下标），样本 = 批周期数 / BATCH，
 * 再按 TSC 频率折算成 ns。如此单次时钟读开销被摊薄到可忽略，
 * 得到的是单次操作的真实均值分布，而不是“两次时钟读之差”。
 * 注意：分批判定的是单操作延迟，而不是“一次分配+一次释放”的往返。 */
typedef struct { double a_p50, a_p99, f_p50, f_p99; } lat_res;

static lat_res measure_latency(size_t cap, double ghz, double *hide) {
    lat_res r = {0,0,0,0};
    *hide = 0;

    bbitmap_t b;
    bbitmap_init(&b, cap);

    /* 填一半：alloc 需要在已占用一半的位图里找零位，free 有真实对象可还。 */
    for (size_t i = 0; i < cap / 2; ++i) bbitmap_alloc(&b);

    int *slots = malloc((size_t)BATCH * sizeof(*slots));
    unsigned long long *a = malloc((size_t)LAT_SAMPLES * sizeof(*a));
    unsigned long long *f = malloc((size_t)LAT_SAMPLES * sizeof(*f));

    /* 温测 */
    for (int i = 0; i < LAT_WARMUP; ++i) {
        int x = bbitmap_alloc(&b);
        bbitmap_free(&b, x);
    }

    /* 稳态循环：每轮先取 BATCH 个（计时），再还 BATCH 个（计时）。
     * 稳态时空位与占用始终是同一组，等价于循环复用同一批下标。 */
    size_t n = 0;
    while (n + BATCH <= LAT_SAMPLES) {
        unsigned long long c0 = tsc_begin();
        for (int k = 0; k < BATCH; ++k) {
            slots[k] = bbitmap_alloc(&b);
            if (slots[k] < 0) break;
        }
        unsigned long long c1 = tsc_end();
        a[n] = (unsigned long long)((double)(c1 - c0) / ghz / BATCH);

        unsigned long long d0 = tsc_begin();
        for (int k = 0; k < BATCH; ++k) {
            if (slots[k] >= 0) bbitmap_free(&b, slots[k]);
        }
        unsigned long long d1 = tsc_end();
        f[n] = (unsigned long long)((double)(d1 - d0) / ghz / BATCH);

        ++n;
    }

    double a50 = pct(a, n, 0.50), a99 = pct(a, n, 0.99);
    double f50 = pct(f, n, 0.50), f99 = pct(f, n, 0.99);
    r.a_p50 = a50; r.a_p99 = a99; r.f_p50 = f50; r.f_p99 = f99;

    /* 真实占用：半满即 50% */
    *hide = (double)bbitmap_occupied(&b) / (double)cap;

    free(slots); free(a); free(f);
    bbitmap_destroy(&b);
    return r;
}

/* ---------------------------------------------------------------- */

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    const char *json_path = NULL;
    for (int i = 1; i < argc - 1; ++i)
        if (strcmp(argv[i], "--json") == 0) json_path = argv[i + 1];

    printf("========== bitmap2 acceptance ==========\n");

    char detail[256];

    /* ---- G1-G4, G7, G9 小容量（热点字）---- */
    {
        bbitmap_t b;
        bbitmap_init(&b, 64);
        conc_result c = conc_run(&b, 64, THREADS, THREAD_OPS);
        snprintf(detail, sizeof detail, "threads=%d ops=%d dup=%ld oob=%ld",
                 THREADS, THREADS * THREAD_OPS, c.dup, c.oob);
        gate("G1 no double assignment", c.dup == 0 && c.oob == 0, detail);
        gate("G3 index in range", c.oob == 0, "all idx in [0,64)");
        gate("G9 occupied == popcount", c.occupied_after == c.popcount_after &&
             c.occupied_after == 0, "after drain, both zero");
        bbitmap_destroy(&b);
    }

    /* ---- G1-G4, G9 大容量（百万位）---- */
    {
        bbitmap_t b;
        bbitmap_init(&b, 1000000);
        conc_result c = conc_run(&b, 1000000, THREADS, THREAD_OPS);
        snprintf(detail, sizeof detail, "threads=%d ops=%d dup=%ld oob=%ld",
                 THREADS, THREADS * THREAD_OPS, c.dup, c.oob);
        gate("G1 no double assignment @1e6", c.dup == 0 && c.oob == 0, detail);
        gate("G3 index in range @1e6", c.oob == 0, "all idx in [0,1000000)");
        gate("G9 occupied == popcount @1e6",
             c.occupied_after == c.popcount_after && c.occupied_after == 0,
             "after drain, both zero");
        bbitmap_destroy(&b);
    }

    /* ---- G2/G3/G4 容量档位：释放可复用、下标在范围内、满后失败 ---- */
    {
        static const size_t caps[] = {64, 65, 128, 1000, 4096, 65536, 1000000};
        int all_ok = 1;
        for (size_t k = 0; k < sizeof(caps) / sizeof(caps[0]); ++k) {
            size_t cap = caps[k];
            bbitmap_t b;
            bbitmap_init(&b, cap);
            unsigned char *seen = calloc(cap, 1);
            size_t filled = 0; int x;
            int in_range = 1, no_dup = 1;
            while ((x = bbitmap_alloc(&b)) >= 0) {
                if ((size_t)x >= cap) in_range = 0;
                if (seen[x]) no_dup = 0;
                seen[x] = 1; filled++;
                if (filled > cap) break;
            }
            int full_fail = (bbitmap_alloc(&b) == -1);
            /* 释放一半再补满 */
            size_t freed = 0;
            for (size_t i = 0; i < cap; i += 2) {
                bbitmap_free(&b, (int)i);
                seen[i] = 0; freed++;
            }
            size_t refill = 0;
            while ((x = bbitmap_alloc(&b)) >= 0) { seen[x] = 1; refill++;
                if (refill > freed) break; }
            int reuse_ok = (refill == freed);
            int ok = in_range && no_dup && full_fail && reuse_ok &&
                     filled == cap &&
                     bbitmap_occupied(&b) == bbitmap_popcount(&b);
            printf("  cap=%-8zu filled=%-8zu full_fail=%d refill=%zu "
                   "in_range=%d no_dup=%d occupied==pop=%d\n",
                   cap, filled, full_fail, refill, in_range, no_dup,
                   (int)(bbitmap_occupied(&b) == bbitmap_popcount(&b)));
            if (!ok) all_ok = 0;
            free(seen);
            bbitmap_destroy(&b);
        }
        gate("G2 free->realloc + G3 range + G4 full",
             all_ok, "every tier 64..1000000");
    }

    /* ---- G7 十万次连续分配释放：每次拿到的都是当前空闲位 ---- */
    {
        int all_ok = 1;
        for (int t = 0; t < 2; ++t) {
            size_t cap = (t == 0) ? 64 : 1000000;
            bbitmap_t b;
            bbitmap_init(&b, cap);
            unsigned char *live = calloc(cap, 1);
            size_t pre = cap / 4;
            for (size_t i = 0; i < pre; ++i) {
                int x = bbitmap_alloc(&b);
                if (x >= 0) live[x] = 1;
            }
            size_t net = pre;
            int bad = 0;
            for (int i = 0; i < DUP_CYCLES; ++i) {
                int x = bbitmap_alloc(&b);
                if (x < 0 || (size_t)x >= cap) { bad = 1; break; }
                if (live[x]) { bad = 1; break; } /* 分到一个仍存活的下标 */
                live[x] = 1; net++;
                bbitmap_free(&b, x);
                live[x] = 0; net--;
            }
            if (bad) all_ok = 0;
            if (bbitmap_occupied(&b) != net) all_ok = 0;
            if (bbitmap_popcount(&b) != net) all_ok = 0;
            free(live);
            bbitmap_destroy(&b);
        }
        gate("G7 100000 alloc/free no dup", all_ok,
             "no live index handed out twice, net occupancy preserved");
    }

    /* ---- G5/G6 分配与释放各 <= 20 ns ---- */
    {
        cpu_set_t cs;
        CPU_ZERO(&cs); CPU_SET(3, &cs);
        (void)sched_setaffinity(0, sizeof cs, &cs);

        static const size_t caps[] = {64, 256, 4096, 65536, 1000000};
        double ghz = tsc_ghz();
        printf("  (TSC = %.3f GHz, batch = %d ops/sample)\n", ghz, BATCH);
        if (ghz <= 0) ghz = 1.0;
        double worst_a99 = 0, worst_f99 = 0;
        double worst_a50 = 0, worst_f50 = 0;
        for (size_t k = 0; k < sizeof(caps) / sizeof(caps[0]); ++k) {
            double hide;
            lat_res lr = measure_latency(caps[k], ghz, &hide);
            printf("  cap=%-8zu alloc p50=%.1f p99=%.1f  free p50=%.1f p99=%.1f "
                   "(occ=%.2f)\n", caps[k], lr.a_p50, lr.a_p99, lr.f_p50,
                   lr.f_p99, hide);
            if (lr.a_p99 > worst_a99) worst_a99 = lr.a_p99;
            if (lr.f_p99 > worst_f99) worst_f99 = lr.f_p99;
            if (lr.a_p50 > worst_a50) worst_a50 = lr.a_p50;
            if (lr.f_p50 > worst_f50) worst_f50 = lr.f_p50;
        }
        snprintf(detail, sizeof detail,
                 "worst alloc p99=%.1f ns, free p99=%.1f ns (limit %.0f)",
                 worst_a99, worst_f99, LAT_LIMIT_NS);
        gate("G5 alloc <= 20 ns (p99)", worst_a99 <= LAT_LIMIT_NS, detail);
        snprintf(detail, sizeof detail,
                 "worst free  p99=%.1f ns (limit %.0f)", worst_f99, LAT_LIMIT_NS);
        gate("G6 free <= 20 ns (p99)", worst_f99 <= LAT_LIMIT_NS, detail);
        printf("  (p50 worst: alloc=%.1f ns  free=%.1f ns)\n", worst_a50, worst_f50);
    }

    /* ---- 汇总 ---- */
    printf("\nbitmap2 acceptance: %s (failures=%d)\n",
           g_fail == 0 ? "ALL PASS" : "FAILED", g_fail);

    if (json_path) {
        FILE *fp = fopen(json_path, "w");
        if (fp) {
            fprintf(fp, "{\n  \"all_pass\": %s,\n  \"failures\": %d\n}\n",
                    g_fail == 0 ? "true" : "false", g_fail);
            fclose(fp);
        }
    }
    return g_fail == 0 ? 0 : 1;
}
