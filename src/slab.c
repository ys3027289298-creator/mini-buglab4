#include "slab.h"

#include <stdint.h>

/*
 * 实现要点：
 *  - 容量判定用 nslots = cap / obj，第 nslots 个对象之后即池界，
 *    从根上消除基线 `used > cap` 谓词在 used == cap 时漏判、
 *    返回 mem+used 越界块的问题。
 *  - 空闲块的首字复用为链表指针（侵入式 free list），池本身不额外
 *    分配元数据：池占用内存就是调用方的 cap 字节加一个 slab_t。
 *  - get/put 都在同一把互斥量内完成“摘链/挂链 + 计数”，并发使用者
 *    不可能拿到同一块；临界区只有几条指针操作，无扫描、无系统调用。
 */

void slab_init(slab_t *s, void *mem, size_t cap, size_t obj) {
    s->mem = (unsigned char *)mem;
    s->cap = cap;
    s->obj = obj;
    s->used = 0;
    s->nslots = (obj != 0 && cap >= obj) ? cap / obj : 0;
    s->free_head = NULL;
    pthread_mutex_init(&s->lock, NULL);

    /* 依次把头插链：初始化后表头为最高槽位，链表覆盖全部槽位。 */
    for (size_t i = 0; i < s->nslots; ++i) {
        void *block = s->mem + i * obj;
        *(void **)block = s->free_head;
        s->free_head = block;
    }
}

void *slab_get(slab_t *s) {
    pthread_mutex_lock(&s->lock);

    void *p = s->free_head;
    if (p != NULL) {
        /* 摘链：空闲块首字保存的是下一个空闲块。 */
        s->free_head = *(void **)p;
        s->used += s->obj;
    }

    pthread_mutex_unlock(&s->lock);
    return p; /* 池空时为 NULL */
}

void slab_put(slab_t *s, void *p) {
    if (p == NULL || s->nslots == 0) {
        return;
    }

    unsigned char *bp = (unsigned char *)p;
    unsigned char *base = s->mem;
    size_t span = s->nslots * s->obj;

    /* 只接受本池切片内、按 obj 对齐的块，挡住越界/野指针归还。 */
    if (bp < base || bp >= base + span ||
        (size_t)(bp - base) % s->obj != 0) {
        return;
    }

    pthread_mutex_lock(&s->lock);

    /* 挂回链表头（LIFO），并回减已用字节。 */
    *(void **)bp = s->free_head;
    s->free_head = bp;
    s->used -= s->obj;

    pthread_mutex_unlock(&s->lock);
}

size_t slab_used(const slab_t *s) {
    /* const 视图下加锁读取，保证与 get/put 的计数更新互斥。 */
    pthread_mutex_lock((pthread_mutex_t *)&s->lock);
    size_t used = s->used;
    pthread_mutex_unlock((pthread_mutex_t *)&s->lock);
    return used;
}

size_t slab_slots(const slab_t *s) {
    return s->nslots;
}

void slab_destroy(slab_t *s) {
    pthread_mutex_destroy(&s->lock);
}
