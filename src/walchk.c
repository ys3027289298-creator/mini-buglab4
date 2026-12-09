#include <stdlib.h>
#include <string.h>
#include <cpuid.h>
#include <nmmintrin.h>
#include "walchk.h"

/* IEEE 802.3 CRC32，表驱动，单条校验目标 < 50ns。 */
static uint32_t crc_tab[256];
static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc_tab[i] = c;
    }
}
static inline uint32_t crc32_sw(uint32_t crc, const unsigned char *p, size_t n) {
    crc = ~crc;
    while (n >= 4) {
        crc = crc_tab[(crc ^ p[0]) & 0xFFu] ^ (crc >> 8);
        crc = crc_tab[(crc ^ p[1]) & 0xFFu] ^ (crc >> 8);
        crc = crc_tab[(crc ^ p[2]) & 0xFFu] ^ (crc >> 8);
        crc = crc_tab[(crc ^ p[3]) & 0xFFu] ^ (crc >> 8);
        p += 4; n -= 4;
    }
    while (n--) crc = crc_tab[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

#if defined(__x86_64__) || defined(__i386__)
__attribute__((target("sse4.2")))
static inline uint32_t crc32_hw(uint32_t crc, const unsigned char *p, size_t n) {
    crc = ~crc;
    while (n >= 8) {
        uint64_t v;
        memcpy(&v, p, 8);                          /* 对齐无关，memcpy 编译器收成 mov */
        crc = (uint32_t)_mm_crc32_u64(crc, v);
        p += 8; n -= 8;
    }
    if (n >= 4) { crc = _mm_crc32_u32(crc, *(const uint32_t *)p); p += 4; n -= 4; }
    while (n--) crc = _mm_crc32_u8(crc, *p++);
    return ~crc;
}
#endif

static int hw_available(void) {
#if defined(__x86_64__) || defined(__i386__)
    /* 直接走 CPUID leaf 1 的 ECX bit20（SSE4.2）。
     * 不用 getauxval(AT_HWCAP)：部分 WSL2 内核只上报 FPU 位，会漏掉 SSE4.2。 */
    unsigned int eax, ebx, ecx, edx;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx))
        return (ecx & (1u << 20)) != 0;
    return 0;
#else
    return 0;
#endif
}

/* 软件 CRC 表必须在 IFUNC 解析（加载期）前就绪，用 constructor 最早初始化。 */
__attribute__((constructor))
static void wal_crc_boot(void) {
    crc_init();
}

/* 小端固定 4 字节，保证不同主机字节序下校验和一致。 */
static void put_le32(unsigned char out[4], uint32_t v) {
    out[0] = (unsigned char)v;
    out[1] = (unsigned char)(v >> 8);
    out[2] = (unsigned char)(v >> 16);
    out[3] = (unsigned char)(v >> 24);
}
static uint32_t get_le32(const unsigned char in[4]) {
    return (uint32_t)in[0] | ((uint32_t)in[1] << 8) |
           ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
}

/* 两份完整的校验和实现：默认 target 的软件版 + sse4.2 的硬件版。
 * 用 IFUNC 在加载时按 CPUID 选一份绑定到 wal_sum，热路径无逐条分支、无额外 call。 */
static uint32_t wal_sum_sw(const wal_t *w) {
    unsigned char hdr[8];
    put_le32(hdr, w->len);
    put_le32(hdr + 4, w->seq);
    uint32_t c = crc32_sw(0u, hdr, 8);
    return crc32_sw(c, w->body, w->len);
}

#if defined(__x86_64__) || defined(__i386__)
__attribute__((target("sse4.2")))
static uint32_t wal_sum_hw(const wal_t *w) {
    unsigned char hdr[8];
    put_le32(hdr, w->len);
    put_le32(hdr + 4, w->seq);
    uint32_t c = crc32_hw(0u, hdr, 8);
    return crc32_hw(c, w->body, w->len);
}

typedef uint32_t (*wal_sum_fn)(const wal_t *);

__attribute__((used))
static wal_sum_fn wal_sum_resolver(void) {
    return hw_available() ? wal_sum_hw : wal_sum_sw;
}

uint32_t wal_sum(const wal_t *w)
    __attribute__((ifunc("wal_sum_resolver")));
#else
uint32_t wal_sum(const wal_t *w) { return wal_sum_sw(w); }
#endif

void wal_seal(wal_t *w) { w->crc = wal_sum(w); }

int wal_check_cap(const wal_t *w, uint32_t cap, uint32_t expect_seq) {
    if (cap < WAL_CAP_MIN || cap > WAL_CAP_MAX) return WAL_E_CAP;
    /* 关键修复：用 > 判容量、== 不算越界但照样往下过序号和校验和，
     * 旧实现 len==32 时整条免检的洞就在这里。 */
    if (w->len > cap) return WAL_E_LEN;
    if (w->seq != expect_seq) return WAL_E_SEQ;
    if (wal_sum(w) != w->crc) return WAL_E_CRC;
    return WAL_OK;
}

int wal_check(const wal_t *w, uint32_t expect_seq) {
    return wal_check_cap(w, WAL_CAP_MIN, expect_seq);
}

wal_t *wal_alloc(uint32_t cap) {
    if (cap < WAL_CAP_MIN || cap > WAL_CAP_MAX) return NULL;
    wal_t *w = calloc(1, sizeof(wal_t) + cap);
    return w;
}

size_t wal_bytes(const wal_t *w) { return (size_t)WAL_HDR_SZ + w->len; }

size_t wal_decode(const unsigned char *buf, size_t n, uint32_t cap,
                  uint32_t expect_seq, wal_t *out, int *reason) {
    if (reason) *reason = WAL_OK;
    if (cap < WAL_CAP_MIN || cap > WAL_CAP_MAX) {
        if (reason) *reason = WAL_E_CAP;
        return 0;
    }
    if (n < WAL_HDR_SZ) {
        if (reason) *reason = WAL_E_SHORT;          /* 连头都不完整，无法定界 */
        return 0;
    }
    uint32_t len = get_le32(buf);
    uint32_t seq = get_le32(buf + 4);
    uint32_t crc = get_le32(buf + 8);
    if (len > cap) {
        if (reason) *reason = WAL_E_LEN;
        return 0;                                   /* 帧长未知，不能继续扫描 */
    }
    size_t frame = (size_t)WAL_HDR_SZ + len;
    if (n < frame) {
        if (reason) *reason = WAL_E_SHORT;          /* 半条：头在、体被截断 */
        return 0;
    }
    out->len = len;
    out->seq = seq;
    out->crc = crc;
    memcpy(out->body, buf + WAL_HDR_SZ, len);
    int rc = wal_check_cap(out, cap, expect_seq);
    if (reason) *reason = rc;
    return frame;                                  /* 帧完整，拒绝码由 reason 带 */
}

const char *wal_strerror(int e) {
    switch (e) {
    case WAL_OK:      return "ok";
    case WAL_E_LEN:   return "length-over-cap";
    case WAL_E_SEQ:   return "seq-mismatch";
    case WAL_E_CRC:   return "crc-mismatch";
    case WAL_E_CAP:   return "bad-capacity";
    case WAL_E_SHORT: return "truncated-frame";
    default:          return "unknown";
    }
}
