/*
 * 缺陷类复现：位偏移没有对位图长度取模/掩码时，
 * `b->bm[bit >> 3]` 是越界写 —— 正是 bloomring.c 基线注释所指的隐患，
 * 也是线上“FPR 在 30~40 万之间随机点位跳到近一半、重跑点位变化”
 * 这类非确定性现象的典型根因（越界写破坏相邻内存，阈值随堆布局/ASLR 漂移）。
 *
 * 本程序刻意保留缺陷索引（无 % BBITS / 无 mask）。
 * 用 ASan+UBSan 构建运行时，应在极少数几次插入内被
 * AddressSanitizer 判定为 stack-buffer-overflow 并以非零退出中止：
 *
 *   gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
 *       acceptance/repro_oob.c -o build/bench/repro_oob_asan
 *   ./build/bench/repro_oob_asan   # 预期退出码非 0，stderr 含 buffer-overflow
 *
 * 正常（无 sanitizer）构建仅用于展示“代码本身可编译、缺陷静默存在”。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#define LEGACY_BBITS 256
typedef struct {
    unsigned char bm[LEGACY_BBITS / 8]; /* 32 字节位图 */
    int k;
} legacy_bloom_t;

/* 与基线 bloomring.c 相同的哈希表达式，但去掉了 `% BBITS` 归约。 */
static void legacy_add_unbounded(legacy_bloom_t *b, unsigned key) {
    for (int i = 0; i < b->k; ++i) {
        unsigned bit = key * 2654435761u + (unsigned)i * 97u; /* BUG: 无界 */
        b->bm[bit >> 3] |= (unsigned char)(1u << (bit & 7u));
    }
}

int main(void) {
    legacy_bloom_t b;
    memset(&b, 0, sizeof b);
    b.k = 8;
    /* 前几个键的第 4 个落位即可能使 bit>>3 >= 32，踩到结构红区/相邻栈。 */
    for (unsigned i = 0; i < 64; ++i) legacy_add_unbounded(&b, i);
    printf("repro_oob: completed without sanitizer trap "
           "(defect stayed silent in this build)\n");
    return 0;
}
