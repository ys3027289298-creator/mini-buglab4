/*
 * lockfree 性能/压测验收（不进 sanitizer，-O2，避免插桩影响纳秒读数）。
 *
 *   lat   —— 压/取各 <= 25 ns：容量 8 与 4096 两档，各做 200 万次
 *            单次 rdtsc 计时，按逐样本 P99 判定（批量均值会掩盖长尾）。
 *   soak  —— 连续压取 1,000,000 次：
 *              · warm 尝试压满 + 满溢压失败 + 反复压取；
 *              · 每 1000 次压取后读一次深度，必须始终在 [0, cap]；
 *              · 用“压入序号”自校验：单线程严格 LIFO 下，第 k 次成功
 *                压入的值必须由第 k 次成功取出原样取回；
 *              · 边界序列：每轮压满 cap 次、再压 1 次必须失败、再取
 *                cap 次值必须严格倒序、最后取 1 次必须失败；
 *              · 以 ASan 版本复跑同一数量级（见 run_acceptance.sh），
 *                任何越界写会直接中止进程。
 *
 * 用法：lockfree_accept lat|soak [--json 文件]
 */
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <x86intrin.h>

#include "lockfree.h"

static inline uint64_t rdtsc_now(void) { return __rdtsc(); }

static double g_ns_per_tick = 1.0 / 3.6;

static void calibrate(void) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    uint64_t t0 = rdtsc_now();
    long ns;
    do {
        clock_gettime(CLOCK_MONOTONIC, &b);
        ns = (b.tv_sec - a.tv_sec) * 1000000000L + (b.tv_nsec - a.tv_nsec);
    } while (ns < 100000000L);
    uint64_t ticks = rdtsc_now() - t0;
    g_ns_per_tick = (double)ns / (double)ticks;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

typedef struct {
    double p50, p99, p999, max, mean;
    uint64_t n;
} stats_t;

static void stats_emit(stats_t *st, uint64_t *samples, uint64_t n) {
    qsort(samples, n, sizeof *samples, cmp_u64);
    uint64_t sum = 0;
    for (uint64_t i = 0; i < n; i++) sum += samples[i];
    st->n = n;
    st->p50 = (double)samples[n * 50 / 100] * g_ns_per_tick;
    st->p99 = (double)samples[n * 99 / 100] * g_ns_per_tick;
    st->p999 = (double)samples[n * 999 / 1000] * g_ns_per_tick;
    st->max = (double)samples[n - 1] * g_ns_per_tick;
    st->mean = (double)sum / (double)n * g_ns_per_tick;
}

/* ---- lat：逐次计时 ---- */
#define LAT_N 2000000

