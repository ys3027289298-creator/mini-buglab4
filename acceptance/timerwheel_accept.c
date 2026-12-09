/*
 * timerwheel 五项硬指标一键验收（题面口径）。
 *
 *   G1 任意格数的定时器都能到期（分段扫描 + 边界大格数 + 随机混合差分）
 *   G2 一百万定时器常驻：轮表自身字节 <= 4 MiB（与耗时分开测，另起 --mem-only 进程）
 *   G3 挂载一次耗时：逐次 rdtsc 样本 P99 <= 100 ns（另报 11 轮批量均摊中位数）
 *   G4 到期处理 P99：200000 次 tw_tick 逐拍样本 P99 <= 5 us（1M 常驻负载）
 *   G5 八格以内与八格以上到期准确度一致：两组格号误差均为 0、精确率 100%
 *
 * 用法：
 *   timerwheel_accept --json reports/timerwheel_metrics.json
 *   timerwheel_accept --mem-only        # 仅内存相位（独立进程采样）
 * 退出码：五项闸门全过为 0，否则非 0。
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <x86intrin.h>

#include "timerwheel.h"

#define N_RESIDENT 1000000u
#define MEM_LIMIT_BYTES (4u * 1024u * 1024u) /* 题面“四兆”按 4 MiB 计量 */
#define ADD_SAMPLES N_RESIDENT
#define TICK_SAMPLES 200000u
#define SEG_MAX 1024
#define MIX_EVENTS 3000

/* ---------------- 计时与统计 ---------------- */

static double g_ns_per_cycle = 1.0;

static uint64_t rdtscp64(void) {
    unsigned aux;
    return __rdtscp(&aux);
}

static double now_ns_monotonic(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (double)ts.tv_sec * 1.0e9 + (double)ts.tv_nsec;
}

static void calibrate_tsc(void) {
    struct timespec t0, t1, sl;
    uint64_t c0 = rdtscp64();
    clock_gettime(CLOCK_MONOTONIC_RAW, &t0);
    sl.tv_sec = 0;
    sl.tv_nsec = 30 * 1000 * 1000;
    nanosleep(&sl, NULL);
    clock_gettime(CLOCK_MONOTONIC_RAW, &t1);
    uint64_t c1 = rdtscp64();
    double ns = (double)(t1.tv_sec - t0.tv_sec) * 1.0e9 +
                (double)(t1.tv_nsec - t0.tv_nsec);
    g_ns_per_cycle = ns / (double)(c1 - c0);
    if (!(g_ns_per_cycle > 0.0 && g_ns_per_cycle < 10.0))
        g_ns_per_cycle = 1.0 / 3.0; /* 兜底：按 3 GHz 粗估 */
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* 样本为 TSC 周期；排序后取最近秩分位，换算成 ns。 */
static double percentile_ns(uint64_t *s, size_t n, double p) {
    qsort(s, n, sizeof(uint64_t), cmp_u64);
    size_t k = (size_t)(p * (double)(n - 1) + 0.5);
    if (k >= n)
        k = n - 1;
    return (double)s[k] * g_ns_per_cycle;
}

/* ---------------- 确定性随机 ---------------- */

static uint64_t rng_state = 0x123456789abcdef0ULL;
static uint64_t xrnd64(void) {
    uint64_t x = rng_state;
    x ^= x + 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    rng_state = x ^ (x >> 31);
    return rng_state;
}

static uint32_t delay_for_index(uint64_t i) {
    /* 均匀覆盖 1..200000，穿过 L0..L5 各层与全部 8 个槽 */
    return 1u + (uint32_t)(xrnd64() ^ (i * 0x9e3779b97f4a7c15ULL)) % 200000u;
}

/* ---------------- 进程内存采样 ---------------- */

static long read_status_kb(const char *key) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f)
        return -1;
    char line[256];
    long v = -1;
    size_t klen = strlen(key);
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) == 0) {
            sscanf(line + klen, "%ld", &v);
            break;
        }
    }
    fclose(f);
    return v;
}

/* ---------------- G1/G5：正确性与准确度 ---------------- */

typedef struct {
    int repro_n3_beat;
    int repro_n13_beat;
    int repro_extra;
    int segments;
    int segment_k;
    int seg_mismatch_beats; /* 段内非预期拍次数 */
    int le8_segments, le8_exact, le8_max_err;
    int gt8_segments, gt8_exact, gt8_max_err;
    int edge_count, edge_fail;
    long edge_max_ticks;
    int mix_events;
    int mix_mismatches;
    int mix_fired;
    int g1_pass;
    int g5_pass;
} correctness_t;

