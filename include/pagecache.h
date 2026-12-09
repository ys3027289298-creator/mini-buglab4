#include <stddef.h>
/* 页缓存：固定页数，命中计数。 */
#define PC 16
typedef struct { int page[PC]; int valid[PC]; int hits; int miss; } pc_t;
void pc_init(pc_t *c);
int  pc_get(pc_t *c, int id);
