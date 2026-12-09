#include <stdio.h>
#include "tpool.h"
int main(void) {
    setbuf(stdout, NULL);
    tp_t t;
    tp_init(&t, 4);
    int ok = 0;
    for (int i = 0; i < 20; i++) ok += tp_submit(&t);
    printf("tpool: workers=4 submitted=%d busy=%d (should cap at 4)\n", ok, t.busy);
    return 0;
}
