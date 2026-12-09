#define _GNU_SOURCE
#include <stdatomic.h>
#include <sched.h>
#include <errno.h>
#include <unistd.h>
#include <sys/syscall.h>
#include "barrier2.h"

/* 感知反转（sense-reversing）可复用屏障：
 * 每个等待者比对自己持有的 local_sense，全局感知每轮翻转，
 * 因而计数器在轮次之间复用也不会发生代际错配。
 *
 * 自适应等待：
 * - 线程数 <= 在线核数：纯自旋，热路径无系统调用，亚微秒放行；
 * - 超订（线程多于核）：自旋预算耗尽后 futex 睡眠，由最后到达者唤醒，
 *   避免自旋抢占最后到达者导致的毫秒级排队。 */

#ifndef FUTEX_WAIT
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#endif

#define OVERSUBSCRIBE_SPINS 256

static long futex_op(_Atomic unsigned *uaddr, int op, unsigned val) {
    return syscall(SYS_futex, (unsigned int *)uaddr, op, val, NULL, NULL, 0);
}

void bar_init(bar_t *b, int total) {
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    atomic_init(&b->count, total);
    atomic_init(&b->global_sense, 0);
    atomic_init(&b->futex_word, 0u);
    b->total = total;
    b->spin_limit = (ncpu > 0 && total <= (int)ncpu) ? 0 : OVERSUBSCRIBE_SPINS;
}

void bar_destroy(bar_t *b) { (void)b; }

int bar_wait(bar_t *b, int *local_sense) {
    *local_sense ^= 1;
    int sense = *local_sense;

    int remaining = atomic_fetch_sub_explicit(&b->count, 1,
                                              memory_order_acq_rel);
    if (remaining == 1) {
        /* 最后一个到的：先复位计数，再翻转感知放行所有人 */
        atomic_store_explicit(&b->count, b->total, memory_order_relaxed);
        atomic_store_explicit(&b->global_sense, sense, memory_order_release);
        if (b->spin_limit) {
            /* 同步推进 futex 字并唤醒所有睡眠等待者 */
            atomic_store_explicit(&b->futex_word, (unsigned)sense,
                                  memory_order_release);
            futex_op(&b->futex_word, FUTEX_WAKE, (unsigned)(b->total - 1));
        }
        return 1;
    }

    int spins = 0;
    for (;;) {
        if (atomic_load_explicit(&b->global_sense,
                                 memory_order_acquire) == sense)
            return 0;
        if (b->spin_limit == 0 || spins < b->spin_limit) {
            spins++;
            continue;
        }
        /* 自旋预算耗尽（超订场景）：入睡前再核一次 futex 字，
         * word != sense 时内核拒绝睡眠，因此不存在唤醒丢失。 */
        unsigned word = atomic_load_explicit(&b->futex_word,
                                             memory_order_acquire);
        if (word == (unsigned)sense)
            return 0;
        long r = futex_op(&b->futex_word, FUTEX_WAIT, word);
        if (r < 0 && errno != EAGAIN && errno != EINTR)
            sched_yield(); /* 极端情况下退回让出，保证可前进 */
    }
}
