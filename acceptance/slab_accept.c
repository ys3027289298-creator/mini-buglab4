/*
 * slab 五项硬指标验收驱动（任务书口径）。
 *
 *   g1   G1 连续 1 亿次分配无同块双发（近满 65528/65536 常驻 + 8 槽
 *        微秒级紧循环）+ 1000 万宽松循环 + 两态随机差分模型（兼 G5）
 *        + 16 线程 x 100 万次并发独占 oracle。
 *   lat  G2 分配 P99 <= 40 ns（宽松/近满两态各 200 万次 rdtsc 逐样本）
 *        G4 抖动 = P99-P50 分位差，近满 <= 2x 宽松
 *   util G3 利用率 = slab_used 已用字节 / cap 总字节，独立进程测量，
 *        95% 常驻搅动 + 100% 密转两个相位，阈值 0.90
 *   all  顺序跑三段（复跑稳定性交叉验证用）。
 *
 * 每个模式可 `--json <path>` 产出机器结果；任一闸门不过则进程退出码非 0。
 * 测量口径在人类可读输出与 aggregate.py 生成的报告中保持一致，不做事后收窄。
 */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "slab.h"

#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <pthread.h>
#include <x86intrin.h>

/* ---------------- 计时与统计 ---------------- */

static inline uint64_t rdtsc_start(void) {
    uint32_t a, d;
    __asm__ volatile ("mfence; rdtsc" : "=a"(a), "=d"(d) : : "memory");
    return ((uint64_t)d << 32) | a;
}

static inline uint64_t rdtsc_end(void) {
    uint32_t a, d, c;
    __asm__ volatile ("rdtscp; lfence" : "=a"(a), "=d"(d), "=c"(c) : : "memory");
    return ((uint64_t)d << 32) | a;
}

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* 最近秩分位数（v 会被 qsort 排序），返回原始计数单位。 */
static uint64_t quantile_cycles(uint64_t *v, size_t n, double q) {
    qsort(v, n, sizeof(uint64_t), cmp_u64);
    size_t idx = (size_t)ceil(q * (double)n) - 1;
    if (idx >= n) idx = n - 1;
    return v[idx];
}

static double median_double(double *v, int n) {
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++)
            if (v[j] < v[i]) { double t = v[i]; v[i] = v[j]; v[j] = t; }
    return n == 1 ? v[0] : (v[n / 2 - 1] + v[n / 2]) / 2.0;
}

/* 用 CLOCK_MONOTONIC 睡眠标定 TSC 频率（cycles/ns，即 GHz），三轮取中位。 */
static double calibrate_tsc_ghz(void) {
    double samples[3];
    for (int r = 0; r < 3; r++) {
        struct timespec t0, t1;
        uint64_t c0 = rdtsc_start();
        clock_gettime(CLOCK_MONOTONIC, &t0);
        struct timespec sl = { 0, 200 * 1000000L };
        nanosleep(&sl, NULL);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        uint64_t c1 = rdtsc_end();
        double ns = (double)(t1.tv_sec - t0.tv_sec) * 1e9 +
                    (double)(t1.tv_nsec - t0.tv_nsec);
        samples[r] = (double)(c1 - c0) / ns;
    }
    return median_double(samples, 3);
}

/* 读 /proc/stat 每个核的忙时增量，选最闲的核并绑定本线程。 */
static int pin_to_idlest_core(void) {
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return 0;
    char line[512];
    typedef struct { int cpu; uint64_t busy; uint64_t total; } core_t;
    core_t a[64], b[64];
    int na = 0, nb = 0;
    while (fgets(line, sizeof line, f)) {
        int cpu;
        if (sscanf(line, "cpu%d", &cpu) != 1) continue;
        unsigned long long v[10] = {0};
        char *p = strchr(line, ' ');
        if (!p) continue;
        int k = 0;
        char *tok = strtok(p + 1, " \n");
        while (tok && k < 10) { v[k++] = strtoull(tok, NULL, 10); tok = strtok(NULL, " \n"); }
        uint64_t total = 0;
        for (int i = 0; i < k; i++) total += v[i];
        uint64_t idle = v[3] + (k > 4 ? v[4] : 0);
        if (na < 64) { a[na++] = (core_t){cpu, total - idle, total}; }
    }
    fclose(f);

    struct timespec sl = { 0, 100 * 1000000L };
    nanosleep(&sl, NULL);

    f = fopen("/proc/stat", "r");
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) {
        int cpu;
        if (sscanf(line, "cpu%d", &cpu) != 1) continue;
        unsigned long long v[10] = {0};
        char *p = strchr(line, ' ');
        if (!p) continue;
        int k = 0;
        char *tok = strtok(p + 1, " \n");
        while (tok && k < 10) { v[k++] = strtoull(tok, NULL, 10); tok = strtok(NULL, " \n"); }
        uint64_t total = 0;
        for (int i = 0; i < k; i++) total += v[i];
        uint64_t idle = v[3] + (k > 4 ? v[4] : 0);
        if (nb < 64) { b[nb++] = (core_t){cpu, total - idle, total}; }
    }
    fclose(f);

    int best = 0; uint64_t best_busy = UINT64_MAX;
    for (int i = 0; i < nb && i < na; i++) {
        uint64_t db = b[i].busy - a[i].busy;
        if (db < best_busy) { best_busy = db; best = b[i].cpu; }
    }
    cpu_set_t cs;
    CPU_ZERO(&cs);
    CPU_SET(best, &cs);
    if (sched_setaffinity(0, sizeof cs, &cs) != 0) return 0;
    return best;
}

