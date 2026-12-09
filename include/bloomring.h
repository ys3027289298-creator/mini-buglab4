#include <stddef.h>
/* 布隆过滤器：k 个哈希函数落位。 */
#define BBITS 256
typedef struct { unsigned char bm[BBITS / 8]; int k; } bloom_t;
void bloom_init(bloom_t *b, int k);
void bloom_add(bloom_t *b, unsigned key);
int  bloom_maybe(const bloom_t *b, unsigned key);
