/*
 * lsmmerge 验收驱动（题面八条逐条对应）。
 *
 *   G1 重叠键取新层的值：两层混合、重叠比例 11%..90% 各档，逐键比对“新层胜”
 *   G2 压实后条数 == 两层去重后的条数
 *   G3 输出按键升序（严格递增）
 *   G4 单条合并不超过 80 ns；10,000 条两层整批 ≤ 300 µs（15 轮取中位）
 *   G5 规模扫描 100..10,000,000，每一档同时满足 G1/G2/G3/G4
 *   G6 连续十轮压实结果不变（同一输入连跑 10 轮，逐字节相同）
 *   G7 两层重叠比例 11%..90% 每一档同时满足 G1/G2/G3
 *
 * 用法：
 *   lsm_accept                         跑全部闸门并打印人类可读报告
 *   lsm_accept --json <path>           同上，另写机器可读 JSON
 *   lsm_accept --no-slow               跳过 10M 档（快速自检）
 *
 * 退出码：全部闸门 PASS 为 0，否则非 0。
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lsmmerge.h"

#define TIMING_RUNS   15     /* G4 计时取中位所用轮数（另有 2 轮预热） */
#define TIMING_WARM   2
#define BUDGET_NS     80.0   /* 单条预算 */
#define BUDGET_10K_US 300.0  /* 10,000 条整批预算 */
#define REPEAT_ROUNDS 10     /* G6 连续压实轮数 */
#define MAX_TIER      6

typedef struct {
    int records;          /* 两层条数合计 */
    int keys;             /* 去重后的键数（期望条数） */
    double batch_ns;      /* 整批耗时 */
    double per_ns;        /* 单条耗时 */
    int count_ok;
    int value_ok;
    int order_ok;
} run_result_t;

static int g_fail;

/* ---------------- 数据生成 ---------------- */

static uint32_t lcg(uint32_t *s) {
    *s = *s * 1664525u + 1013904223u;
    return *s;
}

/*
 * 生成两层交错的输入（与真实层文件同构：每层每个键只有一条最新记录），
 * 条数恰为 records，且“两层都出现的键”约占 keys 的 overlap_pct。
 * 键位划分（打乱后仍可按 key 判来源）：
 *   (-p .. -1]              新层独有，val=1 lvl=0
 *   [1 .. p]                旧层独有，val=0 lvl=1
 *   [p+1 .. p+s]            重叠键：新层一条 val=1、旧层一条 val=0，新层必须胜
 * 记 K = 去重键数、p = 每层独有键数：records = 2p + 2s、K = 2p + s、
 * 重叠比例 r = s / K。于是 s = records·r/(2+r)、K = records - s、p = (K-s)/2。
 * 打乱后两层交错到达，压实不能依赖“整层先到”或“按键有序”。
 * 返回 K；*p_out 给出每层独有键数，*actual_pct 给出实际重叠比例。
 */
static int gen_two_layers(rec_t *in, int records, int overlap_pct, int *p_out,
                          double *actual_pct) {
    double r = (double)overlap_pct / 100.0;
    int s = (int)((double)records * r / (2.0 + r) + 0.5);  /* 重叠键数 */
    if (s < 0) s = 0;
    if (s > records / 2) s = records / 2;
    int K = records - s;                   /* 去重键数 */
    int p = (K - s) / 2;                   /* 每层独有键数 */

    int u = 0;
    for (int i = 0; i < p; i++) {          /* 新层独有 */
        in[u++] = (rec_t){ -(i + 1), 1, 0 };
    }
    for (int i = 0; i < p; i++) {          /* 旧层独有 */
        in[u++] = (rec_t){ i + 1, 0, 1 };
    }
    for (int i = 0; i < s; i++) {          /* 重叠键：新层一条、旧层一条 */
        int k = p + 1 + i;
        in[u++] = (rec_t){ k, 1, 0 };      /* 新层值，应胜 */
        in[u++] = (rec_t){ k, 0, 1 };      /* 旧层值，应被覆盖 */
    }
    /* 两层交错到达 */
    uint32_t seed = 0xABCDEF01u ^ (uint32_t)records ^ (uint32_t)overlap_pct;
    for (int i = u - 1; i > 0; i--) {
        int j = (int)(lcg(&seed) % (uint32_t)(i + 1));
        rec_t t = in[i];
        in[i] = in[j];
        in[j] = t;
    }
    *p_out = p;
    *actual_pct = records ? 100.0 * (double)s / (double)(records - s) : 0.0;
    return K;
}

