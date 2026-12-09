/* lsmmerge 仓库内正确性测试（make 自动收录，ASan/UBSan/TSan 下均可跑）。
 * 覆盖任务书验收的前三条（值来源、条数、升序），外加边界与差分：
 *   1) 题面原样用例：同层重复按键取后写入的那条；
 *   2) 两层交错输入，同键必须取新层；同层重复取后写入；
 *   3) 结果条数 == 两层去重后条数（含 cap 小于结果条数的截断语义）；
 *   4) 输出按键严格升序；
 *   5) 与逐条暴力参考实现做 4000 组随机差分（覆盖负键/极值/全同键/高重复）；
 *   6) 输入不被修改，输入为 NULL / n=0 / 负 cap 时的返回约定。
 * 性能指标（80 ns/条、10 万条 300 µs、连续十轮稳定、规模与重叠比例扫描）
 * 在 acceptance/lsm_accept.c 中单独测量。
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lsmmerge.h"

static int g_fail;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            printf("lsmmerge FAIL: %s (line %d)\n", (msg), __LINE__);         \
            g_fail++;                                                         \
        }                                                                     \
    } while (0)

/* 暴力参考：逐条按键归并，同层后写入者胜（lvl 小者更新，等层时后来的更新）。 */
static int ref_merge(const rec_t *in, int n, rec_t *out) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        int at = -1;
        for (int j = 0; j < m; j++)
            if (out[j].key == in[i].key) { at = j; break; }
        if (at < 0) out[m++] = in[i];
        else if (in[i].lvl <= out[at].lvl) out[at] = in[i];
    }
    return m;
}

static uint32_t rng = 0x12345678u;
static uint32_t xrnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static int is_sorted(const rec_t *a, int n) {
    for (int i = 1; i < n; i++)
        if (a[i - 1].key >= a[i].key) return 0;  /* 去重后必须严格递增 */
    return 1;
}

/* 1) 题面原样用例：基线在 {1,20,0} 上把 L0 的同层重复当成了“不同记录”。 */
static void check_repro(void) {
    rec_t in[4] = {{1, 10, 0}, {1, 20, 0}, {2, 30, 1}, {2, 40, 0}};
    rec_t out[8];
    int n = lsm_merge(in, 4, out, 8);
    CHECK(n == 2, "repro: 4 records -> 2 keys");
    CHECK(out[0].key == 1 && out[0].val == 20, "repro: key 1 keeps later same-layer write");
    CHECK(out[1].key == 2 && out[1].val == 40, "repro: key 2 keeps L0 value");
    printf("lsmmerge: repro same-layer duplicate -> val=20 OK\n");
}

/* 2) 两层交错：同键不论先后，层号小者胜；同层重复取层内后写入的。 */
static void check_layers(void) {
    rec_t in[8] = {{9, 1, 0}, {3, 2, 1}, {9, 3, 1}, {2, 4, 0},
                   {7, 5, 1}, {3, 6, 0}, {1, 7, 0}, {5, 8, 1}};
    rec_t out[8];
    int m = lsm_merge(in, 8, out, 8);
    CHECK(m == 6, "layers: dedup to 6");
    CHECK(out[2].key == 3 && out[2].val == 6, "layers: L0 wins over earlier L1");
    CHECK(out[5].key == 9 && out[5].val == 1, "layers: L0 wins over later L1");
    CHECK(out[1].key == 2 && out[1].val == 4, "layers: L0-only value kept");
    CHECK(out[4].key == 7 && out[4].val == 5, "layers: L1-only value kept");

    /* 同层重复取后写入：先旧值再新值，旧层记录最后到也不能翻盘。 */
    rec_t same[3] = {{1, 10, 0}, {1, 20, 0}, {1, 30, 1}};
    CHECK(lsm_merge(same, 3, out, 8) == 1 && out[0].val == 20,
          "layers: same-layer repeats take the last one");
    rec_t stale[4] = {{5, 10, 0}, {6, 0, 1}, {5, 20, 0}, {6, 99, 1}};
    CHECK(lsm_merge(stale, 4, out, 8) == 2 && out[0].val == 20 && out[1].val == 99,
          "layers: L0 older write and L1 record both beaten by newest write");
}

