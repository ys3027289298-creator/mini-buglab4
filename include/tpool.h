#ifndef TPOOL_H
#define TPOOL_H

#include <pthread.h>

/*
 * 线程池的接单准入与计数模型。
 *
 * 容量由 tp_init 的 workers 给定（工作线程数 W）。tp_t 同时维护
 * 一套 FIFO 等待队列和四个计数，所有状态都在 lock 保护下更新，
 * 多个服务线程可以并发调用 tp_submit / tp_done。
 *
 * 字段口径：
 *   tasks     总提交数 S：每调用一次 tp_submit 加一，
 *             无论订单是立即进入槽位还是进入等待队列。
 *   workers   线程数（槽位容量）W，tp_init 之后不变。
 *   busy      当前占用工作槽位、正在执行的订单数 B，恒满足 0 <= B <= W。
 *   queued    等待队列长度 Q：已提交但还没有拿到槽位的订单数。
 *   accepted  累计接单 A：曾经进入工作槽位的订单数
 *             （立即接单与队列提升都计入），恒满足 A == busy + completed。
 *   completed 累计完成数 C：tp_done 有效释放槽位的次数。
 *
 * 任何时刻成立的记账恒等式：
 *   S == A + Q          （总提交数 = 累计接单数 + 当前排队数）
 *   A == B + C          （累计接单 = 在跑数 + 累计完成数）
 *   B <= W              （在跑数不超过线程数）
 *
 * tp_submit 的返回值就是“接单是否成功（是否拿到线程槽位）”：
 *   返回 1：存在空闲槽位，订单立即接单，busy 与 accepted 各加一；
 *   返回 0：槽位已满，订单进入 FIFO 队列排队，queued 加一，
 *           本次调用不算接单成功；
 *   t 为空或 workers <= 0：返回 0 且不改动任何计数。
 *
 * tp_done 表示一个在跑订单执行完成：busy 减一、completed 加一，
 * 随即把队列队首的订单提升到空出的槽位（queued 减一，
 * busy 与 accepted 各加一）。没有在跑订单时调用为空操作，
 * 所有计数保持非负、恒等式继续成立。
 *
 * 队列是内联环形缓冲，容量 TPQ_CAP。题面要求的最大单池提交量
 * 为一万单、最小线程档为四，最大排队量为 9996；65536 的容量
 * 留有充足余量，且热路径上没有任何堆分配，保证单次接单的
 * 延迟稳定在三十纳秒闸门以内。
 */

#define TPQ_CAP 65536

typedef struct {
    /* 原始接口字段（c04d9ca 起的布局与含义保留） */
    int tasks;
    int workers;
    int busy;

    /* 扩展记账字段 */
    int queued;
    int accepted;
    int completed;

    pthread_mutex_t lock;

    int q_head;
    int q_tail;
    int q_ids[TPQ_CAP];
} tp_t;

/* 一致的计数快照，供接口层落库与前端展示使用。 */
typedef struct {
    int total;      /* S 总提交数 */
    int workers;    /* W 线程数 */
    int busy;       /* B 在跑数 */
    int queued;     /* Q 排队数 */
    int accepted;   /* A 累计接单数 */
    int completed;  /* C 累计完成数 */
} tp_stats_t;

/* 初始化一个线程池。workers 必须 > 0；重复初始化前应先 tp_destroy。 */
void tp_init(tp_t *t, int workers);

/* 销毁锁（内联队列无堆内存，调用后池体不再使用）。 */
void tp_destroy(tp_t *t);

/* 派一个订单：1 = 立即接单占用槽位；0 = 已满，进入队列排队。 */
int tp_submit(tp_t *t);

/* 完成一个在跑订单并提升队首订单。 */
void tp_done(tp_t *t);

/* 加锁读取一份一致快照。t 非空。 */
void tp_snapshot(tp_t *t, tp_stats_t *out);

/* 队列中等待的订单数（加锁读取）。 */
int tp_queue_length(tp_t *t);

#endif /* TPOOL_H */
