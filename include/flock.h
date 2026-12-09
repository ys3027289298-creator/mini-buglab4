#ifndef FLOCK_H
#define FLOCK_H
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>
/* 访问闸门：同一时刻只允许一个持有者（非递归互斥）。
   lock  0=空闲 1=持有，CAS 获取、release 释放；
   owner 记录持有者线程身份，0 表示无主；
   users 当前持有者数（正常只取 0/1），可落闸门表供前端展示。 */
typedef struct {
    _Atomic int           lock;
    _Atomic unsigned long owner;
    _Atomic int           users;
} gate_t;
void gate_init(gate_t *g);
/* 成功获取返回 1；本线程已持有时重复进入返回 0（不自死锁） */
int  gate_enter(gate_t *g);
/* 成功释放返回 1；未持有或释放者不是持有者返回 0 */
int  gate_leave(gate_t *g);
#endif
