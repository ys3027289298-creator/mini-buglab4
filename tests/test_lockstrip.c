#include <stdio.h>
#include "lockstrip.h"
int main(void) {
    setbuf(stdout, NULL);
    printf("lockstrip: key=17 -> %d\n", lock_stripe(17));
    printf("lockstrip: key=-17 -> %d ok=%d\n", lock_stripe(-17), stripe_ok(-17));
    return 0;
}
