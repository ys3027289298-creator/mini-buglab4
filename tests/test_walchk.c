#include <stdio.h>
#include <string.h>
#include "walchk.h"
int main(void) {
    setbuf(stdout, NULL);
    wal_t w;
    memset(&w, 0, sizeof w);
    w.len = 32; w.seq = 1;
    for (int i = 0; i < 32; i++) w.body[i] = (unsigned char)i;
    printf("walchk: len=32 check=%d (expect -1 for overflow? no, 32 is ok)\n", wal_check(&w, 1));
    w.len = 40;
    printf("walchk: len=40 check=%d (expect -1)\n", wal_check(&w, 1));
    w.len = 32; w.seq = 5;
    printf("walchk: bad seq check=%d (expect -2)\n", wal_check(&w, 1));
    printf("walchk: sum=0x%08x\n", wal_sum(&w));
    return 0;
}
