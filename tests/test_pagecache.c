#include <assert.h>
#include <stdio.h>
#include <limits.h>
#include "pagecache.h"

int main(void) {
    setbuf(stdout, NULL);

    pc_t *c = pc_init(PC);
    assert(c);

    /* 范围内：首次未命中，第二次命中，同页号两次内容一致。 */
    for (int i = 0; i < PC; i++) {
        int a = pc_get(c, i);
        int b = pc_get(c, i);
        assert(a == i * 10 && a == b);
    }
    /* 越界页号必须失败，且不改动聚合计数之外的任何页内状态。 */
    int oob[4] = {PC, PC + 1, INT_MAX, INT_MIN};
    for (unsigned i = 0; i < sizeof(oob) / sizeof(oob[0]); i++)
        assert(pc_get(c, oob[i]) == PC_FAIL);

    /* 每页命中次数可查，越界页号查询同样拒绝。 */
    for (int i = 0; i < PC; i++) assert(pc_hits_of(c, i) == 1);
    assert(pc_hits_of(c, PC) == -1);

    printf("pagecache: pages=%zu hits=%ld miss=%ld\n",
           pc_pages(c), pc_hits_total(c), pc_miss_total(c));
    pc_free(c);
    pc_free(NULL); /* 空操作不得崩溃 */
    assert(pc_init(0) == NULL);
    return 0;
}
