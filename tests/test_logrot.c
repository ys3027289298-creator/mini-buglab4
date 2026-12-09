/*
 * logrot 验收测试（对应任务的八条验收标准）：
 *   1. 每次写入后当前段大小 <= 上限；
 *   2. 单次写入超过上限时，按超出量循环滚够次数（返回值 == 参考模型）；
 *   3. 滚动之后的新段从零开始算（当前段余数与段台账一致）；
 *   4. 所有段的总量 == 累计写入总量（gen*limit + bytes == S，逐段求和）；
 *   5. 单次滚动耗时 <= 80ns 由 tests/bench_logrot.c + `make bench-logrot` 把关；
 *   6. 连续写一万次后段总量 == 写入总量；
 *   7. 单次写入量 1B .. 1MiB 每个档位满足前四条；
 *   8. 段上限 100B .. 1GiB 每个档位满足前三条（本测试按更强的前四条核对）。
 *
 * 用法：make MODE=asan run（或直接运行 build/<mode>/test_logrot）。
 * 任何一条断言失败都会以非零退出码结束。
 */
#include <stdio.h>
#include <stdlib.h>
#include "logrot.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, ...) do {                                       \
    g_checks++;                                                      \
    if (!(cond)) {                                                   \
        g_failures++;                                                \
        printf("  [FAIL] %s:%d: ", __FILE__, __LINE__);              \
        printf(__VA_ARGS__);                                         \
        printf("\n");                                                \
    }                                                                \
} while (0)

/* ---------- 独立参考模型：把累计 S 字节的连续流按上限 L 切段 ---------- */

/* 严格“超过才滚”：S 恰为 L 的整数倍时，最后一个写满的段仍是当前段，
 * 因此已封段数 gen = floor((S-1)/L)（S>0）。 */
static unsigned long ref_gen(unsigned long S, unsigned long L) {
    return S == 0 ? 0 : (S - 1) / L;
}

/* 当前段应有的字节数，取值 1..L（S>0）；S==0 时为 0。 */
static unsigned long ref_cur_bytes(unsigned long S, unsigned long L) {
    if (S == 0) return 0;
    return S - ref_gen(S, L) * L;
}

/* 逐段切分的独立实现，返回段大小数组（调用方 free），*nseg 为段数。
 * 段台账的标准形态：前 gen 段各为 L（已封段），末段为 r->bytes（当前段）。 */
static unsigned long *ref_segments(unsigned long S, unsigned long L, int *nseg) {
    int cap = 16, n = 0;
    unsigned long *seg = (unsigned long *)malloc((size_t)cap * sizeof(*seg));
    unsigned long rem = S;
    while (rem > 0) {
        if (n == cap) {
            cap *= 2;
            seg = (unsigned long *)realloc(seg, (size_t)cap * sizeof(*seg));
        }
        unsigned long sz = rem > L ? L : rem; /* rem == L 时取 L，末段写满 */
        seg[n++] = sz;
        rem -= sz;
    }
    *nseg = n;
    return seg;
}

/* 对某个 rot 状态做全量核对：状态不变量 + 段台账逐段核对（标准 1-4）。 */
static void verify_state(const char *tag, const rot_t *r, unsigned long S) {
    unsigned long L = r->limit;
    unsigned long eg = ref_gen(S, L);
    unsigned long eb = ref_cur_bytes(S, L);

    CHECK(r->bytes <= L, "%s: 当前段 bytes=%lu 超过上限 L=%lu", tag, r->bytes, L);            /* 标准1 */
    CHECK((unsigned long)r->gen == eg,
          "%s: gen=%d 与参考滚动次数 %lu 不符 (S=%lu L=%lu)", tag, r->gen, eg, S, L);        /* 标准2 */
    CHECK(r->bytes == eb,
          "%s: 当前段 bytes=%lu 应为滚动后新段承载的余数 %lu", tag, r->bytes, eb);             /* 标准3 */
    CHECK(rot_total(r) == S,
          "%s: 段总量 rot_total=%lu != 写入总量 S=%lu", tag, rot_total(r), S);                  /* 标准4 */

    int nseg = 0;
    unsigned long *seg = ref_segments(S, L, &nseg);
    int want_seg = (S == 0) ? 0 : r->gen + 1;
    CHECK(nseg == want_seg, "%s: 段台账段数=%d，应为 gen+1=%d", tag, nseg, want_seg);

    unsigned long sum = 0;
    for (int i = 0; i < nseg; i++) {
        sum += seg[i];
        CHECK(seg[i] <= L, "%s: 段[%d] 大小=%lu 超过 L=%lu", tag, i, seg[i], L);
        if (i < r->gen)
            CHECK(seg[i] == L, "%s: 已封段[%d] 大小=%lu != 上限 %lu", tag, i, seg[i], L);
    }
    CHECK(sum == S, "%s: 段台账求和=%lu != 写入总量=%lu", tag, sum, S);
    if (nseg > 0)
        CHECK(seg[nseg - 1] == r->bytes,
              "%s: 台账末段(当前段)=%lu 与 r.bytes=%lu 不一致", tag, seg[nseg - 1], r->bytes);
    free(seg);
}

