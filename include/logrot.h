#include <stddef.h>
typedef struct { unsigned long bytes; unsigned long limit; int gen; } rot_t;
void rot_init(rot_t *r, unsigned long limit);
/* 写 n 字节，超过上限就换一份，返回换了几次 */
int  rot_write(rot_t *r, unsigned long n);