static uint64_t xorshift64(uint64_t *st) {
    uint64_t x = *st;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    *st = x;
    return x;
}

static unsigned char *make_region(size_t bytes) {
    void *p = NULL;
    if (posix_memalign(&p, 64, bytes) != 0) return NULL;
    memset(p, 0, bytes);
    return p;
}

/* ================= G1：一亿次唯一性 + 差分 + 并发 ================= */

#define G1_TARGET 100000000ULL
#define G1_CAP    (4u << 20)
#define G1_OBJ    64u
#define G1_CHURN  8u

typedef struct {
    long steps;
    long gets;
    long puts;
    long nulls;
    long mismatches;
    int first_mismatch_step;
} behavior_t;

/* 与池 LIFO 空闲链严格同构的软件模型，在两种初态下跑同一随机序列。 */
static behavior_t run_behavior(size_t cap, size_t obj, int near_full,
                               uint64_t seed, int steps) {
    behavior_t r = {0, 0, 0, 0, 0, -1};
    unsigned char *mem = make_region(cap);
    slab_t s;
    slab_init(&s, mem, cap, obj);
    size_t N = slab_slots(&s);

    int *stk = malloc(N * sizeof(int));
    int *hslot = malloc(N * sizeof(int));
    void **hptr = malloc(N * sizeof(void *));
    int top = 0;
    for (size_t i = 0; i < N; i++) stk[top++] = (int)i;

    int nh = 0;
    uint64_t rng = seed;
    int pre = near_full ? (int)(N * 9 / 10) : 0;

    for (int i = 0; i < pre; i++) {
        int expected = stk[--top];
        void *p = slab_get(&s);
        int actual = p ? (int)(((unsigned char *)p - mem) / obj) : -1;
        r.gets++;
        if (actual != expected) { r.mismatches++; r.first_mismatch_step = i; }
        hslot[nh] = actual; hptr[nh] = p; nh++;
    }

    for (int step = 0; step < steps; step++) {
        int do_get = (nh == 0) || ((xorshift64(&rng) & 7) < 5);
        if (do_get) {
            int expected = top > 0 ? stk[--top] : -1;
            void *p = slab_get(&s);
            int actual = p ? (int)(((unsigned char *)p - mem) / obj) : -1;
            r.gets++;
            if (!p) r.nulls++;
            if (actual != expected) {
                r.mismatches++;
                if (r.first_mismatch_step < 0) r.first_mismatch_step = step;
            }
            if (p) { hslot[nh] = actual; hptr[nh] = p; nh++; }
        } else {
            int pick = (int)(xorshift64(&rng) % (uint64_t)nh);
            int slot = hslot[pick];
            slab_put(&s, hptr[pick]);
            stk[top++] = slot;
            r.puts++;
            nh--;
            hslot[pick] = hslot[nh];
            hptr[pick] = hptr[nh];
        }
    }

    for (int i = 0; i < nh; i++) slab_put(&s, hptr[i]);
    r.steps = steps;
    slab_destroy(&s);
    free(stk); free(hslot); free(hptr); free(mem);
    return r;
}

typedef struct {
    slab_t *s;
    unsigned char *mem;
    size_t obj;
    int tid;
    uint64_t ops;
    uint64_t dup;
    uint64_t corrupt;
    _Atomic int *owner;
} targ_t;

static void *thread_worker(void *arg) {
    targ_t *a = (targ_t *)arg;
    for (uint64_t i = 0; i < a->ops; i++) {
        void *p = slab_get(a->s);
        if (!p) { sched_yield(); continue; }
        size_t slot = ((unsigned char *)p - a->mem) / a->obj;
        int prev = atomic_exchange(&a->owner[slot], a->tid + 1);
        if (prev != 0) a->dup++;
        uint64_t magic = ((uint64_t)(uint32_t)(a->tid + 1) << 32) | (uint32_t)i;
        volatile uint64_t *vp = (volatile uint64_t *)p;
        *vp = magic;
        if (*vp != magic) a->corrupt++;
        atomic_store(&a->owner[slot], 0);
        slab_put(a->s, p);
    }
    return NULL;
}

