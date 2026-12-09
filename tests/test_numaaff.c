#include <stdio.h>
#include "numaaff.h"
int main(void) {
    setbuf(stdout, NULL);
    printf("numaaff: id=5 nodes=4 -> %d\n", numa_node(5, 4));
    /* 单节点机器 */
    printf("numaaff: id=5 nodes=1 -> %d\n", numa_node(5, 1));
    return 0;
}
