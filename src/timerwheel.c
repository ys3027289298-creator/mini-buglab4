#include "timerwheel.h"
void tw_init(tw_t *t) { for (int i = 0; i < TWHEEL; i++) t->due[i] = 0; t->pos = 0; }
int tw_add(tw_t *t, int n) {
    /* 没有对 TWHEEL 取模，n 大时越界 */
    int slot = t->pos + n;
    t->due[slot]++;
    return slot;
}
int tw_tick(tw_t *t) {
    int d = t->due[t->pos];
    t->due[t->pos] = 0;
    t->pos = (t->pos + 1) % TWHEEL;
    return d;
}
