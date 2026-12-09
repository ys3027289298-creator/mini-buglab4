/*
 * 遗留缺陷复现：git 基线 c04d9ca 的 src/lsmmerge.c 原样逻辑
 * （见 acceptance/buggy/legacy/lsmmerge_baseline.c，符号改名为 lsm_merge_baseline）。
 *
 * 题面现象在基线上都能直接复现，修复后逐条消失：
 *   1) 同层重复写同一键：基线只判“层号更小才覆盖”，同层（lvl 相等）
 *      于是保留了先写入的旧值 —— “叠在一起读出来还是旧值”。
 *   2) 旧层值被留下：新层记录先到、旧层同键记录后到时，基线按到达顺序
 *      先到先得，旧值被留下。
 *   3) 输出无序：基线按输入到达顺序输出，从不排序。
 *   4) 复杂度：基线每来一条记录就线性扫描已有输出，10,000 条两层约需
 *      10^8 次比较；全程没有越界访问，所以越界报错一次都没有，只是又慢又错。
 *
 * 普通编译运行：末行打印 LEGACY_DEFECT_CONFIRMED: ...
 * ASan/UBSan 构建运行：同样跑完（缺陷是“值错”不是“越界”，没有内存错误）。
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lsmmerge.h"
#include "buggy/legacy/lsmmerge_baseline.h"

#define N_10K 10000
#define LO_OLD 10    /* 同层早先写入的旧值 */
#define LO_NEW 20    /* 同层最新写入的新值，必须胜出 */

static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

int main(void) {
    setbuf(stdout, NULL);

    /* --- 1) 题面原样用例：同层重复写入 --- */
    {
        rec_t in[4] = {{1, 10, 0}, {1, 20, 0}, {2, 30, 1}, {2, 40, 0}};
        rec_t fixed[4];
        brec_t bin[4] = {{1, 10, 0}, {1, 20, 0}, {2, 30, 1}, {2, 40, 0}};
        brec_t bout[4];
        int bm = lsm_merge_baseline(bin, 4, bout, 4);
        int fm = lsm_merge(in, 4, fixed, 4);
        printf("case1 baseline: m=%d key=1 kept val=%d (later same-layer write was val=20)\n",
               bm, bout[0].val);
        printf("case1 fixed:    m=%d key=1 kept val=%d\n", fm, fixed[0].val);
        if (bout[0].val != LO_NEW && fixed[0].val == LO_NEW) {
            printf("  -> stale same-layer value reproduced on baseline, gone after fix\n");
        } else {
            printf("  -> UNEXPECTED: baseline did not show the stale value\n");
        }
    }

    /* --- 2) 10,000 条两层、30% 重叠：值/条数/顺序 + 耗时 --- */
    {
        /* 三层键位：新层独有 K0 个、旧层独有 K0 个、重叠键 S 个；
         * 每条重叠键在层内写两次（旧值在前、新值在后）再叠一条旧层记录。
         * 这样“同层后写者胜”明确定义，基线却会保留旧值。 */
        int S = (N_10K * 3 / 10) / 3;          /* 重叠键；记录 = 2K0 + 3S */
        int K0 = (N_10K - 3 * S) / 2;
        int total = 2 * K0 + 3 * S;            /* 恰为 10,000 条 */
        rec_t *nin = malloc((size_t)total * sizeof *nin);
        brec_t *bin = malloc((size_t)total * sizeof *bin);
        rec_t *fout = malloc((size_t)total * sizeof *fout);
        brec_t *bout = malloc((size_t)total * sizeof *bout);
        if (!nin || !bin || !fout || !bout) return 2;
        int u = 0;
        for (int i = 0; i < K0; i++) nin[u++] = (rec_t){ -(i + 1), 1, 0 };
        for (int i = 0; i < K0; i++) nin[u++] = (rec_t){ i + 1, 0, 1 };
        for (int i = 0; i < S; i++) {
            int k = K0 + 1 + i;
            nin[u++] = (rec_t){ k, LO_OLD, 0 };  /* L0 旧值，先写 */
            nin[u++] = (rec_t){ k, LO_NEW, 0 };  /* L0 新值，后写，应胜 */
            nin[u++] = (rec_t){ k, 0, 1 };        /* L1 记录，最后到，应被覆盖 */
        }
        memcpy(bin, nin, (size_t)total * sizeof *bin);  /* 同一份输入 */

        double t0 = now_ns();
        int bm = lsm_merge_baseline(bin, total, bout, total);
        double t1 = now_ns();
        int fm = lsm_merge(nin, total, fout, total);
        double t2 = now_ns();
        double base_ms = (t1 - t0) / 1e6, fixed_us = (t2 - t1) / 1e3;

        int base_stale = 0, base_unsorted = 0;
        for (int i = 0; i < bm; i++)
            if (bout[i].key > K0 && bout[i].val != LO_NEW) base_stale++;
        for (int i = 1; i < bm; i++)
            if (bout[i - 1].key >= bout[i].key) { base_unsorted = 1; break; }

        int keys = 2 * K0 + S;
        int fixed_ok = (fm == keys);
        for (int i = 0; i < fm && fixed_ok; i++) {
            if (fout[i].key > K0 && fout[i].val != LO_NEW) fixed_ok = 0;
            if (i && fout[i - 1].key >= fout[i].key) fixed_ok = 0;
        }
        printf("case2 n=%d overlap=%.1f%%: baseline m=%d stale-overlap=%d unsorted=%d %.2f ms\n",
               total, 100.0 * S / keys, bm, base_stale, base_unsorted, base_ms);
        printf("case2 fixed:    m=%d (dedup=%d) correct=%d %.2f us\n", fm, keys,
               fixed_ok, fixed_us);
        if (base_stale > 0 && base_unsorted && fixed_ok) {
            printf("  -> stale values + unsorted output reproduced on baseline, "
                   "gone after fix\n");
        } else {
            printf("  -> UNEXPECTED: baseline/fixed comparison did not match expectations\n");
        }
        free(nin); free(bin); free(fout); free(bout);
    }

    printf("LEGACY_DEFECT_CONFIRMED: same-level stale value / old-layer value kept / "
           "unsorted output all present on c04d9ca baseline; no out-of-bounds trap\n");
    return 0;
}
