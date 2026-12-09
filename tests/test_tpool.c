/*
 * tpool 线程池接单准入的仓库测试。
 *
 * 覆盖题面八项指标在仓库测试层面的全部口径：
 *   - 四线程接二十单：恰好四单立即接单，十六单排队（事故复现）
 *   - 线程数 4..64 每一档：立即接单数与 busy 都不超过线程数
 *   - 接单数 N=1..10000 每一档：容量边界、排队数、恒等记账、
 *     全部完成后空槽可以再接新单
 *   - 一万单突发：接单计数与完成计数之和不超过线程数
 *   - 多线程并发提交/完成压力下记账恒等式与 TSan 干净
 *   - 优化构建中单次接单批量均值 <= 30ns（sanitizer/-O0 下只打印）
 *
 * 任何断言失败都会让进程以非零状态退出。
 */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>

#include "tpool.h"

static int g_checks;
static int g_failures;

static void check(int cond, const char *fmt, ...) {
    g_checks++;
    if (cond) return;
    g_failures++;
    printf("  FAIL: ");
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

static int sanitizer_build(void) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    return 1;
#elif defined(__has_feature)
    return __has_feature(address_sanitizer) || __has_feature(thread_sanitizer);
#else
    return 0;
#endif
}

#if defined(__OPTIMIZE__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#  define TP_TIMING_GATE 1
#else
#  define TP_TIMING_GATE 0
#endif

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* 单线程静止阶段直接读字段的一致性校验（调用与读取在同一线程，
 * 互斥锁的解锁/加锁构成先后关系）。 */
static int invariants_hold(const tp_t *t) {
    return t->workers > 0 &&
           t->busy >= 0 && t->busy <= t->workers &&
           t->queued >= 0 && t->accepted >= 0 && t->completed >= 0 &&
           t->tasks == t->accepted + t->queued &&
           t->accepted == t->busy + t->completed;
}

static void drain_all(tp_t *t, int total) {
    for (int i = 0; i < total; i++) tp_done(t);
}

/* 事故复现：W=4，连续提交 20 单。 */
static void test_incident_repro(void) {
    printf("[t1] incident repro: W=4, submit 20\n");
    tp_t t;
    tp_init(&t, 4);

    int accepted_returns = 0;
    for (int i = 0; i < 20; i++) accepted_returns += tp_submit(&t);

    check(accepted_returns == 4, "successful accepts=%d expected 4", accepted_returns);
    check(t.busy == 4, "busy=%d expected 4", t.busy);
    check(t.queued == 16, "queued=%d expected 16", t.queued);
    check(t.tasks == 20, "total tasks=%d expected 20", t.tasks);
    check(t.accepted == 4, "cumulative accepted=%d expected 4", t.accepted);
    check(t.completed == 0, "completed=%d expected 0", t.completed);
    check(invariants_hold(&t), "accounting invariants broken");
    /* FIFO 队列里依次是第 5..20 单（序号即提交序号）。 */
    check(t.q_ids[0] == 5 && t.q_ids[15] == 20,
          "queue ring content first=%d last=%d expected 5/20", t.q_ids[0], t.q_ids[15]);

    /* 完成 16 个在跑周期：前 16 次 done 每次提升一个队首，队列清空。 */
    for (int k = 1; k <= 16; k++) {
        tp_done(&t);
        int consumed = t.q_ids[(t.q_head - 1) & (TPQ_CAP - 1)];
        check(consumed == 4 + k, "promotion #%d consumed order id=%d expected %d",
              k, consumed, 4 + k);
        check(t.busy == 4, "after promotion #%d busy=%d expected 4", k, t.busy);
        check(t.queued == 16 - k, "after promotion #%d queued=%d expected %d",
              k, t.queued, 16 - k);
    }
    check(t.queued == 0 && t.accepted == 20 && t.completed == 16,
          "after 16 promotions Q=%d A=%d C=%d", t.queued, t.accepted, t.completed);
    /* 槽里还剩 4 个在跑订单，再完成 4 次全部清空。 */
    drain_all(&t, 4);
    check(t.busy == 0 && t.queued == 0 && t.completed == 20 && t.accepted == 20,
          "drained state B=%d Q=%d C=%d A=%d", t.busy, t.queued, t.completed, t.accepted);
    check(invariants_hold(&t), "invariants after drain");
    tp_destroy(&t);

    /* 非法参数与零线程池：不记账、不崩溃。 */
    check(tp_submit(NULL) == 0, "NULL pool submit returns 0");
    tp_t z;
    tp_init(&z, 0);
    check(tp_submit(&z) == 0, "workers=0 submit returns 0");
    check(z.tasks == 0 && z.busy == 0 && z.queued == 0, "zero-worker pool stays zero");
    tp_done(&z);
    check(z.busy == 0 && z.completed == 0, "done on empty zero-worker pool is no-op");
    tp_destroy(&z);
}

