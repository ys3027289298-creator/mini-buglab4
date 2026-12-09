/*
 * 基线负对照：从 c04d9ca 原样提取的 lockfree 实现（不做任何修改）。
 * 普通运行打印确定性证据；ASan 运行在 lf_push 的 s->v[t] 处报越界写。
 */
#include <stdio.h>
#include "lockfree.h"

int main(void) {
    setbuf(stdout, NULL);
    lf_t s;
    lf_init(&s);
    for (int i = 0; i < 20; i++) {
        lf_push(&s, i);
        if (i >= LF) printf("LEGACY: push #%d wrote v[%d] (capacity %d)\n", i + 1, i, LF);
    }
    printf("LEGACY_DEFECT_CONFIRMED: top=%d capacity=%d\n", s.top, LF);

    int wrong = 0;
    for (int i = 0; i < 12; i++) {
        int out = -1;
        if (!lf_pop(&s, &out)) { printf("LEGACY: pop #%d failed\n", i + 1); break; }
        if (i < LF && out != LF - 1 - i) {
            wrong++;
            printf("LEGACY: pop #%d got %d, expected %d (overwritten by push #%d)\n",
                   i + 1, out, LF - 1 - i, out + 1);
        }
    }
    printf("LEGACY: %d of the first %d pops returned an element that was never there\n",
           wrong, LF);
    return 0;
}
