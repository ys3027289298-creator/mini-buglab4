#ifndef TIMERWHEEL_H
#define TIMERWHEEL_H

#include <stddef.h>
#include <stdint.h>

/* 时间轮：最细层保持原来的 8 个槽位（TWHEEL）。
 *
 * 旧实现只有一层 8 槽，tw_add 直接写 due[pos+n]：n>8 时越界，且大格数
 * 被写到轮表之外、tw_tick 永远读不到，定时器永久丢失。
 *
 * 现实现为基 8 的多层级联时间轮（hierarchical timing wheel）：
 *   - 第 L 层（L=0..TW_LEVELS-1）每个槽的粒度是 8^L 拍，共 8 个槽；
 *   - n 落在 (8^L, 8^(L+1)] 的定时器挂到第 L 层，槽号取绝对到期格号
 *     D=now+n 的第 L 个基 8 数字；
 *   - 每拍时钟 +1；在 8^L 拍边界，第 L 层当前槽整体下放到第 L-1 层，
 *     按每个定时器自己的到期格号重新落槽（高层先级联）；
 *   - 最细层当前槽在本拍到期，tw_tick 返回其总数。
 * 同一条路径处理 n<=8 与 n>8，任意 int 格数都在精确的格号到期。
 */
#define TWHEEL 8
#define TW_LEVELS 11 /* 8^11 = 2^33 > INT_MAX，覆盖所有 int 格数 */
#define TW_CHUNK 256 /* 每个分块存 256 个到期格号，即 4 字节/定时器 */

typedef struct tw_chunk {
    struct tw_chunk *next;
    uint32_t used;
    uint32_t due[TW_CHUNK];
} tw_chunk_t;

typedef struct {
    tw_chunk_t *head; /* 分块链头（最早分配） */
    tw_chunk_t *tail; /* 分块链尾 */
    tw_chunk_t *cur;  /* 当前写入分块 */
    uint32_t count;   /* 桶内定时器个数 */
} tw_bucket_t;

typedef struct {
    uint64_t now;                  /* 已推进拍数；下一拍的绝对格号为 now+1 */
    tw_bucket_t b[TW_LEVELS][TWHEEL];
    uint64_t resident;             /* 轮中定时器总数（不含已到期） */
    size_t alloc_bytes;            /* 轮表拥有的分块堆字节 */
} tw_t;

/* 初始化一个空轮（不分配堆内存）。 */
void tw_init(tw_t *t);
/* 释放轮表全部分块；之后不可再用，除非重新 tw_init。 */
void tw_destroy(tw_t *t);

/* 挂一个 n 拍后到期的定时器，返回它的绝对到期格号（初始时钟下即 n）。
 * n 取正整数；n<=0 按 1 拍处理。任意 n（含 13 及更大）都不会越界或丢失。 */
int tw_add(tw_t *t, int n);

/* 推进一拍：级联到期层并返回本拍到期的定时器个数。 */
int tw_tick(tw_t *t);

/* 计量/观测接口（验收与诊断用）。 */
uint64_t tw_now(const tw_t *t);
uint64_t tw_resident(const tw_t *t);
size_t tw_bytes(const tw_t *t);

#endif /* TIMERWHEEL_H */
