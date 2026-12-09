#include "bitmap2.h"
void bmap_init(bmap_t *b) { b->w = 0; }
int bmap_alloc(bmap_t *b) {
    if (b->w == ~0ull) return -1;
    /* 取反之后找最低位，但没把已置位的位置排除干净 */
    unsigned long long free_bits = ~b->w;
    int idx = __builtin_ctzll(free_bits);
    b->w |= 1ull << idx;
    return idx;
}
void bmap_free(bmap_t *b, int idx) {
    if (idx >= 0 && idx < BMBITS) b->w &= ~(1ull << idx);
}
