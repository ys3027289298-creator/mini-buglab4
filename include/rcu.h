#ifndef RCU_H
#define RCU_H

#include <stdatomic.h>
#include <stddef.h>

/*
 * 读多写少的发布/读取保护。
 *
 * 读端：rcu_read_lock / rcu_read_unlock 只写本线程独占的槽位，
 *       不碰发布端的任何缓存行，因此发布与读取互不影响。
 * 发布端：rcu_publish 只推进版本号，不检查、不等待读者，是 wait-free 的。
 *       已经进入临界区的读者继续使用旧版本；发布返回后新进入的读者
 *       取得新版本。旧版本的回收由调用方在合适的时机进行。
 *
 * 每个线程在进程内固定分配一个槽位编号，进入/退出只写该槽位，槽位按
 * 缓存行隔离，读端互不争用。槽位记录的是“读者正在临界区”这一状态；
 * 发布端不读取槽位，所以槽位复用（同时存活的读线程超过 RCU_MAX_READERS
 * 时）不会影响发布与读取。若要基于槽位实现宽限期回收，需要保证同槽位的
 * 线程不会并发。
 */
#define RCU_CACHELINE 64
#define RCU_MAX_READERS 128

typedef struct {
    _Atomic int depth;              /* 本线程进入深度，槽位独占，普通 load/store */
    char pad[RCU_CACHELINE - sizeof(int)];
} rcu_slot_t;

typedef struct {
    _Alignas(RCU_CACHELINE) _Atomic int gen;   /* 当前版本号，仅发布端写 */
    _Alignas(RCU_CACHELINE) rcu_slot_t slots[RCU_MAX_READERS];
} rcu_t;

void rcu_init(rcu_t *r);
void rcu_read_lock(rcu_t *r);
void rcu_read_unlock(rcu_t *r);
/* 发布新版本，返回旧版本号。不等待读者，不会返回 -1。 */
int  rcu_publish(rcu_t *r);

#endif
