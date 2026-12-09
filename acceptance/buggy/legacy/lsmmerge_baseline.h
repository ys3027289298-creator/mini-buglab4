#include <stddef.h>
#ifndef LSM_BASELINE_H
#define LSM_BASELINE_H
/* 两级合并：把 L0 的记录并进 L1，同 key 后者胜。 */
typedef struct { int key; int val; int lvl; } brec_t;
/* 返回合并后的条数 */
int lsm_merge_baseline(brec_t *recs, int n, brec_t *out, int cap);

#endif
