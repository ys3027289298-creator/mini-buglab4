#include <stddef.h>
/* 两级合并：把 L0 的记录并进 L1，同 key 后者胜。 */
typedef struct { int key; int val; int lvl; } rec_t;
/* 返回合并后的条数 */
int lsm_merge(rec_t *recs, int n, rec_t *out, int cap);
