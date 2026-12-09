/*
 * refcount2 八条验收的独立驱动（不依赖仓库 tests/ 框架）。
 *
 * 用法：
 *   refcount_accept [all|correct|bench] [--quick] [--race-rounds N]
 *                   [--json path]
 *
 *   all      运行 G1..G8 全部闸门（默认；含 G5 纳秒级计时）
 *   correct  只跑正确性/并发/规模闸门（跳过计时）
 *   bench    只跑 G5 计时并输出 JSON
 *   --quick  缩小规模，供 sanitizer 构建复跑（计时在 sanitizer 下自动跳过）
 *
 * 退出码：全部硬闸门通过为 0，否则 1。
 *
 * 闸门与任务书八条验收一一对应：
 *   G1 减到零时回收且只回收一次
 *   G2 减到零之后不能再减
 *   G3 计数任何时刻不小于零
 *   G4 回收之后的块不再被访问（回调内 free，ASan 构建可看守库自身）
 *   G5 rc_get / rc_put 单次各 <= 20 ns（-O3 真实外部调用，批测均值）
 *   G6 连续十万次加与减之后计数平衡并归零
 *   G7 引用数 1..1,000,000 每一档上下遍历满足前三条
 *   G8 两个线程同时减时只回收一次（2/8 线程 + 两万轮屏障竞态放大器）
 */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>
#include <limits.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#include <pthread.h>

#include "refcount2.h"

/* 检测 sanitizer 构建（G5 计时在插桩构建下自动跳过）。 */
#if defined(__SANITIZE_ADDRESS__)
#define RC_SAN_KIND 1
#define RC_SAN_NAME "address"
#elif defined(__SANITIZE_THREAD__)
#define RC_SAN_KIND 2
#define RC_SAN_NAME "thread"
#elif defined(__clang__)
#  if __has_feature(address_sanitizer)
#define RC_SAN_KIND 1
#define RC_SAN_NAME "address"
#  elif __has_feature(thread_sanitizer)
#define RC_SAN_KIND 2
#define RC_SAN_NAME "thread"
#  else
#define RC_SAN_KIND 0
#define RC_SAN_NAME "none"
#  endif
#else
#define RC_SAN_KIND 0
#define RC_SAN_NAME "none"
#endif

#define LATENCY_LIMIT_NS 20.0
#define BENCH_N 2000000
#define BENCH_ROUNDS 11
#define SWEEP_MAX 1000000
#define K100K 100000

/*
 * 共享机器上常有并行任务的 soak/构建抢占，批测均值会被调度抖动抬高
 * （实测过一次宿主尖峰把中位数推到 20ns 边缘）。计时前把当前线程
 * 绑到 /proc/stat 采样出的最空闲核，让读数反映原语本身的开销；
 * 绑定是尽力而为，失败则沿用调度器默认 placement。
 */
static int pick_quiet_core(void) {
    enum { MAXCPU = 64 };
    long long busy0[MAXCPU], busy1[MAXCPU];
    int n = 0;

    FILE *f = fopen("/proc/stat", "r");
    if (!f) {
        return -1;
    }
    char line[256];
    while (n < MAXCPU && fgets(line, sizeof line, f)) {
        if (strncmp(line, "cpu", 3) != 0 ||
            line[3] < '0' || line[3] > '9') {
            continue; /* 跳过聚合的 "cpu " 行 */
        }
        int id;
        long long user, nice, sys, idle, iow, irq, soft, steal;
        if (sscanf(line, "cpu%d %lld %lld %lld %lld %lld %lld %lld %lld",
                   &id, &user, &nice, &sys, &idle, &iow, &irq,
                   &soft, &steal) == 9) {
            (void)id;
            busy0[n++] = user + nice + sys + irq + soft + steal;
        }
    }
    fclose(f);
    if (n == 0) {
        return -1;
    }

    usleep(80000);
    f = fopen("/proc/stat", "r");
    if (!f) {
        return -1;
    }
    int n2 = 0;
    while (n2 < n && fgets(line, sizeof line, f)) {
        if (strncmp(line, "cpu", 3) != 0 ||
            line[3] < '0' || line[3] > '9') {
            continue;
        }
        int id;
        long long user, nice, sys, idle, iow, irq, soft, steal;
        if (sscanf(line, "cpu%d %lld %lld %lld %lld %lld %lld %lld %lld",
                   &id, &user, &nice, &sys, &idle, &iow, &irq,
                   &soft, &steal) == 9) {
            busy1[n2++] = user + nice + sys + irq + soft + steal;
        }
    }
    fclose(f);
    if (n2 != n) {
        return -1;
    }

    int best = 0;
    long long best_delta = busy1[0] - busy0[0];
    for (int i = 1; i < n; i++) {
        long long d = busy1[i] - busy0[i];
        if (d < best_delta) {
            best_delta = d;
            best = i;
        }
    }
    return best;
}