/* 指标 1/2/6 的仓库内版本：W=4..64 每一档容量闸门。 */
static void test_worker_sweep(void) {
    printf("[t2] worker sweep W=4..64 (cap + queue + reuse promotion)\n");
    tp_t t;
    for (int w = 4; w <= 64; w++) {
        tp_init(&t, w);
        int burst = 2 * w + 10;
        int accepted_returns = 0;
        int queued_returns = 0;
        for (int i = 0; i < burst; i++) {
            int r = tp_submit(&t);
            accepted_returns += r;
            if (r == 0) queued_returns++;
        }
        check(accepted_returns == w, "W=%d accepted returns=%d expected %d",
              w, accepted_returns, w);
        check(queued_returns == burst - w, "W=%d queued returns=%d expected %d",
              w, queued_returns, burst - w);
        check(t.busy == w, "W=%d busy=%d expected %d", w, t.busy, w);
        check(t.queued == burst - w, "W=%d queued=%d expected %d", w, t.queued, burst - w);
        check(t.accepted == w && t.tasks == burst && t.completed == 0,
              "W=%d counters A=%d S=%d C=%d", w, t.accepted, t.tasks, t.completed);
        check(invariants_hold(&t), "W=%d invariants", w);

        /* 一个完成释放槽位并提升一个排队订单：容量始终封顶。 */
        tp_done(&t);
        check(t.busy == w, "W=%d busy after done=%d expected %d", w, t.busy, w);
        check(t.queued == burst - w - 1, "W=%d queued after done=%d expected %d",
              w, t.queued, burst - w - 1);
        check(t.accepted == w + 1 && t.completed == 1,
              "W=%d promoted A=%d C=%d", w, t.accepted, t.completed);
        check(invariants_hold(&t), "W=%d invariants after done", w);
        tp_destroy(&t);
    }
}

/* 指标 3：队列无积压时，完成后空出的槽位立刻能接新单（千轮）。 */
static void test_slot_reuse(void) {
    printf("[t3] slot reuse after completion (1000 rounds, W=4)\n");
    tp_t t;
    tp_init(&t, 4);
    for (int k = 0; k < 4; k++) check(tp_submit(&t) == 1, "initial fill %d", k);
    check(t.busy == 4 && t.queued == 0, "initial fill B=%d Q=%d", t.busy, t.queued);

    for (int k = 0; k < 1000; k++) {
        tp_done(&t);
        check(t.busy == 3, "round %d after done busy=%d expected 3", k, t.busy);
        int r = tp_submit(&t);
        check(r == 1, "round %d replacement submit returned %d expected 1", k, r);
        check(t.busy == 4, "round %d after replacement busy=%d expected 4", k, t.busy);
        check(t.queued == 0, "round %d queue must stay empty Q=%d", k, t.queued);
    }
    check(t.tasks == 1004 && t.accepted == 1004 && t.completed == 1000,
          "reuse counters S=%d A=%d C=%d", t.tasks, t.accepted, t.completed);
    check(invariants_hold(&t), "reuse invariants");
    drain_all(&t, 4);
    check(t.busy == 0 && t.completed == 1004, "final drain B=%d C=%d", t.busy, t.completed);
    tp_destroy(&t);
}

