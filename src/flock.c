#include "flock.h"
#include <sched.h>

#if defined(__x86_64__) || defined(__i386__)
#define GATE_PAUSE() __asm__ __volatile__("pause" ::: "memory")
#else
#define GATE_PAUSE() ((void)0)
#endif

/* 自旋多少轮后让出 CPU，避免高竞争下空转烧核 */
#define GATE_SPIN 128

static unsigned long gate_self(void) {
    return (unsigned long)pthread_self();
}

void gate_init(gate_t *g) {
    atomic_init(&g->lock, 0);
    atomic_init(&g->owner, 0UL);
    atomic_init(&g->users, 0);
}

int gate_enter(gate_t *g) {
    unsigned long self = gate_self();
    /* 非递归：同一线程重复拿直接失败，绝不把自己自旋挂死 */
    if (atomic_load_explicit(&g->owner, memory_order_acquire) == self)
        return 0;
    int zero = 0;
    for (;;) {
        /* CAS 把“检查空闲”和“置为持有”合成一步，杜绝两个线程同时进 */
        if (atomic_compare_exchange_weak_explicit(
                &g->lock, &zero, 1,
                memory_order_acquire, memory_order_relaxed))
            break;
        zero = 0;
        for (int i = 0; i < GATE_SPIN; i++) {
            GATE_PAUSE();
            if (atomic_load_explicit(&g->lock, memory_order_relaxed) == 0)
                break;
        }
        if (atomic_load_explicit(&g->lock, memory_order_relaxed) != 0)
            sched_yield();
    }
    /* CAS 已保证排他：先认领身份再抬计数，users 与 lock 不会错位 */
    atomic_store_explicit(&g->owner, self, memory_order_relaxed);
    atomic_fetch_add_explicit(&g->users, 1, memory_order_relaxed);
    return 1;
}

int gate_leave(gate_t *g) {
    unsigned long self = gate_self();
    /* 没拿过 / 持有者不是本线程：返回失败，不许把别人的锁放掉 */
    if (atomic_load_explicit(&g->lock, memory_order_acquire) == 0 ||
        atomic_load_explicit(&g->owner, memory_order_acquire) != self)
        return 0;
    /* 先摘身份、降计数，最后 release 归零并同步临界区内的读写 */
    atomic_store_explicit(&g->owner, 0UL, memory_order_relaxed);
    atomic_fetch_sub_explicit(&g->users, 1, memory_order_relaxed);
    atomic_store_explicit(&g->lock, 0, memory_order_release);
    return 1;
}
