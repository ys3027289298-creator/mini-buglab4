#include "rcu.h"

/*
 * 槽位分配是进程级的：同一线程可能先后使用不同 rcu_t。__thread 只缓存
 * 本线程分到的槽位号，取槽位时始终以传入的 r 为准，槽位由该线程独占。
 * 同时存活的读线程不超过 RCU_MAX_READERS 时槽位不会冲突。
 */
static __thread int rcu_tls_slot = -1;
static _Atomic int rcu_next_slot;

static inline int rcu_claim_slot(void) {
    int i = rcu_tls_slot;
    if (i < 0) {
        i = atomic_fetch_add_explicit(&rcu_next_slot, 1, memory_order_relaxed)
            % RCU_MAX_READERS;
        rcu_tls_slot = i;
    }
    return i;
}

void rcu_init(rcu_t *r) {
    atomic_store_explicit(&r->gen, 0, memory_order_relaxed);
    for (int i = 0; i < RCU_MAX_READERS; i++)
        atomic_store_explicit(&r->slots[i].depth, 0, memory_order_relaxed);
}

static inline rcu_slot_t *rcu_my_slot(rcu_t *r) {
    return &r->slots[rcu_claim_slot()];
}

void rcu_read_lock(rcu_t *r) {
    rcu_slot_t *s = rcu_my_slot(r);
    /* 槽位为本线程独占，relaxed 读写即可；编译器屏障防止临界区被搬到进出之间。 */
    int depth = atomic_load_explicit(&s->depth, memory_order_relaxed);
    atomic_store_explicit(&s->depth, depth + 1, memory_order_relaxed);
    atomic_signal_fence(memory_order_seq_cst);
}

void rcu_read_unlock(rcu_t *r) {
    rcu_slot_t *s = rcu_my_slot(r);
    atomic_signal_fence(memory_order_seq_cst);
    int depth = atomic_load_explicit(&s->depth, memory_order_relaxed);
    atomic_store_explicit(&s->depth, depth - 1, memory_order_relaxed);
}

int rcu_publish(rcu_t *r) {
    /*
     * 只推进版本号：不检查读者，不自旋，不等待。
     * 已在临界区的读者继续用旧版本，发布返回后新读者看到新版本。
     * seq_cst 的读改写同时充当写屏障，保证版本号之前的更新对读者可见。
     */
    return atomic_fetch_add_explicit(&r->gen, 1, memory_order_seq_cst);
}