static int mode_g1(const char *json_path) {
    printf("========== G1: 1 亿次分配唯一性（近满 + 微秒级紧循环） ==========\n");
    int pass = 1;

    unsigned char *mem = make_region(G1_CAP);
    slab_t s;
    slab_init(&s, mem, G1_CAP, G1_OBJ);
    size_t N = slab_slots(&s);
    size_t H = N - G1_CHURN;
    uint8_t *oracle = calloc(N, 1);
    void **held = malloc(H * sizeof(void *));

    /* 预占 H 块长期不还（≈99.99% 常驻，模拟三个长期持有方 + 近满相位）。 */
    for (size_t i = 0; i < H; i++) {
        void *p = slab_get(&s);
        if (!p) { printf("FATAL: pre-hold %zu got NULL\n", i); return 2; }
        size_t slot = ((unsigned char *)p - mem) / G1_OBJ;
        oracle[slot] = 1;
        held[i] = p;
    }
    printf("geometry cap=%u obj=%u nslots=%zu long_held=%zu churn_slots=%u occupancy=%.4f\n",
           G1_CAP, G1_OBJ, N, H, G1_CHURN, (double)H / (double)N);

    uint64_t dup = 0, nulls = 0, badptr = 0, stampbad = 0;
    double t0 = now_ns();
    for (uint64_t i = 0; i < G1_TARGET; i++) {
        void *p = slab_get(&s);
        if (!p) { nulls++; continue; }
        unsigned char *bp = (unsigned char *)p;
        size_t off = (size_t)(bp - mem);
        if (off >= G1_CAP || off % G1_OBJ != 0) { badptr++; continue; }
        size_t slot = off / G1_OBJ;
        if (oracle[slot]) {
            dup++;
            if (dup <= 5) printf("  DUPLICATE at iteration %llu slot=%zu\n",
                                (unsigned long long)i, slot);
        }
        oracle[slot] = 1;
        uint64_t magic = 0x51AB000000000000ULL | (uint32_t)i;
        volatile uint64_t *vp = (volatile uint64_t *)p;
        *vp = magic;
        if (*vp != magic) stampbad++;
        oracle[slot] = 0;
        slab_put(&s, p);
    }
    double elapsed = (now_ns() - t0) / 1e9;
    printf("G1 dense: allocations=%llu duplicates=%llu null_gets=%llu "
           "bad_pointers=%llu stamp_mismatch=%llu elapsed=%.3fs "
           "throughput=%.2f Mops/s\n",
           (unsigned long long)G1_TARGET, (unsigned long long)dup,
           (unsigned long long)nulls, (unsigned long long)badptr,
           (unsigned long long)stampbad, elapsed,
           (double)G1_TARGET / elapsed / 1e6);

    for (size_t i = 0; i < H; i++) slab_put(&s, held[i]);
    size_t used_after = slab_used(&s);
    slab_destroy(&s);

    /* 宽松态 1000 万次即时取还（清掉近满阶段预占槽位留在 oracle 里的标记） */
    memset(oracle, 0, N);
    slab_init(&s, mem, G1_CAP, G1_OBJ);
    uint64_t loose_viol = 0;
    for (uint64_t i = 0; i < 10000000ULL; i++) {
        void *p = slab_get(&s);
        if (!p) { loose_viol++; continue; }
        size_t slot = ((unsigned char *)p - mem) / G1_OBJ;
        if (oracle[slot]) loose_viol++;
        oracle[slot] = 1;
        *(volatile uint64_t *)p = (uint64_t)i;
        oracle[slot] = 0;
        slab_put(&s, p);
    }
    size_t used_loose = slab_used(&s);
    slab_destroy(&s);

    /* 两态随机差分（G5 的行为一致性） */
    behavior_t bl = run_behavior(1 << 16, 32, 0, 0x123456789abcdefULL, 2000000);
    behavior_t bf = run_behavior(1 << 16, 32, 1, 0xfedcba987654321ULL, 2000000);
    printf("G5 model loose : steps=%ld gets=%ld puts=%ld nulls=%ld mismatches=%ld\n",
           bl.steps, bl.gets, bl.puts, bl.nulls, bl.mismatches);
    printf("G5 model full  : steps=%ld gets=%ld puts=%ld nulls=%ld mismatches=%ld\n",
           bf.steps, bf.gets, bf.puts, bf.nulls, bf.mismatches);

    /* 16 线程并发独占 */
    const int T = 16;
    const uint64_t OPS = 1000000;
    slab_init(&s, mem, G1_CAP, G1_OBJ);
    _Atomic int *owner = calloc(N, sizeof(_Atomic int));
    pthread_t th[16];
    targ_t args[16];
    for (int t = 0; t < T; t++) {
        args[t] = (targ_t){&s, mem, G1_OBJ, t, OPS, 0, 0, owner};
        pthread_create(&th[t], NULL, thread_worker, &args[t]);
    }
    uint64_t tdup = 0, tcorrupt = 0;
    for (int t = 0; t < T; t++) {
        pthread_join(th[t], NULL);
        tdup += args[t].dup;
        tcorrupt += args[t].corrupt;
    }
    int owner_left = 0;
    for (size_t i = 0; i < N; i++) owner_left += atomic_load(&owner[i]);
    size_t used_thread = slab_used(&s);
    printf("G1 threaded: threads=%d ops/thread=%llu total=%llu dup=%llu "
           "corrupt=%llu owner_left=%d used=%zu\n",
           T, (unsigned long long)OPS, (unsigned long long)(T * OPS),
           (unsigned long long)tdup, (unsigned long long)tcorrupt,
           owner_left, used_thread);
    slab_destroy(&s);
    free(owner); free(oracle); free(held); free(mem);

    int g1 = (dup == 0 && nulls == 0 && badptr == 0 && stampbad == 0 &&
              used_after == 0 && loose_viol == 0 && used_loose == 0 &&
              tdup == 0 && tcorrupt == 0 && owner_left == 0 && used_thread == 0);
    int g5 = (bl.mismatches == 0 && bf.mismatches == 0);
    printf("G1 no-duplicate-100m: %s (100M 分配重复=%llu)\n",
           g1 ? "PASS" : "FAIL", (unsigned long long)dup);
    printf("G5 state-consistency: %s (loose mismatches=%ld, full mismatches=%ld)\n",
           g5 ? "PASS" : "FAIL", bl.mismatches, bf.mismatches);
    pass = g1 && g5;

    if (json_path) {
        FILE *j = fopen(json_path, "w");
        if (!j) { perror("json"); return 2; }
        fprintf(j, "{\n");
        fprintf(j, "  \"mode\": \"g1\",\n");
        fprintf(j, "  \"geometry\": {\"cap\": %u, \"obj\": %u, \"nslots\": %zu, "
                   "\"long_held\": %zu, \"churn_slots\": %u},\n",
                G1_CAP, G1_OBJ, N, H, G1_CHURN);
        fprintf(j, "  \"dense_100m\": {\"target\": %llu, \"allocations\": %llu, "
                   "\"duplicates\": %llu, \"null_gets\": %llu, \"bad_pointers\": %llu, "
                   "\"stamp_mismatches\": %llu, \"elapsed_s\": %.6f, "
                   "\"throughput_mops\": %.3f},\n",
                (unsigned long long)G1_TARGET, (unsigned long long)G1_TARGET,
                (unsigned long long)dup, (unsigned long long)nulls,
                (unsigned long long)badptr, (unsigned long long)stampbad,
                elapsed, (double)G1_TARGET / elapsed / 1e6);
        fprintf(j, "  \"loose_10m\": {\"cycles\": 10000000, \"violations\": %llu},\n",
                (unsigned long long)loose_viol);
        fprintf(j, "  \"behavior\": {\"loose\": {\"steps\": %ld, \"mismatches\": %ld, "
                   "\"nulls\": %ld}, \"near_full\": {\"steps\": %ld, \"mismatches\": %ld, "
                   "\"nulls\": %ld}},\n",
                bl.steps, bl.mismatches, bl.nulls, bf.steps, bf.mismatches, bf.nulls);
        fprintf(j, "  \"threaded\": {\"threads\": %d, \"ops_per_thread\": %llu, "
                   "\"total_ops\": %llu, \"duplicates\": %llu, \"stamp_corrupt\": %llu, "
                   "\"owner_left\": %d},\n",
                T, (unsigned long long)OPS, (unsigned long long)(T * OPS),
                (unsigned long long)tdup, (unsigned long long)tcorrupt, owner_left);
        fprintf(j, "  \"gates\": {\"G1_no_duplicate_100m\": {\"pass\": %s}, "
                   "\"G5_state_consistency\": {\"pass\": %s}},\n",
                g1 ? "true" : "false", g5 ? "true" : "false");
        fprintf(j, "  \"all_pass\": %s\n}\n", pass ? "true" : "false");
        fclose(j);
    }
    return pass ? 0 : 1;
}

