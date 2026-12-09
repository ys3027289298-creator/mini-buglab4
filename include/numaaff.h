#include <stddef.h>
/* 按 id 选内存节点，返回节点号。 */
int numa_node(int id, int nodes);
/* 判断分配是否落在允许的节点集合里 */
int numa_ok(int id, int nodes);
