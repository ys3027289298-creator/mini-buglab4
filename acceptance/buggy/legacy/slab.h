#include <stddef.h>
/* 定长对象池：按对象大小切片，返回可写指针。 */
typedef struct { unsigned char *mem; size_t cap; size_t obj; size_t used; } slab_t;
void  slab_init(slab_t *s, void *mem, size_t cap, size_t obj);
void *slab_get(slab_t *s);
size_t slab_used(const slab_t *s);
