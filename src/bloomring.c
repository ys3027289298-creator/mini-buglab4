#include "bloomring.h"
void bloom_init(bloom_t *b, int k) {
    for (int i = 0; i < BBITS / 8; i++) b->bm[i] = 0;
    b->k = k;
}
void bloom_add(bloom_t *b, unsigned key) {
    for (int i = 0; i < b->k; i++) {
        /* 位偏移没有对 BBITS 取模，k 大时越界 */
        unsigned bit = (key * 2654435761u + (unsigned)i * 97u) % BBITS;
        b->bm[bit >> 3] |= (unsigned char)(1u << (bit & 7));
    }
}
int bloom_maybe(const bloom_t *b, unsigned key) {
    for (int i = 0; i < b->k; i++) {
        unsigned bit = (key * 2654435761u + (unsigned)i * 97u) % BBITS;
        if (!(b->bm[bit >> 3] & (1u << (bit & 7)))) return 0;
    }
    return 1;
}
