/*
 * bloomring 五项硬指标验收压测（任务口径，逐条独立判定）。
 *
 * 用法: bloom_accept [--json <path>]
 *
 * 口径严格对应任务书：
 *   G1 插入 360000 条后，用 2,000,000 个与键表不相交的探测键测 FPR，<= 1%
 *   G2 位图内存 = bloom_bytes()（位图分配字节数），<= 1 MiB（与 G1 分阶段测）
 *   G3 单次插入耗时：每轮对 360000 次 bloom_add 整体 CLOCK_MONOTONIC 计时，
 *      ns/op = 轮耗时 / 次数；11 轮取中位数（另报最小值），<= 80 ns
 *   G4 单次查询耗时：对“已插入键”（k 位全 1 的最重路径）360000 次查询计时，
 *      11 轮中位数 <= 60 ns；另测不存在键的早退出路径作参考
 *   G5 同一批键、同一批探测键跑两遍（两个全新过滤器），
 *      偏差 = |FPR_run1 - FPR_run2|（百分点），<= 0.2 pp；
 *      并对两张位图做 memcmp，确定性实现应逐位相同
 *
 * 另输出随插入量 10k..360k 的实测 FPR 与理论曲线对照，复现“曲线应在 1% 内”。
 * 退出码：五项全过为 0，否则 1（供 acceptance/run_acceptance.sh 与 CI 判定）。
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <malloc.h>

#include "bloomring.h"

#define N_INSERT      360000u
#define N_FPR_PROBE   2000000u
#define N_TIME_PROBE  1000000u
#define N_CURVE_PROBE  500000u
#define PROBE_BASE    (1u << 20) /* 1048576，严格大于 N_INSERT：探测键必不在键表 */

#define TIMING_ROUNDS 11
#define WARMUP_ROUNDS 2

#define LIMIT_FPR       0.01    /* G1: 1% */
#define LIMIT_MEM_BYTES ((size_t)1 << 20) /* G2: 1 MiB */
#define LIMIT_INS_NS    80.0    /* G3 */
#define LIMIT_QRY_NS    60.0    /* G4 */
#define LIMIT_DELTA_PP  0.2     /* G5 */

static volatile uint64_t g_sink;

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (double)ts.tv_sec * 1.0e9 + (double)ts.tv_nsec;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median_double(double *v, int n) {
    qsort(v, (size_t)n, sizeof(double), cmp_double);
    return v[n / 2];
}

static void make_key_batch(unsigned *keys, unsigned n) {
    /* 顺序整数键：对弱哈希是最苛刻的低熵输入；过滤器内部做雪崩混合。 */
    for (unsigned i = 0; i < n; ++i) keys[i] = i;
}

static void make_probe_batch(unsigned *probes, unsigned n) {
    for (unsigned i = 0; i < n; ++i) probes[i] = PROBE_BASE + i;
}

/* Murmur3 fmix32：32 位双射雪崩混合，把序号变成唯一的伪随机键。 */
static unsigned fmix32(unsigned h) {
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
}

#define RAND_KEY_SALT 0x51ED270Bu

/* ---------- G1/G5：两遍 FPR 试验 + 位图逐位比对 ---------- */

typedef struct {
    unsigned fp_count;
    double fpr;
    uint64_t set_bits;
    size_t bitmap_bytes;
    unsigned char *snapshot; /* 位图快照，供第二遍 memcmp；调用方 free */
} fpr_trial_t;

static void run_fpr_trial(const unsigned *keys, const unsigned *probes,
                           fpr_trial_t *t, unsigned probe_n) {
    bloom_t b;
    bloom_init(&b, BLOOM_DEFAULT_K);
    if (b.bm == NULL) { fprintf(stderr, "bloom_init alloc failed\n"); exit(2); }

    for (unsigned i = 0; i < N_INSERT; ++i) bloom_add(&b, keys[i]);

    unsigned fp = 0;
    for (unsigned i = 0; i < probe_n; ++i)
        fp += (unsigned)bloom_maybe(&b, probes[i]);
    g_sink = fp;

    t->fp_count = fp;
    t->fpr = (double)fp / (double)probe_n;
    t->set_bits = bloom_popcount(&b);
    t->bitmap_bytes = bloom_bytes(&b);

    /* 把位图快照留给外部做两遍 memcmp；调用方负责 free。 */
    unsigned char *snap = (unsigned char *)malloc(t->bitmap_bytes);
    if (snap == NULL) { perror("snapshot malloc"); exit(2); }
    memcpy(snap, b.bm, t->bitmap_bytes);
    t->snapshot = snap; /* 借用结构体末尾字段？见 fpr_trial_t 扩展 */
    bloom_free(&b);
}

