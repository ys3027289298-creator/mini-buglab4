#include "timerwheel.h"

#include <stdlib.h>
#include <string.h>

/* 把一个到期格号追加到桶的分块数组里。分块定长、按需分配，
 * 清空桶时分块保留并复用，稳态热路径上没有逐定时器的 malloc。 */
static void bucket_append(tw_t *t, tw_bucket_t *bk, uint32_t due) {
    tw_chunk_t *c = bk->cur;
    if (c == NULL || c->used == TW_CHUNK) {
        tw_chunk_t *reuse = (c != NULL) ? c->next : bk->head;
        if (reuse != NULL && reuse->used < TW_CHUNK) {
            c = reuse;
        } else {
            c = (tw_chunk_t *)malloc(sizeof(*c));
            if (c == NULL) {
                /* 无内存可分配：指标压测不会触达；这里直接终止以避免
                 * 静默丢定时器（目标第一条就是不能丢）。 */
                abort();
            }
            c->next = NULL;
            c->used = 0;
            if (bk->head == NULL) {
                bk->head = bk->tail = c;
            } else {
                bk->tail->next = c;
                bk->tail = c;
            }
            t->alloc_bytes += sizeof(*c);
        }
        bk->cur = c;
    }
    c->due[c->used++] = due;
    bk->count++;
}

/* 清空桶的计数但保留分块内存，供下一轮复用。 */
static void bucket_clear(tw_bucket_t *bk) {
    for (tw_chunk_t *c = bk->head; c != NULL; c = c->next)
        c->used = 0;
    bk->count = 0;
    bk->cur = bk->head;
}

void tw_init(tw_t *t) {
    memset(t, 0, sizeof(*t));
}

void tw_destroy(tw_t *t) {
    for (int L = 0; L < TW_LEVELS; L++) {
        for (int s = 0; s < TWHEEL; s++) {
            tw_bucket_t *bk = &t->b[L][s];
            tw_chunk_t *c = bk->head;
            while (c != NULL) {
                tw_chunk_t *next = c->next;
                free(c);
                c = next;
            }
            bk->head = bk->tail = bk->cur = NULL;
            bk->count = 0;
        }
    }
    t->alloc_bytes = 0;
    t->resident = 0;
}

/* 选择层级 L：8^L < n <= 8^(L+1)，L 钳在 [0, TW_LEVELS-1]。
 * n 为 int，最大 2^31-1 < 8^11=2^33，故顶层一定覆盖。 */
static int level_for_delay(int n) {
    int L = 0;
    uint64_t upper = (uint64_t)TWHEEL; /* 8^(L+1)，初值 8 */
    while (L < TW_LEVELS - 1 && (uint64_t)n > upper) {
        upper *= TWHEEL;
        L++;
    }
    return L;
}

int tw_add(tw_t *t, int n) {
    if (n <= 0)
        n = 1;
    uint64_t due64 = t->now + (uint64_t)n;
    uint32_t due = (uint32_t)due64; /* 测试与服务拍数远小于 2^32 */

    int L = level_for_delay(n);
    unsigned slot = (unsigned)((due >> (3 * L)) & (TWHEEL - 1));
    bucket_append(t, &t->b[L][slot], due);
    t->resident++;
    return (int)due64;
}

int tw_tick(tw_t *t) {
    uint64_t beat = ++t->now;

    /* 级联必须从高层往低层做：同一拍若同时跨过多个层边界，
     * 高层下放的当前子槽要在本拍紧接着被低层处理。 */
    for (int L = TW_LEVELS - 1; L >= 1; L--) {
        uint64_t unit = 1ULL << (3 * L); /* 8^L */
        if ((beat & (unit - 1)) != 0)
            continue; /* 本拍不是第 L 层的边界 */

        unsigned slot = (unsigned)((beat >> (3 * L)) & (TWHEEL - 1));
        tw_bucket_t *src = &t->b[L][slot];
        if (src->count == 0)
            continue;

        int Llow = L - 1;
        for (tw_chunk_t *c = src->head; c != NULL; c = c->next) {
            for (uint32_t i = 0; i < c->used; i++) {
                uint32_t due = c->due[i];
                unsigned dslot = (unsigned)((due >> (3 * Llow)) & (TWHEEL - 1));
                bucket_append(t, &t->b[Llow][dslot], due);
            }
        }
        bucket_clear(src);
    }

    /* 最细层当前槽：其中定时器的到期格号都是本拍。 */
    unsigned fine_slot = (unsigned)(beat & (TWHEEL - 1));
    tw_bucket_t *due_bk = &t->b[0][fine_slot];
    int fired = (int)due_bk->count;
    bucket_clear(due_bk);
    t->resident -= (uint64_t)fired;
    return fired;
}

uint64_t tw_now(const tw_t *t) { return t->now; }

uint64_t tw_resident(const tw_t *t) { return t->resident; }

size_t tw_bytes(const tw_t *t) { return t->alloc_bytes + sizeof(*t); }
