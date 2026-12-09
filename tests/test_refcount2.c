/*
 * refcount2 引用计数 · 仓库回归用例（对应任务书八条验收）
 *
 *   G1 减到零时回收且只回收一次
 *   G2 减到零之后不能再减（重复 put 被拒绝）
 *   G3 计数在任何时刻不小于零（含十万次重复释放 barrage）
 *   G4 回收之后的块不再被访问（destroy 内 free，ASan 看守库自身）
 *   G6 连续十万次加与减之后计数平衡、最终归零
 *   G7 引用数 1 -> 1_000_000 每一档上下遍历都满足前三条
 *   G8 两个线程同时减时只回收一次（2 线程 / 8 线程 / 配对压力）
 *
 * G5（加减各不超过 20ns）由 acceptance/refcount_accept.c 与
 * acceptance/run_acceptance.sh 以 -O3 独立测量。
 *
 * 退出码：0 全部通过；非 0 存在断言失败（配合 ASan/UBSan/TSan 零诊断）。
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#include <pthread.h>

#include "refcount2.h"

static int g_failures;
static int g_checks;

#define CHECK(cond, ...) do {                                              \
        g_checks++;                                                        \
        if (!(cond)) {                                                     \
            g_failures++;                                                  \
            printf("  FAIL [%s:%d] ", __FILE__, __LINE__);                 \
            printf(__VA_ARGS__);                                           \
            printf("\n");                                                  \
        }                                                                  \
    } while (0)

/* 回收回调计数：每次对象归零恰好 +1（并发用例中由唯一赢家线程调用）。 */
static _Atomic int g_destroy_calls;

static void count_destroy(void *p) {
    (void)p;
    atomic_fetch_add_explicit(&g_destroy_calls, 1, memory_order_acq_rel);
}

static int destroy_calls(void) {
    return atomic_load_explicit(&g_destroy_calls, memory_order_acquire);
}

static void reset_destroy(void) {
    atomic_store_explicit(&g_destroy_calls, 0, memory_order_relaxed);
}

/* G1/G2/G3：完整生命周期 + 归零后的重复 put 全部被拒绝。 */
static void test_basic_lifecycle(void) {
    printf("T1 basic lifecycle (G1/G2/G3)\n");
    reset_destroy();

    rc_t o;
    rc_init(&o, count_destroy);
    CHECK(rc_count(&o) == 1, "init rc=%d want 1", rc_count(&o));

    rc_get(&o);
    CHECK(rc_count(&o) == 2, "after rc_get rc=%d want 2", rc_count(&o));

    CHECK(rc_put(&o) == RC_PUT_ALIVE, "first put should return ALIVE");
    CHECK(rc_count(&o) == 1, "after first put rc=%d want 1", rc_count(&o));
    CHECK(destroy_calls() == 0, "destroy fired early: %d", destroy_calls());

    CHECK(rc_put(&o) == RC_PUT_DESTROY,
          "1->0 put must return RC_PUT_DESTROY");
    CHECK(rc_count(&o) == 0, "rc at zero is %d want 0", rc_count(&o));
    CHECK(destroy_calls() == 1, "destroy calls=%d want exactly 1",
          destroy_calls());

    /* 减到零之后再减：必须拒绝，计数停在 0，回收不重复。 */
    for (int i = 0; i < 16; i++) {
        int r = rc_put(&o);
        CHECK(r == RC_PUT_REJECT,
              "extra put #%d returned %d want RC_PUT_REJECT(-1)", i, r);
        CHECK(rc_count(&o) == 0,
              "rc after extra put #%d is %d must stay 0", i, rc_count(&o));
        CHECK(destroy_calls() == 1,
              "destroy count after extra put #%d is %d must stay 1",
              i, destroy_calls());
    }
}

