#include "shared_line.h"

/*
 * 反面对照：容器 64 字节对齐，但 4 个 long 都在同一条缓存行（32 字节）。
 * 它满足“对齐”的字面要求，却仍是伪共享。正式实现把每个计数器隔离到
 * 独立缓存行，本文件用于证明验收判据看的是“地址是否同行”，而不是
 * “结构体是否对齐”。不改动。
 */
void shared_line_init(shared_line_t *c) { c->v[0] = c->v[1] = c->v[2] = c->v[3] = 0; }
void shared_line_inc(shared_line_t *c, int which) {
    c->v[which & 3]++;
}
long shared_line_get(const shared_line_t *c, int which) { return c->v[which & 3]; }
