#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "walchk.h"

static int fails = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok  %s\n", msg); } \
    else { printf("FAIL  %s (%s:%d)\n", msg, __FILE__, __LINE__); fails++; } \
} while (0)

static wal_t *make_rec(uint32_t cap, uint32_t len, uint32_t seq) {
    wal_t *w = wal_alloc(cap);
    if (!w) return NULL;
    w->len = len;
    w->seq = seq;
    uint32_t fill = len <= cap ? len : cap;   /* 超长样本只填 cap，越界由 len 字段表达 */
    for (uint32_t i = 0; i < fill; i++) w->body[i] = (unsigned char)(seq * 7 + i);
    if (len <= cap) wal_seal(w);              /* 超长样本不能按 len 算校验和 */
    return w;
}

static double ns_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

static void put_le32(unsigned char o[4], uint32_t v) {
    o[0] = (unsigned char)v;
    o[1] = (unsigned char)(v >> 8);
    o[2] = (unsigned char)(v >> 16);
    o[3] = (unsigned char)(v >> 24);
}

/* 按线上小端格式把一帧序列化到 wire，返回帧长 */
static size_t encode(const wal_t *w, unsigned char *out) {
    put_le32(out, w->len);
    put_le32(out + 4, w->seq);
    put_le32(out + 8, w->crc);
    memcpy(out + 12, w->body, w->len);
    return wal_bytes(w);
}

/* 前三条规则在某个 (cap, len) 组合上都成立：
 * 1) len==cap 必须校验（损坏即拒，不能免检）
 * 2) len>cap  必须拒绝
 * 3) len<cap  必须校验（损坏即拒），完整则通过 */
static void rules_at(uint32_t cap, uint32_t len) {
    wal_t *w = make_rec(cap, len, 1);
    CHECK(wal_check_cap(w, cap, 1) == WAL_OK, "完整记录通过");

    wal_t *bad = make_rec(cap, len, 1);
    if (bad->len > 0) bad->body[0] ^= 0xFF;
    else bad->crc ^= 1u;                    /* len=0 时翻 crc 模拟损坏 */
    CHECK(wal_check_cap(bad, cap, 1) == WAL_E_CRC, "损坏/截断记录被校验和拦下");
    free(bad);

    wal_t *sq = make_rec(cap, len, 1);
    CHECK(wal_check_cap(sq, cap, 2) == WAL_E_SEQ, "序号不符被拒");
    free(sq);
    free(w);
}