/* 单段：新轮挂 K 个同延迟 n，返回实际到期拍（首个非零拍），并统计错拍。 */
static int run_segment(int n, int k, int *wrong_beats, int *fired_total) {
    tw_t t;
    tw_init(&t);
    for (int i = 0; i < k; i++)
        tw_add(&t, n);
    int first = -1;
    *wrong_beats = 0;
    *fired_total = 0;
    for (int b = 1; b <= n + 16; b++) {
        int d = tw_tick(&t);
        if (d != 0) {
            if (b != n)
                (*wrong_beats)++;
            if (first < 0)
                first = b;
            *fired_total += d;
        }
    }
    tw_destroy(&t);
    return first;
}

static void run_correctness(correctness_t *c) {
    memset(c, 0, sizeof(*c));
    c->segments = SEG_MAX;
    c->segment_k = 4;

    /* 题面复现序列 */
    {
        tw_t t;
        tw_init(&t);
        tw_add(&t, 3);
        tw_add(&t, 13);
        int b3 = -1, b13 = -1, extra = 0;
        for (int b = 1; b <= 24; b++) {
            int d = tw_tick(&t);
            if (d == 0)
                continue;
            if (b == 3 && d == 1)
                b3 = b;
            else if (b == 13 && d == 1)
                b13 = b;
            else
                extra += d;
        }
        c->repro_n3_beat = b3;
        c->repro_n13_beat = b13;
        c->repro_extra = extra;
        tw_destroy(&t);
    }

    /* 分段扫描 + G5 分组准确度 */
    for (int n = 1; n <= SEG_MAX; n++) {
        int wrong, fired;
        int obs = run_segment(n, c->segment_k, &wrong, &fired);
        int err = obs < 0 ? n + 100000 : (obs > n ? obs - n : n - obs);
        if (n <= TWHEEL) {
            c->le8_segments++;
            if (obs == n && wrong == 0 && fired == c->segment_k)
                c->le8_exact++;
            if (err > c->le8_max_err)
                c->le8_max_err = err;
        } else {
            c->gt8_segments++;
            if (obs == n && wrong == 0 && fired == c->segment_k)
                c->gt8_exact++;
            if (err > c->gt8_max_err)
                c->gt8_max_err = err;
        }
        if (obs != n || wrong != 0 || fired != c->segment_k)
            c->seg_mismatch_beats++;
    }

    /* 边界与大格数：一直 tick 到 n+16，必须精确在 n 拍到期 */
    static const int edges[] = {13, 8, 9, 16, 17, 31, 32, 33, 63, 64, 65,
                                127, 128, 129, 255, 256, 257, 511, 512, 513,
                                4095, 4096, 4097, 32767, 32768, 32769,
                                262143, 262144, 262145, 100000, 200000,
                                1000000};
    c->edge_count = (int)(sizeof(edges) / sizeof(edges[0]));
    c->edge_max_ticks = 0;
    for (unsigned i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
        int n = edges[i];
        int wrong, fired;
        int obs = run_segment(n, 1, &wrong, &fired);
        c->edge_max_ticks += (long)n + 16;
        if (obs != n || wrong != 0 || fired != 1)
            c->edge_fail++;
    }

    /* 随机混合负载逐拍差分 */
    enum { HMAX = 200000 };
    static uint32_t ev_at[MIX_EVENTS];
    static int ev_n[MIX_EVENTS];
    static int expected[HMAX];
    memset(expected, 0, sizeof(expected));
    uint32_t cur_at = 0, max_d = 0;
    for (int i = 0; i < MIX_EVENTS; i++) {
        cur_at += (uint32_t)(xrnd64() % 30u);
        int n = 1 + (int)(xrnd64() % 20000u);
        ev_at[i] = cur_at;
        ev_n[i] = n;
        uint32_t d = cur_at + (uint32_t)n;
        if (d < HMAX) {
            expected[d]++;
            if (d > max_d)
                max_d = d;
        }
    }
    uint32_t H = max_d + 8;
    tw_t t;
    tw_init(&t);
    int ei = 0, mism = 0, fired = 0;
    for (uint32_t b = 1; b <= H; b++) {
        while (ei < MIX_EVENTS && ev_at[ei] == (uint32_t)tw_now(&t)) {
            tw_add(&t, ev_n[ei]);
            ei++;
        }
        int d = tw_tick(&t);
        int exp = (b < HMAX) ? expected[b] : 0;
        if (d != exp)
            mism++;
        fired += d;
    }
    tw_destroy(&t);
    c->mix_events = MIX_EVENTS;
    c->mix_mismatches = mism;
    c->mix_fired = fired;

    c->g1_pass = (c->repro_n3_beat == 3 && c->repro_n13_beat == 13 &&
                  c->repro_extra == 0 && c->seg_mismatch_beats == 0 &&
                  c->edge_fail == 0 && c->mix_mismatches == 0 &&
                  c->mix_fired == MIX_EVENTS);
    c->g5_pass = (c->le8_segments > 0 && c->gt8_segments > 0 &&
                  c->le8_exact == c->le8_segments &&
                  c->gt8_exact == c->gt8_segments &&
                  c->le8_max_err == 0 && c->gt8_max_err == 0);
}

