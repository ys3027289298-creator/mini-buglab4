#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L   /* posix_memalign 需要 */
#endif
#include "falshare.h"

#include <stdlib.h>
#include <string.h>

/*
 * 每个计数器独占一条缓存行。热路径只有一次下标计算、一次地址计算和
 * 一次自增：槽位互不共享缓存行，多线程并发累加时没有缓存行来回迁移。
 * 下标越界直接忽略，避免像原实现那样把越界写落到 d 号槽位。
 */

void cnt_init(cnt_t *c) {
    if (c == NULL) return;
    memset(c, 0, sizeof(*c));
}

void cnt_inc(cnt_t *c, int which) {
    if (c == NULL || which < 0 || which >= CNT_MAX) return;
    c->slot[which].v++;
}

long cnt_get(const cnt_t *c, int which) {
    if (c == NULL || which < 0 || which >= CNT_MAX) return 0;
    return c->slot[which].v;
}

const long *cnt_addr(const cnt_t *c, int which) {
    if (c == NULL || which < 0 || which >= CNT_MAX) return NULL;
    return &c->slot[which].v;
}

cnt_t *cnt_new(void) {
    cnt_t *c = NULL;
    /* 64 字节对齐；失败时返回 NULL 而不是退回未对齐的 malloc。 */
    if (posix_memalign((void **)&c, CNT_CACHELINE, sizeof(*c)) != 0) return NULL;
    cnt_init(c);
    return c;
}

void cnt_delete(cnt_t *c) {
    free(c);
}

void cnt_packed_init(cnt_packed_t *c) {
    if (c == NULL) return;
    memset(c, 0, sizeof(*c));
}

void cnt_packed_inc(cnt_packed_t *c, int which) {
    if (c == NULL || which < 0 || which >= CNT_PACKED_MAX) return;
    c->v[which]++;
}

long cnt_packed_get(const cnt_packed_t *c, int which) {
    if (c == NULL || which < 0 || which >= CNT_PACKED_MAX) return 0;
    return c->v[which];
}

const long *cnt_packed_addr(const cnt_packed_t *c, int which) {
    if (c == NULL || which < 0 || which >= CNT_PACKED_MAX) return NULL;
    return &c->v[which];
}