/* 指标 5/7：N=1..nmax 每一档完整生命周期；一万单突发专项。 */
static void test_order_sweep(void) {
    int nmax = sanitizer_build() ? 300 : 10000;
    printf("[t4] order-count sweep N=1..%d (sanitizer=%d)\n", nmax, sanitizer_build());
    tp_t t;
    int bad_n = -1;
    const char *bad_why = "";
    for (int n = 1; n <= nmax; n++) {
        tp_init(&t, 4);
        int accepted_returns = 0;
        int queued_returns = 0;
        for (int i = 0; i < n; i++) {
            int r = tp_submit(&t);
            accepted_returns += r;
            if (r == 0) queued_returns++;
        }
        int expect_acc = n < 4 ? n : 4;
        if (accepted_returns != expect_acc || t.busy != expect_acc ||
            t.queued != n - expect_acc || queued_returns != n - expect_acc ||
            t.tasks != n || t.accepted != expect_acc || t.completed != 0 ||
            !invariants_hold(&t)) {
            bad_n = n;
            bad_why = "burst boundary/counters";
            break;
        }
        /* 指标 5 的口径：突发结束瞬间，接单计数与完成计数之和 <= W。 */
        if (t.busy + t.completed > 4) {
            bad_n = n;
            bad_why = "accepted+completed > workers";
            break;
        }
        /* 全部完成：N 次 done 恰好清空（每次 done 完成一个并提升队首）。 */
        drain_all(&t, n);
        if (!(t.busy == 0 && t.queued == 0 && t.completed == n &&
              t.accepted == n && t.tasks == n && invariants_hold(&t))) {
            bad_n = n;
            bad_why = "drain accounting";
            break;
        }
        /* 指标 3：清空后的空槽可以接新单。 */
        if (tp_submit(&t) != 1 || t.busy != 1) {
            bad_n = n;
            bad_why = "reuse after full drain";
            break;
        }
        tp_done(&t);
        tp_destroy(&t);
    }
    check(bad_n < 0, "every N=1..%d passes M1-M3/M8 (first bad N=%d: %s)",
          nmax, bad_n, bad_why);

    /* 一万单专项：连续提交一万单、期间不完成。 */
    tp_init(&t, 4);
    int ra = 0;
    for (int i = 0; i < 10000; i++) ra += tp_submit(&t);
    check(ra == 4, "10k burst accepted returns=%d expected 4", ra);
    check(ra + t.completed <= 4, "M5 return-accepted + completed=%d > 4", ra + t.completed);
    check(t.busy + t.completed <= 4, "M5 busy+completed=%d > 4", t.busy + t.completed);
    check(t.busy == 4 && t.queued == 9996 && t.tasks == 10000 && t.accepted == 4,
          "10k burst B=%d Q=%d S=%d A=%d", t.busy, t.queued, t.tasks, t.accepted);
    check(invariants_hold(&t), "10k burst invariants");
    drain_all(&t, 10000);
    check(t.busy == 0 && t.queued == 0 && t.completed == 10000 && t.accepted == 10000,
          "10k drain B=%d Q=%d C=%d A=%d", t.busy, t.queued, t.completed, t.accepted);
    tp_destroy(&t);
}

/* 指标 4 的仓库内计时：批量均摊 ns/次；只有优化且无 sanitizer 时设硬闸门。 */
static void test_latency(void) {
    printf("[t5] per-submit latency (batch amortized, gate 30ns)\n");
    tp_t t;
    tp_init(&t, 4);
    const int n = 10000;
    for (int warm = 0; warm < 20; warm++) {
        for (int i = 0; i < n; i++) tp_submit(&t);
        drain_all(&t, n);
    }
    double samples[7];
    double worst = 0;
    for (int rep = 0; rep < 7; rep++) {
        drain_all(&t, n);
        double t0 = now_ns();
        for (int i = 0; i < n; i++) tp_submit(&t);
        double t1 = now_ns();
        double ns = (t1 - t0) / (double)n;
        samples[rep] = ns;
        if (ns > worst) worst = ns;
        printf("  rep%d: %.3f ns/submit\n", rep, ns);
        drain_all(&t, n);
    }
    double sorted[7];
    for (int i = 0; i < 7; i++) sorted[i] = samples[i];
    for (int i = 0; i < 7; i++)
        for (int j = i + 1; j < 7; j++)
            if (sorted[j] < sorted[i]) { double tmp = sorted[i]; sorted[i] = sorted[j]; sorted[j] = tmp; }
    double median = sorted[3];
    printf("  min=%.3f median=%.3f worst=%.3f ns (gate 30; 以中位数判定)\n",
           sorted[0], median, worst);
#if TP_TIMING_GATE
    printf("  [gated]\n");
    check(median < 30.0, "submit median latency %.3f ns >= 30 ns (worst %.3f)", median, worst);
#else
    printf("  [informational: unoptimized/sanitizer build]\n");
#endif
    tp_destroy(&t);
}

/* ---------- 多线程压力 ---------- */

#define BURST_THR 8
#define BURST_PER 500
static tp_t g_burst_pool;
static pthread_barrier_t g_burst_bar;

static void *burst_worker(void *arg) {
    (void)arg;
    pthread_barrier_wait(&g_burst_bar);
    for (int i = 0; i < BURST_PER; i++) tp_submit(&g_burst_pool);
    return NULL;
}