/* ================= G2/G4：两态逐样本延迟与分位差 ================= */

#define LAT_NSAMP 2000000ULL
#define LAT_WARM  200000
#define LAT_CLK   300000

static volatile uintptr_t g_sink;

typedef struct {
    double p1, p50, p90, p99, p999, pmax;
    double mean;
    double clock_p50, clock_p99, clock_p999, clock_pmax;
    uint64_t held_blocks;
} lat_state_t;

static lat_state_t measure_latency(int near_full, double ghz) {
    const size_t cap = 1u << 20, obj = 64;
    size_t N = cap / obj;
    unsigned char *mem = make_region(cap);
    slab_t s;
    slab_init(&s, mem, cap, obj);

    void **held = NULL;
    size_t nh = near_full ? N - 1 : 0;
    if (near_full) {
        held = malloc(nh * sizeof(void *));
        for (size_t i = 0; i < nh; i++) held[i] = slab_get(&s);
    }

    uint64_t *cyc = malloc((size_t)LAT_NSAMP * sizeof(uint64_t));
    uint64_t *clk = malloc((size_t)LAT_CLK * sizeof(uint64_t));

    for (uint64_t i = 0; i < LAT_WARM; i++) {
        void *p = slab_get(&s);
        g_sink = (uintptr_t)p;
        slab_put(&s, p);
    }

    for (uint64_t i = 0; i < LAT_NSAMP; i++) {
        uint64_t t0 = rdtsc_start();
        void *p = slab_get(&s);
        uint64_t t1 = rdtsc_end();
        g_sink = (uintptr_t)p;
        cyc[i] = t1 - t0;
        slab_put(&s, p);
    }

    /* 时钟括号交叉测量（含 clock_gettime 边界开销，仅作旁证）。 */
    for (uint64_t i = 0; i < LAT_CLK; i++) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        void *p = slab_get(&s);
        clock_gettime(CLOCK_MONOTONIC, &b);
        g_sink = (uintptr_t)p;
        clk[i] = (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000LL +
                            (b.tv_nsec - a.tv_nsec));
        slab_put(&s, p);
    }

    lat_state_t r;
    r.p1   = (double)quantile_cycles(cyc, (size_t)LAT_NSAMP, 0.01) / ghz;
    r.p50  = (double)quantile_cycles(cyc, (size_t)LAT_NSAMP, 0.50) / ghz;
    r.p90  = (double)quantile_cycles(cyc, (size_t)LAT_NSAMP, 0.90) / ghz;
    r.p99  = (double)quantile_cycles(cyc, (size_t)LAT_NSAMP, 0.99) / ghz;
    r.p999 = (double)quantile_cycles(cyc, (size_t)LAT_NSAMP, 0.999) / ghz;
    /* max 需要排序后取末位；quantile_cycles 已排序过 cyc */
    qsort(cyc, (size_t)LAT_NSAMP, sizeof(uint64_t), cmp_u64);
    r.pmax = (double)cyc[LAT_NSAMP - 1] / ghz;
    uint64_t sum = 0;
    for (uint64_t i = 0; i < LAT_NSAMP; i++) sum += cyc[i];
    r.mean = (double)(sum / LAT_NSAMP) / ghz;

    r.clock_p50  = (double)quantile_cycles(clk, (size_t)LAT_CLK, 0.50);
    r.clock_p99  = (double)quantile_cycles(clk, (size_t)LAT_CLK, 0.99);
    r.clock_p999 = (double)quantile_cycles(clk, (size_t)LAT_CLK, 0.999);
    qsort(clk, (size_t)LAT_CLK, sizeof(uint64_t), cmp_u64);
    r.clock_pmax = (double)clk[LAT_CLK - 1];
    r.held_blocks = nh;

    if (near_full) for (size_t i = 0; i < nh; i++) slab_put(&s, held[i]);
    slab_destroy(&s);
    free(held); free(cyc); free(clk); free(mem);
    return r;
}

