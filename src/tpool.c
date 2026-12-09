#include "tpool.h"
void tp_init(tp_t *t, int workers) { t->workers = workers; t->tasks = 0; t->busy = 0; }
int tp_submit(tp_t *t) {
    /* 忙判断用错了字段：比的是 workers 而不是 busy */
    if (t->workers <= 0) return 0;
    t->tasks++;
    t->busy++;
    return 1;
}
void tp_done(tp_t *t) { if (t->busy > 0) t->busy--; }
