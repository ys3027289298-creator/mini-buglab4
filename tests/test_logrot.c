#include <stdio.h>
#include "logrot.h"
int main(void) {
    setbuf(stdout, NULL);
    rot_t r;
    rot_init(&r, 100);
    int total = 0;
    for (int i = 0; i < 10; i++) total += rot_write(&r, 30);
    printf("logrot: 10 x 30B limit 100 -> rolled=%d\n", total);
    /* 单次写入超过上限 */
    rot_init(&r, 100);
    int one = rot_write(&r, 350);
    printf("logrot: one 350B limit 100 -> rolled=%d bytes=%lu\n", one, r.bytes);
    return 0;
}
