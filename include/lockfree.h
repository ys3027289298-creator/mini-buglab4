#ifndef LOCKFREE_H
#define LOCKFREE_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

/*
 * 无锁栈（Treiber 栈，固定节点池 + 带标签索引）。
 *
 * 基线缺陷：lf_push 不判满，top 越过容量后继续写 v[top]（ASan 报
 * 越界写），覆盖了相邻内存；lf_pop 读回的是被覆盖位置的内容，所以
 * 压 20 次后 top 涨到 20、容量只有 8，取回的元素约一半是别人的。
 *
 * 现实现：
 *   - 容量在初始化时确定（8..4096），每个栈独立分配 cap 个节点；
 *   - push 先原子预占一个深度名额（仅当 top < cap 才成功），占不到即
 *     返回 0，栈满后不会再写任何槽；
 *   - pop 原子摘下栈顶节点，空栈返回 0 且不写 *out；
 *   - top 恒在 [0, cap]，lf_depth() 即前端按接口展示的栈深度；
 *   - 负载在节点发布前写好，节点出栈后原样取回，严格 LIFO；
 *   - 栈头与空闲链都用 64 位编码：低 16 位是“下标 + 1”（0 表示链尾），
 *     高 48 位是版本号；每次成功 CAS 都把版本号 +1，因此同一个 64 位
 *     头值不会在 2^48 次操作内重现，ABA 在构造上被排除；
 *   - 全程只有原子 CAS/读改写，没有锁；CAS 失败只重试本线程自己的
 *     一步，不等待、不自旋等别的线程做出进展。
 *
 * 并发语义：
 *   - 容量上限由“先取空闲节点、再预占深度名额”两步共同保证，任何时刻
 *     lf_depth() <= cap，实际栈上元素数 <= 深度；
 *   - push 与 pop 在容量边界附近可能分别短暂返回 0（栈满时 push 失败、
 *     元素正在交接时 pop 看到空栈），都可线性化到另一个操作完成之前，
 *     不是错误，调用方按返回值处理即可；
 *   - 单线程顺序使用时，pop 严格返回最后成功 push 的值。
 */

#define LF          8      /* 兼容旧接口：默认容量，也是最小容量 */
#define LF_MIN_CAP  8
#define LF_MAX_CAP  4096

typedef struct {
    int v;                  /* 负载；节点被独占期间才读写 */
    _Atomic uint64_t next;  /* 链中下一项的带标签编码；0 表示链尾 */
} lf_node_t;

typedef struct {
    _Atomic uint64_t head;      /* 栈顶，带标签编码；0 为空栈 */
    _Atomic uint64_t free_head; /* 空闲节点链，带标签编码；0 为空 */
    _Atomic int top;            /* 当前深度；恒在 [0, cap] */
    int cap;                    /* 容量，初始化后不变 */
    lf_node_t *nodes;           /* cap 个节点的池 */
} lf_t;

/* 初始化容量为 LF（8）的栈；成功返回 1，失败返回 0。 */
int  lf_init(lf_t *s);
/* 初始化指定容量的栈，cap 必须在 [LF_MIN_CAP, LF_MAX_CAP]；
 * 成功返回 1；容量非法或内存不足返回 0，栈保持“未初始化”。 */
int  lf_init_cap(lf_t *s, int cap);
/* 释放节点池。调用时不得有并发操作，之后需重新初始化才能使用。 */
void lf_destroy(lf_t *s);

/* 压栈：成功返回 1；栈满（或暂时取不到空闲节点）返回 0，不越界写。 */
int  lf_push(lf_t *s, int x);
/* 弹栈：成功返回 1 并把栈顶值写入 *out；空栈返回 0，不写 *out。 */
int  lf_pop(lf_t *s, int *out);

/* 当前深度（即 top，前端展示的每个栈的深度）。 */
int  lf_depth(const lf_t *s);
/* 当前容量。 */
int  lf_capacity(const lf_t *s);

#endif