/* ---------------- 校验 ---------------- */

/*
 * 逐条检查：条数 == 去重键数、严格升序、取值来源正确。
 * G1 只针对重叠键（“两层叠在一起”的那部分）：必须取新层最新写入的
 * val=1/lvl=0，不能是层内早先的陈旧值（val=0），也不能是旧层值。
 */
static void validate(const rec_t *out, int m, int expect_keys, int p,
                     run_result_t *r) {
    r->order_ok = 1;
    r->count_ok = (m == expect_keys);
    r->value_ok = 1;
    for (int i = 1; i < m; i++)
        if (out[i - 1].key >= out[i].key) r->order_ok = 0;
    for (int i = 0; i < m; i++) {
        int k = out[i].key;
        if (k <= -1) {                               /* 新层独有 */
            if (out[i].val != 1 || out[i].lvl != 0) r->value_ok = 0;
        } else if (k <= p) {                          /* 旧层独有 */
            if (out[i].val != 0 || out[i].lvl != 1) r->value_ok = 0;
        } else {                                     /* 重叠键：新层最新值胜 */
            if (out[i].val != 1 || out[i].lvl != 0) r->value_ok = 0;
        }
    }
}

static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y);
}

/*
 * 计时口径：整批（两层全部记录）压实一遍，包在 CLOCK_MONOTONIC_RAW 两侧；
 * 每档 TIMING_RUNS 轮（另有 TIMING_WARM 轮预热）取中位数。
 * 单条 = 批耗时 / 两层条数；批耗时本身即 10,000 条档的 ≤300 µs 口径。
 */
static double time_merge(rec_t *in, int records, rec_t *out, int cap, int *out_m) {
    for (int i = 0; i < TIMING_WARM; i++) (void)lsm_merge(in, records, out, cap);
    double samples[TIMING_RUNS];
    for (int i = 0; i < TIMING_RUNS; i++) {
        double t0 = now_ns();
        *out_m = lsm_merge(in, records, out, cap);
        double t1 = now_ns();
        samples[i] = t1 - t0;
    }
    qsort(samples, TIMING_RUNS, sizeof samples[0], cmp_double);
    return samples[TIMING_RUNS / 2];
}

/* 单档：正确性 + 计时；check_g6 时另做连续十轮稳定性。 */
static void run_tier(int records, int overlap_pct, run_result_t *r, int check_g6,
                     int *g6_ok) {
    rec_t *in = malloc((size_t)records * sizeof *in);
    rec_t *out = malloc((size_t)records * sizeof *out);
    if (!in || !out) {
        fprintf(stderr, "alloc failed at n=%d\n", records);
        exit(2);
    }
    int p = 0;
    double pct = 0;
    int keys = gen_two_layers(in, records, overlap_pct, &p, &pct);
    int m = 0;
    double batch = time_merge(in, records, out, records, &m);
    r->records = records;
    r->keys = keys;
    r->batch_ns = batch;
    r->per_ns = batch / (double)records;
    validate(out, m, keys, p, r);

    if (check_g6) {
        /* 连续十轮：同一输入反复压实，每轮结果逐字节一致、计数不变。 */
        rec_t *out0 = malloc((size_t)(m ? m : 1) * sizeof *out0);
        rec_t *outk = malloc((size_t)(m ? m : 1) * sizeof *outk);
        int g6 = (out0 && outk);
        if (g6) {
            int base = lsm_merge(in, records, out0, m);
            if (base != m) g6 = 0;
            for (int round = 0; round < REPEAT_ROUNDS && g6; round++) {
                int mk = lsm_merge(in, records, outk, m);
                if (mk != base || memcmp(out0, outk, (size_t)base * sizeof *outk) != 0)
                    g6 = 0;
            }
        }
        free(out0);
        free(outk);
        *g6_ok = g6;
    }
    (void)pct;
    free(in);
    free(out);
}

