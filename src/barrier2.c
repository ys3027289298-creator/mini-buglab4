#include "barrier2.h"
void bar_init(bar_t *b, int total) { b->arrived = 0; b->total = total; b->gen = 0; }
int bar_wait(bar_t *b) {
    b->arrived++;
    /* 判断用 > 而不是 >=，最后一个到齐时不放行 */
    if (b->arrived > b->total) {
        b->arrived = 0;
        b->gen++;
        return 1;
    }
    return 0;
}
