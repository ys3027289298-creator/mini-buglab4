#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sqlite3.h>
#include "walsrv.h"

struct walsrv {
    sqlite3       *db;
    wal_obj_store *obj;
    uint32_t       cap;
    uint32_t       rotate;
    uint32_t       expect;
    unsigned long  gen;
    int            fd;                 /* 当前段的本地暂存文件 */
    size_t         seg_bytes;
    char           stage[512];
    char           segname[64];
    sqlite3_stmt  *ins;
    sqlite3_stmt  *list_stmt;
    sqlite3_stmt  *cnt_stmt;
};

static const char *SQL_CREATE =
    "CREATE TABLE IF NOT EXISTS wal_check ("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,"
    " seq INTEGER NOT NULL, len INTEGER NOT NULL,"
    " result INTEGER NOT NULL, reason TEXT NOT NULL,"
    " segment TEXT NOT NULL DEFAULT '',"
    " ts TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')))";

static int exec0(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

static void seg_name(walsrv *s) {
    snprintf(s->segname, sizeof s->segname, "seg-%010lu.wal", s->gen);
}

static int seg_open(walsrv *s) {
    seg_name(s);
    char path[600];
    snprintf(path, sizeof path, "%s/%s", s->stage, s->segname);
    s->fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (s->fd < 0) return -1;
    s->seg_bytes = 0;
    return 0;
}

/* 把当前段整体推上对象存储并删除本地暂存；不打开新段。空段直接删。 */
static int seg_flush(walsrv *s) {
    if (s->fd < 0) return 0;
    fsync(s->fd);
    close(s->fd);
    s->fd = -1;
    char path[600];
    snprintf(path, sizeof path, "%s/%s", s->stage, s->segname);
    if (s->seg_bytes == 0) { unlink(path); return 0; }   /* 空段不上传 */
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    unsigned char *buf = malloc(s->seg_bytes);
    if (!buf) { fclose(f); return -1; }
    size_t rd = fread(buf, 1, s->seg_bytes, f);
    fclose(f);
    int rc = -1;
    if (rd == s->seg_bytes)
        rc = wobj_put(s->obj, s->segname, buf, s->seg_bytes);
    free(buf);
    unlink(path);
    return rc;
}

/* 段满：当前段落对象存储，再开新段。 */
static int seg_rotate(walsrv *s) {
    if (seg_flush(s) != 0) return -1;
    s->gen++;
    return seg_open(s);
}

static int db_insert(walsrv *s, const wal_t *w, int result,
                     const char *reason, const char *segment) {
    sqlite3_stmt *st = s->ins;
    sqlite3_bind_int64(st, 1, w->seq);
    sqlite3_bind_int64(st, 2, w->len);
    sqlite3_bind_int(st, 3, result);
    sqlite3_bind_text(st, 4, reason, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, segment ? segment : "", -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(st);
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    return rc == SQLITE_DONE ? 0 : -1;
}

walsrv *wsrv_open(const walsrv_cfg *cfg) {
    if (!cfg || !cfg->db_path || !cfg->obj ||
        cfg->cap < WAL_CAP_MIN || cfg->cap > WAL_CAP_MAX)
        return NULL;
    walsrv *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->obj = cfg->obj;
    s->cap = cfg->cap;
    s->rotate = cfg->rotate_bytes ? cfg->rotate_bytes : WSRV_DEFAULT_ROTATE;
    s->expect = cfg->start_seq;
    s->fd = -1;
    snprintf(s->stage, sizeof s->stage, "%s.stage", cfg->db_path);
    mkdir(s->stage, 0700);
    if (sqlite3_open(cfg->db_path, &s->db) != SQLITE_OK) goto fail;
    if (exec0(s->db, SQL_CREATE) != 0) goto fail;
    exec0(s->db, "PRAGMA journal_mode=WAL");
    exec0(s->db, "PRAGMA synchronous=NORMAL");
    if (sqlite3_prepare_v2(s->db,
            "INSERT INTO wal_check(seq,len,result,reason,segment)"
            " VALUES(?,?,?,?,?)", -1, &s->ins, NULL) != SQLITE_OK) goto fail;
    if (sqlite3_prepare_v2(s->db,
            "SELECT id,seq,len,result,reason,segment FROM wal_check"
            " ORDER BY id DESC LIMIT ?", -1, &s->list_stmt, NULL) != SQLITE_OK) goto fail;
    if (sqlite3_prepare_v2(s->db,
            "SELECT COUNT(*) FROM wal_check WHERE result=?", -1,
            &s->cnt_stmt, NULL) != SQLITE_OK) goto fail;
    if (seg_open(s) != 0) goto fail;
    return s;
fail:
    if (s->ins) sqlite3_finalize(s->ins);
    if (s->list_stmt) sqlite3_finalize(s->list_stmt);
    if (s->cnt_stmt) sqlite3_finalize(s->cnt_stmt);
    if (s->db) sqlite3_close(s->db);
    if (s->fd >= 0) close(s->fd);
    free(s);
    return NULL;
}

void wsrv_close(walsrv *s) {
    if (!s) return;
    /* 收尾：把最后一个段也推进对象存储，保证不丢段；空段直接清理，不再新开。 */
    seg_flush(s);
    rmdir(s->stage);
    sqlite3_finalize(s->ins);
    sqlite3_finalize(s->list_stmt);
    sqlite3_finalize(s->cnt_stmt);
    sqlite3_close(s->db);
    free(s);
}

int wsrv_append(walsrv *s, wal_t *rec) {
    /* 长度先于一切：len>cap 时绝不触碰 body，避免按 len 越界读。 */
    if (rec->len > s->cap) {
        db_insert(s, rec, WAL_E_LEN, wal_strerror(WAL_E_LEN), "");
        return WAL_E_LEN;
    }
    /* 服务端重算校验和，不信任任何客户端带来的 crc。 */
    wal_seal(rec);
    int rc = wal_check_cap(rec, s->cap, s->expect);
    const char *reason = wal_strerror(rc);
    if (rc != WAL_OK) {
        db_insert(s, rec, rc, reason, "");
        return rc;                                  /* 拒绝：不进段、不动序号 */
    }
    size_t frame = wal_bytes(rec);
    unsigned char hdr[WAL_HDR_SZ];
    hdr[0] = (unsigned char)rec->len;
    hdr[1] = (unsigned char)(rec->len >> 8);
    hdr[2] = (unsigned char)(rec->len >> 16);
    hdr[3] = (unsigned char)(rec->len >> 24);
    hdr[4] = (unsigned char)rec->seq;
    hdr[5] = (unsigned char)(rec->seq >> 8);
    hdr[6] = (unsigned char)(rec->seq >> 16);
    hdr[7] = (unsigned char)(rec->seq >> 24);
    hdr[8] = (unsigned char)rec->crc;
    hdr[9] = (unsigned char)(rec->crc >> 8);
    hdr[10] = (unsigned char)(rec->crc >> 16);
    hdr[11] = (unsigned char)(rec->crc >> 24);
    if (s->seg_bytes + frame > s->rotate && seg_rotate(s) != 0) {
        db_insert(s, rec, -6, "rotate-failed", "");
        return -6;
    }
    const unsigned char *parts[2] = { hdr, rec->body };
    size_t lens[2] = { WAL_HDR_SZ, rec->len };
    for (int k = 0; k < 2; k++) {
        size_t left = lens[k];
        const unsigned char *p = parts[k];
        while (left) {
            ssize_t w = write(s->fd, p, left);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                db_insert(s, rec, -6, "segment-write-failed", "");
                return -6;
            }
            p += w; left -= (size_t)w;
        }
    }
    s->seg_bytes += frame;
    if (db_insert(s, rec, WAL_OK, reason, s->segname) != 0) return -6;
    s->expect++;                                     /* 只有通过才推进序号 */
    return WAL_OK;
}

int wsrv_list(walsrv *s, int limit, wsrv_row *out, int max) {
    sqlite3_stmt *st = s->list_stmt;
    sqlite3_bind_int(st, 1, limit <= 0 ? max : limit);
    int rows = 0;
    while (rows < max && sqlite3_step(st) == SQLITE_ROW) {
        out[rows].id = sqlite3_column_int64(st, 0);
        out[rows].seq = (uint32_t)sqlite3_column_int64(st, 1);
        out[rows].len = (uint32_t)sqlite3_column_int64(st, 2);
        out[rows].result = sqlite3_column_int(st, 3);
        /* 在 reset 前把文本拷进调用方结构，避免指向已释放的列内存。 */
        const unsigned char *reason = sqlite3_column_text(st, 4);
        const unsigned char *seg = sqlite3_column_text(st, 5);
        snprintf(out[rows].reason, sizeof out[rows].reason, "%s",
                 reason ? (const char *)reason : "");
        snprintf(out[rows].segment, sizeof out[rows].segment, "%s",
                 seg ? (const char *)seg : "");
        rows++;
    }
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    return rows;
}

long wsrv_count(walsrv *s, int result) {
    sqlite3_stmt *st = s->cnt_stmt;
    sqlite3_bind_int(st, 1, result);
    long n = 0;
    if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    return n;
}

int wsrv_recover_segment(walsrv *s, const char *key) {
    size_t total = 0;
    if (wobj_size(s->obj, key, &total) != 0) return -1;
    unsigned char *buf = malloc(total ? total : 1);
    if (!buf) return -1;
    if (wobj_get(s->obj, key, buf, total) != 0) { free(buf); return -1; }

    int recovered = 0;
    size_t off = 0;
    wal_t *frame = wal_alloc(s->cap);
    if (!frame) { free(buf); return -1; }
    while (off < total) {
        int reason = WAL_OK;
        size_t step = wal_decode(buf + off, total - off, s->cap,
                                 s->expect, frame, &reason);
        if (step == 0) {
            /* 半条或无法定界：记一条拒绝并停止，恢复绝不把半条当整记录。 */
            wal_t fake;
            memset(&fake, 0, sizeof fake);
            fake.len = (uint32_t)(total - off);
            fake.seq = s->expect;
            db_insert(s, &fake, reason, wal_strerror(reason), key);
            break;
        }
        if (reason == WAL_OK) {
            db_insert(s, frame, WAL_OK, "recovered", key);
            s->expect++;
            recovered++;
        } else {
            db_insert(s, frame, reason, wal_strerror(reason), key);
        }
        off += step;
    }
    free(frame);
    free(buf);
    return recovered;
}

int wsrv_current_segment(walsrv *s, char *out, size_t n) {
    return snprintf(out, n, "%s", s->segname) < (int)n ? 0 : -1;
}

uint32_t wsrv_cap(walsrv *s) { return s->cap; }
