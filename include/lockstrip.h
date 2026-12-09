#include <stddef.h>
/* 分段锁：按键分段，返回段号。 */
#define LS 8
int lock_stripe(int key);
/* 检查所有段号是否落在范围内 */
int stripe_ok(int key);
