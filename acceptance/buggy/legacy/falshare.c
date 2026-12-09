#include "legacy_cnt.h"

/* 原样保留 c04d9ca 的缺陷实现，供验收脚本复现事故。不改动。 */
void legacy_cnt_init(legacy_cnt_t *c) { c->a = c->b = c->c = c->d = 0; }
void legacy_cnt_inc(legacy_cnt_t *c, int which) {
    switch (which) {
    case 0: c->a++; break;
    case 1: c->b++; break;
    case 2: c->c++; break;
    default: c->d++; break;
    }
}
long legacy_cnt_get(const legacy_cnt_t *c, int which) {
    switch (which) {
    case 0: return c->a;
    case 1: return c->b;
    case 2: return c->c;
    default: return c->d;
    }
}
