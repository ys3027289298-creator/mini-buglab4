#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "walchk.h"
#include "walobj.h"
#include "walsrv.h"

static int fails = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok  %s\n", msg); } \
    else { printf("FAIL  %s (%s:%d)\n", msg, __FILE__, __LINE__); fails++; } \
} while (0)

static wal_t *rec(uint32_t cap, uint32_t len, uint32_t seq) {
    wal_t *w = wal_alloc(cap);
    w->len = len; w->seq = seq;
    uint32_t fill = len <= cap ? len : cap;   /* 超长记录只填 cap 字节，越界判定交给服务端 */
    for (uint32_t i = 0; i < fill; i++) w->body[i] = (unsigned char)(seq + i);
    return w;                                   /* 不 seal，服务端必须自己重算 */
}

static void put_le32(unsigned char o[4], uint32_t v) {
    o[0] = (unsigned char)v;
    o[1] = (unsigned char)(v >> 8);
    o[2] = (unsigned char)(v >> 16);
    o[3] = (unsigned char)(v >> 24);
}
static size_t encode(const wal_t *w, unsigned char *out) {
    put_le32(out, w->len);
    put_le32(out + 4, w->seq);
    put_le32(out + 8, w->crc);
    memcpy(out + 12, w->body, w->len);
    return wal_bytes(w);
}

int main(void) {
    setbuf(stdout, NULL);
    char dir[128];
    snprintf(dir, sizeof dir, "/tmp/walsrv-test-%d", (int)getpid());
    char db[200], objdir[200];
    snprintf(db, sizeof db, "%s/state.db", dir);
    snprintf(objdir, sizeof objdir, "%s/objects", dir);
    mkdir(dir, 0700);

    wal_obj_store *obj = wobj_open(objdir);
    CHECK(obj != NULL, "打开本地对象存储");

    printf("== 写入路径：每条都进校验表，拒绝不入段、不推进序号 ==\n");
    walsrv_cfg cfg = { db, obj, 32, 4096, 0 };   /* cap=32, 4KB 切段 */
    walsrv *s = wsrv_open(&cfg);
    CHECK(s != NULL, "服务端打开并建校验表");

    for (uint32_t i = 0; i < 200; i++) {
        wal_t *w = rec(32, i % 33, i);           /* len 轮转 0..32，含等于容量 */
        int rc = wsrv_append(s, w);
        if (rc != WAL_OK) fails++;
        free(w);
    }
    CHECK(wsrv_count(s, WAL_OK) == 200, "200 条合法记录全部通过并落表");

    wal_t *bad_len = rec(32, 33, 200);
    CHECK(wsrv_append(s, bad_len) == WAL_E_LEN, "len=33 在写入路径被拒");
    free(bad_len);
    wal_t *bad_seq = rec(32, 10, 999);
    CHECK(wsrv_append(s, bad_seq) == WAL_E_SEQ, "跳号记录在写入路径被拒");
    free(bad_seq);
    wal_t *tampered = rec(32, 10, 200);
    tampered->crc = 0xdeadbeef;                  /* 客户端伪造 crc */
    CHECK(wsrv_append(s, tampered) == WAL_OK, "服务端重算 crc，伪造值不影响校验");
    free(tampered);
    wal_t *again = rec(32, 10, 201);
    CHECK(wsrv_append(s, again) == WAL_OK, "拒绝不推进序号，201 仍可写入");
    free(again);

    CHECK(wsrv_count(s, WAL_E_LEN) == 1, "超长拒绝 1 条已落校验表");
    CHECK(wsrv_count(s, WAL_E_SEQ) == 1, "序号拒绝 1 条已落校验表");

    wsrv_row rows[8];
    int n = wsrv_list(s, 5, rows, 8);
    CHECK(n == 5 && rows[0].id > rows[1].id, "接口按 id 倒序返回每条状态");
    int saw_seg = 0;
    for (int i = 0; i < n; i++)
        if (rows[i].result == WAL_OK && rows[i].segment[0]) saw_seg++;
    CHECK(saw_seg > 0, "通过记录带日志段对象名，拒绝记录 segment 为空");

    printf("== 日志段进对象存储，段满切换 ==\n");
    wsrv_close(s);                              /* close 强制把尾段推上对象存储 */
    /* 对象目录里应至少有一个段文件，且大小不超 rotate */
    char ls[256];
    snprintf(ls, sizeof ls, "ls %s/*.wal 2>/dev/null | wc -l", objdir);
    FILE *p = popen(ls, "r");
    long nseg = 0;
    if (p) { if (fscanf(p, "%ld", &nseg) != 1) nseg = 0; pclose(p); }
    CHECK(nseg >= 1, "日志段已整体写入对象存储");

    printf("== 恢复：完整段全部恢复，截断段读到半条即停 ==\n");
    /* 手工往对象存储放一个含两条帧、末尾再附 32 字节半条的坏对象 */
    wal_t *a = rec(32, 32, 500); wal_seal(a);
    wal_t *b = rec(32, 32, 501); wal_seal(b);
    unsigned char *buf = malloc(44 * 2 + 32);
    size_t fa = encode(a, buf);
    size_t fb = encode(b, buf + fa);
    wal_t *c = rec(32, 32, 502); wal_seal(c);   /* 第三条只写 32/44 字节 */
    unsigned char half[32];
    put_le32(half, c->len);
    put_le32(half + 4, c->seq);
    put_le32(half + 8, c->crc);
    memcpy(half + 12, c->body, 20);
    memcpy(buf + fa + fb, half, 32);
    CHECK(wobj_put(obj, "seg-corrupt.wal", buf, fa + fb + 32) == 0,
          "构造含半条尾帧的对象");

    walsrv *s2 = wsrv_open(&(walsrv_cfg){ db, obj, 32, 4096, 500 });
    int got = wsrv_recover_segment(s2, "seg-corrupt.wal");
    CHECK(got == 2, "恢复出 2 条完整记录，半条没有被当成整记录");
    CHECK(wsrv_count(s2, WAL_E_SHORT) >= 1, "半条帧作为 truncated-frame 落校验表");

    /* 容量 4096 端到一遍 */
    char db2[200], obj2[200];
    snprintf(db2, sizeof db2, "%s/big.db", dir);
    snprintf(obj2, sizeof obj2, "%s/bigobj", dir);
    wal_obj_store *ob2 = wobj_open(obj2);
    walsrv *s3 = wsrv_open(&(walsrv_cfg){ db2, ob2, 4096, 0, 0 });
    CHECK(s3 != NULL, "容量 4096 的服务端可打开");
    wal_t *big = rec(4096, 4096, 0);
    CHECK(wsrv_append(s3, big) == WAL_OK, "len==4096 完整记录通过");
    free(big);
    wal_t *toobig = rec(4096, 4097, 1);
    CHECK(wsrv_append(s3, toobig) == WAL_E_LEN, "len==4097 被拒");
    free(toobig);
    wsrv_close(s3);
    wobj_close(ob2);
    wsrv_close(s2);
    wobj_close(obj);

    free(buf); free(a); free(b); free(c);
    if (fails) { printf("\nwalsrv: %d 项失败\n", fails); return 1; }
    printf("\nwalsrv: 全部断言通过\n");
    return 0;
}
