#include "numaaff.h"
int numa_node(int id, int nodes) {
    /* 节点数减一之后可能为零，除零 */
    return id % (nodes - 1);
}
int numa_ok(int id, int nodes) {
    int n = numa_node(id, nodes);
    return n >= 0 && n < nodes;
}
