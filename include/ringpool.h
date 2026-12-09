#include <stddef.h>
/* 环形对象池：固定容量，槽号取用与归还有序。
 * ring/owned 均由调用方提供（ring 至少 cap 个 int，owned 至少 cap 个 char），
 * 池本身不做内存分配，可放进服务端预分配的内存路径。
 * 槽号作为数据在空闲环里传递：head/tail 只是 ring 的下标，永远在 [0,cap) 内
 * 回绕，下标绕多少圈都不改变槽号身份，因此不会错位或把别人的对象取出来。
 * owned 记录每个槽当前是否已借出：取置 1、还清 0，重复归还会被拒绝，
 * 同一个槽不可能同时在外出现两次。 */
typedef struct {
    int           *ring;   /* 空闲槽号环 */
    unsigned char *owned;  /* 1=已借出在外，0=在环内空闲 */
    int            cap;    /* 槽总数 */
    int            head;   /* 下一个取出位置（ring 下标） */
    int            tail;   /* 下一个归还落点（ring 下标） */
    int            count;  /* 环中空闲槽数；已借出 = cap - count */
} rp_t;

void rp_init(rp_t *p, int *ring, unsigned char *owned, int cap);
int  rp_get(rp_t *p);           /* 取：返回槽号 0..cap-1；池满返回 -1 */
void rp_put(rp_t *p, int slot); /* 还：归还先前取出的槽号；非法或重复归还被拒绝 */
int  rp_used(const rp_t *p);    /* 已借出槽数，供池表/前端接口展示用量 */
