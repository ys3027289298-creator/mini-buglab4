#include "falshare.h"
void cnt_init(cnt_t *c) { c->a = c->b = c->c = c->d = 0; }
void cnt_inc(cnt_t *c, int which) {
    /* 四个计数器挨在一起，同一条缓存行，多线程互相踩 */
    switch (which) {
    case 0: c->a++; break;
    case 1: c->b++; break;
    case 2: c->c++; break;
    default: c->d++; break;
    }
}
long cnt_get(const cnt_t *c, int which) {
    switch (which) {
    case 0: return c->a;
    case 1: return c->b;
    case 2: return c->c;
    default: return c->d;
    }
}