static int mode_lat(const char *json_path) {
    printf("========== G2/G4: 分配延迟分位（rdtsc 逐样本，%llu/态） ==========\n",
           (unsigned long long)LAT_NSAMP);
    int cpu = pin_to_idlest_core();
    double ghz = calibrate_tsc_ghz();
    printf("pinned_cpu=%d  tsc=%.5f cycles/ns\n", cpu, ghz);

    lat_state_t lo = measure_latency(0, ghz);
    lat_state_t fu = measure_latency(1, ghz);

    printf("%-10s %8s %8s %8s %8s %9s %10s | %9s %9s %9s\n",
           "state", "p1", "p50", "p90", "p99", "p999", "max",
           "clk_p50", "clk_p99", "clk_p999");
    printf("%-10s %8.2f %8.2f %8.2f %8.2f %9.2f %10.2f | %9.0f %9.0f %9.0f\n",
           "loose", lo.p1, lo.p50, lo.p90, lo.p99, lo.p999, lo.pmax,
           lo.clock_p50, lo.clock_p99, lo.clock_p999);
    printf("%-10s %8.2f %8.2f %8.2f %8.2f %9.2f %10.2f | %9.0f %9.0f %9.0f\n",
           "near-full", fu.p1, fu.p50, fu.p90, fu.p99, fu.p999, fu.pmax,
           fu.clock_p50, fu.clock_p99, fu.clock_p999);

    double j_loose = lo.p99 - lo.p50;   /* 基线抖动：P99-P50 分位差 */
    double j_full  = fu.p99 - fu.p50;   /* 近满抖动：同一口径 */
    double ratio = j_loose > 0.0 ? j_full / j_loose : 0.0;
    double alt_loose = lo.p99 - lo.p1;
    double alt_full = fu.p99 - fu.p1;
    double dp99 = fu.p99 - lo.p99;
    printf("jitter J=P99-P50: loose=%.2f ns  near-full=%.2f ns  ratio=%.3f (gate <=2.0)\n",
           j_loose, j_full, ratio);
    printf("alt spread P99-P1: loose=%.2f full=%.2f ; P99 shift full-loose=%+.2f ns\n",
           alt_loose, alt_full, dp99);

    int g2 = (lo.p99 <= 40.0 && fu.p99 <= 40.0);
    int g4 = (j_loose > 0.0 && j_full <= 2.0 * j_loose);
    printf("G2 alloc P99 <= 40ns (both states): %s (loose p99=%.2f, full p99=%.2f)\n",
           g2 ? "PASS" : "FAIL", lo.p99, fu.p99);
    printf("G4 near-full jitter <= 2x baseline : %s (J_full=%.2f <= 2*J_loose=%.2f)\n",
           g4 ? "PASS" : "FAIL", j_full, 2.0 * j_loose);

    if (json_path) {
        FILE *j = fopen(json_path, "w");
        if (!j) { perror("json"); return 2; }
        fprintf(j, "{\n  \"mode\": \"lat\",\n");
        fprintf(j, "  \"measurement\": {\"samples_per_state\": %llu, \"warmup\": %d, "
                   "\"clock_cross_samples\": %d, \"tsc_ghz\": %.6f, \"pinned_cpu\": %d, "
                   "\"timer\": \"rdtsc+mfence/lfence, cycles/tsc_ghz\"},\n",
                (unsigned long long)LAT_NSAMP, LAT_WARM, LAT_CLK, ghz, cpu);
        fprintf(j, "  \"states\": {\n");
        fprintf(j, "    \"loose\": {\"held_blocks\": %llu, \"p1_ns\": %.4f, \"p50_ns\": %.4f, "
                   "\"p90_ns\": %.4f, \"p99_ns\": %.4f, \"p999_ns\": %.4f, \"max_ns\": %.4f, "
                   "\"mean_ns\": %.4f, \"clock_p50_ns\": %.0f, \"clock_p99_ns\": %.0f, "
                   "\"clock_p999_ns\": %.0f, \"clock_max_ns\": %.0f},\n",
                (unsigned long long)lo.held_blocks, lo.p1, lo.p50, lo.p90, lo.p99,
                lo.p999, lo.pmax, lo.mean, lo.clock_p50, lo.clock_p99,
                lo.clock_p999, lo.clock_pmax);
        fprintf(j, "    \"near_full\": {\"held_blocks\": %llu, \"p1_ns\": %.4f, \"p50_ns\": %.4f, "
                   "\"p90_ns\": %.4f, \"p99_ns\": %.4f, \"p999_ns\": %.4f, \"max_ns\": %.4f, "
                   "\"mean_ns\": %.4f, \"clock_p50_ns\": %.0f, \"clock_p99_ns\": %.0f, "
                   "\"clock_p999_ns\": %.0f, \"clock_max_ns\": %.0f}\n",
                (unsigned long long)fu.held_blocks, fu.p1, fu.p50, fu.p90, fu.p99,
                fu.p999, fu.pmax, fu.mean, fu.clock_p50, fu.clock_p99,
                fu.clock_p999, fu.clock_pmax);
        fprintf(j, "  },\n");
        fprintf(j, "  \"jitter\": {\"definition\": \"J(state)=P99-P50 per-call samples\", "
                   "\"j_loose_ns\": %.4f, \"j_near_full_ns\": %.4f, \"ratio\": %.4f, "
                   "\"alt_p99_p1_loose_ns\": %.4f, \"alt_p99_p1_full_ns\": %.4f, "
                   "\"p99_shift_full_minus_loose_ns\": %.4f},\n",
                j_loose, j_full, ratio, alt_loose, alt_full, dp99);
        fprintf(j, "  \"gates\": {\"G2_p99_le_40ns\": {\"pass\": %s, \"threshold_ns\": 40.0, "
                   "\"p99_loose_ns\": %.4f, \"p99_near_full_ns\": %.4f}, "
                   "\"G4_jitter_ratio_le_2\": {\"pass\": %s, \"threshold_ratio\": 2.0, "
                   "\"j_loose_ns\": %.4f, \"j_near_full_ns\": %.4f, \"ratio\": %.4f}},\n",
                g2 ? "true" : "false", lo.p99, fu.p99,
                g4 ? "true" : "false", j_loose, j_full, ratio);
        fprintf(j, "  \"all_pass\": %s\n}\n", (g2 && g4) ? "true" : "false");
        fclose(j);
    }
    return (g2 && g4) ? 0 : 1;
}

