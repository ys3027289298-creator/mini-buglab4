#include <stddef.h>
/* 引用计数对象，归零时回调销毁。 */
typedef void (*dstr_fn)(void *p);
typedef struct { int rc; dstr_fn destroy; } rc_t;
void rc_init(rc_t *o, dstr_fn fn);
void rc_get(rc_t *o);
int  rc_put(rc_t *o);
