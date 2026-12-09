/*
 * 基线复现：用任务的 36 万键口径压测仓库提交版本的 bloomring
 * （源码原样保存在 acceptance/buggy/legacy/，BBITS=256 的 32 字节位图）。
 *
 * 编译（见 run_acceptance.sh）：
 *   gcc -O2 -Iacceptance/buggy/legacy \
 *       acceptance/repro_legacy_stress.c acceptance/buggy/legacy/bloomring.c \
 *       -o build/bench/repro_legacy
 *
 * 预期：256 bit 位图在几十次插入后即饱和，36 万键时 FPR≈100%，
 * 远不满足 G1(<=1%)/G2 之外的任何容量要求 —— 这是“线上组件不堪用”的基线证据。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>

#include "bloomring.h" /* 基线头：acceptance/buggy/legacy/bloomring.h */

#define N_INSERT 360000u
#define N_PROBE  2000000u
#define N_CURVE  500000u
#define PROBE_BASE (1u << 20)

int main(void) {
    setbuf(stdout, NULL);
    bloom_t b;
    bloom_init(&b, 8);

    static const unsigned checkpoints[] = {10000, 100000, 360000};
    unsigned inserted = 0;
    for (unsigned c = 0; c < sizeof(checkpoints) / sizeof(checkpoints[0]); ++c) {
        unsigned n = checkpoints[c];
        for (; inserted < n; ++inserted) bloom_add(&b, inserted);
        unsigned fp = 0;
        for (unsigned i = 0; i < N_CURVE; ++i)
            fp += (unsigned)bloom_maybe(&b, PROBE_BASE + i);
        printf("legacy(BBITS=%d) n=%6u  FPR=%7.2f%%  (fp=%u/%u)\n",
               BBITS, n, 100.0 * (double)fp / (double)N_CURVE, fp, N_CURVE);
    }

    unsigned fp = 0;
    for (unsigned i = 0; i < N_PROBE; ++i)
        fp += (unsigned)bloom_maybe(&b, PROBE_BASE + i);
    printf("legacy final: n=%u probes=%u fp=%u FPR=%.3f%% bitmap_bytes=%d\n",
           N_INSERT, N_PROBE, fp, 100.0 * (double)fp / (double)N_PROBE,
           BBITS / 8);
    printf("BASELINE RESULT: %s (the shipped component cannot meet G1)\n",
           (double)fp / (double)N_PROBE > 0.01 ? "FAIL-AS-EXPECTED"
                                               : "UNEXPECTED-PASS");
    return 0;
}