/* ================= G3：利用率（独立进程口径） ================= */

typedef struct {
    double mean_util;
    double min_util;
    double max_util;
    long samples;
    uint64_t nulls;
} util_phase_t;

static util_phase_t util_phase_resident(slab_t *s, unsigned char *mem, size_t cap,
                                        size_t obj, size_t H, uint64_t churn_iters) {
    size_t N = slab_slots(s);
    void **held = malloc(H * sizeof(void *));
    for (size_t i = 0; i < H; i++) held[i] = slab_get(s);

    double sum = 0, mn = 2.0, mx = 0.0;
    long samples = 0;
    uint64_t nulls = 0;
    const uint64_t sample_every = 4096;
    for (uint64_t i = 0; i < churn_iters; i++) {
        void *p = slab_get(s);
        if (!p) { nulls++; }
        else {
            *(volatile uint64_t *)p = (uint64_t)i;
            slab_put(s, p);
        }
        if ((i & (sample_every - 1)) == 0) {
            double u = (double)slab_used(s) / (double)cap;
            sum += u; samples++;
            if (u < mn) mn = u;
            if (u > mx) mx = u;
        }
    }
    for (size_t i = 0; i < H; i++) slab_put(s, held[i]);
    free(held);
    (void)mem; (void)obj; (void)N;
    return (util_phase_t){sum / (double)samples, mn, mx, samples, nulls};
}

