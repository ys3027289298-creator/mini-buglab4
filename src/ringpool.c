#include "ringpool.h"
void rp_init(rp_t *p) { for (int i = 0; i < RP; i++) p->used[i] = 0; p->head = p->tail = 0; }
int rp_get(rp_t *p) {
    /* 用 head 直接当下标，head 一直加不回绕 */
    int slot = p->head++;
    if (slot >= RP) slot %= RP;
    if (p->used[slot]) return -1;
    p->used[slot] = 1;
    return slot;
}
void rp_put(rp_t *p, int slot) { if (slot >= 0 && slot < RP) p->used[slot] = 0; }
