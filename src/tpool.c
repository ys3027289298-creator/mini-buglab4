#include "tpool.h"

#include <assert.h>

/*
 * 线程池接单准入：容量闸门 + FIFO 等待队列 + 一套恒等记账。
 * 所有可变状态只在 t->lock 内访问；计数关系见 tpool.h 顶部说明。
 */

void tp_init(tp_t *t, int workers) {
    assert(t != NULL);
    /* 整块清零，保证栈上分配的池体也处于确定的初始状态。 */
    __builtin_memset(t, 0, sizeof(*t));
    t->workers = workers;
    pthread_mutex_init(&t->lock, NULL);
}

void tp_destroy(tp_t *t) {
    if (t == NULL) return;
    pthread_mutex_destroy(&t->lock);
}

int tp_submit(tp_t *t) {
    if (t == NULL) return 0;

    pthread_mutex_lock(&t->lock);

    if (t->workers <= 0) {
        pthread_mutex_unlock(&t->lock);
        return 0;
    }

    /* 每一次提交都计入总提交数 S；订单序号直接用 S，单调且唯一。 */
    int order_id = t->tasks + 1;
    t->tasks = order_id;

    if (t->busy < t->workers) {
        /* 有空槽：本单立即接单，占用一个线程。 */
        t->busy++;
        t->accepted++;
        pthread_mutex_unlock(&t->lock);
        return 1;
    }

    /* 槽位已满：进入 FIFO 队列排队，本次调用不算接单成功。
     * 题面口径下单池最多一万单、队列上限远小于 TPQ_CAP；
     * 真的满了说明容量配置超出设计范围，就地暴露而不是丢单。 */
    assert(t->queued < TPQ_CAP);
    t->q_ids[t->q_tail] = order_id;
    t->q_tail = (t->q_tail + 1) & (TPQ_CAP - 1);
    t->queued++;

    pthread_mutex_unlock(&t->lock);
    return 0;
}

void tp_done(tp_t *t) {
    if (t == NULL) return;

    pthread_mutex_lock(&t->lock);

    if (t->busy > 0) {
        /* 一个在跑订单完成，释放一个槽位。 */
        t->busy--;
        t->completed++;

        /* 空出的位置立即交给队首排队订单：FIFO 提升。 */
        if (t->queued > 0) {
            (void)t->q_ids[t->q_head]; /* 序号供记录层使用，记账只看计数 */
            t->q_head = (t->q_head + 1) & (TPQ_CAP - 1);
            t->queued--;

            t->busy++;
            t->accepted++;
        }
    }

    pthread_mutex_unlock(&t->lock);
}

void tp_snapshot(tp_t *t, tp_stats_t *out) {
    assert(t != NULL && out != NULL);
    pthread_mutex_lock(&t->lock);
    out->total = t->tasks;
    out->workers = t->workers;
    out->busy = t->busy;
    out->queued = t->queued;
    out->accepted = t->accepted;
    out->completed = t->completed;
    pthread_mutex_unlock(&t->lock);
}

int tp_queue_length(tp_t *t) {
    int q;
    assert(t != NULL);
    pthread_mutex_lock(&t->lock);
    q = t->queued;
    pthread_mutex_unlock(&t->lock);
    return q;
}