static util_phase_t util_phase_dense(slab_t *s, size_t cap, size_t N,
                                     uint64_t rotations) {
    void **all = malloc(N * sizeof(void *));
    for (size_t i = 0; i < N; i++) all[i] = slab_get(s);

    double sum = 0, mn = 2.0, mx = 0.0;
    long samples = 0;
    uint64_t nulls = 0;
    const uint64_t sample_every = 4096;
    for (uint64_t i = 0; i < rotations; i++) {
        size_t idx = (size_t)((i * 7919ULL) % N);
        slab_put(s, all[idx]);
        void *p = slab_get(s);
        if (!p) { nulls++; } else { all[idx] = p; }
        if ((i & (sample_every - 1)) == 0) {
            double u = (double)slab_used(s) / (double)cap;
            sum += u; samples++;
            if (u < mn) mn = u;
            if (u > mx) mx = u;
        }
    }
    for (size_t i = 0; i < N; i++) slab_put(s, all[i]);
    free(all);
    return (util_phase_t){sum / (double)samples, mn, mx, samples, nulls};
}

static int read_rss_kb(long *vmrss, long *vmhwm) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    *vmrss = *vmhwm = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "VmRSS:", 6)) sscanf(line + 6, "%ld", vmrss);
        if (!strncmp(line, "VmHWM:", 6)) sscanf(line + 6, "%ld", vmhwm);
    }
    fclose(f);
    return 0;
}

