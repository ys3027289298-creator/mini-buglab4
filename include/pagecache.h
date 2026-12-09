#ifndef PAGECACHE_H
#define PAGECACHE_H

#include <stdatomic.h>
#include <stddef.h>

/* 默认页数：页号 0..15 有效，与旧实现的固定容量一致。 */
#define PC 16

/* 取页失败（页号越界、初始化失败等）的返回值。 */
#define PC_FAIL (-1)

/*
 * 页缓存：页数在初始化时给定（16 到一百万以上均可），运行期不再改变。
 * 服务端读路径多线程共用本结构，因此所有可变字段都是原子量：
 * valid[] 是页内容的发布点（release/acquire 同步），hits[] 是每页命中
 * 次数供前端按接口展示；page/valid/hits 长度都等于 pages，下标即页号。
 * 页表条目经 ptt_save 落数据库，页内容经 obj_put 进对象存储（见下方回调）。
 */
typedef struct {
    _Atomic int    *page;      /* 页内容（对象存储返回的句柄/值），发布后只读 */
    _Atomic char   *valid;     /* 0=空闲 1=填充中 2=已发布，CAS 保证只填充一次 */
    _Atomic long   *hits;      /* 每页命中次数 */
    size_t          pages;     /* 页数，合法页号区间为 [0, pages) */
    _Atomic long    hits_all;  /* 聚合命中次数 */
    _Atomic long    miss_all;  /* 聚合未命中次数（含被拒绝的越界请求） */
    /* 后端钩子：未命中时由测试或服务端注入，为空则用内置填充规则。 */
    int  (*obj_get)(size_t id);                    /* 对象存储：取页内容 */
    void (*obj_put)(size_t id, int value);         /* 对象存储：存页内容 */
    void (*ptt_save)(size_t id, int value, long h);/* 数据库：落页表 */
} pc_t;

/* 分配并初始化 pages 页的缓存；pages 为 0 或分配失败返回 NULL。 */
pc_t *pc_init(size_t pages);
/* 释放缓存及其内部数组，c 为 NULL 时为空操作。 */
void  pc_free(pc_t *c);
/* 注入后端回调，任何一个参数都可为 NULL（清除该回调）。 */
void  pc_backend(pc_t *c,
                 int  (*obj_get)(size_t id),
                 void (*obj_put)(size_t id, int value),
                 void (*ptt_save)(size_t id, int value, long hits));

/*
 * 取页：页号在 [0, pages) 内时返回该页内容，同一页号两次取到的内容相同，
 * 且绝不访问页数组之外的内存；页号越界（含负值）返回 PC_FAIL，不写任何
 * 页内数组。线程安全：无锁，热路径为一次边界判断、一次 acquire 读和一次
 * 原子自增，O(1) 耗时。
 */
int   pc_get(pc_t *c, int id);

/* 查询接口：总页数 / 聚合命中、未命中 / 单页命中次数（越界页号返回 -1）。 */
size_t pc_pages(const pc_t *c);
long   pc_hits_total(const pc_t *c);
long   pc_miss_total(const pc_t *c);
long   pc_hits_of(const pc_t *c, int id);

#endif
