#include <stddef.h>
/* 时间轮：槽数固定，每槽挂一个到期计数。 */
#define TWHEEL 8
typedef struct { int due[TWHEEL]; int pos; } tw_t;
void tw_init(tw_t *t);
/* 挂一个 n 拍后到期的定时器，返回槽位 */
int  tw_add(tw_t *t, int n);
/* 推进一拍，返回本拍到期的个数 */
int  tw_tick(tw_t *t);
