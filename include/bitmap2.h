#include <stddef.h>
/* 位图分配器：找第一个零位并置一，返回下标，满了返回 -1。 */
#define BMBITS 64
typedef struct { unsigned long long w; } bmap_t;
void bmap_init(bmap_t *b);
int  bmap_alloc(bmap_t *b);
void bmap_free(bmap_t *b, int idx);
