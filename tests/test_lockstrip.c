#include <limits.h>
#include <stdio.h>
#include <time.h>
#include "lockstrip.h"

static int fails = 0;
static void check(int cond, const char *what, int key, int got) {
    if (!cond) {
        printf("lockstrip: FAIL %s key=%d stripe=%d\n", what, key, got);
        fails++;
    }
}

/* 旧实现（正数键）用于确认正数键段号不变 */
static int ref_stripe(int key, int n) { return key % n; }

static unsigned xorshift(unsigned *s) {
    unsigned x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *s = x;
}

/* 一条要求：段号落在 [0, n)，负数键非负，正数键不变，同键同段 */
static void check_props(int n, const char *tag) {
    int edge[] = { INT_MIN, INT_MIN + 1, -65536, -65535, -1, 0, 1,
                   65535, 65536, INT_MAX };
    for (unsigned i = 0; i < sizeof edge / sizeof edge[0]; i++) {
        int k = edge[i];
        int s = lock_stripe_n(k, n);
        check(s >= 0 && s < n, tag, k, s);
        check(lock_stripe_n(k, n) == s, tag, k, s);
        if (k > 0) check(s == ref_stripe(k, n), tag, k, s);
    }
    unsigned seed = 2463534242u ^ (unsigned)n;
    for (int i = 0; i < 256; i++) {
        int k = (int)xorshift(&seed);
        int s = lock_stripe_n(k, n);
        check(s >= 0 && s < n, tag, k, s);
        check(lock_stripe_n(k, n) == s, tag, k, s);
        if (k > 0) check(s == ref_stripe(k, n), tag, k, s);
    }
}

/* 单次调用耗时：取 5 批中最快一批，避免调度抖动 */
static double stripe_ns(int n) {
    const int batch = 1000000;
    double best = 1e30;
    for (int b = 0; b < 5; b++) {
        struct timespec t0, t1;
        volatile unsigned sink = 0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int i = 0; i < batch; i++) sink += lock_stripe(i * 2654435761u);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ns = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / batch;
        if (ns < best) best = ns;
    }
    (void)n;
    return best;
}

int main(void) {
    setbuf(stdout, NULL);

    /* 正数键段号不变（与旧公式一致），负数键落在 [0, LS) */
    printf("lockstrip: key=17 -> %d (old %d)\n", lock_stripe(17), ref_stripe(17, LS));
    printf("lockstrip: key=-17 -> %d ok=%d\n", lock_stripe(-17), stripe_ok(-17));
    check(lock_stripe(17) == ref_stripe(17, LS), "positive-unchanged", 17, lock_stripe(17));
    check(stripe_ok(-17), "negative-in-range", -17, lock_stripe(-17));
    check(lock_stripe(INT_MIN) >= 0 && lock_stripe(INT_MIN) < LS,
          "intmin-in-range", INT_MIN, lock_stripe(INT_MIN));
    check(stripe_ok(INT_MIN), "intmin-ok", INT_MIN, lock_stripe(INT_MIN));

    /* 一百万个随机键，正负混合，段号全在范围内且同键同段 */
    unsigned seed = 0x9e3779b9u;
    int neg = 0, pos = 0;
    for (int i = 0; i < 1000000; i++) {
        int k = (int)xorshift(&seed);
        int s = lock_stripe(k);
        check(s >= 0 && s < LS, "random-in-range", k, s);
        check(lock_stripe(k) == s, "random-deterministic", k, s);
        if (k < 0) neg++; else pos++;
    }
    printf("lockstrip: 1M random keys neg=%d pos=%d all in [0,%d)\n", neg, pos, LS);

    /* 段数 8..65536 每一档都满足前四条 */
    for (int n = 8; n <= 65536; n++) check_props(n, "stripe-count");
    printf("lockstrip: stripe counts 8..65536 checked\n");

    /* 单次计算不超过 5 纳秒 */
    double ns = stripe_ns(LS);
    printf("lockstrip: %.2f ns/call (limit 5)\n", ns);
    check(ns <= 5.0, "latency", 0, (int)(ns * 100));

    printf("lockstrip: fails=%d\n", fails);
    return fails ? 1 : 0;
}