/* ---------- G3：插入计时 ---------- */

static double bench_insert(bloom_t *b, const unsigned *keys, double *min_out) {
    size_t bytes = bloom_bytes(b);
    double samples[TIMING_ROUNDS];
    double best = 1e100;

    for (int w = 0; w < WARMUP_ROUNDS; ++w) {
        memset(b->bm, 0, bytes);
        double t0 = now_ns();
        for (unsigned i = 0; i < N_INSERT; ++i) bloom_add(b, keys[i]);
        double t1 = now_ns();
        if (t1 - t0 < 0) break;
    }

    for (int r = 0; r < TIMING_ROUNDS; ++r) {
        memset(b->bm, 0, bytes); /* 重置在计时区外：每轮都是空过滤器插入 */
        double t0 = now_ns();
        for (unsigned i = 0; i < N_INSERT; ++i) bloom_add(b, keys[i]);
        double t1 = now_ns();
        double ns_op = (t1 - t0) / (double)N_INSERT;
        samples[r] = ns_op;
        if (ns_op < best) best = ns_op;
    }
    *min_out = best;
    /* 最后一轮的写入必须被消费，防止编译器删除插入循环。 */
    g_sink = bloom_popcount(b);
    return median_double(samples, TIMING_ROUNDS);
}

/* ---------- G4：查询计时（present 最重路径 / absent 早退出路径） ---------- */

static double bench_query(const bloom_t *b, const unsigned *qs, unsigned n,
                          int rounds, double *min_out) {
    double samples[32];
    double best = 1e100;
    uint64_t acc = 0;

    for (int w = 0; w < WARMUP_ROUNDS; ++w)
        for (unsigned i = 0; i < n; ++i) acc += (uint64_t)bloom_maybe(b, qs[i]);

    for (int r = 0; r < rounds; ++r) {
        double t0 = now_ns();
        for (unsigned i = 0; i < n; ++i) acc += (uint64_t)bloom_maybe(b, qs[i]);
        double t1 = now_ns();
        double ns_op = (t1 - t0) / (double)n;
        samples[r] = ns_op;
        if (ns_op < best) best = ns_op;
    }
    g_sink = acc;
    *min_out = best;
    return median_double(samples, rounds);
}

/* ---------- 理论曲线 ---------- */

static double theory_fpr(unsigned n, int k, uint32_t m_bits) {
    double lambda = (double)k * (double)n / (double)m_bits;
    double set_frac = 1.0 - exp(-lambda);
    return pow(set_frac, k);
}

static void emit_env_json(FILE *j) {
    struct utsname u;
    if (uname(&u) != 0) memset(&u, 0, sizeof u);
    char cpu[300] = "unknown";
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[640];
        while (fgets(line, sizeof line, f)) {
            if (strncmp(line, "model name", 10) == 0) {
                char *p = strchr(line, ':');
                if (p) {
                    p += 1;
                    while (*p == ' ') p++;
                    size_t l = strlen(p);
                    while (l > 0 && (p[l - 1] == '\n' || p[l - 1] == '\r'))
                        p[--l] = '\0';
                    snprintf(cpu, sizeof cpu, "%s", p);
                }
                break;
            }
        }
        fclose(f);
    }
    long rss_kb = -1;
    f = fopen("/proc/self/status", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f))
            if (strncmp(line, "VmRSS:", 6) == 0) { sscanf(line + 6, "%ld", &rss_kb); break; }
        fclose(f);
    }
    fprintf(j,
            "  \"environment\": {\n"
            "    \"os\": \"%s\",\n"
            "    \"kernel\": \"%s\",\n"
            "    \"machine\": \"%s\",\n"
            "    \"cpu\": \"%s\",\n"
            "    \"compiler\": \"gcc %s\",\n"
            "    \"vmrss_kb\": %ld\n"
            "  },\n",
            u.sysname, u.release, u.machine, cpu, __VERSION__, rss_kb);
}

