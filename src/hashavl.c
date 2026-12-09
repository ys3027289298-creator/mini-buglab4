#include "hashavl.h"
#include <stdint.h>
#include <stdlib.h>

/* Fibonacci 哈希：取 32 位乘积的高 log2(nb) 位作桶号。
 * 用高位而非取模（低位），键的低位有规律（对齐 ID、负键）时分布仍均匀。 */
static unsigned hv_idx(const hv_t *h, int key) {
    return (unsigned)(((uint32_t)key * 2654435761u) >> h->shift);
}

void hv_init(hv_t *h) {
    h->nb = HB;
    h->shift = 32 - 4; /* log2(HB) = 4 */
    h->used = 0;
    h->b = calloc(h->nb, sizeof *h->b);
    if (!h->b) h->nb = 0;
}

static int hv_grow(hv_t *h) {
    size_t nnb = h->nb * 2;
    hent_t **nb = calloc(nnb, sizeof *nb);
    if (!nb) return 0;
    unsigned nshift = h->shift - 1;
    for (size_t i = 0; i < h->nb; i++) {
        hent_t *e = h->b[i];
        while (e) {
            hent_t *nx = e->next;
            unsigned idx = (unsigned)(((uint32_t)e->key * 2654435761u) >> nshift);
            e->next = nb[idx];
            nb[idx] = e;
            e = nx;
        }
    }
    free(h->b);
    h->b = nb;
    h->nb = nnb;
    h->shift = nshift;
    return 1;
}

int hv_put(hv_t *h, int key) {
    if (!h->b) return 0;
    unsigned idx = hv_idx(h, key);
    for (hent_t *e = h->b[idx]; e; e = e->next)
        if (e->key == key) return 1; /* 同键去重，只占一条 */
    if ((h->used + 1) * 4 > h->nb * 3)
        hv_grow(h); /* 扩容失败不致命：链变长但功能仍正确 */
    idx = hv_idx(h, key); /* 扩容后桶号可能变化，重算 */
    hent_t *e = malloc(sizeof *e);
    if (!e) return 0;
    e->key = key;
    e->next = h->b[idx];
    h->b[idx] = e;
    h->used++;
    return 1;
}

int hv_has(const hv_t *h, int key) {
    if (!h->b) return 0;
    unsigned idx = hv_idx(h, key);
    for (hent_t *e = h->b[idx]; e; e = e->next)
        if (e->key == key) return 1;
    return 0;
}

void hv_free(hv_t *h) {
    if (!h->b) return;
    for (size_t i = 0; i < h->nb; i++) {
        hent_t *e = h->b[i];
        while (e) {
            hent_t *nx = e->next;
            free(e);
            e = nx;
        }
    }
    free(h->b);
    h->b = NULL;
    h->nb = 0;
    h->used = 0;
}
