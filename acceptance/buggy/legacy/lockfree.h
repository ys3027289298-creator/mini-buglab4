#include <stddef.h>
/* 无锁栈：push 与 pop 基于下标模拟。 */
#define LF 8
typedef struct { int v[LF]; int top; } lf_t;
void lf_init(lf_t *s);
int  lf_push(lf_t *s, int x);
int  lf_pop(lf_t *s, int *out);
/* 负对照用的只读访问器（基线结构体无 cap 字段，这里补充声明）。 */
int  lf_depth(const lf_t *s);
int  lf_capacity(const lf_t *s);