/* 3) 条数 == 去重条数；cap 不足时只写前 cap 条并返回 cap。 */
static void check_count_and_cap(void) {
    rec_t in[8] = {{9, 1, 0}, {3, 2, 1}, {9, 3, 1}, {2, 4, 0},
                   {7, 5, 1}, {3, 6, 0}, {1, 7, 0}, {5, 8, 1}};
    rec_t out[8];
    CHECK(lsm_merge(in, 8, out, 3) == 3, "cap: returns number written");
    CHECK(out[0].key == 1 && out[2].key == 3, "cap: first cap keys, still ascending");
    CHECK(lsm_merge(in, 8, out, 0) == 0, "cap: zero writes nothing");
    CHECK(lsm_merge(in, 8, out, -1) == -1, "cap: negative rejected");
    CHECK(lsm_merge(NULL, 8, out, 8) == -1, "null input rejected");
    CHECK(lsm_merge(in, 8, NULL, 8) == -1, "null output rejected");
    CHECK(lsm_merge(in, 0, out, 8) == 0, "n=0 returns 0");
}

/* 4) 升序：键取覆盖 int 全域的随机值，输出必须严格递增。 */
static void check_sorted(void) {
    enum { N = 4096 };
    static rec_t in[N], out[N];
    for (int i = 0; i < N; i++) {
        in[i].key = (int)xrnd();
        in[i].val = i;
        in[i].lvl = (int)(xrnd() & 1u);
    }
    int m = lsm_merge(in, N, out, N);
    CHECK(m > 0 && is_sorted(out, m), "sorted: output strictly ascending");
    CHECK(m <= N, "sorted: count bounded");
}

/* 5) 与暴力参考差分：混合层号、重复、负键、极值、全同键。 */
static void check_differential(void) {
    enum { MAXN = 300 };
    for (int t = 0; t < 4000; t++) {
        int n = (int)(xrnd() % MAXN) + 1;
        int shape = (int)(xrnd() % 6u);
        rec_t in[MAXN], want[MAXN], got[MAXN];
        for (int i = 0; i < n; i++) {
            int k;
            switch (shape) {
            case 0: k = 7; break;                                        /* 全同键 */
            case 1: k = i - n / 2; break;                                /* 单调、含负 */
            case 2: k = (int)(xrnd() % 9u) - 4; break;                   /* 极窄区间 */
            case 3: k = INT32_MIN + (int)(xrnd() % 7u); break;           /* 下界附近 */
            case 4: k = INT32_MAX - (int)(xrnd() % 7u); break;           /* 上界附近 */
            default: k = (int)(xrnd() % (unsigned)(2 * n)) - n; break;    /* 随机负/正 */
            }
            in[i].key = k;
            in[i].val = i;
            in[i].lvl = (int)(xrnd() & 1u);
        }
        int rm = ref_merge(in, n, want);
        int gm = lsm_merge(in, n, got, n);
        if (gm != rm) {
            printf("lsmmerge FAIL: diff count t=%d shape=%d got=%d want=%d\n",
                   t, shape, gm, rm);
            g_fail++;
            continue;
        }
        rec_t keyed[MAXN];
        memcpy(keyed, want, (size_t)rm * sizeof *keyed);
        for (int i = 1; i < rm; i++) {          /* 参考结果按键插入排序后比对 */
            rec_t x = keyed[i];
            int j = i;
            while (j > 0 && keyed[j - 1].key > x.key) { keyed[j] = keyed[j - 1]; j--; }
            keyed[j] = x;
        }
        for (int i = 0; i < gm; i++) {
            if (got[i].key != keyed[i].key || got[i].val != keyed[i].val ||
                got[i].lvl != keyed[i].lvl) {
                printf("lsmmerge FAIL: diff value t=%d shape=%d i=%d\n", t, shape, i);
                g_fail++;
                break;
            }
        }
    }
}

/* 6) 输入不被修改（修复后只读输入，之前的就地排序会改掉调用方的数据）。 */
static void check_input_immutable(void) {
    enum { N = 2048 };
    static rec_t in[N], copy[N], out[N];
    for (int i = 0; i < N; i++) {
        in[i].key = (int)(xrnd() % 1000u) - 500;
        in[i].val = i;
        in[i].lvl = (int)(xrnd() & 1u);
    }
    memcpy(copy, in, sizeof in);
    lsm_merge(in, N, out, N);
    CHECK(memcmp(in, copy, sizeof in) == 0, "input: left untouched");
}

int main(void) {
    setbuf(stdout, NULL);
    check_repro();
    check_layers();
    check_count_and_cap();
    check_sorted();
    check_differential();
    check_input_immutable();
    printf("lsmmerge_check: %s\n", g_fail ? "FAILED" : "all checks passed");
    return g_fail != 0;
}