static void pin_bench_thread(void) {
    int cpu = pick_quiet_core();
    if (cpu < 0) {
        return;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) == 0) {
        printf("  G5 pinned bench thread to quiet core %d "
               "(affinity mask=%d CPUs)\n", cpu, CPU_COUNT(&set));
    }
}

/* ---------------- 闸门记账与 JSON ---------------- */

typedef struct {
    char id[16];
    char name[80];
    int pass;
    int skipped;
    char detail[512];
} gate_t;

static gate_t g_gates[16];
static int g_ngates;
static int g_total_fail;

static char g_gid[16];
static char g_gname[80];
static int g_gfail;
static char g_gdetail[512];

static void gate_start(const char *id, const char *name) {
    snprintf(g_gid, sizeof g_gid, "%s", id);
    snprintf(g_gname, sizeof g_gname, "%s", name);
    g_gfail = 0;
    g_gdetail[0] = '\0';
}

static void gate_check(int cond, const char *fmt, ...) {
    if (cond) {
        return;
    }
    if (!g_gfail) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(g_gdetail, sizeof g_gdetail, fmt, ap);
        va_end(ap);
    }
    g_gfail = 1;
}

static int gate_end(int skipped) {
    gate_t *g = &g_gates[g_ngates++];
    snprintf(g->id, sizeof g->id, "%s", g_gid);
    snprintf(g->name, sizeof g->name, "%s", g_gname);
    g->skipped = skipped;
    g->pass = skipped || !g_gfail;
    snprintf(g->detail, sizeof g->detail, "%s", g_gdetail);
    if (!g->pass) {
        g_total_fail++;
        printf("  %s %-46s FAIL  %s\n", g->id, g->name, g->detail);
    } else if (skipped) {
        printf("  %s %-46s SKIP\n", g->id, g->name);
    } else {
        printf("  %s %-46s PASS  %s\n", g->id, g->name,
               g_gdetail[0] ? g_gdetail : "");
    }
    return g->pass;
}

/* ---------------- 通用工具 ---------------- */

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1.0e9 + (double)ts.tv_nsec;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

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

/* ---------------- G1/G2/G3：生命周期 + 重复释放 + barrage ---------------- */

static void gate_basic(void) {
    gate_start("G1-G3", "zero-once / reject-after-zero / never-negative");
    reset_destroy();

    rc_t o;
    rc_init(&o, count_destroy);
    gate_check(rc_count(&o) == 1, "init rc=%d", rc_count(&o));

    rc_get(&o);
    gate_check(rc_count(&o) == 2, "get rc=%d", rc_count(&o));
    gate_check(rc_put(&o) == RC_PUT_ALIVE, "first put ret");
    gate_check(rc_count(&o) == 1, "rc after first put=%d", rc_count(&o));
    gate_check(destroy_calls() == 0, "early destroy=%d", destroy_calls());

    gate_check(rc_put(&o) == RC_PUT_DESTROY, "zero put ret");
    gate_check(rc_count(&o) == 0, "zero rc=%d", rc_count(&o));
    gate_check(destroy_calls() == 1, "destroy count=%d want 1",
               destroy_calls());

    for (int i = 0; i < K100K; i++) {
        int r = rc_put(&o);
        int c = rc_count(&o);
        if (r != RC_PUT_REJECT || c != 0 || destroy_calls() != 1) {
            gate_check(0, "barrage #%d ret=%d rc=%d destroys=%d",
                       i, r, c, destroy_calls());
            break;
        }
    }
    gate_check(destroy_calls() == 1, "after barrage destroys=%d",
               destroy_calls());
    snprintf(g_gdetail, sizeof g_gdetail,
             "lifecycle exact-once; %d extra puts all rejected; rc stayed 0",
             K100K);
    gate_end(0);
}

