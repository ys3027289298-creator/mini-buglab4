#include "refcount2.h"

/*
 * 引用计数的正确实现要点：
 *
 * 旧实现先普通自减再判 ==0，有三类缺陷：
 *   - 非原子 read-modify-write，两个线程同时减会丢失更新，
 *     可能都读到旧值 1、都写出 0，于是 destroy 被调用两次（双重回收）；
 *   - 减到 0 之后再减一次，计数变成 -1（题面现象：一天十几次、
 *     压测十分钟撞上两次，第二次回收时块已分给别人）；
 *   - 回调返回后控制流仍围绕 o 工作，回收后的块存在被再次访问的窗口。
 *
 * 新实现用原子 CAS 做“仅当当前计数 > 0 才减一”：
 *   - CAS 成功且旧值为 1 的线程是 1->0 转换的唯一赢家，由它调用一次
 *     destroy；CAS 失败只说明计数被别的线程改动，重读重试；
 *   - 计数为 0 时直接返回 RC_PUT_REJECT，不发起任何写操作，
 *     因此计数在任何时刻都不可能变成负数，也不可能第二次回收；
 *   - 调用 destroy 前把回调指针取到局部变量，回调返回后立刻 return，
 *     不再解引用 o（destroy 很可能已经释放了承载 rc_t 的对象块）。
 */

void rc_init(rc_t *o, dstr_fn fn) {
    atomic_init(&o->rc, 1);
    o->destroy = fn;
}

void rc_get(rc_t *o) {
    /*
     * 建立一个新引用。relaxed 即可：引用的生命周期由计数自身的
     * 原子修改顺序维护；与归零回收之间的同步由 rc_put 中
     * acq_rel/acquire 的 CAS 承担。x86 上 relaxed 与 seq_cst
     * 的锁定指令形态相同，不影响纳秒级开销。
     */
    atomic_fetch_add_explicit(&o->rc, 1, memory_order_relaxed);
}

int rc_put(rc_t *o) {
    int cur = atomic_load_explicit(&o->rc, memory_order_acquire);

    for (;;) {
        if (cur <= 0) {
            /* 已经归零并回收过：重复释放，拒绝且不改动计数。 */
            return RC_PUT_REJECT;
        }

        /*
         * 只有当计数仍等于 cur（且 cur>0）时才把 cur-1 写回去。
         * 弱 CAS 失败时 cur 会被刷新为计数的当前值，循环重试。
         * 成功的 CAS 写入的值恒为非负，所以计数永不为负。
         */
        if (atomic_compare_exchange_weak_explicit(
                &o->rc, &cur, cur - 1,
                memory_order_acq_rel, memory_order_acquire)) {
            if (cur == 1) {
                /*
                 * 本线程独占 1->0 转换：回收恰好一次。
                 * 先快照回调；回调可能释放 o 所在的整块内存，
                 * 此后本函数不得再访问 o。
                 */
                dstr_fn destroy = o->destroy;
                if (destroy != NULL) {
                    destroy(o);
                }
                return RC_PUT_DESTROY;
            }
            return RC_PUT_ALIVE;
        }
    }
}

int rc_count(const rc_t *o) {
    return atomic_load_explicit(&o->rc, memory_order_acquire);
}
