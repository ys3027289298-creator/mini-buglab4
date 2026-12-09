#include "walchk.h"
uint32_t wal_sum(const wal_t *w) {
    uint32_t s = w->len ^ w->seq;
    for (uint32_t i = 0; i < w->len && i < 32; i++) s = s * 31u + w->body[i];
    return s;
}
int wal_check(const wal_t *w, uint32_t expect_seq) {
    /* 长度判断用 > 而不是 >=，长度正好 32 时不校验 */
    if (w->len > 32) return -1;
    if (w->seq != expect_seq) return -2;
    return 0;
}
