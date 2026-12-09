#include <stddef.h>
/* c04d9ca 原始实现：四个 long 紧挨在一条缓存行上。 */
typedef struct { long a; long b; long c; long d; } legacy_cnt_t;
void legacy_cnt_init(legacy_cnt_t *c);
void legacy_cnt_inc(legacy_cnt_t *c, int which);
long legacy_cnt_get(const legacy_cnt_t *c, int which);
