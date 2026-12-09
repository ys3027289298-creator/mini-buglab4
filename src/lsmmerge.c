#include "lsmmerge.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* 小规模直接插入排序，省掉堆分配。 */
#define SMALL 256

static void insort(rec_t *a, int n) {
    for (int i = 1; i < n; i++) {
        rec_t x = a[i];
        int j = i;
        while (j > 0 && a[j - 1].key > x.key) {
            a[j] = a[j - 1];
            j--;
        }
        a[j] = x;
    }
}

/* 键最小位数：异或符号位后按无符号序看，覆盖到最高有效位即可。 */
static int bits_for(uint32_t span) {
    int bits = 0;
    while (span) {
        bits++;
        span >>= 1;
    }
    return bits;
}

/* 把 in 的 n 条按键升序排进新缓冲区并返回，调用者负责 free。
   按 LSD 基数排序：趟数与桶宽按 (max-min) 实际占用的位数自适应，
   窄区间一趟过，全 int 区间最多三趟。排序稳定，同键保持原有先后；
   全程只写自己的工作缓冲，不改动 in。 */
static rec_t *sort_big(const rec_t *in, int n) {
    uint32_t umin = UINT32_MAX, umax = 0;
    for (int i = 0; i < n; i++) {
        uint32_t u = (uint32_t)in[i].key ^ 0x80000000u;
        if (u < umin) umin = u;
        if (u > umax) umax = u;
    }
    uint32_t span = umax - umin;         /* 键区间宽度，与符号无关 */
    int bits = bits_for(span);
    if (bits == 0) {                     /* 键全相同：顺序原样即已有序 */
        rec_t *only = malloc((size_t)n * sizeof *only);
        if (!only) return NULL;
        memcpy(only, in, (size_t)n * sizeof *only);
        return only;
    }

    int passes = bits <= 16 ? 1 : bits <= 24 ? 2 : 3;
    int width = (bits + passes - 1) / passes;   /* 每趟覆盖的位数，≤ 16 */
    unsigned nrad = 1u << width;
    unsigned mask = nrad - 1;

    rec_t *buf = malloc((size_t)n * sizeof *buf);
    rec_t *tmp = passes > 1 ? malloc((size_t)n * sizeof *tmp) : NULL;
    size_t *cnt = malloc((size_t)nrad * sizeof *cnt);
    if (!cnt || !buf || (passes > 1 && !tmp)) {
        free(buf); free(tmp); free(cnt);
        return NULL;
    }

    const rec_t *src = in;
    rec_t *dst = buf;
    for (int pass = 0; pass < passes; pass++) {
        int shift = pass * width;
        memset(cnt, 0, (size_t)nrad * sizeof *cnt);
        for (int i = 0; i < n; i++)
            cnt[((((uint32_t)src[i].key ^ 0x80000000u) - umin) >> shift) & mask]++;
        size_t sum = 0;
        for (unsigned d = 0; d < nrad; d++) {
            size_t c = cnt[d];
            cnt[d] = sum;
            sum += c;
        }
        for (int i = 0; i < n; i++)
            dst[cnt[((((uint32_t)src[i].key ^ 0x80000000u) - umin) >> shift) & mask]++] = src[i];
        src = dst;
        dst = (dst == buf) ? tmp : buf;  /* buf/tmp 交替，永不写回 in */
    }
    rec_t *res = (rec_t *)src;
    free(res == buf ? tmp : buf);
    free(cnt);
    return res;
}

int lsm_merge(rec_t *recs, int n, rec_t *out, int cap) {
    if (n < 0 || cap < 0) return -1;
    if (n == 0) return 0;
    if (!recs || !out) return -1;

    rec_t small[SMALL];
    const rec_t *src;
    rec_t *heap = NULL;
    if (n <= SMALL) {
        memcpy(small, recs, (size_t)n * sizeof *small);
        insort(small, n);
        src = small;
    } else {
        heap = sort_big(recs, n);
        if (!heap) return -1;
        src = heap;
    }

    int m = 0;
    for (int i = 0; i < n; ) {
        int j = i + 1;
        while (j < n && src[j].key == src[i].key) j++;
        /* 同键取新层（层号小）；同层则取后写入的那条。 */
        rec_t w = src[i];
        for (int k = i + 1; k < j; k++) {
            if (src[k].lvl <= w.lvl) w = src[k];
        }
        if (m < cap) out[m] = w;
        if (++m == cap) {                /* out 已写满：键已升序，剩余键只会更大 */
            i = j;
            break;
        }
        i = j;
    }

    free(heap);
    return m < cap ? m : cap;
}
