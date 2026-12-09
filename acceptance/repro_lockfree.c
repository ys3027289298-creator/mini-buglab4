/*
 * 题面复现驱动：压 20 次后看 top 与容量，再逐个取出逐值核对。
 * 同一驱动分别链接修复前（acceptance/buggy/legacy）与修复后实现：
 * 修复前应打印 top=20、容量 8、取回元素错位；修复后只有 8 次压成功且
 * 取回值与压入值严格一致。退出码 = 取回错值个数（0 表示正确）。
 */
#include <stdio.h>
#include "lockfree.h"

int main(void) {
    setbuf(stdout, NULL);
    lf_t s;
    lf_init(&s);

    int accepted[64];
    int n = 0, ok = 0;
    for (int i = 0; i < 20; i++) {
        if (lf_push(&s, i)) {
            ok++;
            accepted[n++] = i;
        }
    }
    printf("repro: of 20 pushes accepted=%d top=%d (capacity %d)\n",
           ok, lf_depth(&s), lf_capacity(&s));

    int got = 0, wrong = 0;
    while (n > 0) {
        int out;
        if (!lf_pop(&s, &out)) break;
        got++;
        int expect = accepted[--n];
        if (out != expect) {
            wrong++;
            printf("repro: pop #%d got %d, expected %d\n", got, out, expect);
        }
    }
    printf("repro: popped=%d wrong=%d\n", got, wrong);
    return wrong;
}
