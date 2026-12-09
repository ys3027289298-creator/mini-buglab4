#include "lockfree.h"

#include <stdlib.h>

#define LF_NONE 0ULL
#define LF_IDX_BITS 16
#define LF_IDX_MASK ((1ULL << LF_IDX_BITS) - 1ULL)

/*
 * 栈头与空闲链头的 64 位编码：低 16 位是“节点下标 + 1”（0 表示空链），
 * 高 48 位是版本号。每次成功 CAS 都把版本号加一，因此同一个 64 位头值
 * 不会在 2^48 次操作内重现，ABA 在构造上被排除。
 */
static uint64_t lf_pack(uint64_t tag, uint64_t idx) {
    return (tag << LF_IDX_BITS) | (idx & LF_IDX_MASK);
}

static uint64_t lf_tag(uint64_t h) { return h >> LF_IDX_BITS; }

static lf_node_t *lf_node(lf_t *s, uint64_t h) {
    return &s->nodes[(h & LF_IDX_MASK) - 1];
}

int lf_init_cap(lf_t *s, int cap) {
    s->head = 0;
    s->free_head = 0;
    s->top = 0;
    s->cap = 0;
    s->nodes = NULL;
    if (cap < LF_MIN_CAP || cap > LF_MAX_CAP) return 0;
    s->nodes = malloc((size_t)cap * sizeof *s->nodes);
    if (!s->nodes) return 0;
    s->cap = cap;

    /* 把全部节点建成空闲链：下标 0 在链尾，下标 cap-1 在链首。 */
    uint64_t tag = (uint64_t)cap;
    uint64_t prev = LF_NONE;
    for (int i = cap - 1; i >= 0; i--) {
        uint64_t self = lf_pack(tag, (uint64_t)i + 1);
        atomic_store_explicit(&s->nodes[i].next, prev, memory_order_relaxed);
        prev = self;
    }
    atomic_store_explicit(&s->free_head, prev, memory_order_release);
    atomic_store_explicit(&s->head, 0, memory_order_relaxed);
    atomic_store_explicit(&s->top, 0, memory_order_relaxed);
    return 1;
}

int lf_init(lf_t *s) { return lf_init_cap(s, LF); }

void lf_destroy(lf_t *s) {
    free(s->nodes);
    s->nodes = NULL;
    s->cap = 0;
    s->head = 0;
    s->free_head = 0;
    s->top = 0;
}

/* 从空闲链摘一个节点；空闲链为空返回 NULL。 */
static lf_node_t *lf_take_free(lf_t *s) {
    uint64_t f = atomic_load_explicit(&s->free_head, memory_order_acquire);
    for (;;) {
        if ((f & LF_IDX_MASK) == 0) return NULL;
        lf_node_t *n = lf_node(s, f);
        uint64_t next = atomic_load_explicit(&n->next, memory_order_relaxed);
        if (atomic_compare_exchange_weak_explicit(
                &s->free_head, &f, lf_pack(lf_tag(f) + 1, next & LF_IDX_MASK),
                memory_order_acq_rel, memory_order_acquire))
            return n;
    }
}

/* 把节点挂回空闲链。 */
static void lf_give_free(lf_t *s, lf_node_t *n) {
    uint64_t f = atomic_load_explicit(&s->free_head, memory_order_relaxed);
    for (;;) {
        atomic_store_explicit(&n->next, lf_pack(lf_tag(f) + 1, f & LF_IDX_MASK),
                              memory_order_relaxed);
        if (atomic_compare_exchange_weak_explicit(
                &s->free_head, &f,
                lf_pack(lf_tag(f) + 1, (uint64_t)(n - s->nodes) + 1),
                memory_order_release, memory_order_relaxed))
            return;
    }
}

/* 预占一个深度名额；栈满返回 0。 */
static int lf_reserve(lf_t *s) {
    int t = atomic_load_explicit(&s->top, memory_order_relaxed);
    for (;;) {
        if (t >= s->cap) return 0;
        if (atomic_compare_exchange_weak_explicit(&s->top, &t, t + 1,
                                                  memory_order_acq_rel,
                                                  memory_order_relaxed))
            return 1;
    }
}

int lf_push(lf_t *s, int x) {
    /* 1. 先取空闲节点：取不到说明没有可写的位置（栈满，或已有节点
     *    正在出入栈的瞬时窗口），直接失败，绝不写任何槽。 */
    lf_node_t *node = lf_take_free(s);
    if (!node) return 0;

    /* 2. 预占深度名额。由于节点已在手，top < cap 时名额必然与
     *    “栈上节点数 + 在途节点数”一致；top 已达 cap 就还回节点。 */
    if (!lf_reserve(s)) {
        lf_give_free(s, node);
        return 0;
    }

    /* 3. 写负载，再把节点挂到栈顶。负载与 next 都在发布前写好；
     *    CAS 失败只说明栈顶变了，本节点尚未可见，重试即可。 */
    node->v = x;
    uint64_t h = atomic_load_explicit(&s->head, memory_order_relaxed);
    for (;;) {
        atomic_store_explicit(&node->next,
                              lf_pack(lf_tag(h) + 1, h & LF_IDX_MASK),
                              memory_order_relaxed);
        if (atomic_compare_exchange_weak_explicit(
                &s->head, &h,
                lf_pack(lf_tag(h) + 1,
                        (uint64_t)(node - s->nodes) + 1),
                memory_order_release, memory_order_relaxed))
            return 1;
    }
}

int lf_pop(lf_t *s, int *out) {
    /* 1. 摘栈顶：CAS 成功即独占该节点，负载原样读回。 */
    uint64_t h = atomic_load_explicit(&s->head, memory_order_acquire);
    lf_node_t *n;
    for (;;) {
        if ((h & LF_IDX_MASK) == 0) return 0; /* 空栈 */
        n = lf_node(s, h);
        uint64_t next = atomic_load_explicit(&n->next, memory_order_relaxed);
        if (atomic_compare_exchange_weak_explicit(
                &s->head, &h, lf_pack(lf_tag(h) + 1, next & LF_IDX_MASK),
                memory_order_acq_rel, memory_order_acquire))
            break;
    }

    /* 2. 节点在归还前归本线程独占，先读回负载，再挂回空闲链。
     *    归还后节点可能立刻被别的 push 拿去改写，所以必须在之前读。 */
    int x = n->v;
    lf_give_free(s, n);
    int t = atomic_load_explicit(&s->top, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&s->top, &t, t - 1,
                                                  memory_order_acq_rel,
                                                  memory_order_relaxed))
        ;

    *out = x;
    return 1;
}

int lf_depth(const lf_t *s) {
    return atomic_load_explicit(&s->top, memory_order_relaxed);
}

int lf_capacity(const lf_t *s) { return s->cap; }
