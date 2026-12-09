#include <stddef.h>
typedef struct { int readers; int gen; } rcu_t;
void rcu_init(rcu_t *r);
void rcu_read_lock(rcu_t *r);
void rcu_read_unlock(rcu_t *r);
/* 发布新版本，返回旧版本号；有读者返回 -1 */
int  rcu_publish(rcu_t *r);
