#pragma once
#include <stddef.h>
#include <stdint.h>
#include "walchk.h"
#include "walobj.h"

/* 服务端写入路径：每条记录先校验，结果落 SQLite 校验表，
 * 通过的记录追加到当前日志段，段满整体推进对象存储。 */

#define WSRV_DEFAULT_ROTATE 65536u

typedef struct walsrv walsrv;

typedef struct {
    const char *db_path;          /* SQLite 校验表路径 */
    wal_obj_store *obj;           /* 日志段对象存储 */
    uint32_t cap;                 /* 字段容量，32..4096 */
    uint32_t rotate_bytes;        /* 单段上限，0 用默认值 */
    uint32_t start_seq;           /* 起始期望序号 */
} walsrv_cfg;

typedef struct {
    long        id;
    uint32_t    seq;
    uint32_t    len;
    int         result;           /* WAL_OK / 负错误码 */
    char        reason[48];       /* 持有副本，不依赖 sqlite 列内存 */
    char        segment[128];     /* 通过记录所在对象，拒绝时为空 */
} wsrv_row;

walsrv *wsrv_open(const walsrv_cfg *cfg);
void    wsrv_close(walsrv *s);

/* 写入路径入口。rec 是调用方已填好 len/seq/body 的记录（crc 可空，
 * 服务端用 wal_seal 重算，避免信任客户端）。
 * 无论通过还是拒绝都写校验表；返回 wal_check_cap 的结果码。 */
int     wsrv_append(walsrv *s, wal_t *rec);

/* 校验表查询：limit<=0 取全部，按 id 倒序。返回行数。 */
int     wsrv_list(walsrv *s, int limit, wsrv_row *out, int max);
long    wsrv_count(walsrv *s, int result);        /* 按结果码统计，0 表示通过数 */

/* 从对象存储恢复一个段：逐帧 wal_decode，半条/坏帧记入校验表并停下。
 * 返回恢复出的有效记录数。 */
int     wsrv_recover_segment(walsrv *s, const char *key);
int     wsrv_current_segment(walsrv *s, char *out, size_t n);
uint32_t wsrv_cap(walsrv *s);
