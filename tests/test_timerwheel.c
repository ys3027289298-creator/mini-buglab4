#include <stdio.h>
#include "timerwheel.h"
int main(void) {
    setbuf(stdout, NULL);
    tw_t t;
    tw_init(&t);
    int s = tw_add(&t, 3);
    printf("timerwheel: small n slot=%d\n", s);
    s = tw_add(&t, 13);
    printf("timerwheel: n=13 slot=%d (wheel is 8)\n", s);
    tw_destroy(&t);
    return 0;
}
