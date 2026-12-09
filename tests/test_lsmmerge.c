#include <stdio.h>
#include "lsmmerge.h"
int main(void) {
    setbuf(stdout, NULL);
    rec_t in[4] = {{1, 10, 0}, {1, 20, 0}, {2, 30, 1}, {2, 40, 0}};
    rec_t out[8];
    int n = lsm_merge(in, 4, out, 8);
    printf("lsmmerge: n=%d\n", n);
    for (int i = 0; i < n; i++) printf("  key=%d val=%d lvl=%d\n", out[i].key, out[i].val, out[i].lvl);
    return 0;
}
