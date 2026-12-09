#include <stdatomic.h>
#include <stdint.h>

/*
 * 快照顺序锁（单写多读；并发多写也安全）。
 *
 * 序号和值打包在同一个 64 位字里：低 32 位是写端序号，高 32 位是值。
 * 写端用一条 64 位原子 CAS 把「序号 + 2、新值」一次性提交，读端用一条
 * 64 位原子读取出整个快照。读端任何时刻拿到的序号与值都来自同一次完整
 * 提交，不存在“读到一半”的窗口，因此读端永远不需要重试；读端状态也
 * 完全不出现在写路径上，写端不会因为读者而等待。
 *
 * 匿名结构保留 seq/value 两个字段名，按旧接口读 s->seq / s->value 仍然有效。
 */
typedef struct {
    union {
        struct { unsigned seq; int value; };
        _Atomic unsigned long long snapshot;
    };
} sl_t;

void sl_init(sl_t *s);
/* 写：把 (序号 + 2, v) 作为一个 64 位字一次性提交；CAS 成功即发布 */
void sl_write(sl_t *s, int v);
/* 读：一次 64 位原子读，恒返回 1；*out 为某次完整提交的值 */
int  sl_read(sl_t *s, int *out);