static void test_threaded_burst(void) {
    printf("[t6] threaded concurrent submit burst (%d threads x %d)\n",
           BURST_THR, BURST_PER);
    tp_init(&g_burst_pool, 8);
    pthread_barrier_init(&g_burst_bar, NULL, BURST_THR);
    pthread_t th[BURST_THR];
    for (int i = 0; i < BURST_THR; i++)
        check(pthread_create(&th[i], NULL, burst_worker, NULL) == 0, "create burst thread %d", i);
    for (int i = 0; i < BURST_THR; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&g_burst_bar);

    tp_stats_t s;
    tp_snapshot(&g_burst_pool, &s);
    int total = BURST_THR * BURST_PER;
    check(s.total == total, "threaded total=%d expected %d", s.total, total);
    check(s.workers == 8 && s.busy == 8, "threaded W=%d B=%d expected 8/8", s.workers, s.busy);
    check(s.accepted == 8 && s.queued == total - 8 && s.completed == 0,
          "threaded A=%d Q=%d C=%d expected 8/%d/0", s.accepted, s.queued, s.completed, total - 8);
    check(s.queued + s.accepted == s.total, "threaded identity Q+A != S");
    check(s.accepted == s.busy + s.completed, "threaded identity A != B+C");

    drain_all(&g_burst_pool, total);
    tp_snapshot(&g_burst_pool, &s);
    check(s.busy == 0 && s.queued == 0 && s.completed == total && s.accepted == total,
          "threaded drain B=%d Q=%d C=%d A=%d", s.busy, s.queued, s.completed, s.accepted);
    tp_destroy(&g_burst_pool);
}

#define CHURN_THR 6
#define CHURN_ITERS 600
static tp_t g_churn_pool;
static _Atomic int g_churn_stop;
static _Atomic int g_churn_bad;

static void *churn_sampler(void *arg) {
    tp_t *t = (tp_t *)arg;
    while (!__atomic_load_n(&g_churn_stop, __ATOMIC_ACQUIRE)) {
        tp_stats_t s;
        tp_snapshot(t, &s);
        if (!(s.busy >= 0 && s.busy <= s.workers &&
              s.queued + s.accepted == s.total &&
              s.accepted == s.busy + s.completed)) {
            __atomic_store_n(&g_churn_bad, 1, __ATOMIC_RELEASE);
        }
        sched_yield();
    }
    return NULL;
}

static void *churn_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < CHURN_ITERS; i++) {
        tp_submit(&g_churn_pool);
        tp_done(&g_churn_pool);
        if ((i & 63) == 0) sched_yield();
    }
    return NULL;
}

static void test_threaded_churn(void) {
    printf("[t7] threaded submit/done churn (%d threads x %d + sampler)\n",
           CHURN_THR, CHURN_ITERS);
    tp_init(&g_churn_pool, 4);
    __atomic_store_n(&g_churn_stop, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_churn_bad, 0, __ATOMIC_RELAXED);

    pthread_t sampler;
    check(pthread_create(&sampler, NULL, churn_sampler, &g_churn_pool) == 0, "create sampler");
    pthread_t th[CHURN_THR];
    for (int i = 0; i < CHURN_THR; i++)
        check(pthread_create(&th[i], NULL, churn_worker, NULL) == 0, "create churn thread %d", i);
    for (int i = 0; i < CHURN_THR; i++) pthread_join(th[i], NULL);
    __atomic_store_n(&g_churn_stop, 1, __ATOMIC_RELEASE);
    pthread_join(sampler, NULL);

    int total = CHURN_THR * CHURN_ITERS;
    /* 配对调用已产生大量完成；再补足够多的 done 把残余订单排空。 */
    drain_all(&g_churn_pool, total + 4);
    tp_stats_t s;
    tp_snapshot(&g_churn_pool, &s);
    check(!__atomic_load_n(&g_churn_bad, __ATOMIC_ACQUIRE), "sampler observed invariant violation");
    check(s.busy == 0 && s.queued == 0, "churn final B=%d Q=%d", s.busy, s.queued);
    check(s.total == total, "churn total=%d expected %d", s.total, total);
    check(s.accepted == total && s.completed == total,
          "churn A=%d C=%d expected %d/%d", s.accepted, s.completed, total, total);
    check(s.queued + s.accepted == s.total && s.accepted == s.busy + s.completed,
          "churn final identities");
    tp_destroy(&g_churn_pool);
}

int main(void) {
    setbuf(stdout, NULL);
    printf("== test_tpool: admission cap, FIFO queue, accounting identities, latency ==\n");
    test_incident_repro();
    test_worker_sweep();
    test_slot_reuse();
    test_order_sweep();
    test_latency();
    test_threaded_burst();
    test_threaded_churn();
    printf("== tpool: %d checks, %d failures ==\n", g_checks, g_failures);
    if (g_failures == 0) {
        printf("tpool TEST PASS\n");
        return 0;
    }
    printf("tpool TEST FAIL\n");
    return 1;
}
