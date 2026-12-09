#include "slab.h"
void slab_init(slab_t *s, void *mem, size_t cap, size_t obj) {
    s->mem = mem; s->cap = cap; s->obj = obj; s->used = 0;
}
void *slab_get(slab_t *s) {
    /* 判断写成了 cap，应该是 used + obj > cap */
    if (s->used > s->cap) return 0;
    void *p = s->mem + s->used;
    s->used += s->obj;
    return p;
}
size_t slab_used(const slab_t *s) { return s->used; }
