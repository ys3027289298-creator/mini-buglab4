#include "bloomring.h"

#include <stdlib.h>
#include <string.h>

/*
 * 确定性 64 位雪崩混合（splitmix64 终段）。
 * 对顺序整数键也有完整雪崩，避免旧实现 key*常数 只混合低若干位、
 * 且 k 个落位仅相差 97 的相关性问题。
 */
static inline uint64_t bloom_mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/*
 * 双哈希派生（Kirsch-Mitzenmacher）：
 *   h1 = mix(key ^ seed)
 *   h2 = mix(key ^ seed ^ SALT) | 1   （强制奇数 => gcd(h2, 2^q)=1）
 * 第 j 个落位：(h1 + j*h2) & (m_bits-1)。
 * m 为 2 的幂，掩码即对 m 取模；结果严格落在 [0, m_bits)，
 * 因而 byte = bit>>3 严格落在 [0, m_bits/8)，不可能越界。
 */
static inline void bloom_hashes(unsigned key, uint64_t seed,
                                uint64_t *h1, uint64_t *h2) {
    uint64_t x = (uint64_t)key ^ seed;
    *h1 = bloom_mix64(x);
    *h2 = bloom_mix64(x ^ 0x9e3779b97f4a7c15ULL) | 1ULL;
}

static int bloom_valid_m_bits(uint32_t m_bits) {
    return m_bits >= 64u && (m_bits & (m_bits - 1u)) == 0u;
}

static int bloom_clamp_k(int k) {
    if (k <= 0) return BLOOM_DEFAULT_K;
    if (k > BLOOM_MAX_K) return BLOOM_MAX_K;
    return k;
}

void bloom_init_sized(bloom_t *b, int k, uint32_t m_bits, uint64_t seed) {
    if (b == NULL) return;
    memset(b, 0, sizeof(*b));
    if (!bloom_valid_m_bits(m_bits)) m_bits = BLOOM_DEFAULT_M_BITS;

    size_t bytes = (size_t)(m_bits >> 3);
    unsigned char *bm = (unsigned char *)calloc(1, bytes);
    if (bm == NULL) {
        /* 分配失败：保持 bm=NULL，m_bits=0；调用方不应继续使用。 */
        b->k = bloom_clamp_k(k);
        b->seed = seed;
        return;
    }
    b->bm = bm;
    b->m_bits = m_bits;
    b->mask = m_bits - 1u;
    b->k = bloom_clamp_k(k);
    b->seed = seed;
    b->owned = 1;
}

int bloom_init_static(bloom_t *b, unsigned char *storage, size_t storage_bytes,
                      int k, uint32_t m_bits, uint64_t seed) {
    if (b == NULL || storage == NULL || !bloom_valid_m_bits(m_bits)) return -1;
    size_t bytes = (size_t)(m_bits >> 3);
    if (storage_bytes < bytes) return -1;

    memset(storage, 0, bytes);
    memset(b, 0, sizeof(*b));
    b->bm = storage;
    b->m_bits = m_bits;
    b->mask = m_bits - 1u;
    b->k = bloom_clamp_k(k);
    b->seed = seed;
    b->owned = 0;
    return 0;
}

void bloom_init(bloom_t *b, int k) {
    bloom_init_sized(b, k, BLOOM_DEFAULT_M_BITS, BLOOM_DEFAULT_SEED);
}

void bloom_free(bloom_t *b) {
    if (b == NULL) return;
    if (b->owned && b->bm != NULL) free(b->bm);
    b->bm = NULL;
    b->m_bits = 0;
    b->mask = 0;
    b->k = 0;
    b->owned = 0;
}

size_t bloom_bytes(const bloom_t *b) {
    if (b == NULL || b->m_bits == 0) return 0;
    return (size_t)(b->m_bits >> 3);
}

uint64_t bloom_popcount(const bloom_t *b) {
    if (b == NULL || b->bm == NULL || b->m_bits == 0) return 0;
    size_t bytes = (size_t)(b->m_bits >> 3);
    uint64_t set = 0;
    for (size_t i = 0; i < bytes; ++i)
        set += (uint64_t)__builtin_popcount((unsigned)b->bm[i]);
    return set;
}

void bloom_add(bloom_t *b, unsigned key) {
    uint64_t h1, h2;
    bloom_hashes(key, b->seed, &h1, &h2);

    const uint32_t mask = b->mask;
    unsigned char *bm = b->bm;
    const int k = b->k;

    for (int j = 0; j < k; ++j) {
        uint32_t bit = (uint32_t)((h1 + (uint64_t)(unsigned)j * h2) &
                                  (uint64_t)mask);
        bm[bit >> 3] |= (unsigned char)(1u << (bit & 7u));
    }
}

int bloom_maybe(const bloom_t *b, unsigned key) {
    uint64_t h1, h2;
    bloom_hashes(key, b->seed, &h1, &h2);

    const uint32_t mask = b->mask;
    const unsigned char *bm = b->bm;
    const int k = b->k;

    for (int j = 0; j < k; ++j) {
        uint32_t bit = (uint32_t)((h1 + (uint64_t)(unsigned)j * h2) &
                                  (uint64_t)mask);
        if ((bm[bit >> 3] & (unsigned char)(1u << (bit & 7u))) == 0)
            return 0;
    }
    return 1;
}
