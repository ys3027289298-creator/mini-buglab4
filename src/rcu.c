#include "rcu.h"
void rcu_init(rcu_t *r) { r->readers = 0; r->gen = 0; }
void rcu_read_lock(rcu_t *r) { r->readers++; }
void rcu_read_unlock(rcu_t *r) { r->readers--; }
int rcu_publish(rcu_t *r) {
    /* 判断写成 >= 0，读数为零时永不发布 */
    if (r->readers > 0) return -1;
    int old = r->gen;
    r->gen++;
    return old;
}
