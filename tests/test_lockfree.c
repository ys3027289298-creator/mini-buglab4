#include <stdio.h>
#include "lockfree.h"
int main(void) {
    setbuf(stdout, NULL);
    lf_t s;
    lf_init(&s);
    int ok = 0;
    for (int i = 0; i < 20; i++) ok += lf_push(&s, i);
    printf("lockfree: pushed=%d top=%d (cap 8)\n", ok, s.top);
    return 0;
}
