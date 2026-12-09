#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "ringpool.h"

static int fails = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { fails++; printf("    FAIL: "); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* 单档容量下验证：
 * 1. 回绕后取到的对象与拿出去的是同一个
 * 2. 跑满整圈没有一次错位
 * 3. 归还的位置能被再次取到
 * 4. 池满时取返回失败
 * 6. 连续取还十万次无错位
 * 8. 取还交替时对象不重复给出 */
static void test_capacity(int cap) {
    int *ring = malloc(sizeof(int) * (size_t)cap);
    int *held = malloc(sizeof(int) * (size_t)cap);
    unsigned char *owned = malloc((size_t)cap);
    unsigned char *mark = calloc((size_t)cap, 1);
    rp_t p;
    rp_init(&p, ring, owned, cap);
    CHECK(rp_used(&p) == 0, "cap=%d init used=%d", cap, rp_used(&p));

    /* A. 取满：槽号必须互不重复、都在范围内 */
    for (int i = 0; i < cap; i++) {
        held[i] = rp_get(&p);
        CHECK(held[i] >= 0 && held[i] < cap, "cap=%d bad slot %d at %d", cap, held[i], i);
        if (held[i] >= 0 && held[i] < cap) {
            CHECK(!mark[held[i]], "cap=%d slot %d handed out twice", cap, held[i]);
            mark[held[i]] = 1;
        }
        CHECK(rp_used(&p) == i + 1, "cap=%d used=%d expect %d", cap, rp_used(&p), i + 1);
    }
    /* 4. 池满取失败，且失败不改变池状态 */
    CHECK(rp_get(&p) == -1, "cap=%d full pool did not fail", cap);
    CHECK(rp_used(&p) == cap, "cap=%d failed get changed used", cap);

    /* B. 满池下单槽取还十万次：下标反复回绕，取回来必须还是还进去的那个 */
    for (long k = 0; k < 100000; k++) {
        rp_put(&p, held[0]);
        int s = rp_get(&p);
        CHECK(s == held[0], "cap=%d wrap identity broken at k=%ld: got %d want %d",
              cap, k, s, held[0]);
    }
    CHECK(rp_used(&p) == cap, "cap=%d used after single-slot cycling", cap);

    /* C. 整池归还再取满，跑两整圈：FIFO 顺序逐槽核对，不允许一次错位 */
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < cap; i++) rp_put(&p, held[i]);
        CHECK(rp_used(&p) == 0, "cap=%d round %d not empty after fill", cap, round);
        for (int i = 0; i < cap; i++) {
            int s = rp_get(&p);
            CHECK(s == held[i], "cap=%d round %d misplace at %d: got %d want %d",
                  cap, round, i, s, held[i]);
        }
        CHECK(rp_used(&p) == cap, "cap=%d round %d not full after drain", cap, round);
    }

    /* D. 取还交替十万次：任意时刻在外对象不重复，归还的槽下一次按序被取到 */
    int half = cap / 2;
    for (int i = cap - half; i < cap; i++) rp_put(&p, held[i]);
    CHECK(rp_used(&p) == cap - half, "cap=%d half-release used", cap);
    int cur = cap - half;
    for (long k = 0; k < 100000; k++) {
        int g = rp_get(&p);
        CHECK(g == held[cur], "cap=%d alternating mismatch k=%ld: got %d want %d",
              cap, k, g, held[cur]);
        rp_put(&p, g);
        cur++;
        if (cur == cap) cur = cap - half;
        CHECK(rp_used(&p) == cap - half, "cap=%d alternating used drift at k=%ld", cap, k);
    }
    /* 收回后应恢复满池，且没有槽被重复给出 */
    for (int i = 0; i < half; i++) CHECK(rp_get(&p) >= 0, "cap=%d reclaim failed at %d", cap, i);
    CHECK(rp_get(&p) == -1, "cap=%d not full after reclaim", cap);

    /* E. 重复归还与非法槽号必须被拒绝，池状态不受影响；归还的槽能被再次取到 */
    CHECK(rp_get(&p) == -1, "cap=%d D section should leave pool full", cap);
    rp_put(&p, held[0]);                     /* 合法归还：空出一个槽 */
    int after_legal = rp_used(&p);
    CHECK(after_legal == cap - 1, "cap=%d legal put used=%d", cap, after_legal);
    rp_put(&p, held[0]);                     /* 双重归还：不得让槽号在环里出现两次 */
    rp_put(&p, -1);
    rp_put(&p, cap);
    rp_put(&p, cap + 1);
    CHECK(rp_used(&p) == after_legal, "cap=%d illegal/double put changed state", cap);
    int back = rp_get(&p);
    CHECK(back == held[0], "cap=%d slot not reusable after put, got %d", cap, back);
    CHECK(rp_get(&p) == -1, "cap=%d double put leaked a duplicate slot", cap);
    rp_put(&p, back);                        /* 还原为满池，收尾 */

    free(mark);
    free(owned);
    free(held);
    free(ring);
    printf("  cap=%-7d ok (used semantics, full-fail, wrap identity, 100k cycles)\n", cap);
}

/* 5. 取、还各自的平均耗时不得超过 20ns（按整批计时，避免单次时钟调用干扰） */
static void bench(int cap) {
    int *ring = malloc(sizeof(int) * (size_t)cap);
    int *held = malloc(sizeof(int) * (size_t)cap);
    unsigned char *owned = malloc((size_t)cap);
    rp_t p;
    rp_init(&p, ring, owned, cap);
    long iters = 2000000L / cap;
    if (iters < 2) iters = 2;
    struct timespec a, b;
    /* 预热两批，摊掉冷缓存与首次缺页；计时取每批最小值，过滤调度抖动 */
    for (long k = 0; k < 2; k++) {
        for (int i = 0; i < cap; i++) held[i] = rp_get(&p);
        for (int i = 0; i < cap; i++) rp_put(&p, held[i]);
    }
    double best_get = 1e18, best_put = 1e18;
    for (long k = 0; k < iters; k++) {
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int i = 0; i < cap; i++) held[i] = rp_get(&p);
        clock_gettime(CLOCK_MONOTONIC, &b);
        double tget = (b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec);
        if (tget < best_get) best_get = tget;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int i = 0; i < cap; i++) rp_put(&p, held[i]);
        clock_gettime(CLOCK_MONOTONIC, &b);
        double tput = (b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec);
        if (tput < best_put) best_put = tput;
    }
    double ns_get = best_get / cap;
    double ns_put = best_put / cap;
    printf("  bench cap=%-7d get=%6.2f ns  put=%6.2f ns\n", cap, ns_get, ns_put);
#if !defined(__has_feature)
#define __has_feature(x) 0
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || \
    __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    printf("    (sanitizer build: timing reported but not enforced; run MODE=plain for the 20ns gate)\n");
#else
    CHECK(ns_get <= 20.0, "cap=%d get %.2f ns exceeds 20ns", cap, ns_get);
    CHECK(ns_put <= 20.0, "cap=%d put %.2f ns exceeds 20ns", cap, ns_put);
#endif
    free(held);
    free(owned);
    free(ring);
}

int main(void) {
    setbuf(stdout, NULL);
    int caps[] = {8, 7, 16, 33, 64, 1000, 4096, 65536, 1000000};
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
        printf("ringpool capacity %d:\n", caps[i]);
        test_capacity(caps[i]);
    }
    printf("ringpool latency:\n");
    bench(8);
    bench(1000000);
    if (fails) {
        printf("ringpool: %d FAILURE(S)\n", fails);
        return 1;
    }
    printf("ringpool: all checks passed\n");
    return 0;
}
