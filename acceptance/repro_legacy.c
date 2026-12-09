/*
 * 基线 slab（c04d9ca 原样，见 acceptance/buggy/legacy/slab.c）缺陷复现：
 * 满判断 `used > cap` 应为 `used + obj > cap`。
 *
 * 普通构建：后备缓冲多留 64B canary，确定性观察到第 5 次分配返回
 * mem+cap（区域末尾之外）并把 16B 标记写进 canary。
 * ASan/UBSan 构建：后备缓冲精确 64B，越界 memset 应被
 * AddressSanitizer 立即捕获（heap-buffer-overflow）。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "slab.h"

int main(void) {
    setbuf(stdout, NULL);
    const size_t cap = 64, obj = 16;
#ifdef __SANITIZE_ADDRESS__
    size_t alloc_bytes = cap;          /* 精确大小：越界即入 ASan 红区 */
#else
    size_t alloc_bytes = cap + 64;      /* 普通运行留 canary 防堆破坏 */
#endif
    unsigned char *region = malloc(alloc_bytes);
    if (!region) { perror("malloc"); return 2; }
    memset(region, 0xCC, alloc_bytes);

    slab_t s;
    slab_init(&s, region, cap, obj);

    int got = 0;
    int observed_oob = 0;
    for (;;) {
        void *p = slab_get(&s);
        if (!p) break;
        long off = (long)((unsigned char *)p - region);
        if (off >= (long)cap) {
            observed_oob = 1;
            printf("LEGACY_DEFECT_CONFIRMED: get#%d returned p=%p = region+%ld "
                   "(cap=%zu, one object starts past the pool end); slab_used=%zu\n",
                   got + 1, p, off, cap, slab_used(&s));
            fflush(stdout);
        }
        memset(p, 0xAB, obj); /* 与仓库原测试相同的写模式 */
        got++;
        if (got > 10) break;
    }

    int canary_clobbered = 0;
#ifndef __SANITIZE_ADDRESS__
    canary_clobbered = (memchr(region + cap, 0xAB, 16) != NULL);
    printf("legacy repro: got=%d slab_used=%zu canary[64..80) clobbered=%d\n",
           got, slab_used(&s), canary_clobbered);
#else
    (void)canary_clobbered;
#endif

    if (observed_oob) {
        printf("LEGACY_DEFECT_CONFIRMED\n");
        return 0;
    }
    printf("LEGACY_DEFECT_NOT_OBSERVED\n");
    return 1;
}