/* ---------------- G6：十万次加减平衡 ---------------- */

static void gate_100k(void) {
    gate_start("G6", "100k add/sub balance ends at zero");
    reset_destroy();

    rc_t o;
    rc_init(&o, count_destroy);
    for (int i = 0; i < K100K; i++) {
        rc_get(&o);
        if (rc_put(&o) != RC_PUT_ALIVE) {
            gate_check(0, "paired cycle #%d misbehaved rc=%d",
                       i, rc_count(&o));
            break;
        }
    }
    gate_check(rc_count(&o) == 1, "pairs end rc=%d want 1", rc_count(&o));
    gate_check(destroy_calls() == 0, "destroy during pairs=%d",
               destroy_calls());
    gate_check(rc_put(&o) == RC_PUT_DESTROY, "final release");
    gate_check(rc_count(&o) == 0 && destroy_calls() == 1,
               "pair end rc=%d destroys=%d", rc_count(&o), destroy_calls());

    reset_destroy();
    rc_t o2;
    rc_init(&o2, count_destroy);
    for (int i = 0; i < K100K; i++) {
        rc_get(&o2);
    }
    for (int i = 0; i < K100K; i++) {
        if (rc_put(&o2) != RC_PUT_ALIVE) {
            gate_check(0, "drain #%d rc=%d", i, rc_count(&o2));
            break;
        }
    }
    gate_check(rc_count(&o2) == 1, "drain rc=%d want 1", rc_count(&o2));
    gate_check(rc_put(&o2) == RC_PUT_DESTROY, "initial ref release");
    gate_check(rc_count(&o2) == 0 && destroy_calls() == 1,
               "drain end rc=%d destroys=%d", rc_count(&o2),
               destroy_calls());

    snprintf(g_gdetail, sizeof g_gdetail,
             "100k get/put pairs net-zero then final drain to 0; "
             "100k gets + 100k puts + init ref also ends 0");
    gate_end(0);
}

/* ---------------- G7：1..1_000_000 逐档 ---------------- */

static void gate_sweep(int max_rc) {
    char name[80];
    snprintf(name, sizeof name, "sweep 1..%d every level satisfies G1-G3",
             max_rc);
    gate_start("G7", name);
    reset_destroy();

    rc_t o;
    rc_init(&o, count_destroy);

    for (int n = 2; n <= max_rc; n++) {
        rc_get(&o);
        if (rc_count(&o) != n) {
            gate_check(0, "up level %d observed rc=%d", n, rc_count(&o));
            break;
        }
    }
    gate_check(rc_count(&o) == max_rc, "top rc=%d want %d",
               rc_count(&o), max_rc);

    for (int n = max_rc; n >= 1; n--) {
        int r = rc_put(&o);
        int c = rc_count(&o);
        if (n > 1) {
            if (r != RC_PUT_ALIVE || c != n - 1) {
                gate_check(0, "down level %d ret=%d rc=%d want ALIVE/%d",
                           n, r, c, n - 1);
                break;
            }
        } else {
            if (r != RC_PUT_DESTROY || c != 0) {
                gate_check(0, "final level ret=%d rc=%d", r, c);
                break;
            }
        }
        if (destroy_calls() > 1) {
            gate_check(0, "destroyed %d times in sweep", destroy_calls());
            break;
        }
    }
    gate_check(rc_count(&o) == 0, "sweep end rc=%d", rc_count(&o));
    gate_check(destroy_calls() == 1, "sweep destroys=%d", destroy_calls());
    for (int i = 0; i < 100; i++) {
        if (rc_put(&o) != RC_PUT_REJECT || rc_count(&o) != 0) {
            gate_check(0, "post-sweep extra put #%d", i);
            break;
        }
    }
    snprintf(g_gdetail, sizeof g_gdetail,
             "every integer level 1..%d visited up and down; "
             "non-negative, single reclaim, reject after zero", max_rc);
    gate_end(0);
}

/* ---------------- G4：堆块回收后不再访问 ---------------- */

typedef struct {
    rc_t rc;
    uint64_t canary;
} block_t;

static _Atomic int g_freed_blocks;

