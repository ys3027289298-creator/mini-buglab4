#include <stdio.h>
#include "barrier2.h"
int main(void) {
    setbuf(stdout, NULL);
    bar_t b;
    bar_init(&b, 4);
    int released = 0;
    for (int i = 0; i < 4; i++) released += bar_wait(&b);
    printf("barrier2: 4 arrived, released=%d gen=%d (expect 1)\n", released, b.gen);
    /* 第 5 个才放行 */
    printf("barrier2: 5th released=%d\n", bar_wait(&b));
    return 0;
}
