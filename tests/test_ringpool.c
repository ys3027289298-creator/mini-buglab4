#include <stdio.h>
#include "ringpool.h"
int main(void) {
    setbuf(stdout, NULL);
    rp_t p;
    rp_init(&p);
    int ok = 0, fail = 0;
    for (int i = 0; i < 20; i++) {
        int s = rp_get(&p);
        if (s < 0) fail++; else { ok++; rp_put(&p, s); }
    }
    printf("ringpool: ok=%d fail=%d (8 slots, should not fail)\n", ok, fail);
    return 0;
}
