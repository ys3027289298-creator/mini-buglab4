#include <stddef.h>
/* 给一个文件加访问计数，进出各一次。 */
typedef struct { int lock; int users; } gate_t;
void gate_init(gate_t *g);
int  gate_enter(gate_t *g);
int  gate_leave(gate_t *g);