/* 确定性 xorshift64，保证压测可复现。 */
static unsigned long rng_state = 0x9e3779b97f4a7c15UL;
static unsigned long xrnd(void) {
    unsigned long x = rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rng_state = x;
    return x;
}

/* 按给定写入序列驱动，逐次核对返回滚动数与增量不变量，最后全量核对。 */
static unsigned long run_sequence(const char *tag, rot_t *r,
                                  const unsigned long *ws, int n) {
    unsigned long S = 0;
    int rolls = 0;
    for (int i = 0; i < n; i++) {
        unsigned long before = S;
        S += ws[i];
        int rr = rot_write(r, ws[i]);
        rolls += rr;

        unsigned long dgen = ref_gen(S, r->limit) - ref_gen(before, r->limit);
        CHECK((unsigned long)rr == dgen,
              "%s 第%d次写 n=%lu: 返回滚 %d 次，参考增量 %lu 次 (累计 %lu->%lu)",
              tag, i + 1, ws[i], rr, dgen, before, S);
        CHECK(r->bytes <= r->limit,
              "%s 第%d次写后 bytes=%lu > L=%lu", tag, i + 1, r->bytes, r->limit);
        CHECK(rot_total(r) == S,
              "%s 第%d次写后总量=%lu != 累计写入 %lu", tag, i + 1, rot_total(r), S);
    }
    printf("    %-28s writes=%d total=%lu rolls=%d gen=%d bytes=%lu\n",
           tag, n, S, rolls, r->gen, r->bytes);
    verify_state(tag, r, S);
    return S;
}

/* 同一总字节数用不同切分方式写入，最终段状态必须完全一致。 */
static void check_chunking_equivalence(unsigned long S, unsigned long L) {
    char tag[64];
    rot_t a, b, c, d;
    rot_init(&a, L);
    rot_init(&b, L);
    rot_init(&c, L);
    rot_init(&d, L);

    int ra = rot_write(&a, S); /* 单次大写入 */
    (void)ra;

    /* 每字节一次 */
    for (unsigned long i = 0; i < S; i++) (void)rot_write(&b, 1);

    /* 每 37 字节一次，末尾余数 */
    unsigned long rem = S;
    while (rem > 0) {
        unsigned long n = rem >= 37 ? 37 : rem;
        (void)rot_write(&c, n);
        rem -= n;
    }

    /* 每 1000 字节一次，末尾余数 */
    rem = S;
    while (rem > 0) {
        unsigned long n = rem >= 1000 ? 1000 : rem;
        (void)rot_write(&d, n);
        rem -= n;
    }

    snprintf(tag, sizeof(tag), "equiv S=%lu L=%lu", S, L);
    CHECK(a.gen == b.gen && a.gen == c.gen && a.gen == d.gen,
          "%s: gen 不一致 single=%d 1B=%d 37B=%d 1000B=%d",
          tag, a.gen, b.gen, c.gen, d.gen);
    CHECK(a.bytes == b.bytes && a.bytes == c.bytes && a.bytes == d.bytes,
          "%s: bytes 不一致 single=%lu 1B=%lu 37B=%lu 1000B=%lu",
          tag, a.bytes, b.bytes, c.bytes, d.bytes);
    CHECK(rot_total(&a) == S && rot_total(&b) == S &&
          rot_total(&c) == S && rot_total(&d) == S,
          "%s: 各切分方式总量未全部等于 S", tag);
    verify_state(tag, &a, S);
}

