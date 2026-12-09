#ifndef BITMAP2_H
#define BITMAP2_H

#include <stddef.h>
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * bitmap2 —— 服务端内存分配路径上的位图分配器。
 *
 * 语义（每个下标即一个“位”，一位同一时刻只归一个调用方）：
 *   - bmap_alloc()  找到第一个零位、置一，把下标返回给调用方；容量耗尽返回 -1；
 *   - bmap_free()   把该下标对应的位置零，之后可以被再次分配；
 *   - 位图容量可配置为任意正数（64 → 1,000,000 等每一档都成立）；
 *   - 所有入口线程安全：并发 bmap_alloc 绝不会把同一位发给两个调用方。
 *
 * 旧接口（BMBITS=64、单字 bmap_t）签名保持不变，供仓库既有测试/调用方使用；
 * 需要更大容量或与外部登记表（数据库块表）对齐时用 *_sized 接口。
 *
 * 占用口径：bmap_occupied() 返回当前已分配的下标数（基准位图置一计数），
 * 与“已分配下标数 == 已用位数”严格一致；前端已用比例 = occupied / capacity。
 *
 * 历史缺陷（基线 c04d9ca 的 src/bitmap2.c）：
 *   1) bmap_alloc 对共享的 64 位字做无同步的读-改-写
 *      （w 读入 -> ctz 选位 -> w |= 位），两个并发调用可以读到同一个零位、
 *      同一时刻都认为该位置一成功，把同一位发给两个调用方；
 *   2) 只有 64 位容量，无法承载线上百万级的块表；
 *   3) 没有可靠的占用计数接口，已用比例只能按位图现推，与分配记录不一致。
 *   本实现在每个 64 位字上用原子 CAS 完成“找零位 + 置一”的不可分割提交，
 *   并在置一成功时原子累加占用计数；释放同样以 CAS 清位并原子回减计数。
 */

/* 旧接口容量（一个 unsigned long long 的位数）。 */
#define BMBITS 64

/* 新的可配置容量分配器：64 位字数组 + 原子占用计数 + 搜索提示。 */
typedef struct {
    _Atomic unsigned long long *w; /* 位图字数组，长度 nwords == ceil(cap/64) */
    size_t nwords;                 /* 字数 */
    size_t cap;                    /* 总位数（可分配下标的个数） */
    _Atomic size_t hint;           /* 下一次搜索起始字，降低从 0 重扫的开销 */
    _Atomic size_t occupied;       /* 当前已分配下标数（已置位数） */
    _Atomic unsigned long long inline_w; /* nwords == 1 时的内联单字，零堆分配 */
    int heap;                      /* w 是否指向腾挪出来的堆内存（destroy 释放） */
    int ready;                     /* init 成功标志 */
} bbitmap_t;

/* ---- 旧接口（容量固定 BMBITS=64，签名不变） ---- */
typedef struct { unsigned long long w; } bmap_t;

void bmap_init(bmap_t *b);
int  bmap_alloc(bmap_t *b);
void bmap_free(bmap_t *b, int idx);

/* ---- 可配置容量 + 并发安全接口 ---- */

/*
 * 初始化 capacity 个位的位图。capacity == 0 视为非法，返回 -1；
 * 内存不足返回 -1（堆分配失败）。capacity <= 64 时不分配堆内存。
 * 重复初始化会丢弃前一份位图（请先 bmap_destroy）。
 */
int  bbitmap_init(bbitmap_t *b, size_t capacity);

/* 释放内部堆内存；对零初始化/未初始化结构安全，可重复调用。 */
void bbitmap_destroy(bbitmap_t *b);

/* 找一个零位并置一，返回下标；容量已满返回 -1。线程安全。 */
int  bbitmap_alloc(bbitmap_t *b);

/* 释放下标 idx 对应的位；非法下标（<0 或 >= capacity）被忽略。线程安全。 */
void bbitmap_free(bbitmap_t *b, int idx);

/* 当前已分配的下标数；与位图置一数严格相等。线程安全。 */
size_t bbitmap_occupied(const bbitmap_t *b);

/* 位图容量（可分配下标总数）。 */
size_t bbitmap_capacity(const bbitmap_t *b);

/* 直接统计位图中置一的位数（诊断用，O(nwords) 全扫）。 */
size_t bbitmap_popcount(const bbitmap_t *b);

#ifdef __cplusplus
}
#endif

#endif /* BITMAP2_H */
