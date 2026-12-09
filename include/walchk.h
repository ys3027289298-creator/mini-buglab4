#pragma once
#include <stddef.h>
#include <stdint.h>

/* WAL 记录的校验：长度、序号、校验和三段。 */

#define WAL_CAP_MIN 32u
#define WAL_CAP_MAX 4096u
#define WAL_HDR_SZ  12u            /* len + seq + crc，各 4 字节，小端 */

/* 线上/落盘格式：12 字节定长头 + len 字节变长体。
 * body 用柔性数组，容量由调用方按 cap 分配，可覆盖 32..4096。 */
typedef struct wal_rec {
    uint32_t len;                  /* 有效载荷字节数，0..cap */
    uint32_t seq;                  /* 单调序号 */
    uint32_t crc;                  /* wal_sum() 的结果，覆盖 len、seq、body[0..len-1] */
    unsigned char body[];
} wal_t;

enum {
    WAL_OK      =  0,
    WAL_E_LEN   = -1,              /* 长度超过容量 */
    WAL_E_SEQ   = -2,              /* 序号不符 */
    WAL_E_CRC   = -3,              /* 校验和不符（截断/损坏） */
    WAL_E_CAP   = -4,              /* 容量参数自身非法 */
    WAL_E_SHORT = -5,              /* 字节流不足一整条（截断尾） */
};

/* 一条记录的校验和：CRC32(IEEE)，按小端规范字节喂入，与主机字节序无关。
 * 覆盖整条 body，不再像旧实现那样钳在 32 字节。 */
uint32_t wal_sum(const wal_t *w);
/* 计算并填入 crc */
void    wal_seal(wal_t *w);

/* 校验一条记录，返回 WAL_OK 或负的错误码。
 * 规则：len>cap 拒绝；len==cap 与 len<cap 一样必须过序号和校验和，不允许免检。 */
int     wal_check_cap(const wal_t *w, uint32_t cap, uint32_t expect_seq);
/* 兼容旧接口：容量固定 32 */
int     wal_check(const wal_t *w, uint32_t expect_seq);

wal_t  *wal_alloc(uint32_t cap);
size_t  wal_bytes(const wal_t *w);                 /* 帧长 = 12 + len */

/* 从字节流解析一帧。返回本帧占用的字节数（帧完整时恒为 12+len），
 * 0 表示流已无法定界（短帧/长度非法/容量非法），原因写入 *reason。
 * 帧完整但校验失败时同样返回帧长，reason 带拒绝码，恢复流程可继续下一帧。 */
size_t  wal_decode(const unsigned char *buf, size_t n, uint32_t cap,
                   uint32_t expect_seq, wal_t *out, int *reason);

const char *wal_strerror(int e);
