#include <stddef.h>
/*
 * 段式日志轮转（segment rotation）。
 *
 * rot_t 只描述“当前段”的记账状态：
 *   bytes : 当前段已写入字节数，任何 rot_write 返回后恒有 0 <= bytes <= limit
 *   limit : 单个段的容量上限（字节），取值范围按验收为 100 .. 1GiB
 *   gen   : 已经滚出（封掉）的段数，每滚动一次 +1
 *
 * 段边界落在连续字节流的 limit 整数倍处；写入边界不影响分段结果。
 * 由此得到两个对账不变量：
 *   1. 当前段大小 r->bytes 永远不超过 r->limit；
 *   2. 所有段的总量 = gen * limit + bytes = 累计写入字节数 rot_total()。
 *
 * 触发规则为“严格超过”：bytes 恰好等于 limit 时段是写满的当前段，
 * 不立即滚动，下一次写入才滚（与“不超过上限”的验收口径一致）。
 */
typedef struct {
    unsigned long bytes;
    unsigned long limit;
    int           gen;
} rot_t;

void rot_init(rot_t *r, unsigned long limit);

/* 写 n 字节：按段容量把本次写入切分到若干段，超过上限就循环滚够次数，
 * 返回本次调用实际滚动的次数。单次 n 远大于 limit 也不会丢字节。 */
int rot_write(rot_t *r, unsigned long n);

/* 段表总量对账值：已封段（每段 limit）+ 当前段（bytes）。 */
unsigned long rot_total(const rot_t *r);