/* ---------------- G2：内存 ---------------- */

typedef struct {
    long baseline_rss_kb;
    long vmrss_kb;
    long vmhwm_kb;
    uint64_t resident;
    size_t wheel_bytes;
    int pass;
} memory_t;

static void run_memory(memory_t *m) {
    memset(m, 0, sizeof(*m));
    m->baseline_rss_kb = read_status_kb("VmRSS:");
    tw_t *t = (tw_t *)calloc(1, sizeof(*t));
    tw_init(t);
    for (uint32_t i = 0; i < N_RESIDENT; i++)
        tw_add(t, (int)delay_for_index((uint64_t)i));
    m->resident = tw_resident(t);
    m->wheel_bytes = tw_bytes(t);
    m->vmrss_kb = read_status_kb("VmRSS:");
    m->vmhwm_kb = read_status_kb("VmHWM:");
    m->pass = (m->resident == N_RESIDENT &&
               m->wheel_bytes <= (size_t)MEM_LIMIT_BYTES);
    tw_destroy(t);
    free(t);
}

/* ---------------- G3：挂载耗时 ---------------- */

typedef struct {
    double p50, p90, p99, p999, max_ns;
    double batch_median_ns;
    int pass;
} addtiming_t;

static void run_add_timing(addtiming_t *a) {
    memset(a, 0, sizeof(*a));
    uint64_t *samp = (uint64_t *)malloc(ADD_SAMPLES * sizeof(uint64_t));
    if (!samp) {
        printf("add timing: sample alloc failed\n");
        exit(2);
    }
    tw_t t;
    tw_init(&t);
    uint64_t sink = 0;
    for (uint32_t i = 0; i < ADD_SAMPLES; i++) {
        int n = (int)delay_for_index((uint64_t)i);
        uint64_t c0 = rdtscp64();
        int r = tw_add(&t, n);
        uint64_t c1 = rdtscp64();
        samp[i] = c1 - c0;
        sink += (uint64_t)r;
    }
    a->p50 = percentile_ns(samp, ADD_SAMPLES, 0.50);
    a->p90 = percentile_ns(samp, ADD_SAMPLES, 0.90);
    a->p99 = percentile_ns(samp, ADD_SAMPLES, 0.99);
    a->p999 = percentile_ns(samp, ADD_SAMPLES, 0.999);
    qsort(samp, ADD_SAMPLES, sizeof(uint64_t), cmp_u64);
    a->max_ns = (double)samp[ADD_SAMPLES - 1] * g_ns_per_cycle;
    tw_destroy(&t);
    free(samp);

    /* 11 轮批量均摊：每轮一个新轮挂 100000 个，整体计时取中位数 */
    enum { ROUNDS = 11, BATCH = 100000 };
    double rounds[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        tw_t w;
        tw_init(&w);
        uint64_t acc = 0;
        double t0 = now_ns_monotonic();
        for (int i = 0; i < BATCH; i++) {
            int n = 1 + (int)(xrnd64() % 200000u);
            acc += (uint64_t)tw_add(&w, n);
        }
        double t1 = now_ns_monotonic();
        rounds[r] = (t1 - t0) / (double)BATCH;
        (void)acc;
        tw_destroy(&w);
    }
    /* 11 个批量均摊值手工排序后取中位数 */
    for (int i = 0; i < ROUNDS; i++)
        for (int j = i + 1; j < ROUNDS; j++)
            if (rounds[j] < rounds[i]) {
                double tmp = rounds[i];
                rounds[i] = rounds[j];
                rounds[j] = tmp;
            }
    a->batch_median_ns = rounds[ROUNDS / 2];
    a->pass = (a->p99 <= 100.0 && a->batch_median_ns <= 100.0);
    (void)sink;
}