/* 上限扫描的一组工况：整上限、超 1 字节、多倍超出、边界倍数、序列写入。 */
static void limit_battery(unsigned long L) {
    char tag[64];
    rot_t r;

    snprintf(tag, sizeof(tag), "L=%lu exact", L);
    rot_init(&r, L);
    int rr = rot_write(&r, L); /* 恰好写满：不滚，当前段 == L */
    CHECK(rr == 0, "%s: 写满 L 不应滚动，返回 %d", tag, rr);
    verify_state(tag, &r, L);

    snprintf(tag, sizeof(tag), "L=%lu +1", L);
    rot_init(&r, L);
    rr = rot_write(&r, L + 1); /* 超 1：恰好滚 1 次，新段 1 字节 */
    CHECK(rr == 1, "%s: L+1 应滚 1 次，返回 %d", tag, rr);
    verify_state(tag, &r, L + 1);

    snprintf(tag, sizeof(tag), "L=%lu 3L+7", L);
    unsigned long w3 = 3 * L + 7;
    rot_init(&r, L);
    rr = rot_write(&r, w3);
    CHECK((unsigned long)rr == ref_gen(w3, L), "%s: 返回 %d != 参考 %lu",
          tag, rr, ref_gen(w3, L));
    verify_state(tag, &r, w3); /* 期望 gen=3、当前段=7 */
    CHECK(r.gen == 3 && r.bytes == 7, "%s: 期望 gen=3 bytes=7，得 gen=%d bytes=%lu",
          tag, r.gen, r.bytes);

    snprintf(tag, sizeof(tag), "L=%lu 8L-1", L);
    unsigned long w8 = 8 * L - 1;
    rot_init(&r, L);
    rr = rot_write(&r, w8);
    CHECK((unsigned long)rr == ref_gen(w8, L), "%s: 返回 %d != 参考 %lu",
          tag, rr, ref_gen(w8, L));
    verify_state(tag, &r, w8);

    snprintf(tag, sizeof(tag), "L=%lu seq64", L);
    rot_init(&r, L);
    unsigned long step = L / 8 + 3;
    unsigned long S = 0;
    for (int i = 0; i < 64; i++) {
        unsigned long before = S;
        S += step;
        rr = rot_write(&r, step);
        CHECK((unsigned long)rr == ref_gen(S, L) - ref_gen(before, L),
              "%s 第%d次滚动数不符", tag, i + 1);
        CHECK(r.bytes <= L, "%s 第%d次后超上限", tag, i + 1);
    }
    verify_state(tag, &r, S);
}