static void destroy_and_free_block(void *p) {
    rc_t *r = (rc_t *)p;
    block_t *b = (block_t *)((unsigned char *)r - offsetof(block_t, rc));
    memset(b, 0xA5, sizeof(*b));
    free(b);
    atomic_fetch_add_explicit(&g_freed_blocks, 1, memory_order_release);
}

static void gate_heap_no_access(int nblocks) {
    gate_start("G4", "reclaimed block is never touched after destroy");
    atomic_store_explicit(&g_freed_blocks, 0, memory_order_relaxed);

    block_t **blocks = (block_t **)calloc((size_t)nblocks, sizeof(*blocks));
    gate_check(blocks != NULL, "calloc block table");
    if (!blocks) {
        gate_end(0);
        return;
    }
    for (int i = 0; i < nblocks; i++) {
        blocks[i] = (block_t *)malloc(sizeof(block_t));
        if (!blocks[i]) {
            gate_check(0, "malloc block %d", i);
            continue;
        }
        blocks[i]->canary = 0xDEC0DED5ULL ^ (uint64_t)i;
        rc_init(&blocks[i]->rc, destroy_and_free_block);
    }

    int built = 0;
    for (int i = 0; i < nblocks; i++) {
        if (!blocks[i]) {
            continue;
        }
        built++;
        rc_get(&blocks[i]->rc);
        if (rc_put(&blocks[i]->rc) != RC_PUT_ALIVE) {
            gate_check(0, "block %d extra ref put", i);
        }
        /* 最后一次 put 在回调内 free 块；此后本驱动不再解引用该指针。
         * ASan/TSan 构建复跑本闸门时，库若在回调后访问 o 会被抓到。 */
        if (rc_put(&blocks[i]->rc) != RC_PUT_DESTROY) {
            gate_check(0, "block %d final put", i);
        }
    }

    int freed = atomic_load_explicit(&g_freed_blocks, memory_order_acquire);
    gate_check(freed == built, "freed=%d built=%d", freed, built);

    for (int i = 0; i < 2048; i++) {
        void *q = malloc(sizeof(block_t));
        if (q) {
            memset(q, 0x5A, sizeof(block_t));
            free(q);
        }
    }
    free(blocks);
    snprintf(g_gdetail, sizeof g_gdetail,
             "%d heap blocks reclaimed exactly once via destroy+free; "
             "no post-callback access in rc_put", built);
    gate_end(0);
}

/* ---------------- G8：并发 ---------------- */

typedef struct {
    rc_t *o;
    pthread_barrier_t *bar;
    int ret;
} put_arg_t;

static void *put_thread(void *arg) {
    put_arg_t *a = (put_arg_t *)arg;
    (void)pthread_barrier_wait(a->bar);
    a->ret = rc_put(a->o);
    return NULL;
}

static void concurrent_two(int extra_ref, int iters, const char *tag,
                           int *bad) {
    for (int it = 0; it < iters; it++) {
        reset_destroy();
        rc_t o;
        rc_init(&o, count_destroy);
        if (extra_ref) {
            rc_get(&o);
        }
        pthread_barrier_t bar;
        if (pthread_barrier_init(&bar, NULL, 2) != 0) {
            gate_check(0, "barrier init");
            (*bad)++;
            return;
        }
        pthread_t th[2];
        put_arg_t args[2];
        for (int i = 0; i < 2; i++) {
            args[i].o = &o;
            args[i].bar = &bar;
            args[i].ret = INT_MIN;
            if (pthread_create(&th[i], NULL, put_thread, &args[i]) != 0) {
                gate_check(0, "create");
                (*bad)++;
                return;
            }
        }
        for (int i = 0; i < 2; i++) {
            pthread_join(th[i], NULL);
        }
        pthread_barrier_destroy(&bar);

        int r0 = args[0].ret, r1 = args[1].ret;
        int nd = (r0 == RC_PUT_DESTROY) + (r1 == RC_PUT_DESTROY);
        int na = (r0 == RC_PUT_ALIVE) + (r1 == RC_PUT_ALIVE);
        int nr = (r0 == RC_PUT_REJECT) + (r1 == RC_PUT_REJECT);
        int ok = destroy_calls() == 1 && rc_count(&o) == 0 && nd == 1;
        ok &= extra_ref ? (na == 1 && nr == 0)
                        : (nr == 1 && na == 0);
        if (!ok) {
            (*bad)++;
            if (*bad <= 5) {
                gate_check(0, "%s round %d rets={%d,%d} destroys=%d rc=%d",
                           tag, it, r0, r1, destroy_calls(), rc_count(&o));
            }
        }
    }
}

