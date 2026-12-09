#include "bitmap2.h"

#include <stdlib.h>
#include <stdint.h>
#include <string.h>

/*
 * 关键实现点：
 *
 * 1) “找零位 + 置一”必须是一次不可分割的提交。
 *    基线在共享字上做无同步的 `w |= 1ull << ctz(~w)`：两个线程可以同时
 *    读到同一个零位、各自置一、各自返回同一个下标 —— 同一位被分配两次，
 *    而中间那一位从未被置位（从已用比例看，占用比实际少）。
 *    这里改为对每个 64 位字做 compare-and-swap：只有 CAS 成功的那一个
 *    调用方拿到该下标；CAS 失败则用 CAS 回写的旧值继续找下一个零位。
 *
 * 2) 容量可配置。把 N 位切成 ceil(N/64) 个原子字；最后一个字的尾部
 *    （哨兵位）在初始化时就置一，搜索时永远不会被选中，因此下标严格落在
 *    [0, capacity)，不会越界写出。
 *
 * 3) 占用计数与置一同步维护。只有 CAS 成功的调用方 fetch_add，
 *    释放时 CAS 清位成功的调用方 fetch_sub，于是
 *    “已分配下标数 == 已用位数”在任意并发交错下都成立。
 *
 * 4) hint 记录上次成功分配的字，空位密集时把它保持在热点字上，
 *    稳态 alloc/free 只在一个 64 位字上做一次 CAS，满足 20 ns 预算。
 */

#define WORD_BITS 64u

static inline size_t words_for(size_t cap) {
    return (cap + WORD_BITS - 1u) / WORD_BITS;
}

/* 把第 idx 位（从 0 起）所在字的位掩码。 */
static inline unsigned long long bit_mask(size_t idx) {
    return 1ULL << (idx % WORD_BITS);
}

/* ---- 旧接口：容量固定 64 位；并发安全用原子 CAS，语义与 bbitmap_* 一致 ---- */

void bmap_init(bmap_t *b) { b->w = 0; }