/* G2/G3：直接释放初始引用归零后，十万次重复减都不得把计数打成负数。 */
static void test_overput_barrage(void) {
    printf("T2 100k over-put barrage (G2/G3)\n");
    reset_destroy();

    rc_t o;
    rc_init(&o, count_destroy);
    CHECK(rc_put(&o) == RC_PUT_DESTROY, "release initial reference");
    CHECK(rc_count(&o) == 0 && destroy_calls() == 1,
          "initial drain state rc=%d destroys=%d",
          rc_count(&o), destroy_calls());

    for (int i = 0; i < 100000; i++) {
        if (rc_put(&o) != RC_PUT_REJECT) {
            CHECK(0, "barrage put #%d was not rejected", i);
            break;
        }
        if (rc_count(&o) != 0) {
            CHECK(0, "rc became %d at barrage #%d (must never be < 0)",
                  rc_count(&o), i);
            break;
        }
    }
    CHECK(destroy_calls() == 1,
          "double reclaim after barrage: destroy calls=%d want 1",
          destroy_calls());
}

/* G6：十万次加/减配对后计数回到初值；十万加 + 十万减 + 释放初始引用归零。 */
static void test_100k_balance(void) {
    printf("T3 100k add/sub balance (G6)\n");
    reset_destroy();

    rc_t o;
    rc_init(&o, count_destroy);
    for (int i = 0; i < 100000; i++) {
        rc_get(&o);
        int r = rc_put(&o);
        if (r != RC_PUT_ALIVE) {
            CHECK(0, "paired cycle #%d put returned %d rc=%d",
                  i, r, rc_count(&o));
            break;
        }
    }
    CHECK(rc_count(&o) == 1,
          "after 100k get/put pairs rc=%d want 1", rc_count(&o));
    CHECK(destroy_calls() == 0, "unexpected destroy during pairs: %d",
          destroy_calls());
    CHECK(rc_put(&o) == RC_PUT_DESTROY, "final release of initial ref");
    CHECK(rc_count(&o) == 0 && destroy_calls() == 1,
          "pair-balance end state rc=%d destroys=%d",
          rc_count(&o), destroy_calls());

    /* 另一种口径：连续十万次加，再连续十万次减，最后放掉初始引用 -> 0。 */
    reset_destroy();
    rc_t o2;
    rc_init(&o2, count_destroy);
    for (int i = 0; i < 100000; i++) {
        rc_get(&o2);
    }
    CHECK(rc_count(&o2) == 100001,
          "after 100k gets rc=%d want 100001", rc_count(&o2));
    for (int i = 0; i < 100000; i++) {
        int r = rc_put(&o2);
        if (r != RC_PUT_ALIVE) {
            CHECK(0, "drain put #%d returned %d rc=%d",
                  i, r, rc_count(&o2));
            break;
        }
    }
    CHECK(rc_count(&o2) == 1,
          "after 100k puts rc=%d want 1", rc_count(&o2));
    CHECK(rc_put(&o2) == RC_PUT_DESTROY, "release initial reference at end");
    CHECK(rc_count(&o2) == 0 && destroy_calls() == 1,
          "add-then-drain end state rc=%d destroys=%d",
          rc_count(&o2), destroy_calls());
}

