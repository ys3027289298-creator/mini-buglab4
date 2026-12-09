#include <stdio.h>
#include "seqlock.h"
int main(void) {
    setbuf(stdout, NULL);
    sl_t s;
    sl_init(&s);
    sl_write(&s, 42);
    int v = 0;
    printf("seqlock: after write seq=%u even=%d\n", s.seq, (s.seq % 2) == 0);
    printf("seqlock: read ok=%d value=%d\n", sl_read(&s, &v), v);
    return 0;
}
