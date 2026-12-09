#include "lockfree.h"
void lf_init(lf_t *s) { s->top = 0; }
int lf_push(lf_t *s, int x) {
    /* 满了之后没有判，top 一直加 */
    int t = s->top;
    s->v[t] = x;
    s->top = t + 1;
    return 1;
}
int lf_pop(lf_t *s, int *out) {
    int t = s->top;
    if (t <= 0) return 0;
    *out = s->v[t - 1];
    s->top = t - 1;
    return 1;
}
