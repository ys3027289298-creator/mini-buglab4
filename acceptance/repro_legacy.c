/*
 * 基线负对照：从 c04d9ca 原样提取的 lockfree 实现（不做任何修改）。
 * 普通运行打印确定性证据：压 20 次、top=20、容量 8，越界位置的值
 * 覆盖了真实元素；ASan 运行在 lf_push 的 s->v[t] 处报越界写。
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
    /* 继续取出会读到被越界写覆盖的相邻内存：由 ASan 在此前就中止，
     * 普通运行到此为止，只保留确定性证据，避免触发栈保护。 */
    return 0;
}