static int mode_util(const char *json_path) {
    printf("========== G3: 内存利用率（已用字节 / 总字节，独立测量） ==========\n");
    const size_t cap = 1u << 20, obj = 64;
    unsigned char *mem = make_region(cap);
    slab_t s;
    slab_init(&s, mem, cap, obj);
    size_t N = slab_slots(&s);
    double cap_eff = (double)(N * obj) / (double)cap;
    printf("cap=%zu obj=%zu nslots=%zu slice_bytes=%zu capacity_efficiency=%.4f "
           "sizeof(slab_t)=%zu\n",
           cap, obj, N, N * obj, cap_eff, sizeof(slab_t));

    size_t H95 = N * 95 / 100;
    util_phase_t u1 = util_phase_resident(&s, mem, cap, obj, H95, 20000000ULL);
    printf("phase resident95: long_held=%zu churn_iters=20M samples=%ld "
           "mean_util=%.4f min=%.4f max=%.4f nulls=%llu\n",
           H95, u1.samples, u1.mean_util, u1.min_util, u1.max_util,
           (unsigned long long)u1.nulls);

    util_phase_t u2 = util_phase_dense(&s, cap, N, 5000000ULL);
    printf("phase dense100 : rotations=5M samples=%ld mean_util=%.4f "
           "min=%.4f max=%.4f nulls=%llu\n",
           u2.samples, u2.mean_util, u2.min_util, u2.max_util,
           (unsigned long long)u2.nulls);

    long rss = 0, hwm = 0;
    read_rss_kb(&rss, &hwm);
    printf("process RSS=%ld kB HWM=%ld kB (含运行时/二进制基线；池自身内存=cap 字节区域 + "
           "slab_t 元数据，无逐对象标记、无堆分配)\n", rss, hwm);

    slab_destroy(&s);
    free(mem);

    int g3 = (cap_eff >= 0.90 && u1.mean_util >= 0.90 && u1.min_util >= 0.90 &&
              u2.mean_util >= 0.90 && u2.min_util >= 0.90 &&
              u1.nulls == 0 && u2.nulls == 0);
    printf("G3 utilization >= 0.90: %s (resident95 mean=%.4f min=%.4f; "
           "dense100 mean=%.4f; slicing=%.4f)\n",
           g3 ? "PASS" : "FAIL", u1.mean_util, u1.min_util,
           u2.mean_util, cap_eff);

    if (json_path) {
        FILE *j = fopen(json_path, "w");
        if (!j) { perror("json"); return 2; }
        fprintf(j, "{\n  \"mode\": \"util\",\n");
        fprintf(j, "  \"geometry\": {\"cap_bytes\": %zu, \"obj_bytes\": %zu, "
                   "\"nslots\": %zu, \"sliced_bytes\": %zu, \"capacity_efficiency\": %.6f, "
                   "\"sizeof_slab_t\": %zu},\n",
                cap, obj, N, N * obj, cap_eff, sizeof(slab_t));
        fprintf(j, "  \"phases\": {\n");
        fprintf(j, "    \"resident_95pct\": {\"long_held\": %zu, \"churn_iters\": 20000000, "
                   "\"samples\": %ld, \"mean_util\": %.6f, \"min_util\": %.6f, "
                   "\"max_util\": %.6f, \"null_gets\": %llu},\n",
                H95, u1.samples, u1.mean_util, u1.min_util, u1.max_util,
                (unsigned long long)u1.nulls);
        fprintf(j, "    \"dense_100pct_rotation\": {\"rotations\": 5000000, \"samples\": %ld, "
                   "\"mean_util\": %.6f, \"min_util\": %.6f, \"max_util\": %.6f, "
                   "\"null_gets\": %llu}\n",
                u2.samples, u2.mean_util, u2.min_util, u2.max_util,
                (unsigned long long)u2.nulls);
        fprintf(j, "  },\n");
        fprintf(j, "  \"process_rss_kb\": %ld, \"process_rss_hwm_kb\": %ld,\n", rss, hwm);
        fprintf(j, "  \"formula\": \"utilization = slab_used()_bytes / cap_bytes "
                   "(已用字节除以总字节)\",\n");
        fprintf(j, "  \"gates\": {\"G3_utilization_ge_0.90\": {\"pass\": %s, "
                   "\"threshold\": 0.90, \"resident_mean_util\": %.6f, "
                   "\"resident_min_util\": %.6f, \"dense_mean_util\": %.6f, "
                   "\"capacity_efficiency\": %.6f}},\n",
                g3 ? "true" : "false", u1.mean_util, u1.min_util, u2.mean_util, cap_eff);
        fprintf(j, "  \"all_pass\": %s\n}\n", g3 ? "true" : "false");
        fclose(j);
    }
    return g3 ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "all";
    const char *json_path = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--json") && i + 1 < argc) json_path = argv[++i];
    }

    if (!strcmp(mode, "g1")) return mode_g1(json_path);
    if (!strcmp(mode, "lat")) return mode_lat(json_path);
    if (!strcmp(mode, "util")) return mode_util(json_path);
    if (!strcmp(mode, "all")) {
        int a = mode_g1(NULL);
        int b = mode_lat(NULL);
        int c = mode_util(NULL);
        int ok = (a == 0 && b == 0 && c == 0);
        printf("\nACCEPTANCE VERDICT: %s\n",
               ok ? "ALL FIVE GATES PASS" : "SOME GATES FAILED");
        return ok ? 0 : 1;
    }
    fprintf(stderr, "unknown mode '%s' (use g1|lat|util|all)\n", mode);
    return 2;
}
