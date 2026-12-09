/* 负对照用的访问器：只读基线结构的字段，不改变基线实现。 */
#include "lockfree.h"
int lf_depth(const lf_t *s) { return s->top; }
int lf_capacity(const lf_t *s) { return LF; }
