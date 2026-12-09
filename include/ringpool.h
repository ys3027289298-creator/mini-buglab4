#include <stddef.h>
/* 环形对象池：固定槽数，取用与归还有序。 */
#define RP 8
typedef struct { int used[RP]; int head; int tail; } rp_t;
void rp_init(rp_t *p);
int  rp_get(rp_t *p);
void rp_put(rp_t *p, int slot);