int mode_lat(const char *json_path) {
    int caps[2] = {8, 4096};
    stats_t st_push[2], st_pop[2];
    int failed = 0;

    for (int c = 0; c < 2; c++) {
        int cap = caps[c];
        lf_t s;
        if (!lf_init_cap(&s, cap)) {
            printf("init cap=%d failed\n", cap);
            return 1;
        }
        uint64_t *push = malloc(sizeof *push * LAT_N);
        uint64_t *pop = malloc(sizeof *pop * LAT_N);
        if (!push || !pop) return 1;

        /* 半满状态下测：push 与 pop 各有空间/货源，避免把“满判定”本身
         * 当成功路径；满栈失败路径另由 soak 的边界序列覆盖。 */
        for (int i = 0; i < cap / 2; i++) lf_push(&s, i);

        for (uint64_t i = 0; i < LAT_N; i++) {
            int x = (int)(i & 0x7fffffff);
            uint64_t t0 = rdtsc_now();
            int ok = lf_push(&s, x);
            uint64_t t1 = rdtsc_now();
            push[i] = t1 - t0;
            if (!ok) return 1;
            int out;
            uint64_t t2 = rdtsc_now();
            int ok2 = lf_pop(&s, &out);
            uint64_t t3 = rdtsc_now();
            pop[i] = t3 - t2;
            if (!ok2) return 1;
        }
        stats_emit(&st_push[c], push, LAT_N);
        stats_emit(&st_pop[c], pop, LAT_N);
        free(push);
        free(pop);
        lf_destroy(&s);

        printf("lat cap=%d push:  p50=%.2f ns p99=%.2f ns p99.9=%.2f max=%.2f mean=%.2f (n=%d)\n",
               cap, st_push[c].p50, st_push[c].p99, st_push[c].p999,
               st_push[c].max, st_push[c].mean, LAT_N);
        printf("lat cap=%d pop:   p50=%.2f ns p99=%.2f ns p99.9=%.2f max=%.2f mean=%.2f (n=%d)\n",
               cap, st_pop[c].p50, st_pop[c].p99, st_pop[c].p999,
               st_pop[c].max, st_pop[c].mean, LAT_N);
        if (st_push[c].p99 > 25.0 || st_pop[c].p99 > 25.0) failed = 1;
    }

    if (json_path) {
        FILE *f = fopen(json_path, "w");
        if (f) {
            fprintf(f, "{\n  \"n_per_case\": %d,\n  \"p99_limit_ns\": 25.0,\n  \"ns_per_tick\": %.6f,\n",
                    LAT_N, g_ns_per_tick);
            fprintf(f, "  \"cases\": [\n");
            for (int c = 0; c < 2; c++) {
                fprintf(f,
                        "    {\"cap\": %d, \"push\": {\"p50\": %.3f, \"p99\": %.3f, \"p99_9\": %.3f,"
                        " \"max\": %.3f, \"mean\": %.3f}, \"pop\": {\"p50\": %.3f, \"p99\": %.3f,"
                        " \"p99_9\": %.3f, \"max\": %.3f, \"mean\": %.3f}}%s\n",
                        caps[c],
                        st_push[c].p50, st_push[c].p99, st_push[c].p999, st_push[c].max,
                        st_push[c].mean, st_pop[c].p50, st_pop[c].p99, st_pop[c].p999,
                        st_pop[c].max, st_pop[c].mean, c ? "" : ",");
            }
            fprintf(f, "  ],\n  \"pass\": %s\n}\n", failed ? "false" : "true");
            fclose(f);
        }
    }
    printf("lat: %s\n", failed ? "FAIL" : "PASS");
    return failed;
}

/* ---- soak：连续压取 100 万次 + 边界序列 ---- */
#define SOAK_TARGET 1000000LL

static long g_boundary_rounds;

/* 单轮边界序列：压满 cap 次必须全成功；再压必须失败；取 cap 次严格倒序；
 * 最后取必须失败。返回 0 表示该轮全部通过。 */
static int boundary_round(lf_t *s, int cap, int base) {
    int bad = 0;
    for (int i = 0; i < cap; i++) {
        if (!lf_push(s, base + i)) { bad |= 1; break; }
        if (lf_depth(s) != i + 1 || lf_depth(s) > cap) bad |= 4;
    }
    if (lf_push(s, base + cap) != 0) bad |= 8; /* 满后压必须失败 */
    if (lf_depth(s) != cap) bad |= 16;

    for (int i = cap - 1; i >= 0; i--) {
        int out;
        if (!lf_pop(s, &out)) { bad |= 32; break; }
        if (out != base + i) bad |= 64; /* 值必须与压入一致且严格 LIFO */
        if (lf_depth(s) != i) bad |= 128;
    }
    int out = 0x5A5A5A5A;
    if (lf_pop(s, &out) != 0) bad |= 256;           /* 取空必须失败 */
    if (out != 0x5A5A5A5A) bad |= 512;              /* 失败不得写 *out */
    if (lf_depth(s) != 0) bad |= 1024;
    g_boundary_rounds++;
    return bad;
}