/* G7：1 -> 1,000,000 逐档加，再逐档减回 0，每一档都校验前三条。 */
static void test_sweep_to_million(void) {
    printf("T4 sweep 1..1,000,000 every level (G7)\n");
    const int MAX_RC = 1000000;
    reset_destroy();

    rc_t o;
    rc_init(&o, count_destroy); /* rc = 1，第一档 */

    for (int n = 2; n <= MAX_RC; n++) {
        rc_get(&o);
        if (rc_count(&o) != n) {
            CHECK(0, "up-sweep level %d observed rc=%d", n, rc_count(&o));
            break;
        }
    }
    CHECK(rc_count(&o) == MAX_RC, "up-sweep top rc=%d", rc_count(&o));
    CHECK(destroy_calls() == 0, "destroy during up-sweep: %d",
          destroy_calls());

    for (int n = MAX_RC; n >= 1; n--) {
        int r = rc_put(&o);
        int c = rc_count(&o);
        if (n > 1) {
            if (r != RC_PUT_ALIVE || c != n - 1) {
                CHECK(0, "down-sweep at level %d: ret=%d rc=%d want ALIVE/%d",
                      n, r, c, n - 1);
                break;
            }
        } else {
            if (r != RC_PUT_DESTROY || c != 0) {
                CHECK(0, "final level 1: ret=%d rc=%d want DESTROY/0", r, c);
                break;
            }
        }
        if (destroy_calls() > 1) {
            CHECK(0, "destroy called %d times during sweep", destroy_calls());
            break;
        }
    }

    CHECK(rc_count(&o) == 0, "sweep end rc=%d want 0", rc_count(&o));
    CHECK(destroy_calls() == 1,
          "sweep destroy calls=%d want exactly 1", destroy_calls());

    for (int i = 0; i < 1000; i++) {
        if (rc_put(&o) != RC_PUT_REJECT || rc_count(&o) != 0) {
            CHECK(0, "post-sweep extra put #%d misbehaved: ret/rc", i);
            break;
        }
    }
    CHECK(destroy_calls() == 1, "post-sweep destroys=%d want 1",
          destroy_calls());
}

typedef struct {
    rc_t *o;
    pthread_barrier_t *bar;
    int ret;
} put_arg_t;

static void *put_thread(void *arg) {
    put_arg_t *a = (put_arg_t *)arg;
    (void)pthread_barrier_wait(a->bar); /* 齐步走，放大竞争窗口 */
    a->ret = rc_put(a->o);
    return NULL;
}

/* G8：两个线程同时减。extra_ref=1 时 rc=2（两个合法引用）；
 * extra_ref=0 时 rc=1（其中一次是多余释放，应被拒绝而非二次回收）。 */
static void test_two_threads(int extra_ref, int iters, const char *label) {
    printf("T5 two-thread simultaneous put: %s (%d rounds) (G8)\n",
           label, iters);

    for (int it = 0; it < iters; it++) {
        reset_destroy();
        rc_t o;
        rc_init(&o, count_destroy);
        if (extra_ref) {
            rc_get(&o); /* rc = 2：每个线程各持有一个引用 */
        }

        pthread_barrier_t bar;
        CHECK(pthread_barrier_init(&bar, NULL, 2) == 0,
              "barrier init round %d", it);

        pthread_t th[2];
        put_arg_t args[2];
        for (int i = 0; i < 2; i++) {
            args[i].o = &o;
            args[i].bar = &bar;
            args[i].ret = INT_MIN;
            CHECK(pthread_create(&th[i], NULL, put_thread, &args[i]) == 0,
                  "thread create round %d i=%d", it, i);
        }
        for (int i = 0; i < 2; i++) {
            pthread_join(th[i], NULL);
        }
        pthread_barrier_destroy(&bar);

        int r0 = args[0].ret;
        int r1 = args[1].ret;
        int nd = (r0 == RC_PUT_DESTROY) + (r1 == RC_PUT_DESTROY);
        int na = (r0 == RC_PUT_ALIVE) + (r1 == RC_PUT_ALIVE);
        int nr = (r0 == RC_PUT_REJECT) + (r1 == RC_PUT_REJECT);

        CHECK(destroy_calls() == 1,
              "round %d: destroy calls=%d want 1 (rets=%d,%d)",
              it, destroy_calls(), r0, r1);
        CHECK(rc_count(&o) == 0,
              "round %d: rc=%d want 0", it, rc_count(&o));
        if (extra_ref) {
            CHECK(nd == 1 && na == 1 && nr == 0,
                  "round %d: rets={%d,%d} want {DESTROY,ALIVE}",
                  it, r0, r1);
        } else {
            CHECK(nd == 1 && nr == 1 && na == 0,
                  "round %d: rets={%d,%d} want {DESTROY,REJECT}",
                  it, r0, r1);
        }
    }
}

