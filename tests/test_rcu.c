#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "rcu.h"

/* 有读者占用临界区时，发布不能等待：版本号必须立即推进。 */
static rcu_t R;
static _Atomic int stop;

static void *busy_reader(void *p) {
    (void)p;
    while (!atomic_load(&stop)) {
        rcu_read_lock(&R);
        __asm__ volatile("pause" ::: "memory");
        rcu_read_unlock(&R);
    }
    return NULL;
}

int main(void) {
    setbuf(stdout, NULL);
    int fail = 0;

    rcu_init(&R);
    if (rcu_publish(&R) != 0) { printf("rcu: 空读发布失败\n"); fail++; }
    if (atomic_load(&R.gen) != 1) { printf("rcu: 空读发布后版本未推进\n"); fail++; }

    rcu_read_lock(&R);
    int old = rcu_publish(&R);
    rcu_read_unlock(&R);
    printf("rcu: 单读者在临界区时发布 -> %d（期望 1，且立即返回，不自旋）%s\n",
           old, old == 1 ? " OK" : " FAIL");
    if (old != 1) fail++;

    pthread_t t;
    atomic_store(&stop, 0);
    pthread_create(&t, NULL, busy_reader, NULL);
    int refused = 0;
    for (int i = 0; i < 1000; i++) {
        if (rcu_publish(&R) < 0) refused++;
    }
    atomic_store(&stop, 1);
    pthread_join(t, NULL);
    printf("rcu: 读者持续进出时 1000 次发布，被拒绝 %d 次（期望 0）%s\n",
           refused, refused == 0 ? " OK" : " FAIL");
    if (refused) fail++;

    printf("%s\n", fail ? "RESULT: FAIL" : "RESULT: PASS");
    return fail;
}