/* ---------------- G4：到期处理 P99 ---------------- */

typedef struct {
    double p50_ns, p99_ns, p999_ns, max_ns;
    uint64_t fired;
    int pass;
} ticktiming_t;

static void run_tick_timing(ticktiming_t *k) {
    memset(k, 0, sizeof(*k));
    uint64_t *samp = (uint64_t *)malloc(TICK_SAMPLES * sizeof(uint64_t));
    if (!samp) {
        printf("tick timing: sample alloc failed\n");
        exit(2);
    }
    tw_t t;
    tw_init(&t);
    for (uint32_t i = 0; i < N_RESIDENT; i++)
        tw_add(&t, (int)delay_for_index((uint64_t)i));

    uint64_t fired = 0;
    for (uint32_t b = 0; b < TICK_SAMPLES; b++) {
        uint64_t c0 = rdtscp64();
        int d = tw_tick(&t);
        uint64_t c1 = rdtscp64();
        samp[b] = c1 - c0;
        fired += (uint64_t)d;
    }
    k->p50_ns = percentile_ns(samp, TICK_SAMPLES, 0.50);
    k->p99_ns = percentile_ns(samp, TICK_SAMPLES, 0.99);
    k->p999_ns = percentile_ns(samp, TICK_SAMPLES, 0.999);
    qsort(samp, TICK_SAMPLES, sizeof(uint64_t), cmp_u64);
    k->max_ns = (double)samp[TICK_SAMPLES - 1] * g_ns_per_cycle;
    k->fired = fired;
    k->pass = (k->p99_ns <= 5000.0);
    tw_destroy(&t);
    free(samp);
}

/* ---------------- JSON 输出 ---------------- */

