#ifndef REFCOUNT2_H
#define REFCOUNT2_H

#include <stdatomic.h>
#include <stddef.h>

/*
 * 引用计数对象：rc_init 后计数为 1；rc_get 加一，rc_put 减一。
 *
 * 不变量（题面验收口径）：
 *   1. 计数从 1 减到 0 的那次 rc_put 唯一负责调用 destroy 回收，且只调用一次；
 *   2. 计数已经为 0 之后再 rc_put 属于重复释放，调用被拒绝，计数保持 0，
 *      不会减成负数，也不会第二次触发 destroy；
 *   3. 任意时刻（含多线程并发）计数都不小于 0；
 *   4. destroy 回调返回后 rc_put 不再访问对象（回收可能已释放该块）。
 *
 * 计数本身是 C11 原子 int，rc_get/rc_put 都是无锁原子 RMW；
 * 归零转换用 CAS 竞态认领，两个线程同时减时只有一个线程完成 1->0。
 */
typedef void (*dstr_fn)(void *p);

typedef struct {
    _Atomic int rc;        /* 当前引用数，恒 >= 0；可直接读取（原子读） */
    dstr_fn destroy;       /* 归零回收回调，可为 NULL；只在 1->0 时调用一次 */
} rc_t;

/* rc_put 返回值约定 */
enum {
    RC_PUT_ALIVE   = 0,    /* 减一后计数仍 > 0，对象存活 */
    RC_PUT_DESTROY = 1,    /* 本次调用完成 1->0，已执行 destroy 回收 */
    RC_PUT_REJECT  = -1    /* 计数已为 0：重复 put，已拒绝，状态不变 */
};

/* 初始化：计数置 1，登记回收回调（fn 可为 NULL）。 */
void rc_init(rc_t *o, dstr_fn fn);

/* 引用加一。无锁，单次原子 RMW。 */
void rc_get(rc_t *o);

/*
 * 引用减一。
 * 返回 RC_PUT_DESTROY 表示本次调用把计数减到 0 并执行了回收回调；
 * 返回 RC_PUT_ALIVE 表示减后仍有引用；
 * 返回 RC_PUT_REJECT 表示计数本已为 0，本次重复释放被拒绝。
 */
int  rc_put(rc_t *o);

/* 读取当前引用数的原子快照（供接口展示 / 测试断言）。 */
int  rc_count(const rc_t *o);

#endif /* REFCOUNT2_H */
