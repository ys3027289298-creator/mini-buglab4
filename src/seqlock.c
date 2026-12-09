#include "seqlock.h"

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define SL_SNAP(seq, v)  (((unsigned long long)(unsigned)(seq) << 32) | (unsigned)(v))
#define SL_SEQ_OF(s)     ((unsigned)((s) >> 32))
#define SL_VALUE_OF(s)   ((int)(unsigned)(s))
#else
#define SL_SNAP(seq, v)  (((unsigned long long)(unsigned)(v) << 32) | (unsigned)(seq))
#define SL_SEQ_OF(s)     ((unsigned)(s))
#define SL_VALUE_OF(s)   ((int)(unsigned)((s) >> 32))
#endif

void sl_init(sl_t *s) {
    atomic_store_explicit(&s->snapshot, 0ULL, memory_order_relaxed);
}

void sl_write(sl_t *s, int v) {
    unsigned long long cur = atomic_load_explicit(&s->snapshot, memory_order_relaxed);
    for (;;) {
        /* 每次提交把序号推进 2，偶数序号表示一次完整提交。 */
        unsigned long long next = SL_SNAP(SL_SEQ_OF(cur) + 2u, v);
        if (atomic_compare_exchange_weak_explicit(&s->snapshot, &cur, next,
                                                  memory_order_release,
                                                  memory_order_relaxed))
            return;
        /* CAS 失败时 cur 已是另一个写端刚提交的快照，循环里重算即可。 */
    }
}

int sl_read(sl_t *s, int *out) {
    /* 一条 64 位原子读取得完整快照，不会有撕裂，也无需重试。 */
    unsigned long long snap = atomic_load_explicit(&s->snapshot, memory_order_acquire);
    *out = SL_VALUE_OF(snap);
    return 1;
}
