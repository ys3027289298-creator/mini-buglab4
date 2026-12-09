#include <stddef.h>
/* 分段锁：按键分段，返回段号。段数默认 8，可用 -DLS=... 覆盖。 */
#ifndef LS
#define LS 8
#endif
int lock_stripe(int key);
/* 按指定段数分段，n 必须为正；段号恒在 [0, n) 内。 */
int lock_stripe_n(int key, int n);
/* 检查所有段号是否落在范围内 */
int stripe_ok(int key);
