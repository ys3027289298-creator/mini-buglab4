#include <stddef.h>
/* 链式哈希：桶数为 2 的幂，初始 16，负载因子超 0.75 时倍增扩容并重哈希。
 * 插入头插；同一个键重复插只占一条；负键可用。 */
#define HB 16 /* 初始桶数 */
typedef struct hent { int key; struct hent *next; } hent_t;
typedef struct {
    hent_t **b;     /* 桶数组，nb 个 */
    size_t nb;      /* 当前桶数（2 的幂） */
    size_t used;    /* 表中条目数 */
    unsigned shift; /* 哈希右移位数 = 32 - log2(nb) */
} hv_t;
void hv_init(hv_t *h);
int  hv_put(hv_t *h, int key); /* 键已存在返回 1 且不重复占位；内存失败返回 0 */
int  hv_has(const hv_t *h, int key);
void hv_free(hv_t *h);
