#ifndef FALSHARE_H
#define FALSHARE_H

#include <stddef.h>

/*
 * 每线程独立的计数器组。
 *
 * 关键点：每个计数器独占一条缓存行。计数器在服务端统计路径上被多个
 * 工作线程并发累加；两个计数器落在同一条缓存行上时，写其中一个会让
 * 其他核心上的整行副本失效（伪共享），单次加法的开销从纳秒级涨到
 * 百纳秒级，线程越多越慢。这里把每个槽位按 CNT_CACHELINE 对齐并填充到
 * 整行，线程之间的写入互不干扰。
 *
 * 布局：
 *   slot[i] 的起始地址 = 对象基址 + i * CNT_CACHELINE，每槽只放一个 long。
 *   对象用 _Alignas 保证 64 字节对齐；堆上分配请用 cnt_new()，
 *   普通 malloc 只保证 16 字节对齐，可能让相邻槽位共享缓存行。
 *
 * 线程数 2..64：每个线程取一个独立下标即可，槽位之间恒隔一条缓存行。
 */
#define CNT_CACHELINE 64
#define CNT_MAX 64

typedef struct {
    _Alignas(CNT_CACHELINE) long v;
    char pad[CNT_CACHELINE - sizeof(long)];
} cnt_slot_t;

typedef struct {
    _Alignas(CNT_CACHELINE) cnt_slot_t slot[CNT_MAX];
} cnt_t;

/*
 * 对照布局：多个 long 紧挨着放在一条缓存行上（原始实现的做法），
 * 仅用于复现与量化伪共享，不用于统计路径。
 */
#define CNT_PACKED_MAX 16
typedef struct {
    _Alignas(CNT_CACHELINE) long v[CNT_PACKED_MAX];
} cnt_packed_t;

/* 全部槽位清零。对象必须已按缓存行对齐（静态/栈对象或 cnt_new()）。 */
void cnt_init(cnt_t *c);

/* 给 which 号计数器加一。which 越界时不做任何事，绝不落到别的槽位上。 */
void cnt_inc(cnt_t *c, int which);

/* 读取 which 号计数器的值。which 越界或 c 为空时返回 0。 */
long cnt_get(const cnt_t *c, int which);

/* which 号计数器所在地址，供布局校验；越界返回 NULL。 */
const long *cnt_addr(const cnt_t *c, int which);

/* 按缓存行对齐的堆分配（POSIX posix_memalign），失败返回 NULL。 */
cnt_t *cnt_new(void);
void cnt_delete(cnt_t *c);

/* ---- 对照布局（伪共享复现用） ---- */
void cnt_packed_init(cnt_packed_t *c);
void cnt_packed_inc(cnt_packed_t *c, int which);
long cnt_packed_get(const cnt_packed_t *c, int which);
const long *cnt_packed_addr(const cnt_packed_t *c, int which);

#endif /* FALSHARE_H */
