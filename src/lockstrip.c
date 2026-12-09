#include "lockstrip.h"
int lock_stripe(int key) {
    /* 先转无符号再取模：负数键也落在 [0, LS) 内，正数键段号不变。
       段数是编译期常量，编译器会换成乘法序列，单次调用开销在纳秒级。 */
    return (int)((unsigned int)key % (unsigned int)LS);
}
int lock_stripe_n(int key, int n) {
    /* n 由调用方保证为正；非法入参夹到 1，避免除零和越界段号 */
    unsigned int m = n > 0 ? (unsigned int)n : 1u;
    return (int)((unsigned int)key % m);
}
int stripe_ok(int key) {
    int s = lock_stripe(key);
    return s >= 0 && s < LS;
}