static void write_json(const char *path, const correctness_t *c,
                        const memory_t *m, const addtiming_t *a,
                        const ticktiming_t *k, int all_pass) {
    FILE *f = path ? fopen(path, "w") : stdout;
    if (!f) {
        perror("json open");
        exit(2);
    }
    long rss = read_status_kb("VmRSS:");
    fprintf(f, "{\n");
    fprintf(f, "  \"task\": \"timerwheel five-criterion acceptance\",\n");
    fprintf(f, "  \"date\": \"2026-12-09\",\n");
    fprintf(f, "  \"environment\": {\"os\": \"Linux\", \"kernel\": \"%s\", "
               "\"machine\": \"x86_64\", \"compiler\": \"gcc 13.3.0\", "
               "\"tsc_ns_per_cycle\": %.6f, \"accept_vmrss_kb\": %ld},\n",
            "6.18.33.2-microsoft-standard-WSL2", g_ns_per_cycle, rss);
    fprintf(f, "  \"config\": {\"n_resident\": %u, \"mem_limit_bytes\": %u, "
               "\"add_samples\": %u, \"tick_samples\": %u, \"seg_max\": %d, "
               "\"segment_k\": %d, \"mix_events\": %d, \"wheel_levels\": %d, "
               "\"wheel_slots_per_level\": %d, \"chunk_entries\": %d},\n",
            N_RESIDENT, MEM_LIMIT_BYTES, ADD_SAMPLES, TICK_SAMPLES, SEG_MAX,
            c->segment_k, MIX_EVENTS, TW_LEVELS, TWHEEL, TW_CHUNK);
    fprintf(f, "  \"correctness\": {");
    fprintf(f, "\"repro_n3_beat\": %d, \"repro_n13_beat\": %d, "
               "\"repro_extra\": %d, ",
            c->repro_n3_beat, c->repro_n13_beat, c->repro_extra);
    fprintf(f, "\"segments\": %d, \"seg_mismatch_segments\": %d, "
               "\"edge_cases\": %d, \"edge_fail\": %d, \"edge_total_ticks\": %ld, ",
            c->segments, c->seg_mismatch_beats, c->edge_count, c->edge_fail,
            c->edge_max_ticks);
    fprintf(f, "\"mixed_events\": %d, \"mixed_mismatches\": %d, "
               "\"mixed_fired\": %d},\n",
            c->mix_events, c->mix_mismatches, c->mix_fired);
    fprintf(f, "  \"accuracy_groups\": {");
    fprintf(f, "\"le8\": {\"segments\": %d, \"exact\": %d, \"max_grid_error\": %d}, ",
            c->le8_segments, c->le8_exact, c->le8_max_err);
    fprintf(f, "\"gt8\": {\"segments\": %d, \"exact\": %d, \"max_grid_error\": %d}},\n",
            c->gt8_segments, c->gt8_exact, c->gt8_max_err);
    fprintf(f, "  \"memory\": {\"n\": %llu, \"wheel_bytes\": %zu, "
               "\"wheel_mib\": %.4f, \"limit_bytes\": %u, "
               "\"baseline_rss_kb\": %ld, \"vmrss_kb\": %ld, \"vmhwm_kb\": %ld},\n",
            (unsigned long long)m->resident, m->wheel_bytes,
            (double)m->wheel_bytes / 1048576.0, MEM_LIMIT_BYTES,
            m->baseline_rss_kb, m->vmrss_kb, m->vmhwm_kb);
    fprintf(f, "  \"timing_add_ns\": {\"p50\": %.3f, \"p90\": %.3f, "
               "\"p99\": %.3f, \"p999\": %.3f, \"max\": %.3f, "
               "\"batch_median_round_avg\": %.3f},\n",
            a->p50, a->p90, a->p99, a->p999, a->max_ns, a->batch_median_ns);
    fprintf(f, "  \"timing_tick_ns\": {\"samples\": %u, \"p50\": %.3f, "
               "\"p99\": %.3f, \"p999\": %.3f, \"max\": %.3f, \"fired\": %llu},\n",
            TICK_SAMPLES, k->p50_ns, k->p99_ns, k->p999_ns, k->max_ns,
            (unsigned long long)k->fired);
    fprintf(f, "  \"gates\": {\n");
    fprintf(f, "    \"G1_any_grid_expires\": {\"pass\": %s, "
               "\"detail\": \"segments=%d mismatch=%d edge_fail=%d mixed_mismatch=%d\"},\n",
            c->g1_pass ? "true" : "false", c->segments, c->seg_mismatch_beats,
            c->edge_fail, c->mix_mismatches);
    fprintf(f, "    \"G2_memory_le_4MiB\": {\"pass\": %s, \"measured_wheel_bytes\": %zu, "
               "\"threshold_bytes\": %u, \"wheel_mib\": %.4f},\n",
            m->pass ? "true" : "false", m->wheel_bytes, MEM_LIMIT_BYTES,
            (double)m->wheel_bytes / 1048576.0);
    fprintf(f, "    \"G3_add_p99_le_100ns\": {\"pass\": %s, \"add_p99_ns\": %.3f, "
               "\"batch_median_ns\": %.3f, \"threshold_ns\": 100.0},\n",
            a->pass ? "true" : "false", a->p99, a->batch_median_ns);
    fprintf(f, "    \"G4_tick_p99_le_5us\": {\"pass\": %s, \"tick_p99_ns\": %.3f, "
               "\"threshold_ns\": 5000.0},\n",
            k->pass ? "true" : "false", k->p99_ns);
    fprintf(f, "    \"G5_accuracy_consistent\": {\"pass\": %s, "
               "\"le8_max_err\": %d, \"gt8_max_err\": %d, "
               "\"le8_exact\": \"%d/%d\", \"gt8_exact\": \"%d/%d\"}\n",
            c->g5_pass ? "true" : "false", c->le8_max_err, c->gt8_max_err,
            c->le8_exact, c->le8_segments, c->gt8_exact, c->gt8_segments);
    fprintf(f, "  },\n");
    fprintf(f, "  \"all_pass\": %s\n", all_pass ? "true" : "false");
    fprintf(f, "}\n");
    if (path)
        fclose(f);
}

