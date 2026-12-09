#include <stdio.h>
#include "pagecache.h"
int main(void) {
    setbuf(stdout, NULL);
    pc_t c;
    pc_init(&c);
    for (int i = 0; i < 20; i++) pc_get(&c, i);
    printf("pagecache: hits=%d miss=%d\n", c.hits, c.miss);
    return 0;
}
