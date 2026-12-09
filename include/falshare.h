#include <stddef.h>
/* 每线程独立的计数器，按结构体布局排开。 */
typedef struct { long a; long b; long c; long d; } cnt_t;
void cnt_init(cnt_t *c);
void cnt_inc(cnt_t *c, int which);
long cnt_get(const cnt_t *c, int which);