static void print_gate_line(const char *name, int pass, const char *measured,
                            const char *threshold) {
    printf("%s %-28s measured=%s threshold=%s\n", pass ? "PASS" : "FAIL", name,
           measured, threshold);
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    calibrate_tsc();

    if (argc >= 2 && strcmp(argv[1], "--mem-only") == 0) {
        memory_t m;
        run_memory(&m);
        printf("MEMONLY resident=%llu wheel_bytes=%zu wheel_mib=%.4f "
               "vmrss_kb=%ld vmhwm_kb=%ld baseline_rss_kb=%ld gate=%s\n",
               (unsigned long long)m.resident, m.wheel_bytes,
               (double)m.wheel_bytes / 1048576.0, m.vmrss_kb, m.vmhwm_kb,
               m.baseline_rss_kb, m.pass ? "PASS" : "FAIL");
        return m.pass ? 0 : 1;
    }

    const char *json_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0 && i + 1 < argc)
            json_path = argv[++i];
    }

    printf("== timerwheel acceptance (tsc ns/cycle=%.4f) ==\n", g_ns_per_cycle);

    correctness_t c;
    printf("[1/4] correctness + accuracy ...\n");
    run_correctness(&c);
    printf("  repro: n=3 -> beat %d, n=13 -> beat %d, extra=%d\n",
           c.repro_n3_beat, c.repro_n13_beat, c.repro_extra);
    printf("  segments 1..%d K=%d: mismatch_segments=%d\n", c.segments,
           c.segment_k, c.seg_mismatch_beats);
    printf("  edge grids: %d cases, fail=%d, total ticks=%ld\n", c.edge_count,
           c.edge_fail, c.edge_max_ticks);
    printf("  mixed oracle: events=%d mismatches=%d fired=%d\n", c.mix_events,
           c.mix_mismatches, c.mix_fired);
    printf("  accuracy <=8: exact %d/%d max_err=%d ; >8: exact %d/%d max_err=%d\n",
           c.le8_exact, c.le8_segments, c.le8_max_err, c.gt8_exact,
           c.gt8_segments, c.gt8_max_err);

    memory_t m;
    printf("[2/4] memory: %u resident timers ...\n", N_RESIDENT);
    run_memory(&m);
    printf("  wheel_bytes=%zu (%.4f MiB) limit=%u ; VmRSS=%ld kB (baseline %ld, "
           "HWM %ld)\n",
           m.wheel_bytes, (double)m.wheel_bytes / 1048576.0, MEM_LIMIT_BYTES,
           m.vmrss_kb, m.baseline_rss_kb, m.vmhwm_kb);

    addtiming_t a;
    printf("[3/4] add latency: %u per-call samples ...\n", ADD_SAMPLES);
    run_add_timing(&a);
    printf("  add ns p50=%.2f p99=%.2f p999=%.2f max=%.2f ; batch median=%.2f\n",
           a.p50, a.p99, a.p999, a.max_ns, a.batch_median_ns);

    ticktiming_t k;
    printf("[4/4] tick latency: %u samples under 1M load ...\n", TICK_SAMPLES);
    run_tick_timing(&k);
    printf("  tick ns p50=%.2f p99=%.2f p999=%.2f max=%.2f ; fired=%llu\n",
           k.p50_ns, k.p99_ns, k.p999_ns, k.max_ns,
           (unsigned long long)k.fired);

    int all_pass = c.g1_pass && m.pass && a.pass && k.pass && c.g5_pass;

    printf("\n-- gates --\n");
    char buf[160];
    snprintf(buf, sizeof buf, "seg_mismatch=%d edge_fail=%d mix_mm=%d",
             c.seg_mismatch_beats, c.edge_fail, c.mix_mismatches);
    print_gate_line("G1_any_grid_expires", c.g1_pass, buf, "all exact");
    snprintf(buf, sizeof buf, "%zu bytes (%.3f MiB)", m.wheel_bytes,
             (double)m.wheel_bytes / 1048576.0);
    print_gate_line("G2_memory_le_4MiB", m.pass, buf, "4194304 bytes");
    snprintf(buf, sizeof buf, "p99=%.2f ns batch=%.2f ns", a.p99,
             a.batch_median_ns);
    print_gate_line("G3_add_p99_le_100ns", a.pass, buf, "100 ns");
    snprintf(buf, sizeof buf, "p99=%.2f ns", k.p99_ns);
    print_gate_line("G4_tick_p99_le_5us", k.pass, buf, "5000 ns");
    snprintf(buf, sizeof buf, "le8_err=%d gt8_err=%d", c.le8_max_err,
             c.gt8_max_err);
    print_gate_line("G5_accuracy_consistent", c.g5_pass, buf, "both err=0");
    printf("ACCEPTANCE VERDICT: %s\n", all_pass ? "PASS (all five gates)"
                                                : "FAIL");

    write_json(json_path, &c, &m, &a, &k, all_pass);
    if (json_path)
        printf("wrote %s\n", json_path);
    return all_pass ? 0 : 1;
}
