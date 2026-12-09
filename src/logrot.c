#include "logrot.h"
void rot_init(rot_t *r, unsigned long limit) { r->bytes = 0; r->limit = limit; r->gen = 0; }
int rot_write(rot_t *r, unsigned long n) {
    int rolled = 0;
    r->bytes += n;
    /* 只比一次，写入量本身超过上限时不会循环 */
    if (r->bytes > r->limit) { r->gen++; r->bytes = 0; rolled++; }
    return rolled;
}
