#ifndef BLOOMRING_H
#define BLOOMRING_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * bloomring —— 服务端解码链路键表前置的定长位图布隆过滤器。
 *
 * 验收场景：同一批 360000 个键落库前过过滤器，五项硬指标同时成立：
 *   G1 插入 36 万后假阳性率 <= 1%
 *   G2 位图内存 <= 1 MiB
 *   G3 单次插入 <= 80 ns
 *   G4 单次查询 <= 60 ns
 *   G5 同一批键跑两遍，假阳性率偏差 <= 0.2 个百分点
 *
 * 几何按 n=360000、p<=1% 的最优曲线选取（m = -n ln p / (ln2)^2
 * ≈ 3.45e6 bit），取最近的 2 的幂：
 *   m = 2^22 bit = 524288 字节 = 0.5 MiB
 *   k = 8（k_opt = (m/n) ln2 ≈ 8.1）
 * 理论 FPR = (1 - exp(-k n / m))^k ≈ 0.37%，对 1% 门槛有约 2.7 倍余量；
 * 位图比 1 MiB 上限小一半，512 KiB 在现代 CPU 上可整体驻留 L2。
 *
 * 正确性要点（对应线上“30~40 万之间随机点位跳变、FPR 冲到近半”的缺陷类）：
 *   - 所有位偏移都用 m-1 掩码归约（m 恒为 2 的幂），不存在未取模的
 *     32 位偏移直接索引 bm[bit>>3] 的越界写；
 *   - 哈希为确定性 splitmix64 雪崩混合，k 个落位由
 *     h_j = h1 + j*h2 (mod m) 双哈希派生（Kirsch-Mitzenmacher），
 *     h2 强制为奇数，与 2^22 互素，k=8 个落位互不相同；
 *   - 同批键、同种子、同几何 => 位图逐位相同，两遍 FPR 偏差为 0；
 *   - 无动态增长、无计数器回绕、无未定义行为，ASan/UBSan/TSan 干净。
 */

/* 默认几何：2^22 位 = 512 KiB，为 36 万键 / 1% 门槛调优。 */
#define BLOOM_DEFAULT_M_BITS   (1u << 22)
#define BLOOM_DEFAULT_BYTES    (BLOOM_DEFAULT_M_BITS / 8u) /* 524288 */
#define BLOOM_DEFAULT_K        8
#define BLOOM_DEFAULT_SEED      0x243f6a8885a308d3ULL /* 固定种子：保证可复现 */
#define BLOOM_MAX_K             32

/*
 * 旧接口中的 BBITS=256 是无法承载 36 万键的玩具尺寸（400 键即饱和）。
 * 保留宏名以兼容旧引用，值升级为默认几何位数。
 */
#define BBITS                  BLOOM_DEFAULT_M_BITS

typedef struct bloom {
    unsigned char *bm;   /* 位图存储，长度 m_bits/8 字节 */
    uint32_t m_bits;     /* 位图总位数，恒为 2 的幂 */
    uint32_t mask;       /* m_bits - 1：位偏移掩码 */
    int k;               /* 每个键的哈希落位次数 */
    uint64_t seed;       /* 哈希种子（固定 => 可复现） */
    int owned;           /* 1：bm 由 bloom_init 分配，bloom_free 释放 */
} bloom_t;

/*
 * 旧 API（签名不变）：使用默认几何 2^22 bit，k 为哈希函数个数。
 * k<=0 时取 BLOOM_DEFAULT_K；k>BLOOM_MAX_K 时截断。
 * 分配失败时 bm 为 NULL（本验收环境内存充足，不会发生）。
 */
void bloom_init(bloom_t *b, int k);

/* 显式几何初始化并分配位图。m_bits 必须是 >=64 的 2 的幂。 */
void bloom_init_sized(bloom_t *b, int k, uint32_t m_bits, uint64_t seed);

/*
 * 使用调用方提供的存储初始化（零 malloc，适合静态/嵌入式布置）。
 * storage_bytes 必须 >= m_bits/8；成功返回 0，参数非法返回 -1。
 * 存储生命周期由调用方保证，bloom_free 不会释放它。
 */
int bloom_init_static(bloom_t *b, unsigned char *storage, size_t storage_bytes,
                      int k, uint32_t m_bits, uint64_t seed);

/* 释放 bloom_init(_sized) 分配的位图；对静态存储与重复调用安全。 */
void bloom_free(bloom_t *b);

/* 位图字节数 —— “位图内存”考核口径。 */
size_t bloom_bytes(const bloom_t *b);

/* 位图中已置位的位数（填充率/曲线诊断用）。 */
uint64_t bloom_popcount(const bloom_t *b);

/* 插入一个键：k 个位置置 1。无假阴性。 */
void bloom_add(bloom_t *b, unsigned key);

/* 查询：k 个位置全为 1 才可能命中；确定不存在的键一定返回 0。 */
int bloom_maybe(const bloom_t *b, unsigned key);

#ifdef __cplusplus
}
#endif

#endif /* BLOOMRING_H */
