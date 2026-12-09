/*
 * lockfree 仓库内一致性测试（make 自动收录，ASan/UBSan 与 TSan 下均可跑）。
 *
 * 覆盖题面每一条验收：
 *   1) 栈满之后压必须失败（返回 0），且 top 不超过容量；
 *   2) 压进去的元素取出来与压进去的相同；
 *   3) 取空栈必须失败且不写 *out；
 *   4) 压满之后再取一次，取到的是最后压进去的那个（LIFO）；
 *   5) 容量 8..4096 每一档都满足前四条；
 *   6) 基线复现序列：连压 20 次只有 8 次成功，top == 8（ASan 下无越界）；
 *   7) 多线程并发压取：各自 push 的值必须原样 pop 回来，深度始终
 *      在 [0, cap]，结束时栈空。
 *
 * 纳秒级延迟与 100 万次压取压测在 acceptance/lockfree_accept.c 中单独
 * 测量（不进粘 sanitizer，避免插桩影响读数）。
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lockfree.h"

static int g_failures;

#define CHECK(cond, msg)                                                                 \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("lockfree_check FAIL: %s (line %d)\n", msg, __LINE__);                \
            g_failures++;                                                                \
        }                                                                                \
    } while (0)

/* 逐条验证一个容量下的前四条。值用 (i*双字 + 校验) 编码，便于识别错位。 */
static void check_capacity(int cap) {
    lf_t s;
    CHECK(lf_init_cap(&s, cap) == 1, "lf_init_cap succeeds");

    /* 空栈 pop 必须失败，且不写 *out。 */
    int out = 0x5A5A5A5A;
    CHECK(lf_pop(&s, &out) == 0, "pop on empty stack fails");
    CHECK(out == 0x5A5A5A5A, "pop on empty stack leaves *out untouched");

    /* 压满：前 cap 次全部成功，之后必须全部失败。 */
    for (int i = 0; i < cap; i++) {
        CHECK(lf_push(&s, 1000 + i) == 1, "push succeeds below capacity");
        CHECK(lf_depth(&s) == i + 1, "depth increments by one");
        CHECK(lf_depth(&s) <= cap, "depth never exceeds capacity");
    }
    CHECK(lf_capacity(&s) == cap, "capacity reports the configured value");
    for (int i = 0; i < 16; i++) {
        CHECK(lf_push(&s, 999999) == 0, "push on full stack fails");
        CHECK(lf_depth(&s) == cap, "depth stays at capacity after failed push");
    }

    /* 满栈取一次 = 最后压进去的那个。 */
    out = -1;
    CHECK(lf_pop(&s, &out) == 1, "pop on full stack succeeds");
    CHECK(out == 1000 + cap - 1, "pop returns the last pushed value (LIFO)");
    CHECK(lf_depth(&s) == cap - 1, "depth decrements by one");

    /* 再压一次仍必须失败？—— 空出一个名额后必须重新成功。 */
    CHECK(lf_push(&s, 7777) == 1, "push succeeds after a pop frees a slot");

    /* 严格后进先出：把剩下的全部弹出，值必须逐个倒序对上（7777 在最上）。 */
    for (int i = cap - 1; i >= 0; i--) {
        int expect = (i == cap - 1) ? 7777 : 1000 + i;
        out = -1;
        CHECK(lf_pop(&s, &out) == 1, "pop succeeds while non-empty");
        CHECK(out == expect, "pop returns values in LIFO order");
    }
    out = 0x5A5A5A5A;
    CHECK(lf_pop(&s, &out) == 0, "pop on emptied stack fails");
    CHECK(out == 0x5A5A5A5A, "failed pop leaves *out untouched");

    lf_destroy(&s);
}

/* 题面复现：压 20 次，成功次数必须恰好等于容量，top 不越过容量。 */
static void check_repro(void) {
    lf_t s;
    CHECK(lf_init(&s) == 1, "lf_init succeeds (default capacity 8)");
    CHECK(lf_capacity(&s) == LF, "default capacity is LF");

    int ok = 0;
    for (int i = 0; i < 20; i++) ok += lf_push(&s, i);
    printf("lockfree_check: 压 20 次成功 %d 次，深度 %d（容量 %d）\n",
           ok, lf_depth(&s), lf_capacity(&s));
    CHECK(ok == LF, "only capacity-many of 20 pushes succeed");
    CHECK(lf_depth(&s) == LF, "depth equals capacity, not 20");
    CHECK(lf_depth(&s) <= lf_capacity(&s), "depth never crosses capacity");

    /* 取回的必须是最后压进去的 7..0，不能是越界位置别人的元素。 */
    for (int i = LF - 1; i >= 0; i--) {
        int out = -1;
        CHECK(lf_pop(&s, &out) == 1, "pop succeeds");
        CHECK(out == i, "pop returns the value that was pushed");
    }
    lf_destroy(&s);
}

