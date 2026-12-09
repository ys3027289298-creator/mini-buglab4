#ifndef SLAB_H
#define SLAB_H

#include <stddef.h>
#include <pthread.h>

/*
 * 定长对象池（slab）：从调用方提供的一块连续内存 mem[0..cap) 中，
 * 按 obj 字节把它切成 floor(cap/obj) 个等长对象，用侵入式空闲链表
 * 回收复用，slab_get / slab_put 均为 O(1)。
 *
 * 约定：
 *   - obj 为单个对象的字节数，且 obj >= sizeof(void *)（空闲块用首字
 *     保存链表指针）；mem 至少按 sizeof(void *) 对齐。
 *   - slab_get 返回的指针归调用方独占，用完必须 slab_put 归还；
 *     池已空时 slab_get 返回 NULL。
 *   - 所有入口函数线程安全（内部互斥量保护池状态），可被多个使用者
 *     并发调用；分配热路径不做任何遍历扫描，占用率高低不改变路径。
 *
 * 历史缺陷（基线 c04d9ca 的 src/slab.c）：满判断写成
 * `if (s->used > s->cap)`，而 used 按 obj 递增，边界处 used == cap
 * 时仍会返回 mem + used（区域外一个对象），且没有回收与同步，
 * 接近满 + 极短间隔并发时会把同一块发给两个使用者。
 */
typedef struct slab {
    unsigned char *mem;        /* 池内存起点，由调用方拥有 */
    size_t cap;                /* 池总字节数 */
    size_t obj;                /* 单个对象字节数 */
    size_t used;               /* 当前已借出字节数（outstanding * obj） */
    size_t nslots;             /* 可切片对象数 = cap / obj */
    void *free_head;           /* 侵入式空闲链表头（LIFO） */
    pthread_mutex_t lock;      /* 保护上述全部状态 */
} slab_t;

/* 初始化池：mem 指向至少 cap 字节的可写区域；重复初始化会重置池。 */
void  slab_init(slab_t *s, void *mem, size_t cap, size_t obj);

/* 取一个空闲对象；池空返回 NULL。 */
void *slab_get(slab_t *s);

/* 归还一个此前由 slab_get 返回的对象；NULL 与非法指针被忽略。 */
void  slab_put(slab_t *s, void *p);

/* 当前已借出字节数（已用字节口径，供利用率统计）。 */
size_t slab_used(const slab_t *s);

/* 池内对象总数（容量块数）。 */
size_t slab_slots(const slab_t *s);

/* 销毁池内部锁；池内存本身归调用方释放。 */
void  slab_destroy(slab_t *s);

#endif /* SLAB_H */
