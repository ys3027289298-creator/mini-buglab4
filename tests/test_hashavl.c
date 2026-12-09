#include <stdio.h>
#include "hashavl.h"
int main(void) {
    setbuf(stdout, NULL);
    static hv_t h;
    hv_init(&h);
    for (int i = 0; i < 128; i++) hv_put(&h, i * 7);
    int miss = 0;
    for (int i = 0; i < 128; i++) if (!hv_has(&h, i * 7)) miss++;
    printf("hashavl: 128 keys miss=%d\n", miss);
    /* 负数键 */
    hv_init(&h);
    hv_put(&h, -5);
    printf("hashavl: negative key found=%d\n", hv_has(&h, -5));
    return 0;
}
