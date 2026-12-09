#include <stdio.h>
#include <time.h>
#include "numaaff.h"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void) {
    setbuf(stdout, NULL);

    /* 1. 每个节点数档位都能选，且结果落在 [0, nodes) */
    for (int nodes = 1; nodes <= 1024; nodes++) {
        for (int i = 0; i < 8; i++) {
            int n = numa_node(i, nodes);
            CHECK(n >= 0 && n < nodes, "nodes=%d id=%d -> %d 越界", nodes, i, n);
            CHECK(numa_ok(i, nodes), "nodes=%d id=%d 未通过 numa_ok", nodes, i);
        }
    }

    /* 2. 单节点时全部落到 0 号节点，且不崩 */
    for (int id = -1000; id <= 1000; id++)
        CHECK(numa_node(id, 1) == 0, "nodes=1 id=%d -> %d", id, numa_node(id, 1));

    /* 3. 改动节点数后立即生效（无缓存、无编译期常量） */
    {
        int nodes = 2, id = 123;
        int a = numa_node(id, nodes);
        nodes = 1024;               /* 同一个配置变量，改完立刻再选 */
        int b = numa_node(id, 1024);
        CHECK(a >= 0 && a < 2, "nodes=2 id=%d -> %d", id, a);
        CHECK(b >= 0 && b < 1024, "nodes=1024 id=%d -> %d", id, b);
        CHECK(a != b, "改节点数后选择未变化：仍在 %d", a);
    }

    /* 4. 连续一千万次不越界 */
    {
        int minv = 1 << 30, maxv = -1;
        for (int i = 0; i < 10000000; i++) {
            int nodes = 1 + (i % 1024);
            int n = numa_node(i * 2654435761u, nodes);
            if (n < minv) minv = n;
            if (n > maxv) maxv = n;
            if (n < 0 || n >= nodes) {
                CHECK(0, "第 %d 次选择越界：nodes=%d -> %d", i, nodes, n);
                break;
            }
        }
        printf("numaaff: 10M 次选择范围 [%d, %d]\n", minv, maxv);
    }

    /* 5. 分布偏差不超过两成（用伪随机 id，顺序 id 取模必然均匀） */
    {
        const int nodes = 16, iters = 160000;
        unsigned x = 2463534242u;
        long cnt[16] = {0};
        for (int i = 0; i < iters; i++) {
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            cnt[numa_node((int)x, nodes)]++;
        }
        double expect = (double)iters / nodes;
        int bad = 0;
        for (int k = 0; k < nodes; k++) {
            double dev = (cnt[k] - expect) / expect;
            if (dev < 0) dev = -dev;
            if (dev > 0.2) bad++;
        }
        CHECK(bad == 0, "节点数 %d 时分布偏差超过 20%%（%d 个节点超标）", nodes, bad);
        printf("numaaff: nodes=%d 每节点 %ld 次（期望 %.0f）\n", nodes, cnt[0], expect);
    }

    /* 6. 选一次不超过 15 纳秒（取 1000 万次平均） */
    {
        const int iters = 10000000;
        struct timespec t0, t1;
        int sink = 0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int i = 0; i < iters; i++) sink += numa_node(i, 7);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ns = ((double)(t1.tv_sec - t0.tv_sec) * 1e9
                     + (double)(t1.tv_nsec - t0.tv_nsec)) / iters;
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
        /* 插桩构建的耗时不可比，只打印不作为失败判据 */
        printf("numaaff: 单次选择平均 %.2f ns（插桩构建，仅供参考）\n", ns);
#else
        CHECK(ns <= 15.0, "单次选择 %.2f ns 超过 15 ns", ns);
        printf("numaaff: 单次选择平均 %.2f ns（sink=%d）\n", ns, sink);
#endif
    }

    printf("numaaff: %s\n", fails ? "有不通过的检查" : "全部检查通过");
    return fails ? 1 : 0;
}
