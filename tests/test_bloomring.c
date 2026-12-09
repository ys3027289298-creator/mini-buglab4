/*
 * bloomring 功能与口径回归测试（由 Makefile 构建，ASan/UBSan/TSan 均可跑）。
 *
 * 覆盖：
 *   - 旧调用方式 bloom_init(&b, 8) + bloom_add/bloom_maybe 签名不变；
 *   - 布隆过滤器无假阴性（已插入键必须全部命中）；
 *   - 36 万键规模下假阳性率 <= 1%（G1），位图 = 512 KiB <= 1 MiB（G2）；
 *   - 同一批键建两个过滤器，位图逐位相同 => 两遍 FPR 偏差为 0（G5 的
 *     确定性基础；计时口径 G3/G4 由 acceptance/bloom_accept.c 测量）；
 *   - bloom_init_static 零分配路径与参数校验；bloom_free 幂等安全。
 *
 * 计时指标不在此测试中测量：Sanitizer 插桩下的纳秒数没有意义。
 */
#include <stdio.h>
#include <string.h>

#include "bloomring.h"

#define N_MAIN       360000u
#define N_PROBE      1000000u
#define PROBE_BASE   (1u << 20) /* 1048576 > N_MAIN，与插入键 [0,N) 不相交 */
#define FPR_LIMIT    0.01       /* G1：1% */

static int g_failures = 0;

static void check(int cond, const char *what) {
    if (!cond) {
        printf("  FAIL: %s\n", what);
        g_failures++;
    }
}

int main(void) {
    setbuf(stdout, NULL);

    /* ---- 1. 旧 API 冒烟 + 无假阴性 + 小规模 FPR ---- */
    {
        bloom_t b;
        bloom_init(&b, 8); /* 仓库原有测试的调用方式 */
        check(b.bm != NULL, "bloom_init allocates bitmap");
        check(b.k == 8, "k preserved as 8");
        check(bloom_bytes(&b) == BLOOM_DEFAULT_BYTES,
              "default bitmap is 512 KiB");
        check(bloom_bytes(&b) <= (size_t)1 << 20, "bitmap <= 1 MiB (G2)");

        const unsigned N = 2000;
        for (unsigned i = 0; i < N; ++i) bloom_add(&b, i);
        for (unsigned i = 0; i < N; ++i)
            check(bloom_maybe(&b, i) == 1, "inserted key must hit (no false negative)");

        unsigned fp = 0;
        const unsigned P = 20000;
        for (unsigned i = 0; i < P; ++i)
            fp += (unsigned)bloom_maybe(&b, PROBE_BASE + i);
        check(fp <= 20, "small-scale FPR negligible (<=20/20000)");
        printf("bloomring smoke: added=%u probes=%u false_positive=%u\n",
               N, P, fp);
        bloom_free(&b);
        bloom_free(&b); /* 重复释放必须安全 */
    }

    /* k 钳制 */
    {
        bloom_t b;
        bloom_init(&b, 0);
        check(b.k == BLOOM_DEFAULT_K, "k<=0 clamps to default 8");
        bloom_free(&b);
        bloom_init(&b, 999);
        check(b.k == BLOOM_MAX_K, "k>32 clamps to 32");
        bloom_free(&b);
    }

    /* ---- 2. 36 万键 G1 + 确定性 G5（位图逐位一致） ---- */
    {
        bloom_t a, c;
        bloom_init(&a, BLOOM_DEFAULT_K);
        bloom_init(&c, BLOOM_DEFAULT_K);
        check(a.m_bits == BLOOM_DEFAULT_M_BITS, "geometry m=2^22");

        for (unsigned i = 0; i < N_MAIN; ++i) {
            bloom_add(&a, i);
            bloom_add(&c, i); /* 同一批键的第二遍 */
        }

        check(memcmp(a.bm, c.bm, bloom_bytes(&a)) == 0,
              "two runs on same key batch produce bit-identical bitmaps");

        for (unsigned i = 0; i < N_MAIN; ++i)
            if (!bloom_maybe(&a, i)) {
                check(0, "360k inserted keys all hit");
                break;
            }

        unsigned fp1 = 0, fp2 = 0;
        for (unsigned i = 0; i < N_PROBE; ++i) {
            unsigned k = PROBE_BASE + i;
            fp1 += (unsigned)bloom_maybe(&a, k);
            fp2 += (unsigned)bloom_maybe(&c, k);
        }
        double fpr1 = (double)fp1 / (double)N_PROBE;
        double fpr2 = (double)fp2 / (double)N_PROBE;
        double d = fpr1 - fpr2;
        double delta_pp = (d < 0 ? -d : d) * 100.0;
        printf("bloomring 360k: fp_run1=%u fpr1=%.4f%%  fp_run2=%u fpr2=%.4f%%  "
               "delta=%.4f pp  set_bits=%llu  bitmap=%zu bytes\n",
               fp1, fpr1 * 100.0, fp2, fpr2 * 100.0, delta_pp,
               (unsigned long long)bloom_popcount(&a), bloom_bytes(&a));

        check(fp1 == fp2, "two runs give identical FP counts");
        check(fpr1 <= FPR_LIMIT, "G1 FPR <= 1% at 360k");
        check(delta_pp <= 0.2, "G5 run-to-run delta <= 0.2 pp");

        bloom_free(&a);
        bloom_free(&c);
    }

    /* ---- 3. 静态存储路径 + 参数校验 ---- */
    {
        static unsigned char storage[1u << 16]; /* 64 KiB，对应 m=2^19 bit */
        bloom_t s;
        int rc = bloom_init_static(&s, storage, sizeof storage, 7, 1u << 19,
                                   BLOOM_DEFAULT_SEED);
        check(rc == 0, "bloom_init_static accepts adequate storage");
        check(s.owned == 0 && s.bm == storage, "static storage not owned");
        check(bloom_bytes(&s) == (size_t)(1u << 16), "static geometry bytes");
        for (unsigned i = 1000; i < 1100; ++i) bloom_add(&s, i);
        int ok = 1;
        for (unsigned i = 1000; i < 1100; ++i) ok &= bloom_maybe(&s, i);
        check(ok, "static bloom works");
        bloom_free(&s); /* 不应释放静态存储 */

        bloom_t bad;
        check(bloom_init_static(&bad, storage, 10, 8, 1u << 19,
                                BLOOM_DEFAULT_SEED) == -1,
              "undersized storage rejected");
        check(bloom_init_static(&bad, storage, sizeof storage, 8, 12345,
                                BLOOM_DEFAULT_SEED) == -1,
              "non-power-of-two m_bits rejected");
        check(bloom_init_static(NULL, storage, sizeof storage, 8,
                                1u << 19, BLOOM_DEFAULT_SEED) == -1,
              "NULL bloom rejected");
    }

    if (g_failures) {
        printf("bloomring: %d CHECK(S) FAILED\n", g_failures);
        return 1;
    }
    printf("bloomring: ALL FUNCTIONAL CHECKS PASSED\n");
    return 0;
}
