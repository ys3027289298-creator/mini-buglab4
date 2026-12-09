#include <stddef.h>
/* 无锁栈：push 与 pop 基于下标模拟。 */
#define LF 8
typedef struct { int v[LF]; int top; } lf_t;
void lf_init(lf_t *s);
int  lf_push(lf_t *s, int x);
int  lf_pop(lf_t *s, int *out);
