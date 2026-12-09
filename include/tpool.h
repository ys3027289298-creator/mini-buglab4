#include <stddef.h>
typedef struct { int tasks; int workers; int busy; } tp_t;
void tp_init(tp_t *t, int workers);
/* 派一个任务，返回是否接单 */
int  tp_submit(tp_t *t);
/* 完成一个 */
void tp_done(tp_t *t);
