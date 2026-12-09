#include <stdio.h>
#include "rcu.h"
int main(void) {
    setbuf(stdout, NULL);
    rcu_t r;
    rcu_init(&r);
    printf("rcu: publish with 0 readers -> %d (expect 0)\n", rcu_publish(&r));
    rcu_read_lock(&r);
    printf("rcu: publish with 1 reader -> %d (expect -1)\n", rcu_publish(&r));
    rcu_read_unlock(&r);
    return 0;
}