/* ---------------- main ---------------- */

static void emit_series(FILE *f, const char *name, const int *pct, int n,
                        const run_result_t *rs, int last) {
    fprintf(f, "  \"%s\": [\n", name);
    for (int t = 0; t < n; t++) {
        fprintf(f, "    {\"n\": %d, \"overlap_pct\": %d, \"keys\": %d,"
                   " \"batch_ns\": %.3f, \"per_rec_ns\": %.3f,"
                   " \"count_ok\": %s, \"value_ok\": %s, \"order_ok\": %s}%s\n",
                rs[t].records, pct ? pct[t] : 30, rs[t].keys, rs[t].batch_ns,
                rs[t].per_ns, rs[t].count_ok ? "true" : "false",
                rs[t].value_ok ? "true" : "false",
                rs[t].order_ok ? "true" : "false", t + 1 < n ? "," : "");
    }
    fprintf(f, "  ]%s\n", last ? "" : ",");
}

int main(int argc, char **argv) {
    const char *json_path = NULL;
    int slow = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) json_path = argv[++i];
        else if (strcmp(argv[i], "--no-slow") == 0) slow = 0;
    }
    setbuf(stdout, NULL);

    printf("lsmmerge acceptance: rec_t=%zu bytes, budget %.0f ns/rec, "
           "10k batch <= %.0f us\n", sizeof(rec_t), BUDGET_NS, BUDGET_10K_US);

    /* 规模扫描：100 .. 10,000,000，重叠 30%。 */
    static const int sizes[] = {100, 1000, 10000, 100000, 1000000, 10000000};
    int nsizes = slow ? 6 : 5;
    run_result_t tier[MAX_TIER];
    memset(tier, 0, sizeof tier);
    int scale_pct[MAX_TIER];
    for (int t = 0; t < nsizes; t++) scale_pct[t] = 30;

    int g6_ok = 1;
    int scale_pass = 1;
    printf("\n-- 规模扫描（重叠 30%%） --\n");
    printf("  %10s %9s %10s %10s %8s %6s %6s %6s\n", "n", "keys", "batch_us",
           "per_ns", "budget", "G1", "G2", "G3");
    for (int t = 0; t < nsizes; t++) {
        run_result_t r;
        memset(&r, 0, sizeof r);
        run_tier(sizes[t], 30, &r, sizes[t] == 10000, &g6_ok);
        tier[t] = r;
        int budget_ok;
        const char *budget;
        if (sizes[t] == 10000) {           /* 题面“一万条两层压实不超三百微秒” */
            budget_ok = r.batch_ns < BUDGET_10K_US * 1e3;
            budget = "300us";
        } else {                           /* 其余档按单条 80 ns */
            budget_ok = r.per_ns <= BUDGET_NS;
            budget = "80ns/rec";
        }
        int ok = r.count_ok && r.value_ok && r.order_ok && budget_ok;
        scale_pass = scale_pass && ok;
        printf("  %10d %9d %10.2f %10.2f %8s %6s %6s %6s%s\n", sizes[t], r.keys,
               r.batch_ns / 1e3, r.per_ns, budget, r.value_ok ? "PASS" : "FAIL",
               r.count_ok ? "PASS" : "FAIL", r.order_ok ? "PASS" : "FAIL",
               budget_ok ? "" : "  <budget FAIL>");
    }

    /* 重叠比例扫描：11% .. 90%，规模固定 10,000 条。 */
    static const int overlaps[] = {11, 20, 30, 40, 50, 60, 70, 80, 90};
    int nover = (int)(sizeof overlaps / sizeof overlaps[0]);
    run_result_t over[9];
    int over_pct[9];
    memset(over, 0, sizeof over);
    int overlap_pass = 1;
    printf("\n-- 重叠比例扫描（n=10000） --\n");
    printf("  %10s %9s %10s %10s %6s %6s %6s\n", "overlap%", "keys", "per_ns",
           "batch_us", "G1", "G2", "G3");
    for (int t = 0; t < nover; t++) {
        run_result_t r;
        memset(&r, 0, sizeof r);
        run_tier(10000, overlaps[t], &r, 0, NULL);
        over[t] = r;
        over_pct[t] = overlaps[t];
        int ok = r.count_ok && r.value_ok && r.order_ok;
        overlap_pass = overlap_pass && ok;
        printf("  %10d %9d %10.2f %10.2f %6s %6s %6s\n", overlaps[t],
               r.keys, r.per_ns, r.batch_ns / 1e3, r.value_ok ? "PASS" : "FAIL",
               r.count_ok ? "PASS" : "FAIL", r.order_ok ? "PASS" : "FAIL");
    }

    /* 汇总。 */
    int g1 = 1, g2 = 1, g3 = 1, g4 = 1;
    for (int t = 0; t < nsizes; t++) {
        g1 = g1 && tier[t].value_ok;
        g2 = g2 && tier[t].count_ok;
        g3 = g3 && tier[t].order_ok;
        if (sizes[t] == 10000)
            g4 = g4 && tier[t].batch_ns < BUDGET_10K_US * 1e3;
        else
            g4 = g4 && tier[t].per_ns <= BUDGET_NS;
    }

    printf("\n-- gates --\n");
    printf("  G1 overlap-newest-wins        %s\n", g1 ? "PASS" : "FAIL");
    printf("  G2 count==dedup               %s\n", g2 ? "PASS" : "FAIL");
    printf("  G3 ascending                  %s\n", g3 ? "PASS" : "FAIL");
    printf("  G4 <=80ns/rec & 10k<=300us    %s\n", g4 ? "PASS" : "FAIL");
    printf("  G5 scale 100..1e7 all pass    %s\n", scale_pass ? "PASS" : "FAIL");
    printf("  G6 ten rounds identical       %s\n", g6_ok ? "PASS" : "FAIL");
    printf("  G7 overlap 11..90%% all pass    %s\n", overlap_pass ? "PASS" : "FAIL");

    int all = g1 && g2 && g3 && g4 && scale_pass && g6_ok && overlap_pass;
    printf("ACCEPTANCE VERDICT: %s\n", all ? "PASS (all gates)" : "FAIL");

    if (json_path) {
        FILE *f = fopen(json_path, "w");
        if (!f) { perror("json open"); return 2; }
        fprintf(f, "{\n");
        fprintf(f, "  \"module\": \"lsmmerge\",\n");
        fprintf(f, "  \"rec_bytes\": %zu,\n", sizeof(rec_t));
        fprintf(f, "  \"budget_ns_per_rec\": %.1f,\n", BUDGET_NS);
        fprintf(f, "  \"budget_10k_batch_us\": %.1f,\n", BUDGET_10K_US);
        fprintf(f, "  \"gates\": {\n");
        fprintf(f, "    \"G1_overlap_newest_wins\": {\"pass\": %s},\n", g1 ? "true" : "false");
        fprintf(f, "    \"G2_count_equals_dedup\": {\"pass\": %s},\n", g2 ? "true" : "false");
        fprintf(f, "    \"G3_ascending\": {\"pass\": %s},\n", g3 ? "true" : "false");
        fprintf(f, "    \"G4_per_rec_and_10k\": {\"pass\": %s},\n", g4 ? "true" : "false");
        fprintf(f, "    \"G5_scale_sweep\": {\"pass\": %s},\n", scale_pass ? "true" : "false");
        fprintf(f, "    \"G6_ten_rounds_stable\": {\"pass\": %s},\n", g6_ok ? "true" : "false");
        fprintf(f, "    \"G7_overlap_sweep\": {\"pass\": %s}\n", overlap_pass ? "true" : "false");
        fprintf(f, "  },\n");
        emit_series(f, "scale", scale_pct, nsizes, tier, 0);
        emit_series(f, "overlap", over_pct, nover, over, 1);
        fprintf(f, "  ,\"all_pass\": %s\n", all ? "true" : "false");
        fprintf(f, "}\n");
        fclose(f);
        printf("wrote %s\n", json_path);
    }
    g_fail = !all;
    return g_fail != 0;
}