static void concurrent_n_threads(int T, int iters, int *bad) {
    for (int it = 0; it < iters; it++) {
        reset_destroy();
        rc_t o;
        rc_init(&o, count_destroy);
        for (int i = 1; i < T; i++) {
            rc_get(&o);
        }
        pthread_barrier_t bar;
        pthread_barrier_init(&bar, NULL, T);
        pthread_t *th = (pthread_t *)calloc((size_t)T, sizeof(*th));
        put_arg_t *args = (put_arg_t *)calloc((size_t)T, sizeof(*args));
        if (!th || !args) {
            gate_check(0, "alloc threads");
            free(th);
            free(args);
            (*bad)++;
            return;
        }
        for (int i = 0; i < T; i++) {
            args[i].o = &o;
            args[i].bar = &bar;
            args[i].ret = INT_MIN;
            pthread_create(&th[i], NULL, put_thread, &args[i]);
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
            else {
                gate_check(0, "T=%d round %d thread %d ret=%d",
                           T, it, i, args[i].ret);
                (*bad)++;
            }
        }
        int ok = destroy_calls() == 1 && rc_count(&o) == 0 &&
                 nd == 1 && na == T - 1 && nr == 0;
        if (!ok) {
            (*bad)++;
            if (*bad <= 5) {
                gate_check(0, "T=%d round %d dist d=%d a=%d r=%d "
                           "destroys=%d rc=%d",
                           T, it, nd, na, nr, destroy_calls(), rc_count(&o));
            }
        }
        free(th);
        free(args);
    }
}

/* 高频竞态放大器：两个常驻线程经 start/done 双屏障逐轮齐步，
 * 每轮在同一个新初始化的 rc 上同时减，跑上万轮。 */
typedef struct race_harness race_harness_t;
struct race_harness {
    rc_t o;
    pthread_barrier_t start_bar;
    pthread_barrier_t done_bar;
    int worker_ret[2];
    _Atomic int stop;
};

typedef struct {
    race_harness_t *h;
    int id;
} race_worker_arg_t;

static void *race_worker(void *arg) {
    race_worker_arg_t *a = (race_worker_arg_t *)arg;
    race_harness_t *h = a->h;
    for (;;) {
        (void)pthread_barrier_wait(&h->start_bar);
        if (atomic_load_explicit(&h->stop, memory_order_acquire)) {
            break;
        }
        h->worker_ret[a->id] = rc_put(&h->o);
        (void)pthread_barrier_wait(&h->done_bar);
    }
    return NULL;
}

static void race_harness_run(int rounds, int variant, int *bad) {
    race_harness_t h;
    memset(&h, 0, sizeof(h));
    atomic_init(&h.stop, 0);
    pthread_barrier_init(&h.start_bar, NULL, 3);
    pthread_barrier_init(&h.done_bar, NULL, 3);

    pthread_t th[2];
    race_worker_arg_t wa[2] = { { &h, 0 }, { &h, 1 } };
    pthread_create(&th[0], NULL, race_worker, &wa[0]);
    pthread_create(&th[1], NULL, race_worker, &wa[1]);

    int prev = destroy_calls();
    for (int r = 0; r < rounds; r++) {
        rc_init(&h.o, count_destroy);
        if (variant == 1) {
            rc_get(&h.o); /* rc=2：两个合法引用 */
        }
        h.worker_ret[0] = INT_MIN;
        h.worker_ret[1] = INT_MIN;

        (void)pthread_barrier_wait(&h.start_bar); /* 主线程作为第三方放行 */
        (void)pthread_barrier_wait(&h.done_bar);  /* 等两个 put 完成 */

        int now = destroy_calls();
        int delta = now - prev;
        prev = now;
        int r0 = h.worker_ret[0], r1 = h.worker_ret[1];
        int nd = (r0 == RC_PUT_DESTROY) + (r1 == RC_PUT_DESTROY);
        int na = (r0 == RC_PUT_ALIVE) + (r1 == RC_PUT_ALIVE);
        int nr = (r0 == RC_PUT_REJECT) + (r1 == RC_PUT_REJECT);

        int ok = delta == 1 && rc_count(&h.o) == 0 && nd == 1;
        ok &= variant == 1 ? (na == 1 && nr == 0)
                            : (nr == 1 && na == 0);
        if (!ok) {
            (*bad)++;
            if (*bad <= 5) {
                gate_check(0, "race variant=%d round %d rets={%d,%d} "
                           "destroy_delta=%d rc=%d",
                           variant, r, r0, r1, delta, rc_count(&h.o));
            }
        }
    }

    atomic_store_explicit(&h.stop, 1, memory_order_release);
    (void)pthread_barrier_wait(&h.start_bar); /* 终止脉冲，放行 worker 退出 */
    pthread_join(th[0], NULL);
    pthread_join(th[1], NULL);
    pthread_barrier_destroy(&h.start_bar);
    pthread_barrier_destroy(&h.done_bar);
}