int main(void) {
    setbuf(stdout, NULL);

    printf("================ logrot 验收测试 ================\n");

    /* ---- A. 任务现场复现：350B / 100B，以及原有 10x30B 演示 ---- */
    printf("\n[A] 故障现场复现\n");
    {
        rot_t r;
        rot_init(&r, 100);
        int rolled = rot_write(&r, 350);
        printf("    rot_write(350) limit=100 -> rolled=%d gen=%d bytes=%lu total=%lu\n",
               rolled, r.gen, r.bytes, rot_total(&r));
        CHECK(rolled == 3, "350B/100B 应滚 3 次（封 3 个 100B 段），实际 %d", rolled);
        CHECK(r.gen == 3, "gen 应为 3，实际 %d", r.gen);
        CHECK(r.bytes == 50, "滚动后当前段应承载余数 50B，实际 %lu", r.bytes);
        CHECK(rot_total(&r) == 350, "段总量应为 350，实际 %lu", rot_total(&r));
        CHECK(!(rolled == 1 && r.bytes == 0), "旧缺陷症状（只滚一次且清零丢字节）仍存在");
        verify_state("A:350/100", &r, 350);
    }
    {
        rot_t r;
        rot_init(&r, 100);
        const unsigned long ws[10] = {30, 30, 30, 30, 30, 30, 30, 30, 30, 30};
        unsigned long S = run_sequence("A:10x30/100", &r, ws, 10);
        CHECK(S == 300, "10x30 累计应为 300，实际 %lu", S);
        CHECK(r.gen == 2 && r.bytes == 100,
              "10x30 后应为 gen=2（第4、7次各滚一次）且当前段写满 100，得 gen=%d bytes=%lu",
              r.gen, r.bytes);
    }

    /* ---- B. 标准 6：连续写一万次；以及切分方式等价性 ---- */
    printf("\n[B] 连续 10000 次写入\n");
    {
        rot_t r;
        rot_init(&r, 100);
        unsigned long S = 0;
        int writes = 0;
        for (int i = 0; i < 10000; i++) {
            unsigned long n = 1 + xrnd() % 997; /* 1..997，频繁出现单次超上限 */
            unsigned long before = S;
            S += n;
            int rr = rot_write(&r, n);
            writes++;
            CHECK((unsigned long)rr == ref_gen(S, 100) - ref_gen(before, 100),
                  "B1 第%d次 n=%lu 滚动数不符", i + 1, n);
            CHECK(r.bytes <= 100, "B1 第%d次后 bytes=%lu 超上限", i + 1, r.bytes);
            CHECK(rot_total(&r) == S, "B1 第%d次后总量不符", i + 1);
        }
        CHECK(writes == 10000, "写入次数应为 10000，实际 %d", writes);
        printf("    B1 随机 1..997B x10000: S=%lu gen=%d bytes=%lu rolls=见返回累计\n",
               S, r.gen, r.bytes);
        verify_state("B1:10000 random", &r, S);
        CHECK(rot_total(&r) == S, "标准6: 一万次后段总量 != 写入总量");
    }
    {
        rot_t r;
        rot_init(&r, 100);
        for (int i = 0; i < 10000; i++) (void)rot_write(&r, 1);
        CHECK(rot_total(&r) == 10000, "B2 10000x1B 总量应为 10000");
        CHECK(r.gen == 99 && r.bytes == 100,
              "B2 10000B/100 应为 99 个已封段 + 写满当前段 100，得 gen=%d bytes=%lu",
              r.gen, r.bytes);
        verify_state("B2:10000x1", &r, 10000);
    }
    printf("    切分边界等价性（同一总量不同写法）:\n");
    check_chunking_equivalence(350, 100);
    check_chunking_equivalence(12345, 100);
    check_chunking_equivalence(1048576, 100);

    /* ---- C. 标准 7：单次写入 1B .. 1MiB 每个档位，满足前四条 ---- */
    printf("\n[C] 单次写入量扫参 1B .. 1MiB（L=100）\n");
    int c_points = 0;
    for (unsigned long w = 1; w <= 128; w++) { /* 小尺寸逐字节档 */
        rot_t r;
        rot_init(&r, 100);
        int rr = rot_write(&r, w);
        CHECK((unsigned long)rr == ref_gen(w, 100), "C dense w=%lu: 返回 %d != %lu",
              w, rr, ref_gen(w, 100));
        verify_state("C:dense", &r, w);
        c_points++;
    }
    static const unsigned long sizes[] = {
        129, 130, 150, 200, 255, 256, 257, 300, 349, 350, 351,
        511, 512, 513, 999, 1000, 1001, 1023, 1024, 1025,
        4095, 4096, 4097, 8191, 8192, 8193, 16384, 32768,
        65535, 65536, 65537, 131072, 262144, 524288, 1048576
    };
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        unsigned long w = sizes[i];
        rot_t r;
        rot_init(&r, 100);
        int rr = rot_write(&r, w);
        CHECK((unsigned long)rr == ref_gen(w, 100), "C w=%lu: 返回 %d != 参考 %lu",
              w, rr, ref_gen(w, 100));
        verify_state("C:grid", &r, w);
        c_points++;
    }
    {
        rot_t r;
        rot_init(&r, 100);
        int rr = rot_write(&r, 1048576UL); /* 1 MiB */
        CHECK(rr == 10485, "1MiB/100 应滚 10485 次，实际 %d", rr);
        CHECK(r.gen == 10485 && r.bytes == 76,
              "1MiB/100 应为 gen=10485 bytes=76，得 gen=%d bytes=%lu", r.gen, r.bytes);
    }
    printf("    C 扫过 %d 个写入量档位，全部满足标准 1-4\n", c_points);

    /* ---- D. 标准 8：上限 100B .. 1GiB 每个档位，满足前三条（实查四条） ---- */
    printf("\n[D] 段上限扫参 100B .. 1GiB\n");
    int d_points = 0;
    for (unsigned long L = 100; L <= 1073741824UL; L *= 2) { /* 几何档 100,200,...,838860800 */
        limit_battery(L);
        d_points++;
        if (L > 1073741824UL / 2) break; /* 防止下一次 *=2 越过并避免溢出 */
    }
    static const unsigned long limits[] = {
        100, 101, 127, 128, 129, 199, 201, 255, 256, 257,
        1023, 1024, 1025, 65535, 65536, 65537,
        1048575, 1048576, 1048577, 1073741823UL, 1073741824UL
    };
    for (unsigned i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        limit_battery(limits[i]);
        d_points++;
    }
    printf("    D 扫过 %d 个上限档位（含端点与边界邻值），每档 5 组工况全部通过\n", d_points);

    /* ---- E. 压缩压测：长时间随机混合写入（对应十分钟压测场景） ---- */
    printf("\n[E] 随机压力与差分\n");
    {
        rot_t r;
        rot_init(&r, 100);
        unsigned long S = 0;
        for (int i = 0; i < 200000; i++) {
            unsigned long n = 1 + xrnd() % 350; /* 现场分布：1..350B */
            unsigned long before = S;
            S += n;
            int rr = rot_write(&r, n);
            CHECK((unsigned long)rr == ref_gen(S, 100) - ref_gen(before, 100),
                  "E1 第%d次滚动数不符", i + 1);
            CHECK(r.bytes <= 100, "E1 第%d次后超上限", i + 1);
            CHECK(rot_total(&r) == S, "E1 第%d次总量不符", i + 1);
        }
        printf("    E1 200000 次 1..350B 混合: S=%lu gen=%d bytes=%lu\n", S, r.gen, r.bytes);
        verify_state("E1:soak", &r, S);
    }
    {
        /* 3000 组随机 (L, 写入序列) 差分；L 甚至覆盖 1..4096 的小上限 */
        for (int t = 0; t < 3000; t++) {
            unsigned long L = 1 + xrnd() % 4096;
            int nw = 1 + (int)(xrnd() % 200);
            rot_t r;
            rot_init(&r, L);
            unsigned long S = 0;
            for (int i = 0; i < nw; i++) {
                unsigned long n = 1 + xrnd() % 1000;
                if (xrnd() % 32 == 0) n = 1 + xrnd() % 20000; /* 偶发超大单次写 */
                S += n;
                (void)rot_write(&r, n);
                CHECK(r.bytes <= L, "E2 trial=%d L=%lu write#%d 后超上限", t, L, i + 1);
                CHECK(rot_total(&r) == S, "E2 trial=%d L=%lu 总量不符", t, L);
            }
            char tag[64];
            snprintf(tag, sizeof(tag), "E2 trial=%d L=%lu", t, L);
            verify_state(tag, &r, S);
        }
        printf("    E2 3000 组随机上限/序列差分全部通过（种子固定可复现）\n");
    }

    /* ---- 汇总 ---- */
    printf("\n================================================\n");
    printf("logrot acceptance checks=%d failures=%d\n", g_checks, g_failures);
    if (g_failures == 0) {
        printf("LOGROT ALL ACCEPTANCE CHECKS PASSED "
               "(标准1-4、6-8；标准5 见 make bench-logrot)\n");
        return 0;
    }
    printf("LOGROT ACCEPTANCE FAILED\n");
    return 1;
}
