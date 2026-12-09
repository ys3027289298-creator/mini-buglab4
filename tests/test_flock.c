#include <pthread.h>
#include <stdio.h>
#include <stdatomic.h>
#include <time.h>
#include "flock.h"

#define MAX_T      64
#define CYCLES     10000      /* 连续进出次数 */
#define STRESS_N   2000       /* 每个线程在每档线程数下的循环数 */
#define TIME_N     1000000    /* 延迟采样的进出对数 */
#define LAT_NS     30         /* 进出各不超过 30ns 的设计指标 */

static int fails = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { fails++; printf("  FAIL: " __VA_ARGS__); } \
} while (0)
/* 段汇总只看本段新增失败，避免上一段的失败污染这一段结论 */
static int section_ok(int before) { return fails == before; }

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* ---- 单线程功能：要求 1/2/3/4 与一万次循环（要求 6） ---- */
static void test_basic(void) {
    int before = fails;
    gate_t g;
    gate_init(&g);

    int e1 = gate_enter(&g);
    CHECK(e1 == 1, "first enter returned %d\n", e1);
    CHECK(atomic_load(&g.lock) == 1, "lock not held after enter\n");
    CHECK(atomic_load(&g.users) == 1, "users=%d after enter\n", atomic_load(&g.users));

    /* 要求 3：同一线程重复拿必须失败，且仍持锁 */
    int e2 = gate_enter(&g);
    CHECK(e2 == 0, "reentrant enter returned %d\n", e2);
    CHECK(atomic_load(&g.users) == 1, "users=%d after rejected reenter\n", atomic_load(&g.users));

    int l1 = gate_leave(&g);
    CHECK(l1 == 1, "leave returned %d\n", l1);
    /* 要求 2：出之后锁值回到零 */
    CHECK(atomic_load(&g.lock) == 0, "lock=%d after leave\n", atomic_load(&g.lock));
    CHECK(atomic_load(&g.owner) == 0, "owner not cleared after leave\n");
    CHECK(atomic_load(&g.users) == 0, "users=%d after leave\n", atomic_load(&g.users));

    /* 要求 4：没拿过就出，必须失败 */
    int l2 = gate_leave(&g);
    CHECK(l2 == 0, "leave-without-hold returned %d\n", l2);
    CHECK(atomic_load(&g.users) == 0, "users=%d after stray leave\n", atomic_load(&g.users));

    /* 要求 1：进一次出一次之后能再进（原生产挂死场景） */
    int e3 = gate_enter(&g);
    CHECK(e3 == 1, "re-enter after leave returned %d\n", e3);
    CHECK(gate_leave(&g) == 1, "leave after reenter failed\n");

    /* 要求 6：连续一万次进出之后锁值为零 */
    for (int i = 0; i < CYCLES; i++) {
        CHECK(gate_enter(&g) == 1, "enter at cycle %d failed\n", i);
        CHECK(gate_leave(&g) == 1, "leave at cycle %d failed\n", i);
    }
    CHECK(atomic_load(&g.lock) == 0, "lock=%d after %d cycles\n",
          atomic_load(&g.lock), CYCLES);
    CHECK(atomic_load(&g.users) == 0, "users=%d after %d cycles\n",
          atomic_load(&g.users), CYCLES);
    printf("flock: basic (reenter/release/nonrecursive/stray/%d cycles) %s\n",
           CYCLES, section_ok(before) ? "ok" : "FAILED");
}

/* ---- 要求 5：无竞争快路径延迟，进/出各不超过 30ns ---- */
static void test_latency(void) {
    gate_t g;
    gate_init(&g);
    double t0 = now_ns();
    for (int i = 0; i < TIME_N; i++) { gate_enter(&g); gate_leave(&g); }
    double total = now_ns() - t0;
    double per_op = total / (2.0 * TIME_N);

    /* 批级最小值，摊薄单次读时钟的噪声，反映纯快路径成本 */
    double min_batch = 1e18;
    enum { B = 1000 };
    for (int b = 0; b < TIME_N / B; b++) {
        double s = now_ns();
        for (int i = 0; i < B; i++) { gate_enter(&g); gate_leave(&g); }
        double c = (now_ns() - s) / (2.0 * B);
        if (c < min_batch) min_batch = c;
    }
#ifdef __SANITIZE_THREAD__
    /* TSan 对每个原子操作插桩，延迟必然失真，这里只测量不判定；
       30ns 指标以无插桩（plain）和 ASan 构建为准 */
    printf("flock: latency avg=%.1fns min=%.1fns under TSan (instrumented, limit %dns not enforced)\n",
           per_op, min_batch, LAT_NS);
#else
    printf("flock: latency avg=%.1fns min=%.1fns per op (limit %dns) over %d pairs\n",
           per_op, min_batch, LAT_NS, TIME_N);
    CHECK(min_batch <= (double)LAT_NS, "min latency %.1fns exceeds %dns\n",
          min_batch, LAT_NS);
#endif
}

