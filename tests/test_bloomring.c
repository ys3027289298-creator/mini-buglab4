#include <stdio.h>
#include "bloomring.h"
int main(void) {
    setbuf(stdout, NULL);
    static bloom_t b;
    bloom_init(&b, 8);
    for (unsigned i = 0; i < 400; i++) bloom_add(&b, i);
    int hit = 0;
    for (unsigned i = 400; i < 800; i++) hit += bloom_maybe(&b, i);
    printf("bloomring: 400 added, 400 probes, false positive=%d\n", hit);
    return 0;
}
