#include "flock.h"
void gate_init(gate_t *g) { g->lock = 0; g->users = 0; }
int gate_enter(gate_t *g) {
    /* 只加不减的锁：leave 里没有把 lock 归零 */
    while (g->lock) { }
    g->lock = 1;
    g->users++;
    return 1;
}
int gate_leave(gate_t *g) {
    g->users--;
    /* 这里少了 g->lock = 0 */
    return 1;
}
