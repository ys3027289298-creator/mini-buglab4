#include <stddef.h>
/* 屏障：所有线程到齐后一起走。 */
typedef struct { int arrived; int total; int gen; } bar_t;
void bar_init(bar_t *b, int total);
/* 到达，返回是否最后一个 */
int  bar_wait(bar_t *b);