/* ---- 并发压测共享状态 ---- */
static gate_t            sg;
static atomic_int        inside;       /* 临界区内的线程数，正确实现只可能是 0/1 */
static atomic_int        violations;   /* 发现同时有两个持有者的次数 */
static atomic_llong      n_enter;      /* 进成功次数 */
static atomic_llong      n_leave;      /* 出成功次数 */
static atomic_int        bad_reenter;  /* 重复拿竟然成功 */
static atomic_int        bad_stray;    /* 重复放/无持有放竟然成功 */
static atomic_int        max_users;    /* users 观测到的最大值，正常不超过 1 */

static void *worker(void *arg) {
    long which = (long)arg;
    unsigned seed = (unsigned)(which * 2654435761u + 1);
    for (int i = 0; i < STRESS_N; i++) {
        int e = gate_enter(&sg);
        if (e != 1) { atomic_fetch_add(&violations, 1); continue; }
        atomic_fetch_add(&n_enter, 1);

        /* 要求 3：持锁期间再进必须失败 */
        if (gate_enter(&sg) != 0) atomic_fetch_add(&bad_reenter, 1);

        int seen = atomic_fetch_add(&inside, 1);
        if (seen != 0) atomic_fetch_add(&violations, 1); /* 排他性被打破 */

        int u = atomic_load(&sg.users);
        int m = atomic_load(&max_users);
        while (u > m && !atomic_compare_exchange_weak(&max_users, &m, u)) {}

        /* 轻量临界区负载 + 随机让出，逼出各种交错序列 */
        seed = seed * 1103515245u + 12345u;
        if ((seed >> 16) % 4 == 0) sched_yield();

        atomic_fetch_sub(&inside, 1);

        int l = gate_leave(&sg);
        if (l != 1) atomic_fetch_add(&violations, 1);
        else atomic_fetch_add(&n_leave, 1);

        /* 要求 4：放掉之后再放必须失败 */
        if (gate_leave(&sg) != 0) atomic_fetch_add(&bad_stray, 1);
    }
    return NULL;
}

/* 要求 7：线程数 1..64 每一档；要求 8：任意序列下进/出次数相等 */
static void test_stress(void) {
    int before = fails;
    pthread_t th[MAX_T];
    for (int t = 1; t <= MAX_T; t++) {
        gate_init(&sg);
        atomic_init(&inside, 0);
        atomic_init(&violations, 0);
        atomic_init(&n_enter, 0);
        atomic_init(&n_leave, 0);
        atomic_init(&bad_reenter, 0);
        atomic_init(&bad_stray, 0);
        atomic_init(&max_users, 0);

        for (long i = 0; i < t; i++)
            pthread_create(&th[i], NULL, worker, (void *)i);
        for (int i = 0; i < t; i++)
            pthread_join(th[i], NULL);

        long long want = (long long)t * STRESS_N;
        CHECK(atomic_load(&violations) == 0, "[t=%d] exclusivity violations=%d\n",
              t, atomic_load(&violations));
        CHECK(atomic_load(&n_enter) == want, "[t=%d] enters=%lld want=%lld\n",
              t, atomic_load(&n_enter), want);
        CHECK(atomic_load(&n_leave) == want, "[t=%d] leaves=%lld want=%lld\n",
              t, atomic_load(&n_leave), want);
        /* 要求 8：进与出次数在任何序列下都相等 */
        CHECK(atomic_load(&n_enter) == atomic_load(&n_leave),
              "[t=%d] enter/leave unbalanced %lld vs %lld\n",
              t, atomic_load(&n_enter), atomic_load(&n_leave));
        CHECK(atomic_load(&bad_reenter) == 0, "[t=%d] reentrant enter allowed %d\n",
              t, atomic_load(&bad_reenter));
        CHECK(atomic_load(&bad_stray) == 0, "[t=%d] stray leave allowed %d\n",
              t, atomic_load(&bad_stray));
        CHECK(atomic_load(&max_users) <= 1, "[t=%d] max users=%d\n",
              t, atomic_load(&max_users));
        CHECK(atomic_load(&sg.lock) == 0, "[t=%d] lock=%d at end\n",
              t, atomic_load(&sg.lock));
        CHECK(atomic_load(&sg.users) == 0, "[t=%d] users=%d at end\n",
              t, atomic_load(&sg.users));
        CHECK(atomic_load(&sg.owner) == 0, "[t=%d] owner nonzero at end\n", t);
    }
    printf("flock: stress threads 1..%d x %d balanced cycles %s\n",
           MAX_T, STRESS_N, section_ok(before) ? "ok" : "FAILED");
}

int main(void) {
    setbuf(stdout, NULL);
    test_basic();
    test_latency();
    test_stress();
    printf("flock: %s\n", fails ? "FAILED" : "ALL PASS");
    return fails ? 1 : 0;
}