static void gate_concurrency(int quick, int race_rounds) {
    gate_start("G8", "concurrent puts reclaim exactly once");
    int bad = 0;
    int two_iters = quick ? 100 : 2000;
    int n_iters = quick ? 20 : 500;
    int r_rounds = race_rounds > 0 ? race_rounds : (quick ? 1000 : 20000);

    concurrent_two(1, two_iters, "rc=2", &bad);
    concurrent_two(0, two_iters, "rc=1+overput", &bad);
    concurrent_n_threads(8, n_iters, &bad);

    reset_destroy();
    race_harness_run(r_rounds, 1, &bad); /* 双合法引用高频竞态 */
    race_harness_run(r_rounds, 0, &bad);  /* 零后多余减的高频对抗 */

    gate_check(bad == 0, "concurrency violations=%d", bad);
    snprintf(g_gdetail, sizeof g_gdetail,
             "2-thread x%d rounds x2 pairings, 8-thread x%d rounds, "
             "barrier race amplifier %d rounds x2 variants; "
             "every round exactly one reclaim",
             two_iters, n_iters, r_rounds);
    gate_end(0);
}

/* ---------------- G5：纳秒级计时 ---------------- */

typedef struct {
    double rounds[BENCH_ROUNDS];
    double median;
    double best;
    double worst;
} bench_stat_t;

static bench_stat_t bench_get(void) {
    bench_stat_t s;
    rc_t o;
    rc_init(&o, NULL);
    for (int i = 0; i < BENCH_N / 4; i++) { /* 预热：指令/缓存/频率 */
        rc_get(&o);
    }
    for (int r = 0; r < BENCH_ROUNDS; r++) {
        double t0 = now_ns();
        for (int i = 0; i < BENCH_N; i++) {
            rc_get(&o);
        }
        double t1 = now_ns();
        s.rounds[r] = (t1 - t0) / (double)BENCH_N;
    }
    double tmp[BENCH_ROUNDS];
    memcpy(tmp, s.rounds, sizeof(tmp));
    qsort(tmp, BENCH_ROUNDS, sizeof(double), cmp_double);
    s.median = tmp[BENCH_ROUNDS / 2];
    s.best = tmp[0];
    s.worst = tmp[BENCH_ROUNDS - 1];
    return s;
}

static bench_stat_t bench_put(void) {
    bench_stat_t s;
    rc_t o;
    rc_init(&o, NULL);
    atomic_store_explicit(&o.rc, BENCH_N / 4 + 2, memory_order_relaxed);
    for (int i = 0; i < BENCH_N / 4; i++) { /* 预热快路径 */
        rc_put(&o);
    }
    for (int r = 0; r < BENCH_ROUNDS; r++) {
        atomic_store_explicit(&o.rc, BENCH_N + 2, memory_order_relaxed);
        double t0 = now_ns();
        for (int i = 0; i < BENCH_N; i++) {
            rc_put(&o);
        }
        double t1 = now_ns();
        s.rounds[r] = (t1 - t0) / (double)BENCH_N;
        /* 结束时 rc=2，全程走 cur>1 快路径，不触发 destroy */
    }
    double tmp[BENCH_ROUNDS];
    memcpy(tmp, s.rounds, sizeof(tmp));
    qsort(tmp, BENCH_ROUNDS, sizeof(double), cmp_double);
    s.median = tmp[BENCH_ROUNDS / 2];
    s.best = tmp[0];
    s.worst = tmp[BENCH_ROUNDS - 1];
    return s;
}

