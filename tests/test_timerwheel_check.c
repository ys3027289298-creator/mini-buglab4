/* timerwheel 仓库内一致性测试（make 自动收录，ASan/TSan 下均可跑）。
 * 覆盖：
 *   1) 题面复现序列：同一轮先挂 n=3 再挂 n=13，分别在第 3、13 格到期；
 *   2) 分段扫描 n=1..256，每段同延迟 2 个定时器，到期格号必须精确等于 n；
 *   3) 在非零时钟相位挂载，到期格号必须等于 base+n；
 *   4) 随机混合延迟/随机挂载时刻，逐拍与精确事件表差分，计数必须逐拍一致。
 * 重型指标（1M 内存/分位耗时）在 acceptance/timerwheel_accept.c 中单独测。
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "timerwheel.h"

static int g_failures;

#define CHECK(cond, msg)                                                                 \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("timerwheel_check FAIL: %s (line %d)\n", msg, __LINE__);              \
            g_failures++;                                                                \
        }                                                                                \
    } while (0)

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static uint32_t xrnd(void) {
    uint64_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rng_state = x;
    return (uint32_t)(x >> 32);
}

/* 题面原始复现：n=3 与 n=13 同批，n=13 不得丢失、不得提前。 */
static void check_repro(void) {
    tw_t t;
    tw_init(&t);
    int r3 = tw_add(&t, 3);
    int r13 = tw_add(&t, 13);
    CHECK(r3 == 3, "tw_add(3) returns grid 3");
    CHECK(r13 == 13, "tw_add(13) returns grid 13");

    int at_beat[32];
    int at_count[32];
    memset(at_beat, 0, sizeof(at_beat));
    for (int b = 1; b <= 20; b++) {
        int d = tw_tick(&t);
        if (d) {
            int found = 0;
            for (int i = 0; i < 32; i++)
                if (at_beat[i] == 0) {
                    at_beat[i] = b;
                    at_count[i] = d;
                    found = 1;
                    break;
                }
            CHECK(found, "expiry record slot available");
        }
    }
    CHECK(at_beat[0] == 3 && at_count[0] == 1, "n=3 fires exactly at beat 3");
    CHECK(at_beat[1] == 13 && at_count[1] == 1, "n=13 fires exactly at beat 13");
    CHECK(at_beat[2] == 0, "no other expirations in the window");
    CHECK(tw_resident(&t) == 0, "repro wheel drained");
    tw_destroy(&t);
    printf("timerwheel_check: repro n=3@3, n=13@13 OK\n");
}

/* 分段扫描：每个 n 一个新轮，同延迟 K 个，必须只在第 n 拍返回 K。 */
static void check_segments(void) {
    enum { K = 2 };
    for (int n = 1; n <= 256; n++) {
        tw_t t;
        tw_init(&t);
        for (int k = 0; k < K; k++)
            CHECK(tw_add(&t, n) == n, "segment add returns n");
        int fired_total = 0;
        int first_beat = -1;
        int wrong_beats = 0;
        for (int b = 1; b <= n + 8; b++) {
            int d = tw_tick(&t);
            if (d != 0) {
                if (b != n)
                    wrong_beats++;
                if (first_beat < 0)
                    first_beat = b;
                fired_total += d;
            }
        }
        CHECK(first_beat == n, "segment fires at expected grid n");
        CHECK(wrong_beats == 0, "no off-grid expirations in segment");
        CHECK(fired_total == K, "segment delivers all timers");
        CHECK(tw_resident(&t) == 0, "segment wheel drained");
        tw_destroy(&t);
    }
    printf("timerwheel_check: segmented sweep n=1..256 (K=%d) OK\n", K);
}

/* 在 base 拍空转后挂载，到期格号必须是 base+n（相位对齐）。 */
static void check_phase(void) {
    const int bases[] = {0, 1, 7, 8, 9, 31, 32, 33, 100, 255, 256, 1000};
    const int ns[] = {1, 2, 7, 8, 9, 13, 16, 17, 32, 64, 65, 128, 257, 1000};
    for (unsigned bi = 0; bi < sizeof(bases) / sizeof(bases[0]); bi++) {
        for (unsigned ni = 0; ni < sizeof(ns) / sizeof(ns[0]); ni++) {
            int base = bases[bi], n = ns[ni];
            tw_t t;
            tw_init(&t);
            for (int b = 0; b < base; b++)
                tw_tick(&t);
            CHECK((int)tw_now(&t) == base, "phase base clock");
            int r = tw_add(&t, n);
            CHECK(r == base + n, "add return is absolute grid base+n");
            int got_beat = -1, got_count = 0;
            for (int b = 1; b <= n + 16; b++) {
                int d = tw_tick(&t);
                if (d) {
                    got_beat = base + b; /* b 是相对挂载后的第几次 tick */
                    got_count = d;
                    break;
                }
            }
            CHECK(got_beat == base + n, "phase-aligned expiry grid");
            CHECK(got_count == 1, "phase expiry count");
            tw_destroy(&t);
        }
    }
    printf("timerwheel_check: phase alignment matrix OK\n");
}

/* 随机混合负载：逐拍与精确事件表差分。 */
static void check_mixed_oracle(void) {
    enum { MEV = 600, HMAX = 200000 };
    typedef struct {
        uint32_t at;
        int n;
    } ev_t;
    static ev_t ev[MEV];
    static int expected[HMAX];
    memset(expected, 0, sizeof(expected));

    uint32_t cur_at = 0;
    uint32_t max_d = 0;
    for (int i = 0; i < MEV; i++) {
        cur_at += xrnd() % 20u;
        int n = 1 + (int)(xrnd() % 400u);
        ev[i].at = cur_at;
        ev[i].n = n;
        uint32_t d = cur_at + (uint32_t)n;
        if (d < HMAX) {
            expected[d]++;
            if (d > max_d)
                max_d = d;
        }
    }
    uint32_t H = max_d + 8;

    tw_t t;
    tw_init(&t);
    int ei = 0, mismatches = 0, fired = 0;
    for (uint32_t b = 1; b <= H; b++) {
        while (ei < MEV && ev[ei].at == (uint32_t)tw_now(&t)) {
            tw_add(&t, ev[ei].n);
            ei++;
        }
        int d = tw_tick(&t);
        int exp = (b < HMAX) ? expected[b] : 0;
        if (d != exp) {
            if (mismatches < 5)
                printf("timerwheel_check MISMATCH beat=%u got=%d expected=%d\n",
                       b, d, exp);
            mismatches++;
        }
        fired += d;
    }
    CHECK(ei == MEV, "all mixed events inserted");
    CHECK(mismatches == 0, "mixed random load matches oracle per beat");
    CHECK(fired == MEV, "all mixed timers fired exactly once");
    CHECK(tw_resident(&t) == 0, "mixed wheel drained");
    tw_destroy(&t);
    printf("timerwheel_check: mixed oracle %d events, horizon %u, mismatches=%d OK\n",
           MEV, H, mismatches);
}

int main(void) {
    setbuf(stdout, NULL);
    check_repro();
    check_segments();
    check_phase();
    check_mixed_oracle();
    if (g_failures) {
        printf("timerwheel_check: %d CHECK(S) FAILED\n", g_failures);
        return 1;
    }
    printf("timerwheel_check: ALL CHECKS PASSED\n");
    return 0;
}
