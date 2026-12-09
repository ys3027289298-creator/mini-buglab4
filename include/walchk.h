#include <stddef.h>
#include <stdint.h>
/* WAL 记录的校验：长度、序号、内容三段。 */
typedef struct { uint32_t len; uint32_t seq; unsigned char body[32]; } wal_t;
uint32_t wal_sum(const wal_t *w);
/* 校验一条记录，返回 0 表示通过 */
int wal_check(const wal_t *w, uint32_t expect_seq);
