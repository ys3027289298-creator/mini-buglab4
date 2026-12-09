#include "refcount2.h"
void rc_init(rc_t *o, dstr_fn fn) { o->rc = 1; o->destroy = fn; }
void rc_get(rc_t *o) { o->rc++; }
int rc_put(rc_t *o) {
    /* 先减再判，减到零之后还允许再减成负数 */
    o->rc--;
    if (o->rc == 0) { if (o->destroy) o->destroy(o); return 1; }
    return 0;
}
