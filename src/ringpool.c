#include "ringpool.h"

void rp_init(rp_t *p, int *ring, unsigned char *owned, int cap) {
    p->ring  = ring;
    p->owned = owned;
    p->cap   = cap > 0 ? cap : 0;
    for (int i = 0; i < p->cap; i++) {
        ring[i] = i;       /* 初始每个空闲槽挂自己的槽号 */
        owned[i] = 0;      /* 全部在环内，没有外借对象 */
    }
    p->head = p->tail = 0;
    p->count = p->cap;
}

int rp_get(rp_t *p) {
    if (p->count == 0) return -1;                /* 池满：取失败 */
    int slot = p->ring[p->head];
    if (++p->head == p->cap) p->head = 0;        /* 下标回绕，槽号身份不变 */
    p->count--;
    p->owned[slot] = 1;                          /* 标记对象已外借 */
    return slot;
}

void rp_put(rp_t *p, int slot) {
    if (slot < 0 || slot >= p->cap) return;      /* 非法槽号：拒绝 */
    if (!p->owned[slot]) return;                 /* 重复归还：该槽本就在环内，拒绝 */
    p->owned[slot] = 0;
    p->ring[p->tail] = slot;
    if (++p->tail == p->cap) p->tail = 0;        /* 下标回绕，落到环尾 */
    p->count++;
}

int rp_used(const rp_t *p) { return p->cap - p->count; }