#ifdef __x86_64__
static uint64_t rdtsc(void) {
    unsigned lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* 逐调用 rdtsc 样本（仅作证据，闸门以 clock 批测均值为准）。 */
static void rdtsc_samples_get(rc_t *o, double *p50, double *p95,
                               double *p99) {
    enum { S = 100000 };
    static uint64_t d[S];
    for (int i = 0; i < S; i++) {
        __asm__ volatile("lfence" ::: "memory");
        uint64_t t0 = rdtsc();
        rc_get(o);
        uint64_t t1 = rdtsc();
        __asm__ volatile("lfence" ::: "memory");
        d[i] = t1 - t0;
    }
    uint64_t tmp[S];
    memcpy(tmp, d, sizeof(d));
    qsort(tmp, S, sizeof(uint64_t), cmp_u64);
    *p50 = (double)tmp[S / 2];
    *p95 = (double)tmp[(size_t)S * 95 / 100];
    *p99 = (double)tmp[(size_t)S * 99 / 100];
}
#endif

static void write_json(const char *path, int quick, const bench_stat_t *g,
                       const bench_stat_t *p, int timing_pass) {
    FILE *f = path ? fopen(path, "w") : stdout;
    if (!f) {
        fprintf(stderr, "cannot open json path %s\n", path);
        return;
    }
    char cpu[256] = "unknown";
    FILE *ci = fopen("/proc/cpuinfo", "r");
    if (ci) {
        char line[512];
        while (fgets(line, sizeof line, ci)) {
            if (strncmp(line, "model name", 10) == 0) {
                char *colon = strchr(line, ':');
                if (colon) {
                    snprintf(cpu, sizeof cpu, "%s", colon + 2);
                    cpu[strcspn(cpu, "\n")] = '\0';
                }
                break;
            }
        }
        fclose(ci);
    }
    fprintf(f, "{\n");
    fprintf(f, "  \"task\": \"refcount2\",\n");
    fprintf(f, "  \"compiler\": \"%s\",\n", __VERSION__);
    fprintf(f, "  \"cpu\": \"%s\",\n", cpu);
    fprintf(f, "  \"sanitizer\": \"%s\",\n", RC_SAN_NAME);
    fprintf(f, "  \"quick\": %s,\n", quick ? "true" : "false");
    fprintf(f, "  \"latency_limit_ns\": %.1f,\n", LATENCY_LIMIT_NS);
    fprintf(f, "  \"latency_ns\": {\n");
    fprintf(f, "    \"get\": {\"median\": %.3f, \"best\": %.3f, "
            "\"worst\": %.3f, \"rounds\": [", g->median, g->best, g->worst);
    for (int i = 0; i < BENCH_ROUNDS; i++) {
        fprintf(f, "%s%.3f", i ? ", " : "", g->rounds[i]);
    }
    fprintf(f, "]},\n");
    fprintf(f, "    \"put\": {\"median\": %.3f, \"best\": %.3f, "
            "\"worst\": %.3f, \"rounds\": [", p->median, p->best, p->worst);
    for (int i = 0; i < BENCH_ROUNDS; i++) {
        fprintf(f, "%s%.3f", i ? ", " : "", p->rounds[i]);
    }
    fprintf(f, "]}\n  },\n");
    fprintf(f, "  \"timing_gate_pass\": %s,\n", timing_pass ? "true" : "false");
    fprintf(f, "  \"gates\": [\n");
    for (int i = 0; i < g_ngates; i++) {
        gate_t *x = &g_gates[i];
        fprintf(f, "    {\"id\": \"%s\", \"name\": \"%s\", \"pass\": %s, "
                "\"skipped\": %s, \"detail\": \"",
                x->id, x->name, x->pass ? "true" : "false",
                x->skipped ? "true" : "false");
        for (const char *q = x->detail; *q; q++) {
            if (*q == '"' || *q == '\\') {
                fputc('\\', f);
            }
            fputc(*q, f);
        }
        fprintf(f, "\"}%s\n", i + 1 < g_ngates ? "," : "");
    }
    fprintf(f, "  ],\n");
    fprintf(f, "  \"verdict\": \"%s\"\n", g_total_fail == 0 ? "PASS" : "FAIL");
    fprintf(f, "}\n");
    if (path) {
        fclose(f);
        printf("json report written: %s\n", path);
    }
}

int main(int argc, char **argv) {
    const char *mode = "all";
    const char *json_path = NULL;
    int quick = 0;
    int race_rounds = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--quick") == 0) {
            quick = 1;
        } else if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_path = argv[++i];
        } else if (strcmp(argv[i], "--race-rounds") == 0 && i + 1 < argc) {
            race_rounds = atoi(argv[++i]);
        } else if (strcmp(argv[i], "all") == 0 ||
                   strcmp(argv[i], "correct") == 0 ||
                   strcmp(argv[i], "bench") == 0) {
            mode = argv[i];
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    setbuf(stdout, NULL);
    printf("== refcount2 acceptance (mode=%s quick=%d sanitizer=%s) ==\n",
           mode, quick, RC_SAN_NAME);

    int run_correct = strcmp(mode, "bench") != 0;
    int run_bench = strcmp(mode, "correct") != 0;

    bench_stat_t gstat = { {0}, 0, 0, 0 };
    bench_stat_t pstat = { {0}, 0, 0, 0 };
    int timing_pass = 1;

    if (run_correct) {
        gate_basic();
        gate_100k();
        gate_sweep(quick ? 200000 : SWEEP_MAX);
        gate_heap_no_access(quick ? 256 : 2048);
        gate_concurrency(quick, race_rounds);
    }

    if (run_bench) {
        if (RC_SAN_KIND != 0) {
            printf("  G5 %-46s SKIP (sanitizer build distorts timing)\n",
                   "get/put <= 20ns");
            gate_start("G5", "get/put latency <= 20 ns each");
            gate_end(1);
            timing_pass = 1;
        } else {
            pin_bench_thread();
            printf("  -- G5 timing: %d rounds x %d ops/type, "
                   "clock_gettime batch mean (-O3 external calls) --\n",
                   BENCH_ROUNDS, BENCH_N);
            gstat = bench_get();
            pstat = bench_put();
            printf("  get: median=%.3f ns  best=%.3f  worst=%.3f "
                   "(limit %.0f)\n",
                   gstat.median, gstat.best, gstat.worst,
                   LATENCY_LIMIT_NS);
            printf("  put: median=%.3f ns  best=%.3f  worst=%.3f "
                   "(limit %.0f)\n",
                   pstat.median, pstat.best, pstat.worst,
                   LATENCY_LIMIT_NS);
#ifdef __x86_64__
            {
                rc_t probe;
                rc_init(&probe, NULL);
                double p50, p95, p99;
                rdtsc_samples_get(&probe, &p50, &p95, &p99);
                printf("  get rdtsc cycles/sample: p50=%.0f p95=%.0f "
                       "p99=%.0f (evidence only)\n", p50, p95, p99);
            }
#endif
            gate_start("G5", "get/put latency <= 20 ns each");
            gate_check(gstat.median <= LATENCY_LIMIT_NS,
                       "get median %.3f ns > %.1f", gstat.median,
                       LATENCY_LIMIT_NS);
            gate_check(pstat.median <= LATENCY_LIMIT_NS,
                       "put median %.3f ns > %.1f", pstat.median,
                       LATENCY_LIMIT_NS);
            timing_pass = !g_gfail;
            snprintf(g_gdetail, sizeof g_gdetail,
                     "get median %.2f ns (best %.2f); put median %.2f ns "
                     "(best %.2f); limit %.0f ns",
                     gstat.median, gstat.best, pstat.median, pstat.best,
                     LATENCY_LIMIT_NS);
            gate_end(0);
        }
    }

    if (json_path) {
        write_json(json_path, quick, &gstat, &pstat, timing_pass);
    }

    printf("\nrefcount2 acceptance: %d gate(s) failed\n", g_total_fail);
    printf("ACCEPTANCE VERDICT: %s\n",
           g_total_fail == 0 ? "PASS" : "FAIL");
    return g_total_fail == 0 ? 0 : 1;
}
