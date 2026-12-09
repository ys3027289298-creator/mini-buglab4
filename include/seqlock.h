#include <stddef.h>
typedef struct { unsigned seq; int value; } sl_t;
void sl_init(sl_t *s);
/* 写：序号加一、写值、序号加一 */
void sl_write(sl_t *s, int v);
/* 读：序号为奇数时重试，返回值是否一次读成功 */
int  sl_read(sl_t *s, int *out);
