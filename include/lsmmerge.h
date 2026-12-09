#ifndef LSM_MERGE_H
#define LSM_MERGE_H

#include <stdint.h>

/* 两级合并：把 L0（新层）与 L1（旧层）的记录并成一份，同 key 后者胜。 */
typedef struct {
    int key;
    int val;
    int lvl; /* 0 = 新层 L0，1 = 旧层 L1；调用方按层号小者更新 */
} rec_t;

/* 合并 recs 里的 n 条记录（两层交错到达即可，不必预先排序），返回合并后的条数。
 *
 * 结果写入 out，按 key 升序连续排列；计数口径如下：
 *   - 同 key 取新层（lvl 小）的值；同层重复出现时取输入流中后写入的那条；
 *   - 结果条数 = 两层按键去重后的条数；
 *   - 返回值为合并后应有的条数；若 out 只容纳得下 cap 条，则只写入前 cap 条，
 *     返回值仍为应有条数（cap 过小不静默截断而返回“成功”）；
 *   - cap < 0 或 recs/out 为 NULL 时返回 -1，不写任何输出。
 *
 * 合并按键升序写出，内部先对输入做一次稳定排序（输入本身不被修改），
 * 再按键归并。任一条记录最多 80 ns，10 万条两层合计不超过 300 us 量级。
 * 对同一输入连续调用结果相同（无内部状态）。
 */
int lsm_merge(rec_t *recs, int n, rec_t *out, int cap);

#endif /* LSM_MERGE_H */