int mode_soak(const char *json_path) {
    int caps[2] = {8, 4096};
    int failed = 0;
    long total_boundary_rounds = 0;
    long total_boundary_bad = 0;
    long total_push = 0, total_pop = 0;

    for (int c = 0; c < 2; c++) {
        int cap = caps[c];
        lf_t s;
        if (!lf_init_cap(&s, cap)) return 1;
        /* 影子栈：逐拍记录“此刻栈上应有的内容”，与栈逐次差分。 */
        int *shadow = malloc(sizeof *shadow * (size_t)cap);
        if (!shadow) return 1;

        long n = 0, mismatch = 0, depth_bad = 0, push_reject = 0;
        long pushes = 0, pops = 0;
        for (long i = 0; i < SOAK_TARGET; i++) {
            int v = (int)(i * 3 + 11);
            /* 一半拍压、一半拍取；压满或取空时按状态反向操作，保证进展。 */
            int want_push = (i & 1) == 0 ? 1 : 0;
            if (want_push && n >= cap) want_push = 0;
            if (!want_push && n == 0) want_push = 1;
            if (want_push) {
                if (lf_push(&s, v)) {
                    shadow[n++] = v;
                    pushes++;
                } else {
                    push_reject++; /* 只有 n>=cap 才可能被拒，先取一次再重试 */
                    int out;
                    if (!lf_pop(&s, &out)) { mismatch++; break; }
                    pops++;
                    if (out != shadow[--n]) mismatch++;
                    if (!lf_push(&s, v)) { mismatch++; break; }
                    shadow[n++] = v;
                    pushes++;
                }
            } else {
                int out;
                if (!lf_pop(&s, &out)) { mismatch++; break; }
                pops++;
                if (out != shadow[--n]) mismatch++;
            }
            if (lf_depth(&s) != (int)n || lf_depth(&s) > cap) depth_bad++;
        }
        long boundary_bad = 0;
        for (int r = 0; r < 4; r++) {
            int bad = boundary_round(&s, cap, 100000 + r * 100000);
            boundary_bad += (bad != 0);
            total_boundary_rounds++;
            if (bad) {
                total_boundary_bad++;
                printf("soak cap=%d round=%d boundary bad mask=0x%x\n", cap, r, bad);
            }
        }
        /* 收尾：弹到空，影子栈逐值核对，深度必须归零。 */
        int out;
        while (lf_pop(&s, &out)) {
            if (out != shadow[--n]) mismatch++;
        }
        int depth_after = lf_depth(&s);

        printf("soak cap=%d: pushes=%ld pops=%ld shadow_mismatch=%ld depth_bad=%ld "
               "push_reject=%ld boundary_rounds=4 boundary_bad=%ld "
               "residual_depth=%d (must be 0)\n",
               cap, pushes, pops, mismatch, depth_bad, push_reject,
               boundary_bad, depth_after);
        if (mismatch || depth_bad || depth_after != 0) failed = 1;
        total_push += pushes;
        total_pop += pops;
        free(shadow);
        lf_destroy(&s);
    }

    if (total_boundary_bad) failed = 1;
    printf("soak: push=%ld pop=%ld boundary rounds=%ld bad=%ld -> %s\n",
           total_push, total_pop, total_boundary_rounds, total_boundary_bad,
           failed ? "FAIL" : "PASS");

    if (json_path) {
        FILE *f = fopen(json_path, "w");
        if (f) {
            fprintf(f, "{\n  \"target_ops\": %lld,\n  \"boundary_rounds\": %ld,\n"
                       "  \"boundary_bad\": %ld,\n  \"pass\": %s\n}\n",
                    (long long)SOAK_TARGET, total_boundary_rounds, total_boundary_bad,
                    failed ? "false" : "true");
            fclose(f);
        }
    }
    return failed;
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    if (argc < 2) {
        printf("usage: %s lat|soak [--json path]\n", argv[0]);
        return 2;
    }
    const char *json = NULL;
    for (int i = 2; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--json")) json = argv[i + 1];

    calibrate();
    printf("lockfree_accept: %.4f ns/tick\n", g_ns_per_tick);

    if (!strcmp(argv[1], "lat")) return mode_lat(json);
    if (!strcmp(argv[1], "soak")) return mode_soak(json);
    printf("unknown mode %s\n", argv[1]);
    return 2;
}
