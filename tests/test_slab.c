#include <stdio.h>
#include <string.h>
#include "slab.h"
int main(void) {
    setbuf(stdout, NULL);
    static unsigned char mem[64];
    slab_t s;
    slab_init(&s, mem, sizeof mem, 16);
    int n = 0;
    for (;;) {
        void *p = slab_get(&s);
        if (!p) break;
        memset(p, 0xAB, 16);
        if (++n > 10) break;
    }
    printf("slab: got=%d used=%zu cap=%zu\n", n, slab_used(&s), sizeof mem);
    return 0;
}