int main(int argc, char **argv) {
    const char *json_path = NULL;
    for (int i = 1; i < argc; ++i)
        if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) json_path = argv[++i];

    unsigned *keys = (unsigned *)malloc((size_t)N_INSERT * sizeof(unsigned));
    unsigned *probes = (unsigned *)malloc((size_t)N_FPR_PROBE * sizeof(unsigned));
    unsigned *tprobes = (unsigned *)malloc((size_t)N_TIME_PROBE * sizeof(unsigned));
    if (!keys || !probes || !tprobes) { perror("key arrays"); return 2; }
    make_key_batch(keys, N_INSERT);
    make_probe_batch(probes, N_FPR_PROBE);
    make_probe_batch(tprobes, N_TIME_PROBE);

    printf("============================================================\n");
    printf(" bloomring acceptance: N=%u k=%d m=2^22 (%zu bytes = %.2f MiB)\n",
           N_INSERT, BLOOM_DEFAULT_K, (size_t)BLOOM_DEFAULT_BYTES,
           (double)BLOOM_DEFAULT_BYTES / (1024.0 * 1024.0));
    printf(" probes/FPR-run=%u  timing-rounds=%d (+%d warmup)\n",
           N_FPR_PROBE, TIMING_ROUNDS, WARMUP_ROUNDS);
    printf("============================================================\n");

    /* ---- G1 + G5：两遍独立试验 ---- */
    fpr_trial_t t1, t2;
    memset(&t1, 0, sizeof t1);
    memset(&t2, 0, sizeof t2);
    run_fpr_trial(keys, probes, &t1, N_FPR_PROBE);

    /* 第二遍：直接建过滤器并与第一遍快照比对位图 */
    int bitmap_identical = 0;
    {
        bloom_t b2;
        bloom_init(&b2, BLOOM_DEFAULT_K);
        for (unsigned i = 0; i < N_INSERT; ++i) bloom_add(&b2, keys[i]);
        unsigned fp = 0;
        for (unsigned i = 0; i < N_FPR_PROBE; ++i)
            fp += (unsigned)bloom_maybe(&b2, probes[i]);
        t2.fp_count = fp;
        t2.fpr = (double)fp / (double)N_FPR_PROBE;
        t2.set_bits = bloom_popcount(&b2);
        t2.bitmap_bytes = bloom_bytes(&b2);
        bitmap_identical = (memcmp(b2.bm, t1.snapshot, t1.bitmap_bytes) == 0);
        bloom_free(&b2);
    }
    double d = t1.fpr - t2.fpr;
    double delta_pp = (d < 0 ? -d : d) * 100.0;

    printf("\n[G1/G5] FPR two runs on the same key batch:\n");
    printf("  run1: fp=%u/%u  FPR=%.6f%%  set_bits=%llu (%.2f%% filled)\n",
           t1.fp_count, N_FPR_PROBE, t1.fpr * 100.0,
           (unsigned long long)t1.set_bits,
           100.0 * (double)t1.set_bits / (double)BLOOM_DEFAULT_M_BITS);
    printf("  run2: fp=%u/%u  FPR=%.6f%%  set_bits=%llu\n",
           t2.fp_count, N_FPR_PROBE, t2.fpr * 100.0,
           (unsigned long long)t2.set_bits);
    printf("  delta=%.6f pp (limit %.2f pp)  bitmaps_identical=%s\n",
           delta_pp, LIMIT_DELTA_PP, bitmap_identical ? "yes" : "NO");

    /* ---- G2：内存（独立阶段，单独量） ---- */
    bloom_t mb;
    bloom_init(&mb, BLOOM_DEFAULT_K);
    size_t bitmap_bytes = bloom_bytes(&mb);
    size_t usable = 0;
