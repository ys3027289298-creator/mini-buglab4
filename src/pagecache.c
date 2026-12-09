#include "pagecache.h"
#include <stdlib.h>

/* 内置填充规则：与旧实现的演示语义一致，仅在没有后端回调时使用。 */
static int pc_default_fill(size_t id) { return (int)(id * 10); }

pc_t *pc_init(size_t pages) {
    if (pages == 0) return NULL;
    pc_t *c = (pc_t *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->page = (_Atomic int *)calloc(pages, sizeof(_Atomic int));
    c->valid = (_Atomic char *)calloc(pages, sizeof(_Atomic char));
    c->hits = (_Atomic long *)calloc(pages, sizeof(_Atomic long));
    if (!c->page || !c->valid || !c->hits) {
        free(c->page);
        free(c->valid);
        free(c->hits);
        free(c);
        return NULL;
    }
    atomic_init(&c->hits_all, 0);
    atomic_init(&c->miss_all, 0);
    c->pages = pages;
    return c;
}

void pc_free(pc_t *c) {
    if (!c) return;
    free(c->page);
    free(c->valid);
    free(c->hits);
    free(c);
}

void pc_backend(pc_t *c,
                int  (*obj_get)(size_t id),
                void (*obj_put)(size_t id, int value),
                void (*ptt_save)(size_t id, int value, long hits)) {
    if (!c) return;
    c->obj_get = obj_get;
    c->obj_put = obj_put;
    c->ptt_save = ptt_save;
}

int pc_get(pc_t *c, int id) {
    /*
     * 先校验再下标：id 是有符号整数，转成无符号后一次比较同时挡住
     * 负值和 >= pages 的页号，任何越界路径都不会解引用 page/valid/hits。
     */
    if (!c || (size_t)id >= c->pages) {
        if (c) atomic_fetch_add_explicit(&c->miss_all, 1, memory_order_relaxed);
        return PC_FAIL;
    }
    size_t idx = (size_t)id;

    /* 命中快路径：valid 状态 2=已发布。acquire 读与发布线程的 release 写
     * 构成 happens-before，读到 2 时 page[idx] 的内容必然已完整发布。 */
    if (atomic_load_explicit(&c->valid[idx], memory_order_acquire) == 2) {
        atomic_fetch_add_explicit(&c->hits_all, 1, memory_order_relaxed);
        long h = atomic_fetch_add_explicit(&c->hits[idx], 1,
                                           memory_order_relaxed) + 1;
        int value = atomic_load_explicit(&c->page[idx], memory_order_relaxed);
        /* 命中也要把最新命中次数刷新进页表，供前端按页展示。 */
        if (c->ptt_save) c->ptt_save(idx, value, h);
        return value;
    }

    /* 未命中：CAS 把状态 0(空闲) 抢占成 1(填充中)，只有赢家负责落库，
     * 输家自旋等待状态变成 2(已发布)，绝不会读到半填充的页内容。 */
    char zero = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &c->valid[idx], &zero, 1,
            memory_order_acquire, memory_order_relaxed)) {
        while (atomic_load_explicit(&c->valid[idx],
                                    memory_order_acquire) != 2)
            ;
        atomic_fetch_add_explicit(&c->hits_all, 1, memory_order_relaxed);
        long h = atomic_fetch_add_explicit(&c->hits[idx], 1,
                                           memory_order_relaxed) + 1;
        int value = atomic_load_explicit(&c->page[idx], memory_order_relaxed);
        if (c->ptt_save) c->ptt_save(idx, value, h);
        return value;
    }

    atomic_fetch_add_explicit(&c->miss_all, 1, memory_order_relaxed);
    /* 页内容进对象存储，页表（页号、内容、命中次数）落数据库。 */
    int value = c->obj_get ? c->obj_get(idx) : pc_default_fill(idx);
    atomic_store_explicit(&c->page[idx], value, memory_order_relaxed);
    /* 最后一步 release 发布：状态 2 对所有线程立即可见且内容齐备。 */
    atomic_store_explicit(&c->valid[idx], 2, memory_order_release);
    if (c->obj_put) c->obj_put(idx, value);
    if (c->ptt_save)
        c->ptt_save(idx, value,
                   atomic_load_explicit(&c->hits[idx], memory_order_relaxed));
    return value;
}

size_t pc_pages(const pc_t *c) { return c ? c->pages : 0; }

long pc_hits_total(const pc_t *c) {
    return c ? atomic_load_explicit(&c->hits_all, memory_order_relaxed) : 0;
}

long pc_miss_total(const pc_t *c) {
    return c ? atomic_load_explicit(&c->miss_all, memory_order_relaxed) : 0;
}

long pc_hits_of(const pc_t *c, int id) {
    if (!c || (size_t)id >= c->pages) return -1;
    return atomic_load_explicit(&c->hits[(size_t)id], memory_order_relaxed);
}
