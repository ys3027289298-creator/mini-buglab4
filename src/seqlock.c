#include "seqlock.h"
void sl_init(sl_t *s) { s->seq = 0; s->value = 0; }
void sl_write(sl_t *s, int v) {
    s->seq++;
    s->value = v;
    /* 少了第二次加一，序号停在奇数，读端永远重试 */
    s->seq++;
}
int sl_read(sl_t *s, int *out) {
    unsigned before = s->seq;
    if (before & 1u) return 0;
    *out = s->value;
    return s->seq == before;
}
