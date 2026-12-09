#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include "hashavl.h"

static hv_t h;
static int fails = 0;

#define CHECK(cond, msg) do { \
    if (cond) printf("ok: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

/* 插入 0..n-1 并逐个查回，返回查不到的个数 */
static int miss_after_fill(int n) {
    hv_init(&h);
    for (int i = 0; i < n; i++) hv_put(&h, i);
    int miss = 0;
    for (int i = 0; i < n; i++) if (!hv_has(&h, i)) miss++;
    hv_free(&h);
    return miss;
}

/* 哈希均匀性：n 个键散到 bins 个固定分桶，相对均值的最大偏差 */
static double hash_deviation(int n, int bins, unsigned shift) {
    static int cnt[1 << 16];
    for (int i = 0; i < bins; i++) cnt[i] = 0;
    for (int i = 0; i < n; i++)
        cnt[((uint32_t)i * 2654435761u) >> shift]++;
    double avg = (double)n / bins, worst = 0;
    for (int i = 0; i < bins; i++) {
        double d = cnt[i] > avg ? (cnt[i] - avg) / avg : (avg - cnt[i]) / avg;
        if (d > worst) worst = d;
    }
    return worst;
}

int main(void) {
    setbuf(stdout, NULL);

    /* 原有用例：128 个键一个不丢 */
    hv_init(&h);
    for (int i = 0; i < 128; i++) hv_put(&h, i * 7);
    int miss = 0;
    for (int i = 0; i < 128; i++) if (!hv_has(&h, i * 7)) miss++;
    printf("hashavl: 128 keys miss=%d\n", miss);
    CHECK(miss == 0, "128 keys all found");
    hv_free(&h);

    /* 负数键 */
    hv_init(&h);
    hv_put(&h, -5);
    printf("hashavl: negative key found=%d\n", hv_has(&h, -5));
    CHECK(hv_has(&h, -5), "negative key found");
    for (int i = 0; i < 1000; i++) hv_put(&h, -i);
    int nmiss = 0;
    for (int i = 0; i < 1000; i++) if (!hv_has(&h, -i)) nmiss++;
    CHECK(nmiss == 0, "1000 negative keys all found");
    hv_free(&h);

    /* 同一个键插两次只占一条 */
    hv_init(&h);
    hv_put(&h, 42);
    hv_put(&h, 42);
    CHECK(h.used == 1, "duplicate key stored once");
    hv_free(&h);

    /* 连续插一万个键之后每个都查得到 */
    CHECK(miss_after_fill(10000) == 0, "10k inserts all found");

    /* 容量从 16 到一百万每一档：全查到 + 去重 */
    int tiers[] = {16, 256, 4096, 65536, 1000000};
    for (unsigned t = 0; t < sizeof tiers / sizeof *tiers; t++) {
        int n = tiers[t];
        char buf[64];
        snprintf(buf, sizeof buf, "tier %d: all found", n);
        CHECK(miss_after_fill(n) == 0, buf);
        hv_init(&h);
        for (int i = 0; i < n; i++) hv_put(&h, i);
        for (int i = 0; i < n; i++) hv_put(&h, i); /* 再插一遍 */
        snprintf(buf, sizeof buf, "tier %d: dedup holds", n);
        CHECK((int)h.used == n, buf);
        hv_free(&h);
    }

    /* 分布偏差不超过三成（1M 键 / 4096 分桶，每桶约 244 个） */
    double dev = hash_deviation(1 << 20, 4096, 32 - 12);
    printf("hashavl: bucket deviation=%.4f\n", dev);
    CHECK(dev <= 0.30, "bucket deviation within 30%");

    /* 单次查询耗时（参考值，随机器波动，只打印不判定） */
    hv_init(&h);
    for (int i = 0; i < 100000; i++) hv_put(&h, i);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    long total = 0;
    for (int r = 0; r < 10; r++)
        for (int i = 0; i < 100000; i++) total += hv_has(&h, i);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ns = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / 1e6;
    printf("hashavl: avg lookup %.1f ns (target <=50ns, found=%ld)\n", ns, total);
    hv_free(&h);

    printf(fails ? "hashavl: %d FAILURES\n" : "hashavl: all checks passed\n", fails);
    return fails ? 1 : 0;
}
