/*
 * 基线（git c04d9ca 的 src/bitmap2.c）缺陷复现 —— 负对照。
 *
 * 只用旧接口 bmap_init/bmap_alloc/bmap_free，编译时用
 *   -Iacceptance/buggy/legacy  acceptance/buggy/legacy/bitmap2.c
 * 即原样基线实现。
 *
 * 线上症状：同一个位被分配出去两次，两次拿到的是同一个下标；
 * 中间那一位从头到尾空着。单独分配不释放时下标从零往上走、不会重复；
 * 释放之后再分配就开始重复，一百次里三十次拿到重复的下标。
 *
 * 本复现构造“分配一个 -> 释放 -> 再连续分配 100 次”的序列，
 * 统计重复下标数。正确实现应为 0；基线应为约 99 次重复（每次都回到 0）。
 */
#include <stdio.h>

#include "bitmap2.h"

int main(void) {
    bmap_t b;
    bmap_init(&b);

    /* 1) 单独分配（不释放）：下标逐次递增、不重复 */
    int prev = -1, ascending = 1, dup_no_free = 0;
    int seen[64];
    for (int i = 0; i < 64; ++i) seen[i] = 0;
    for (int i = 0; i < 64; ++i) {
        int x = bmap_alloc(&b);
        if (x < 0) break;
        if (x <= prev) ascending = 0;
        if (seen[x]) dup_no_free++;
        seen[x] = 1;
        prev = x;
    }
    printf("baseline: alloc-only  idx ascending=%d dup=%d\n",
           ascending, dup_no_free);

    /* 2) 复位，分配一个再释放，然后连续 100 次分配（不释放）：
     *    基线每次都返回同一个下标 0 —— 一百次里 99 次是重复。 */
    bmap_init(&b);
    int first = bmap_alloc(&b);
    bmap_free(&b, first);

    int idxs[100];
    int dup = 0;
    for (int i = 0; i < 100; ++i) {
        idxs[i] = bmap_alloc(&b);
        for (int j = 0; j < i; ++j)
            if (idxs[i] == idxs[j]) { dup++; break; }
    }
    printf("baseline: alloc-after-free 100 次, duplicate=%d, first=%d last=%d\n",
           dup, idxs[0], idxs[99]);

    /* 3) 位图实际占用：设置过的位只有 1 个，而“已分配”的调用方有 100 个
     *    —— 从已用比例看占用比实际少。 */
    int set_bits = 0;
    for (int i = 0; i < 64; ++i)
        if (b.w & (1ull << i)) set_bits++;
    printf("baseline: 100 个存活分配 但位图置一位数=%d (应相等)\n", set_bits);

    return (dup > 0) ? 1 : 0;
}
