#include "hashavl.h"
void hv_init(hv_t *h) {
    for (int i = 0; i < HB; i++) h->b[i] = 0;
    h->used = 0;
}
int hv_put(hv_t *h, int key) {
    if (h->used >= 128) return 0;
    unsigned idx = ((unsigned)key * 2654435761u) % HB;
    hent_t *e = &h->pool[h->used++];
    e->key = key;
    e->next = h->b[idx];
    h->b[idx] = e;
    return 1;
}
int hv_has(const hv_t *h, int key) {
    unsigned idx = ((unsigned)key * 2654435761u) % HB;
    for (hent_t *e = h->b[idx]; e; e = e->next) if (e->key == key) return 1;
    return 0;
}
