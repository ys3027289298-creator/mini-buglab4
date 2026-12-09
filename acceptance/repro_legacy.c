/*
 * 旧实现的独立复现副本：保留修复前的内存布局与越界写法，
 * 普通构建下演示相邻变量被改写，ASan 构建下在取页行直接报越界读。
 * 不与修复后的 src/pagecache.c 链接，避免符号冲突。
 */
#include <stdio.h>

#define LEGACY_PC 16
typedef struct {
    int page[LEGACY_PC];
    int valid[LEGACY_PC];
    int hits;
    int miss;
} legacy_t;

static void legacy_init(legacy_t *c) {
    for (int i = 0; i < LEGACY_PC; i++) { c->page[i] = 0; c->valid[i] = 0; }
    c->hits = c->miss = 0;
}

static int legacy_get(legacy_t *c, int id) {
    /* 旧缺陷：id 未做边界检查直接当下标 */
    if (c->valid[id]) { c->hits++; return c->page[id]; }
    c->miss++;
    c->page[id] = id * 10;   /* id >= 16 时写出页数组，落到 valid/hits/miss */
    c->valid[id] = 1;
    return c->page[id];
}

int main(void) {
    setbuf(stdout, NULL);
    legacy_t c;
    legacy_init(&c);
    for (int i = 0; i < LEGACY_PC; i++) legacy_get(&c, i);
    printf("after 16 in-range gets: hits=%d miss=%d\n", c.hits, c.miss);
    printf("valid[0..3]=%d %d %d %d\n", c.valid[0], c.valid[1],
           c.valid[2], c.valid[3]);

    int v17 = legacy_get(&c, 17);
    printf("get(17) -> %d; now valid[1]=%d hits=%d miss=%d\n",
           v17, c.valid[1], c.hits, c.miss);
    int v17b = legacy_get(&c, 17);
    printf("get(17) again -> %d (same page id reads differently)\n", v17b);

    legacy_get(&c, 18);
    legacy_get(&c, 19);
    printf("after get(18),get(19): hits=%d miss=%d\n", c.hits, c.miss);
    printf("hits field=%d miss field=%d (adjacent variables rewritten)\n",
           c.hits, c.miss);
    return 0;
}
