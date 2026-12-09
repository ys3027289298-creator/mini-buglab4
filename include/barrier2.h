#include <stdatomic.h>
/* 屏障：所有线程到齐后一起走，可重复使用。
 * count       本轮还未到齐的线程数（到齐瞬间由最后一个重置）
 * global_sense 全局感知位，每放行一轮翻转一次
 * 等待方用调用者自己的 local_sense 比对，跨轮次不会错配。 */
typedef struct {
    _Atomic int      count;
    _Atomic int      global_sense;
    _Atomic unsigned futex_word;   /* 与 global_sense 同值，供 futex 睡眠/唤醒 */
    int              total;
    int              spin_limit;   /* 0 表示纯自旋（线程数不超过核数） */
} bar_t;

void bar_init(bar_t *b, int total);
void bar_destroy(bar_t *b);
/* 到达屏障并等待，全部到齐后一起返回；
 * 返回 1 表示本线程是最后一个到的（恰好一个），其余返回 0。
 * local_sense 由调用线程持有，初值 0，每轮在调用前翻转。 */
int  bar_wait(bar_t *b, int *local_sense);
