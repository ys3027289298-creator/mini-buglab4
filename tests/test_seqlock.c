#include <stdio.h>
#include <stdint.h>
#include <pthread.h>
#include "seqlock.h"

/*
 * 并发压力：2 个写线程 + 2 个读线程。
 *
 * 旧实现里写端的两次序号自增是普通读写、不是原子操作：写读重叠时序号可以停在
 * 奇数、或读到撕裂的 (序号, 值)，读端 sl_read 持续返回 0，调用端永远重试，
 * 该读线程再不返回。这里用“读端进度心跳”专门抓这种停摆。
 */
static sl_t g;
static volatile int stop;
static volatile int go;
static volatile uint64_t rd_progress;    /* 读端每 BATCH 次读加一 */
static volatile uint64_t wr_progress;    /* 写端每 BATCH 次写加一 */
static volatile uint64_t reads, writes, bad_reads, failed_reads;

#define BATCH 1024

static void *writer(void *arg) {
    long step = (long)arg;               /* 两个写线程写入互不相交的等差数列 */
    long k = 0;
    uint64_t n = 0;
    while (!__atomic_load_n(&go, __ATOMIC_ACQUIRE)) { }
    while (!stop) {
        sl_write(&g, (int)k);
        k += step;
        if ((++n % BATCH) == 0) __atomic_fetch_add(&wr_progress, 1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&writes, n, __ATOMIC_RELAXED);
    return NULL;
}

static void *reader(void *arg) {
    (void)arg;
    int v;
    uint64_t n = 0, b = 0, f = 0;
    while (!__atomic_load_n(&go, __ATOMIC_ACQUIRE)) { }
    while (!stop) {
        int ok = sl_read(&g, &v);
        if (!ok) f++;                    /* 返回 0 表示读端需要重试 */
        if (v < 0) b++;                  /* 写端只写非负值 */
        if ((++n % BATCH) == 0) __atomic_fetch_add(&rd_progress, 1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&reads, n, __ATOMIC_RELAXED);
    __atomic_add_fetch(&bad_reads, b, __ATOMIC_RELAXED);
    __atomic_add_fetch(&failed_reads, f, __ATOMIC_RELAXED);
    return NULL;
}

int main(void) {
    setbuf(stdout, NULL);
    sl_t s;
    sl_init(&s);
    sl_write(&s, 42);
    printf("seqlock: after write seq=%u even=%d\n", s.seq, (s.seq % 2) == 0);
    int v = 0;
    int ok = sl_read(&s, &v);
    printf("seqlock: read ok=%d value=%d\n", ok, v);

    pthread_t w[2], r[2];
    pthread_create(&w[0], NULL, writer, (void *)1L);
    pthread_create(&w[1], NULL, writer, (void *)2L);
    pthread_create(&r[0], NULL, reader, NULL);
    pthread_create(&r[1], NULL, reader, NULL);
    __atomic_store_n(&go, 1, __ATOMIC_RELEASE);

    /* 3 秒压力；每 250ms 采样，读端连续三个采样点无进度判定为停摆 */
    struct timespec tick = { 0, 250000000L };
    uint64_t prev_rd = 0;
    int stalls = 0, stalled = 0;
    for (int i = 0; i < 12; i++) {
        nanosleep(&tick, NULL);
        uint64_t now = __atomic_load_n(&rd_progress, __ATOMIC_RELAXED);
        if (now == prev_rd) {
            if (++stalls >= 3) stalled = 1;
        } else {
            stalls = 0;
        }
        prev_rd = now;
    }
    stop = 1;
    pthread_join(w[0], NULL); pthread_join(w[1], NULL);
    pthread_join(r[0], NULL); pthread_join(r[1], NULL);

    printf("seqlock: stress reads=%llu writes=%llu failed_reads=%llu bad_reads=%llu final_seq=%u even=%d\n",
           (unsigned long long)reads, (unsigned long long)writes,
           (unsigned long long)failed_reads, (unsigned long long)bad_reads,
           s.seq, (s.seq % 2) == 0);
    if (stalled) {
        printf("seqlock: STALL - reader made no progress for 750ms (permanent retry)\n");
        return 1;
    }
    return (failed_reads || bad_reads || (s.seq % 2)) ? 1 : 0;
}
