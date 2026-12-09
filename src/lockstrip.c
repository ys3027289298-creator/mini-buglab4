#include "lockstrip.h"
int lock_stripe(int key) {
    /* 负键直接取模得到负段号 */
    return key % LS;
}
int stripe_ok(int key) {
    int s = lock_stripe(key);
    return s >= 0 && s < LS;
}
