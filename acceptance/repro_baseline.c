/*
 * 基线缺陷复现：直接编译 c04d9ca 原始的 tpool 桩
 * （acceptance/buggy/legacy/），按题面事故场景 W=4 连续接 20 单。
 * 预期观察到“接单成功数=20、busy=20”，即 4 个线程被估成 20 路并行（5 倍）。
 * 复现成功时退出码为 0；基线行为异常时退出码为 1。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include "buggy/legacy/tpool.h"

int main(void) {
    setbuf(stdout, NULL);
    tp_t t;
    tp_init(&t, 4);

    int accepted = 0;
    for (int i = 0; i < 20; i++) accepted += tp_submit(&t);

    printf("legacy c04d9ca tpool: W=4 submit=20 -> return_accepted=%d busy=%d\n",
           accepted, t.busy);

    if (accepted == 20 && t.busy == 20 && t.workers == 4) {
        printf("BASELINE BUG REPRODUCED: 20 orders accepted against 4 threads "
               "(reported parallelism 5x actual)\n");
        return 0;
    }
    printf("BASELINE REPRO FAILED: expected accepted=20 busy=20\n");
    return 1;
}
