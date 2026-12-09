#include <stdio.h>
#include "bitmap2.h"
int main(void) {
    setbuf(stdout, NULL);
    bmap_t b;
    bmap_init(&b);
    int first = bmap_alloc(&b);
    bmap_free(&b, first);
    /* 反复分配释放，看是否重复给同一个 */
    int seen[70] = {0};
    int dup = 0;
    for (int i = 0; i < 70; i++) {
        int x = bmap_alloc(&b);
        if (x < 0) break;
        if (seen[x]) dup++;
        seen[x] = 1;
    }
    printf("bitmap2: dup=%d\n", dup);
    return 0;
}
