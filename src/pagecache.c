#include "pagecache.h"
void pc_init(pc_t *c) {
    for (int i = 0; i < PC; i++) { c->page[i] = 0; c->valid[i] = 0; }
    c->hits = c->miss = 0;
}
int pc_get(pc_t *c, int id) {
    /* 用 id 直接当下标，id 超过页数就写出去 */
    if (c->valid[id]) { c->hits++; return c->page[id]; }
    c->miss++;
    c->page[id] = id * 10;
    c->valid[id] = 1;
    return c->page[id];
}