/* G8：N 个线程、N 个引用同时减，恰好一个线程回收。 */
static void test_n_threads(void) {
    enum { T = 8, ITERS = 200 };
    printf("T6 %d threads x %d rounds, %d refs each (G8)\n", T, ITERS, T);

    for (int it = 0; it < ITERS; it++) {
        reset_destroy();
        rc_t o;
        rc_init(&o, count_destroy); /* rc = 1 */
        for (int i = 1; i < T; i++) {
            rc_get(&o); /* rc = T */
        }

        pthread_barrier_t bar;
        CHECK(pthread_barrier_init(&bar, NULL, T) == 0, "barrier init");

        pthread_t th[T];
        put_arg_t args[T];
        for (int i = 0; i < T; i++) {
            args[i].o = &o;
            args[i].bar = &bar;
            args[i].ret = INT_MIN;
            CHECK(pthread_create(&th[i], NULL, put_thread, &args[i]) == 0,
                  "create i=%d round=%d", i, it);
        }
        for (int i = 0; i < T; i++) {
            pthread_join(th[i], NULL);
        }
        pthread_barrier_destroy(&bar);

        int nd = 0, na = 0, nr = 0;
        for (int i = 0; i < T; i++) {
            if (args[i].ret == RC_PUT_DESTROY) nd++;
            else if (args[i].ret == RC_PUT_ALIVE) na++;
            else if (args[i].ret == RC_PUT_REJECT) nr++;
            else CHECK(0, "round %d thread %d weird ret=%d",
                       it, i, args[i].ret);
        }
        CHECK(destroy_calls() == 1,
              "round %d: destroys=%d want 1", it, destroy_calls());
        CHECK(rc_count(&o) == 0, "round %d rc=%d", it, rc_count(&o));
        CHECK(nd == 1 && na == T - 1 && nr == 0,
              "round %d distribution destroy=%d alive=%d reject=%d",
              it, nd, na, nr);
    }
}

typedef struct {
    rc_t *o;
    _Atomic long pairs;
    _Atomic long rejects;
} stress_arg_t;

static void *stress_thread(void *arg) {
    stress_arg_t *a = (stress_arg_t *)arg;
    for (int i = 0; i < 20000; i++) {
        rc_get(a->o); /* 每个 put 都有本线程先前的 get 配对 */
        int r = rc_put(a->o);
        atomic_fetch_add_explicit(&a->pairs, 1, memory_order_relaxed);
        if (r != RC_PUT_ALIVE) {
            atomic_fetch_add_explicit(&a->rejects, 1, memory_order_relaxed);
        }
    }
    return NULL;
}

/* G8/G3：8 线程各 2 万次 get/put 配对的高并发压力，期间不得归零回收。 */
static void test_mixed_stress(void) {
    enum { T = 8 };
    printf("T7 mixed get/put stress: %d threads x 20000 pairs (G3/G8)\n", T);

    reset_destroy();
    rc_t o;
    rc_init(&o, count_destroy);

    pthread_t th[T];
    stress_arg_t args[T];
    for (int i = 0; i < T; i++) {
        args[i].o = &o;
        atomic_init(&args[i].pairs, 0);
        atomic_init(&args[i].rejects, 0);
        CHECK(pthread_create(&th[i], NULL, stress_thread, &args[i]) == 0,
              "stress create %d", i);
    }
    for (int i = 0; i < T; i++) {
        pthread_join(th[i], NULL);
    }

    long rejects = 0;
    for (int i = 0; i < T; i++) {
        rejects += atomic_load_explicit(&args[i].rejects,
                                        memory_order_relaxed);
    }
    CHECK(rejects == 0, "paired stress produced %ld non-ALIVE puts", rejects);
    CHECK(rc_count(&o) == 1,
          "post-stress rc=%d want 1 (initial ref untouched)", rc_count(&o));
    CHECK(destroy_calls() == 0, "destroy during paired stress: %d",
          destroy_calls());

    CHECK(rc_put(&o) == RC_PUT_DESTROY, "drain initial ref after stress");
    CHECK(rc_count(&o) == 0 && destroy_calls() == 1,
          "post-stress drain rc=%d destroys=%d",
          rc_count(&o), destroy_calls());
}

