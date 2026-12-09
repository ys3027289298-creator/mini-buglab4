#include "numaaff.h"
int numa_node(int id, int nodes) {
    /* 单节点（或非法配置）时没有可除的数，直接落零号节点 */
    if (nodes <= 1) return 0;
    /* 对节点数取模，而不是节点数减一，结果必然落在 [0, nodes) 内 */
    long long span = nodes;
    long long n = (long long)id % span;
    if (n < 0) n += span;   /* id 为负时取非负余数 */
    return (int)n;
}
int numa_ok(int id, int nodes) {
    if (nodes <= 0) return 0;
    int n = numa_node(id, nodes);
    return n >= 0 && n < nodes;
}