#ifdef __GLIBC__
    usable = malloc_usable_size(mb.bm);
#endif
    printf("\n[G2] bitmap memory measured separately:\n");
    printf("  bloom_bytes=%zu (%.4f MiB)  limit=%zu (1 MiB)  ratio=%.3f\n",
           bitmap_bytes, (double)bitmap_bytes / (1024.0 * 1024.0),
           LIMIT_MEM_BYTES, (double)bitmap_bytes / (double)LIMIT_MEM_BYTES);
    printf("  sizeof(bloom_t)=%zu  malloc_usable_size(bm)=%zu\n",
           sizeof(bloom_t), usable);
    bloom_free(&mb);

    /* ---- G3：插入延迟 ---- */
    bloom_t ib;
    bloom_init(&ib, BLOOM_DEFAULT_K);
    double ins_min;
    double ins_med = bench_insert(&ib, keys, &ins_min);
    printf("\n[G3] insert latency (%d rounds x %u ops, median ns/op):\n",
           TIMING_ROUNDS, N_INSERT);
    printf("  median=%.3f ns  min_round=%.3f ns  limit=%.1f ns\n",
           ins_med, ins_min, LIMIT_INS_NS);
    bloom_free(&ib);

    /* ---- G4：查询延迟（present 最重路径 + absent 早退出） ---- */
    bloom_t qb;
    bloom_init(&qb, BLOOM_DEFAULT_K);
    for (unsigned i = 0; i < N_INSERT; ++i) bloom_add(&qb, keys[i]);

    double qp_min;
    double qp_med = bench_query(&qb, keys, N_INSERT, TIMING_ROUNDS, &qp_min);
    double qa_min;
    double qa_med = bench_query(&qb, tprobes, N_TIME_PROBE, TIMING_ROUNDS, &qa_min);
    printf("\n[G4] query latency:\n");
    printf("  present keys (all k bits set, worst path): median=%.3f ns  "
           "min=%.3f ns  limit=%.1f ns\n", qp_med, qp_min, LIMIT_QRY_NS);
    printf("  absent probes (early exit):               median=%.3f ns  "
           "min=%.3f ns\n", qa_med, qa_min);
    bloom_free(&qb);

    /* ---- 理论曲线对照（压测复现：曲线应全程在 1% 内） ---- */
    static const unsigned checkpoints[] = {10000, 50000, 100000, 200000,
                                           300000, 360000};
    enum { NCP = (int)(sizeof(checkpoints) / sizeof(checkpoints[0])) };
    double meas[NCP], theo[NCP];

    bloom_t cb;
    bloom_init(&cb, BLOOM_DEFAULT_K);
    unsigned inserted = 0;
    printf("\n[curve] FPR vs inserted count (probe set=%u disjoint keys):\n",
           N_CURVE_PROBE);
    printf("  %8s %12s %12s %10s\n", "n", "measured", "theory", "ratio");
    for (int c = 0; c < NCP; ++c) {
        unsigned n = checkpoints[c];
        for (; inserted < n; ++inserted) bloom_add(&cb, keys[inserted]);
        unsigned fp = 0;
        for (unsigned i = 0; i < N_CURVE_PROBE; ++i)
            fp += (unsigned)bloom_maybe(&cb, probes[i]); /* probes 前缀与 tprobes 同基 */
        meas[c] = (double)fp / (double)N_CURVE_PROBE;
        theo[c] = theory_fpr(n, BLOOM_DEFAULT_K, BLOOM_DEFAULT_M_BITS);
        printf("  %8u %11.4f%% %11.4f%% %9.2fx\n", n,
               meas[c] * 100.0, theo[c] * 100.0,
               theo[c] > 0 ? meas[c] / theo[c] : 0.0);
    }
    bloom_free(&cb);

    /* ---- 额外稳健性：伪随机唯一键批（模拟真实 DB 键表，非顺序输入） ---- */
    double random_fpr = -1.0;
    unsigned random_fp = 0;
    {
        bloom_t rb;
        bloom_init(&rb, BLOOM_DEFAULT_K);
        for (unsigned i = 0; i < N_INSERT; ++i)
            bloom_add(&rb, fmix32(i ^ RAND_KEY_SALT));
        for (unsigned i = 0; i < N_FPR_PROBE; ++i)
            random_fp += (unsigned)bloom_maybe(
                &rb, fmix32((PROBE_BASE + i) ^ RAND_KEY_SALT));
        random_fpr = (double)random_fp / (double)N_FPR_PROBE;
        printf("\n[extra] randomized unique-key batch (fmix32-permuted, "
               "disjoint probes):\n");
        printf("  FPR=%.6f%% (fp=%u/%u)  -> %s（附加稳健性项，不计入五条闸门）\n",
               random_fpr * 100.0, random_fp, N_FPR_PROBE,
               random_fpr <= LIMIT_FPR ? "within 1%" : "ABOVE 1%");
        bloom_free(&rb);
    }

    /* ---- 闸门判定（五项独立，全部成立才 PASS） ---- */
    int g1 = t1.fpr <= LIMIT_FPR;
    int g2 = bitmap_bytes <= LIMIT_MEM_BYTES;
    int g3 = ins_med <= LIMIT_INS_NS;
    int g4 = qp_med <= LIMIT_QRY_NS;
    int g5 = delta_pp <= LIMIT_DELTA_PP && bitmap_identical;
    int all_pass = g1 && g2 && g3 && g4 && g5;

    printf("\n============================================================\n");
    printf(" G1 FPR@360k <= 1%%            : %s  (%.4f%%)\n",
           g1 ? "PASS" : "FAIL", t1.fpr * 100.0);
    printf(" G2 bitmap <= 1 MiB            : %s  (%.4f MiB, %zu bytes)\n",
           g2 ? "PASS" : "FAIL",
           (double)bitmap_bytes / (1024.0 * 1024.0), bitmap_bytes);
    printf(" G3 insert <= 80 ns/op (median): %s  (%.3f ns)\n",
           g3 ? "PASS" : "FAIL", ins_med);
    printf(" G4 query  <= 60 ns/op (median): %s  (%.3f ns, present worst)\n",
           g4 ? "PASS" : "FAIL", qp_med);
    printf(" G5 repeat delta <= 0.2 pp     : %s  (%.6f pp, identical=%s)\n",
           g5 ? "PASS" : "FAIL", delta_pp, bitmap_identical ? "yes" : "no");
    printf("------------------------------------------------------------\n");
    printf(" ACCEPTANCE VERDICT: %s\n", all_pass ? "PASS (all five gates)"
                                              : "FAIL (see gates above)");
    printf("============================================================\n");

    /* ---- 机器可读 JSON ---- */
    if (json_path) {
        FILE *j = fopen(json_path, "w");
        if (!j) { perror(json_path); }
        else {
            fprintf(j, "{\n");
            fprintf(j, "  \"task\": \"bloomring five-criterion acceptance "
                       "(n=360000)\",\n");
            fprintf(j, "  \"date\": \"2026-12-09\",\n");
            emit_env_json(j);
            fprintf(j,
                    "  \"config\": {\"n_insert\": %u, \"n_fpr_probe\": %u, "
                    "\"k\": %d, \"m_bits\": %u, \"bitmap_bytes\": %zu, "
                    "\"seed\": \"0x%016llx\", \"timing_rounds\": %d},\n",
                    N_INSERT, N_FPR_PROBE, BLOOM_DEFAULT_K,
                    (unsigned)BLOOM_DEFAULT_M_BITS, (size_t)BLOOM_DEFAULT_BYTES,
                    (unsigned long long)BLOOM_DEFAULT_SEED, TIMING_ROUNDS);
            fprintf(j,
                    "  \"trials\": [\n"
                    "    {\"run\": 1, \"fp_count\": %u, \"probe_count\": %u, "
                    "\"fpr\": %.10f, \"fpr_pp\": %.6f, \"set_bits\": %llu},\n"
                    "    {\"run\": 2, \"fp_count\": %u, \"probe_count\": %u, "
                    "\"fpr\": %.10f, \"fpr_pp\": %.6f, \"set_bits\": %llu}\n"
                    "  ],\n",
                    t1.fp_count, N_FPR_PROBE, t1.fpr, t1.fpr * 100.0,
                    (unsigned long long)t1.set_bits,
                    t2.fp_count, N_FPR_PROBE, t2.fpr, t2.fpr * 100.0,
                    (unsigned long long)t2.set_bits);
            fprintf(j, "  \"repeat_delta_pp\": %.6f,\n", delta_pp);
            fprintf(j, "  \"bitmap_identical_two_runs\": %s,\n",
                    bitmap_identical ? "true" : "false");
            fprintf(j,
                    "  \"memory\": {\"bitmap_bytes\": %zu, "
                    "\"limit_bytes\": %zu, \"mib\": %.6f, "
                    "\"ratio_of_limit\": %.6f, \"sizeof_bloom_t\": %zu, "
                    "\"malloc_usable_size\": %zu},\n",
                    bitmap_bytes, LIMIT_MEM_BYTES,
                    (double)bitmap_bytes / (1024.0 * 1024.0),
                    (double)bitmap_bytes / (double)LIMIT_MEM_BYTES,
                    sizeof(bloom_t), usable);
            fprintf(j,
                    "  \"timing_ns_per_op\": {"
                    "\"insert_median\": %.4f, \"insert_min_round\": %.4f, "
                    "\"query_present_median\": %.4f, "
                    "\"query_present_min_round\": %.4f, "
                    "\"query_absent_median\": %.4f, "
                    "\"query_absent_min_round\": %.4f},\n",
                    ins_med, ins_min, qp_med, qp_min, qa_med, qa_min);
            fprintf(j, "  \"curve\": [");
            for (int c = 0; c < NCP; ++c)
                fprintf(j, "%s{\"n\": %u, \"measured_fpr\": %.10f, "
                           "\"measured_fpr_pp\": %.6f, \"theory_fpr\": %.10f}",
                        c ? ", " : "", checkpoints[c], meas[c],
                        meas[c] * 100.0, theo[c]);
            fprintf(j, "],\n");
            fprintf(j,
                    "  \"robustness_random_keys\": {\"fpr\": %.10f, "
                    "\"fpr_pp\": %.6f, \"fp_count\": %u, "
                    "\"probe_count\": %u, \"note\": \"fmix32-bijection "
                    "unique keys; extra check, not one of the five gates\"},\n",
                    random_fpr, random_fpr * 100.0, random_fp,
                    N_FPR_PROBE);
            fprintf(j,
                    "  \"gates\": {"
                    "\"G1_fpr_le_0.01\": {\"pass\": %s, \"measured_fpr\": %.10f, "
                    "\"threshold\": 0.01},\n"
                    "\"G2_bitmap_le_1048576\": {\"pass\": %s, "
                    "\"measured_bytes\": %zu, \"threshold_bytes\": %zu},\n"
                    "\"G3_insert_ns_le_80\": {\"pass\": %s, "
                    "\"measured_median_ns\": %.4f, \"threshold_ns\": 80.0},\n"
                    "\"G4_query_ns_le_60\": {\"pass\": %s, "
                    "\"measured_median_ns\": %.4f, \"threshold_ns\": 60.0},\n"
                    "\"G5_repeat_delta_pp_le_0.2\": {\"pass\": %s, "
                    "\"measured_delta_pp\": %.6f, \"threshold_pp\": 0.2}\n"
                    "  },\n",
                    g1 ? "true" : "false", t1.fpr,
                    g2 ? "true" : "false", bitmap_bytes, LIMIT_MEM_BYTES,
                    g3 ? "true" : "false", ins_med,
                    g4 ? "true" : "false", qp_med,
                    g5 ? "true" : "false", delta_pp);
            fprintf(j, "  \"all_pass\": %s\n}\n", all_pass ? "true" : "false");
            fclose(j);
            printf("\nJSON metrics written to %s\n", json_path);
        }
    }

    free(t1.snapshot);
    free(keys); free(probes); free(tprobes);
    return all_pass ? 0 : 1;
}
