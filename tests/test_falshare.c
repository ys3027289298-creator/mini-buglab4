#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include "falshare.h"
static cnt_t g;
static void *worker(void *arg) {
    int which = (int)(long)arg;
    for (int i = 0; i < 2000000; i++) cnt_inc(&g, which);
    return NULL;
}
int main(void) {
    setbuf(stdout, NULL);
    cnt_init(&g);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pthread_t th[4];
    for (long i = 0; i < 4; i++) pthread_create(&th[i], NULL, worker, (void *)i);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    printf("falshare: 4x2M inc in %.1f ms a=%ld b=%ld c=%ld d=%ld\n",
           ms, g.a, g.b, g.c, g.d);
    return 0;
}