/* 容量非法必须拒绝，且不留下半个栈。 */
static void check_bad_capacity(void) {
    lf_t s;
    CHECK(lf_init_cap(&s, 0) == 0, "capacity 0 rejected");
    CHECK(lf_init_cap(&s, LF_MIN_CAP - 1) == 0, "capacity below minimum rejected");
    CHECK(lf_init_cap(&s, LF_MAX_CAP + 1) == 0, "capacity above maximum rejected");
    CHECK(lf_init_cap(&s, LF_MIN_CAP) == 1, "minimum capacity accepted");
    lf_destroy(&s);
    CHECK(lf_init_cap(&s, LF_MAX_CAP) == 1, "maximum capacity accepted");
    lf_destroy(&s);
}

/* ---- 多线程：压取全局配对（共享栈上元素本就会被别的线程取走） ---- */
#define NTHREADS 8
#define OPS_PER_THREAD 50000
#define NVALUES (NTHREADS * OPS_PER_THREAD)

static lf_t g_s;
static _Atomic unsigned char g_state[NVALUES]; /* 0 未压，1 已压，2 已取 */
static _Atomic long g_pushes;
static _Atomic long g_pops;
static _Atomic int g_bad_pairs;
static _Atomic int g_bad_depth;

static void *worker(void *arg) {
    int id = (int)(intptr_t)arg;
    for (int i = 0; i < OPS_PER_THREAD; i++) {
        int d = lf_depth(&g_s);
        if (d < 0 || d > lf_capacity(&g_s)) atomic_fetch_add(&g_bad_depth, 1);

        int mine = id * OPS_PER_THREAD + i;
        atomic_store(&g_state[mine], 1);
        do {
            if (lf_push(&g_s, mine)) { atomic_fetch_add(&g_pushes, 1); break; }
            /* 栈满时这次压未生效（可线性化到任一 pop 之前），稍后重试。 */
            if (lf_depth(&g_s) < 0 || lf_depth(&g_s) > lf_capacity(&g_s))
                atomic_fetch_add(&g_bad_depth, 1);
        } while (1);
        int out;
        do {
            if (lf_pop(&g_s, &out)) break;
            /* 取空只可能是自己刚压的那个已被别的线程取走而栈又空了；
             * 压取总量守恒在结束时统一校验。 */
        } while (1);
        atomic_fetch_add(&g_pops, 1);

        if (out < 0 || out >= NVALUES) { atomic_fetch_add(&g_bad_pairs, 1); continue; }
        /* 取出的值必须曾被压入，且只能被取出一次。 */
        unsigned char expect = 1;
        if (!atomic_compare_exchange_strong(&g_state[out], &expect, 2))
            atomic_fetch_add(&g_bad_pairs, 1);
    }
    return NULL;
}

static void check_threads(void) {
    /* 容量取 NTHREADS：元素守恒（push == pop）条件下各线程单发压取永不
     * 真正够不到节点，无需忙等重试；专测并发压取的配对与深度边界。 */
    CHECK(lf_init_cap(&g_s, NTHREADS) == 1, "init small stack for thread test");
    pthread_t th[NTHREADS];
    for (int i = 0; i < NTHREADS; i++)
        pthread_create(&th[i], NULL, worker, (void *)(intptr_t)i);
    for (int i = 0; i < NTHREADS; i++) pthread_join(th[i], NULL);

    CHECK(atomic_load(&g_bad_pairs) == 0, "no duplicate/foreign value under concurrency");
    CHECK(atomic_load(&g_bad_depth) == 0, "depth always within [0, capacity]");
    /* 每次成功压使深度 +1，每次成功取使深度 -1，最终必须守恒归零。 */
    CHECK(atomic_load(&g_pushes) == atomic_load(&g_pops), "successful pushes == pops");
    CHECK(lf_depth(&g_s) == 0, "stack is empty after the thread test");
    int out = 0x5A5A5A5A;
    CHECK(lf_pop(&g_s, &out) == 0, "pop on empty stack fails after the thread test");
    lf_destroy(&g_s);
}

int main(void) {
    setbuf(stdout, NULL);
    check_repro();
    check_bad_capacity();
    for (int cap = LF_MIN_CAP; cap <= LF_MAX_CAP; cap *= 2) check_capacity(cap);
    check_threads();
    printf("%s\n", g_failures ? "RESULT: FAIL" : "RESULT: PASS");
    return g_failures ? 1 : 0;
}
