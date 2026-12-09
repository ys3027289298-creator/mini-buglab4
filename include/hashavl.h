#include <stddef.h>
/* 链式哈希：桶数固定，插入时头插。 */
#define HB 16
typedef struct hent { int key; struct hent *next; } hent_t;
typedef struct { hent_t *b[HB]; hent_t pool[128]; int used; } hv_t;
void hv_init(hv_t *h);
int  hv_put(hv_t *h, int key);
int  hv_has(const hv_t *h, int key);
