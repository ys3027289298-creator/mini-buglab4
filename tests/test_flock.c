#include <stdio.h>
#include "flock.h"
int main(void) {
    setbuf(stdout, NULL);
    gate_t g;
    gate_init(&g);
    int in1 = gate_enter(&g);
    gate_leave(&g);
    printf("flock: first enter=%d users=%d lock=%d\n", in1, g.users, g.lock);
    /* 第二次进，锁还没放 */
    printf("flock: would block on second enter (lock=%d)\n", g.lock);
    return 0;
}