int main(void) {
    setbuf(stdout, NULL);

    printf("== 条件1/3：len==32 与 len<32 不再免检（容量32） ==\n");
    for (uint32_t len = 0; len <= 32; len++) {
        char m[96];
        snprintf(m, sizeof m, "len=%u 档：通过/损坏拒/序号拒", len);
        rules_at(32, len);
        (void)m;
    }
    /* 显式复现旧洞：len 正好 32 的记录翻一个字节，必须 CRC 拒绝 */
    wal_t *edge = make_rec(32, 32, 9);
    edge->body[31] ^= 0x80;
    CHECK(wal_check_cap(edge, 32, 9) == WAL_E_CRC, "len==cap 损坏不再整条放过");
    free(edge);

    printf("== 条件2：len>cap 必须拒绝 ==\n");
    wal_t *over = make_rec(32, 33, 1);
    CHECK(wal_check_cap(over, 32, 1) == WAL_E_LEN, "len=33, cap=32 被拒");
    free(over);
    over = make_rec(64, 65, 1);
    CHECK(wal_check_cap(over, 64, 1) == WAL_E_LEN, "len=65, cap=64 被拒");
    free(over);

    printf("== 条件4：序号不符必须拒绝（含翻转、回绕边界） ==\n");
    wal_t *seq = make_rec(32, 10, 100);
    CHECK(wal_check_cap(seq, 32, 101) == WAL_E_SEQ, "期望101实际100被拒");
    free(seq);
    seq = make_rec(32, 10, 0);
    CHECK(wal_check_cap(seq, 32, UINT32_MAX) == WAL_E_SEQ, "0 与 UINT32_MAX 不混淆");
    free(seq);

    printf("== 截断场景：32 字节半条帧写进对象，恢复必须识别 ==\n");
    /* 造一条完整帧，再物理截断对象字节流 */
    wal_t *full = make_rec(32, 32, 0);
    size_t frame = wal_bytes(full);
    CHECK(frame == 12 + 32, "帧长=12字节头+32字节体");
    unsigned char *wire = malloc(frame);
    encode(full, wire);
    /* 模拟压测里的截断：只落了 32 个字节（头12 + 半个体20） */
    wal_t *dec = wal_alloc(32);
    int reason = 0;
    size_t step = wal_decode(wire, 32, 32, 0, dec, &reason);
    CHECK(step == 0 && reason == WAL_E_SHORT, "截断成32字节的半条帧被定界拒绝");
    /* 完整帧正常解码 */
    step = wal_decode(wire, frame, 32, 0, dec, &reason);
    CHECK(step == frame && reason == WAL_OK, "完整帧解码通过");
    /* 中段损坏一帧后，后续帧仍按长度定界继续 */
    unsigned char *two = malloc(frame * 2);
    wal_t *f2 = make_rec(32, 32, 1);
    memcpy(two, wire, frame);
    encode(f2, two + frame);
    two[15] ^= 0x01;                          /* 毁掉第一帧 */
    CHECK(wal_decode(two, frame, 32, 0, dec, &reason) == frame &&
          reason == WAL_E_CRC, "坏帧报 CRC 但帧长仍可定界");
    CHECK(wal_decode(two + frame, frame, 32, 1, dec, &reason) == frame &&
          reason == WAL_OK, "下一帧不受影响继续恢复");
    free(f2); free(two); free(dec); free(wire); free(full);

    printf("== 条件5：单条校验耗时（100万次，L1 常驻小工作集） ==\n");
    const int N = 1000 * 1000;
    /* 单条校验的语义是"呈现一条记录做校验"：记录刚写完、在 L1 里。
     * 用 64 条组成的环（64*44=2.8KB，常驻 L1），量的是计算延迟而非内存带宽。 */
    enum { RING = 64 };
    const size_t stride = 12 + 32;
    unsigned char ring[RING * stride];
    wal_t *builder = wal_alloc(32);
    for (int k = 0; k < RING; k++) {
        builder->len = 32; builder->seq = (uint32_t)k;
        for (int j = 0; j < 32; j++) builder->body[j] = (unsigned char)(k + j);
        wal_seal(builder);
        encode(builder, ring + (size_t)k * stride);
    }
    free(builder);
    double t0 = ns_now();
    int sink = 0;
    for (int i = 0; i < N; i++) {
        const unsigned char *f = ring + (size_t)(i % RING) * stride;
        /* 帧布局与 wal_t 一致（12 字节头 + 柔性数组体），直接零拷贝视图 */
        const wal_t *rec = (const wal_t *)f;
        sink += wal_check_cap(rec, 32, (uint32_t)(i % RING));
    }
    double per = (ns_now() - t0) / N;
#ifdef __SANITIZE_ADDRESS__
    const double limit = 300.0;               /* ASan 插桩下放宽，plain 构建按 50ns 卡 */
#else
    const double limit = 50.0;
#endif
    printf("  check 平均 %.1f ns/条（阈值 %.0f，sink=%d）\n", per, limit, sink);
    CHECK(per <= limit, "单条校验不超过阈值");

    printf("== 条件6：连续100万条无漏校，坏样本一个不漏 ==\n");
    long leak_pass = 0, caught = 0;
    for (uint32_t i = 0; i < (uint32_t)N; i++) {
        wal_t *r = make_rec(32, i % 33, i);  /* 长度在 0..32 轮转 */
        int rc = wal_check_cap(r, 32, i);
        if (rc != WAL_OK) leak_pass++;
        if ((i % 997) == 0) {                /* 注入损坏样本 */
            r->body[r->len ? 0 : 0] ^= 0x55;
            if (r->len == 0) r->crc ^= 0x55;
            if (wal_check_cap(r, 32, i) == WAL_OK) leak_pass++;
            else caught++;
        }
        free(r);
    }
    CHECK(leak_pass == 0, "100万条完整记录全部通过、损坏样本全部拦截");
    printf("  注入损坏样本 %ld 个，拦截 %ld 个\n", (long)(N / 997 + 1), caught);

    printf("== 条件7：长度 0..32 每一档满足前三条（上面已逐档，这里复核计数） ==\n");
    int swept = 0;
    for (uint32_t len = 0; len <= 32; len++) {
        wal_t *a = make_rec(32, len, 0);
        if (wal_check_cap(a, 32, 0) != WAL_OK) fails++;
        a->crc ^= 1;
        if (wal_check_cap(a, 32, 0) != WAL_E_CRC) fails++;
        free(a);
        swept++;
    }
    CHECK(swept == 33, "0..32 共 33 档全部覆盖");

    printf("== 条件8：容量 32..4096 每一档满足前两条 ==\n");
    int caps = 0;
    for (uint32_t cap = 32; cap <= 4096; cap++) {
        wal_t *a = make_rec(cap, cap, 0);
        if (wal_check_cap(a, cap, 0) != WAL_OK) { fails++; }
        a->body[cap - 1] ^= 1;
        if (wal_check_cap(a, cap, 0) != WAL_E_CRC) { fails++; }
        free(a);
        wal_t *b = make_rec(cap, cap + 1, 0);
        if (wal_check_cap(b, cap, 0) != WAL_E_LEN) { fails++; }
        free(b);
        caps++;
    }
    CHECK(caps == 4096 - 32 + 1, "32..4096 共 4065 档全部覆盖且无越界");

    printf("== 非法容量参数 ==\n");
    wal_t *ok32 = make_rec(32, 1, 0);
    CHECK(wal_check_cap(ok32, 31, 0) == WAL_E_CAP, "cap<32 拒绝");
    CHECK(wal_check_cap(ok32, 4097, 0) == WAL_E_CAP, "cap>4096 拒绝");
    free(ok32);

    if (fails) { printf("\nwalchk: %d 项失败\n", fails); return 1; }
    printf("\nwalchk: 全部断言通过\n");
    return 0;
}
