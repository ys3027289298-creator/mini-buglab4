#include <stddef.h>
/* 与 64 字节对齐的容器：布局本身是对齐的，但四个线程写的是同一行。 */
typedef struct {
    _Alignas(64) long v[4];
} shared_line_t;
void shared_line_init(shared_line_t *c);
void shared_line_inc(shared_line_t *c, int which);
long shared_line_get(const shared_line_t *c, int which);