/* G4：rc_t 内嵌在堆块里，destroy 真正 free 整块；回收后库不得再访问。 */
typedef struct {
    rc_t rc;
    uint64_t canary;
} block_t;

static _Atomic int g_freed_blocks;

static void destroy_and_free_block(void *p) {
    rc_t *r = (rc_t *)p;
    block_t *b = (block_t *)((unsigned char *)r - offsetof(block_t, rc));
    /* 模拟服务端回收路径：毒化后归还分配器，块可能随即分给别人。 */
    memset(b, 0xA5, sizeof(*b));
    free(b);
    atomic_fetch_add_explicit(&g_freed_blocks, 1, memory_order_release);
}

static void test_heap_reclaim_no_access(void) {
    printf("T8 heap block reclaim + no access after destroy (G4)\n");
    enum { N = 4096 };
    atomic_store_explicit(&g_freed_blocks, 0, memory_order_relaxed);

    block_t *blocks[N];
    for (int i = 0; i < N; i++) {
        blocks[i] = (block_t *)malloc(sizeof(block_t));
        CHECK(blocks[i] != NULL, "malloc block %d", i);
        if (!blocks[i]) {
            return;
        }
        blocks[i]->canary = 0xDEC0DED5ULL ^ (uint64_t)i;
        rc_init(&blocks[i]->rc, destroy_and_free_block);
    }

    for (int i = 0; i < N; i++) {
        rc_get(&blocks[i]->rc); /* 多一个引用：2 -> 1 */
        CHECK(rc_put(&blocks[i]->rc) == RC_PUT_ALIVE,
              "block %d extra-ref put", i);
        /* 最后一次 put：1 -> 0，回调内 free(blocks[i])；
         * 返回后本用例与 rc_put 都不得再解引用 blocks[i]。 */
        CHECK(rc_put(&blocks[i]->rc) == RC_PUT_DESTROY,
              "block %d final put must destroy", i);
    }

    CHECK(atomic_load_explicit(&g_freed_blocks, memory_order_acquire) == N,
          "freed blocks=%d want %d",
          atomic_load_explicit(&g_freed_blocks, memory_order_acquire), N);

    /* 制造分配器复用压力：同尺寸块反复申请/释放，确认没有二次回收路径。 */
    for (int i = 0; i < 4096; i++) {
        void *q = malloc(sizeof(block_t));
        if (q) {
            memset(q, 0x5A, sizeof(block_t));
            free(q);
        }
    }
}

/* destroy 回调允许为 NULL：归零照常返回 DESTROY，不崩溃。 */
static void test_null_destroy(void) {
    printf("T9 NULL destroy callback\n");
    rc_t o;
    rc_init(&o, NULL);
    CHECK(rc_count(&o) == 1, "null-destroy init rc=%d", rc_count(&o));
    CHECK(rc_put(&o) == RC_PUT_DESTROY, "null-destroy put");
    CHECK(rc_count(&o) == 0, "null-destroy rc=%d", rc_count(&o));
    CHECK(rc_put(&o) == RC_PUT_REJECT, "null-destroy extra put");
}

int main(void) {
    setbuf(stdout, NULL);

    test_basic_lifecycle();
    test_overput_barrage();
    test_100k_balance();
    test_sweep_to_million();
    test_two_threads(1, 500, "rc=2 two legitimate refs");
    test_two_threads(0, 500, "rc=1 with one over-release");
    test_n_threads();
    test_mixed_stress();
    test_heap_reclaim_no_access();
    test_null_destroy();

    printf("\nrefcount2: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        printf("refcount2: TEST FAILED\n");
        return 1;
    }
    printf("refcount2: ALL CHECKS PASSED\n");
    return 0;
}