int bmap_alloc(bmap_t *b) {
    unsigned long long w = __atomic_load_n(&b->w, __ATOMIC_RELAXED);
    while (w != ~0ULL) {
        unsigned long long free_bits = ~w;
        unsigned long long take = free_bits & (~free_bits + 1ULL); /* 最低零位对应位 */
        if (__atomic_compare_exchange_n(&b->w, &w, w | take,
                                        /*weak*/ 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            return (int)(__builtin_ctzll(take));
        }
        /* CAS 失败：w 已更新为当前值，继续尝试下一个零位。 */
    }
    return -1;
}

void bmap_free(bmap_t *b, int idx) {
    if (idx < 0 || idx >= BMBITS) return;
    unsigned long long nm = 1ULL << idx;
    unsigned long long old = __atomic_load_n(&b->w, __ATOMIC_RELAXED);
    for (;;) {
        if (!(old & nm)) return; /* 该位本来就是零：重复释放，忽略 */
        unsigned long long nv = old & ~nm;
        if (__atomic_compare_exchange_n(&b->w, &old, nv,
                                        /*weak*/ 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            return;
        }
    }
}

/* ---- 可配置容量 + 并发安全接口 ---- */

int bbitmap_init(bbitmap_t *b, size_t capacity) {
    if (b == NULL) return -1;
    memset(b, 0, sizeof(*b));
    if (capacity == 0) return -1;
    /* 下标以 int 返回：容量超过 INT_MAX 无法完整表达，拒绝以防溢出。 */
    if (capacity > (size_t)0x7fffffff) return -1;

    b->cap = capacity;
    b->nwords = words_for(capacity);
    atomic_init(&b->hint, 0);
    atomic_init(&b->occupied, 0);

    if (b->nwords == 1) {
        /* 小容量：单字内联，不碰堆。 */
        b->heap = 0;
        atomic_init(&b->inline_w, 0);
        b->w = &b->inline_w;
    } else {
        b->w = (_Atomic unsigned long long *)calloc(b->nwords,
                                                    sizeof(*b->w));
        if (b->w == NULL) return -1;
        for (size_t i = 0; i < b->nwords; ++i) atomic_init(&b->w[i], 0);
        b->heap = 1;
    }

    /* 尾部哨兵：cap 不是 64 的整数倍时，把最后一个字的高出位全部置一，
     * 使它们在“找零位”时永远不可选，避免分配出 >= cap 的下标。 */
    size_t tail = capacity % WORD_BITS;
    if (tail != 0) {
        unsigned long long sentinel = ~((1ULL << tail) - 1ULL);
        atomic_store_explicit(&b->w[b->nwords - 1], sentinel,
                              memory_order_relaxed);
    }
    b->ready = 1;
    return 0;
}

void bbitmap_destroy(bbitmap_t *b) {
    if (b == NULL) return;
    if (b->heap && b->w != NULL) free((void *)b->w);
    memset(b, 0, sizeof(*b));
}

int bbitmap_alloc(bbitmap_t *b) {
    if (b == NULL || !b->ready) return -1;

    const size_t n = b->nwords;
    size_t start = atomic_load_explicit(&b->hint, memory_order_relaxed) % n;

    /* 从 hint 开始环形扫一遍全部字；每字用 CAS 原子提交“置一”。 */
    for (size_t s = 0; s < n; ++s) {
        size_t i = start + s;
        if (i >= n) i -= n;

        unsigned long long w = atomic_load_explicit(&b->w[i],
                                                    memory_order_relaxed);
        while (w != ~0ULL) {
            unsigned long long free_bits = ~w;
            unsigned long long take = free_bits & (~free_bits + 1ULL);
            if (__atomic_compare_exchange_n(&b->w[i], &w, w | take,
                                            /*weak*/ 0, __ATOMIC_ACQ_REL,
                                            __ATOMIC_RELAXED)) {
                int bit = __builtin_ctzll(take);
                size_t idx = i * WORD_BITS + (size_t)bit;
                /* 哨兵位已被置一，CAS 不可能选中它；此断言仅为防御。 */
                if (idx >= b->cap) {
                    /* 理论不可达；若发生则回滚该位，避免越界下标外泄。 */
                    (void)__atomic_fetch_and(&b->w[i], ~take,
                                             __ATOMIC_ACQ_REL);
                    continue;
                }
                atomic_fetch_add_explicit(&b->occupied, 1,
                                          memory_order_relaxed);
                if (i != start)
                    atomic_store_explicit(&b->hint, i, memory_order_relaxed);
                return (int)idx;
            }
            /* CAS 失败：w 已是另一个线程提交后的最新旧值，继续找零位。 */
        }
    }
    return -1; /* 全部字都被占满 */
}

void bbitmap_free(bbitmap_t *b, int idx) {
    if (b == NULL || !b->ready) return;
    if (idx < 0 || (size_t)idx >= b->cap) return;

    size_t i = (size_t)idx / WORD_BITS;
    unsigned long long nm = bit_mask((size_t)idx);

    unsigned long long old = atomic_load_explicit(&b->w[i],
                                                  memory_order_relaxed);
    for (;;) {
        if (!(old & nm)) return; /* 本来就空闲：重复/野释放，忽略 */
        unsigned long long nv = old & ~nm;
        if (__atomic_compare_exchange_n(&b->w[i], &old, nv,
                                        /*weak*/ 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            atomic_fetch_sub_explicit(&b->occupied, 1,
                                      memory_order_relaxed);
            /* 刚空出来的字优先作为下次分配热点。 */
            size_t hint = atomic_load_explicit(&b->hint, memory_order_relaxed);
            if (i < hint)
                atomic_store_explicit(&b->hint, i, memory_order_relaxed);
            return;
        }
    }
}

size_t bbitmap_occupied(const bbitmap_t *b) {
    if (b == NULL || !b->ready) return 0;
    return atomic_load_explicit(&b->occupied, memory_order_acquire);
}

size_t bbitmap_capacity(const bbitmap_t *b) {
    if (b == NULL) return 0;
    return b->cap;
}

size_t bbitmap_popcount(const bbitmap_t *b) {
    if (b == NULL || !b->ready) return 0;
    size_t set = 0;
    for (size_t i = 0; i < b->nwords; ++i) {
        unsigned long long w = atomic_load_explicit(&b->w[i],
                                                    memory_order_acquire);
        /* 哨兵位不计入占用口径。 */
        size_t hi = (i + 1 == b->nwords) ? b->cap - i * WORD_BITS : WORD_BITS;
        if (hi > WORD_BITS) hi = WORD_BITS;
        unsigned long long mask = (hi == WORD_BITS)
                                      ? ~0ULL
                                      : ((1ULL << hi) - 1ULL);
        set += (size_t)__builtin_popcountll(w & mask);
    }
    return set;
}
