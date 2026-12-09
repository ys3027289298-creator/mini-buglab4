/*
 * tpool 服务端任务分发路径的参考实现。
 *
 * 一个进程内注册三个命名线程池（dispatch-4 / dispatch-16 / dispatch-64），
 * 每个池直接使用仓库的 tpool 准入与记账实现（src/tpool.c，单一事实来源）。
 * HTTP 接口把每次接单/完成送入 tp_submit / tp_done，并把每个池的计数
 * 与每条接单记录写入 SQLite 的 thread_pool / accept_record 表；
 * 前端 static/index.html 通过 GET /api/pools 显示每个池接了多少。
 *
 * 环境变量：
 *   TPORT        监听端口，默认 18091（绑定 127.0.0.1）
 *   TP_DB        SQLite 数据库路径，默认 artifacts/runtime/tpool.db
 *   TP_STATIC_DIR 静态前端目录，默认 server/static
 *
 * 编译见 server/build.sh（链接 src/tpool.c 与 libsqlite3）。
 */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <sqlite3.h>

#include "tpool.h"

#define MAX_POOLS 3
#define MAX_REQ_BYTES 65536
#define RESP_BUF_BYTES (256 * 1024)

typedef struct {
    const char *name;
    int workers;
    tp_t pool;
} pool_entry_t;

/* 全局静态池体表：内联队列使每个 tp_t 约 262KB，放 BSS 避免栈占用。 */
static pool_entry_t g_pools[MAX_POOLS] = {
    { "dispatch-4",  4,  {0} },
    { "dispatch-16", 16, {0} },
    { "dispatch-64", 64, {0} },
};

static sqlite3 *g_db;
static pthread_mutex_t g_db_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_stop;

static const char *env_or(const char *key, const char *fallback) {
    const char *v = getenv(key);
    return (v != NULL && v[0] != '\0') ? v : fallback;
}

static void utc_now(char *out, size_t n) {
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static pool_entry_t *find_pool(const char *name) {
    for (int i = 0; i < MAX_POOLS; i++) {
        if (strcmp(g_pools[i].name, name) == 0) return &g_pools[i];
    }
    return NULL;
}

/* ---------------- SQLite 持久化（调用方持有 g_db_mu 或在锁内调用） ---------------- */

static void db_exec_locked(const char *sql) {
    char *err = NULL;
    int rc = sqlite3_exec(g_db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[tpool-server] sqlite exec failed: %s\n", err ? err : "?");
        sqlite3_free(err);
    }
}

static void persist_pool_locked(pool_entry_t *e) {
    tp_stats_t s;
    tp_snapshot(&e->pool, &s);
    char now[32];
    utc_now(now, sizeof(now));

    char *sql = sqlite3_mprintf(
        "INSERT INTO thread_pool(name,workers,total_submitted,accepted_total,"
        "queued,busy,completed,updated_at) VALUES(%Q,%d,%d,%d,%d,%d,%d,%Q) "
        "ON CONFLICT(name) DO UPDATE SET workers=excluded.workers,"
        "total_submitted=excluded.total_submitted,"
        "accepted_total=excluded.accepted_total,queued=excluded.queued,"
        "busy=excluded.busy,completed=excluded.completed,"
        "updated_at=excluded.updated_at;",
        e->name, s.workers, s.total, s.accepted, s.queued, s.busy,
        s.completed, now);
    db_exec_locked(sql);
    sqlite3_free(sql);
}

static void insert_record_locked(const char *pool_name, int order_seq,
                                 const char *outcome, const tp_stats_t *s) {
    char now[32];
    utc_now(now, sizeof(now));
    char *sql = sqlite3_mprintf(
        "INSERT INTO accept_record(pool_name,order_seq,outcome,busy_after,"
        "queued_after,created_at) VALUES(%Q,%d,%Q,%d,%d,%Q);",
        pool_name, order_seq, outcome, s->busy, s->queued, now);
    db_exec_locked(sql);
    sqlite3_free(sql);
}

/* 一次接单操作：跑 n 次 tp_submit，逐单落记录，最后更新线程表行。 */
static void record_submit_batch(pool_entry_t *e, int n, int *out_immediate,
                               int *out_queued, tp_stats_t *final_stats) {
    int immediate = 0, queued = 0;
    for (int i = 0; i < n; i++) {
        int r = tp_submit(&e->pool);
        tp_stats_t s;
        tp_snapshot(&e->pool, &s);
        if (r == 1) immediate++; else queued++;
        pthread_mutex_lock(&g_db_mu);
        insert_record_locked(e->name, s.total, r == 1 ? "accepted" : "queued", &s);
        pthread_mutex_unlock(&g_db_mu);
    }
    *out_immediate = immediate;
    *out_queued = queued;
    tp_snapshot(&e->pool, final_stats);
    pthread_mutex_lock(&g_db_mu);
    persist_pool_locked(e);
    pthread_mutex_unlock(&g_db_mu);
}

/* 一次完成操作：跑 n 次 tp_done，逐次落 completed 记录。 */
static void record_done_batch(pool_entry_t *e, int n, tp_stats_t *final_stats) {
    for (int i = 0; i < n; i++) {
        tp_done(&e->pool);
        tp_stats_t s;
        tp_snapshot(&e->pool, &s);
        pthread_mutex_lock(&g_db_mu);
        insert_record_locked(e->name, s.completed, "completed", &s);
        pthread_mutex_unlock(&g_db_mu);
    }
    tp_snapshot(&e->pool, final_stats);
    pthread_mutex_lock(&g_db_mu);
    persist_pool_locked(e);
    pthread_mutex_unlock(&g_db_mu);
}

/* ---------------- HTTP 响应 ---------------- */

static void send_all(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(fd, data + off, len - off, MSG_NOSIGNAL);
        if (w <= 0) return;
        off += (size_t)w;
    }
}

static void send_response(int fd, int status, const char *reason,
                         const char *content_type, const char *body) {
    char header[512];
    int hlen = snprintf(header, sizeof(header),
                       "HTTP/1.1 %d %s\r\n"
                       "Content-Type: %s\r\n"
                       "Content-Length: %zu\r\n"
                       "Connection: close\r\n"
                       "Cache-Control: no-store\r\n"
                       "\r\n",
                       status, reason, content_type, strlen(body));
    send_all(fd, header, (size_t)hlen);
    send_all(fd, body, strlen(body));
}

static void send_json(int fd, int status, const char *reason, const char *json) {
    send_response(fd, status, reason, "application/json; charset=utf-8", json);
}

static void send_json_err(int fd, int status, const char *msg) {
    char body[256];
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", msg);
    send_json(fd, status, status == 404 ? "Not Found" :
                            status == 400 ? "Bad Request" : "Error", body);
}

typedef struct {
    char *buf;
    size_t cap;
    size_t off;
} jbuf_t;

static void jappend(jbuf_t *j, const char *fmt, ...) {
    if (j->off >= j->cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(j->buf + j->off, j->cap - j->off, fmt, ap);
    va_end(ap);
    if (n > 0) j->off += (size_t)n;
    if (j->off >= j->cap) j->off = j->cap - 1;
}

/* ---------------- API 处理 ---------------- */

static void api_pools(int fd) {
    jbuf_t jb;
    char body[RESP_BUF_BYTES];
    jb.buf = body; jb.cap = sizeof(body); jb.off = 0;
    jappend(&jb, "[");

    pthread_mutex_lock(&g_db_mu);
    sqlite3_stmt *st = NULL;
    const char *sql =
        "SELECT name,workers,total_submitted,accepted_total,queued,"
        "busy,completed,updated_at FROM thread_pool ORDER BY id;";
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        int first = 1;
        while (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char *name = sqlite3_column_text(st, 0);
            const unsigned char *updated = sqlite3_column_text(st, 7);
            jappend(&jb, "%s{\"name\":\"%s\",\"workers\":%d,"
                    "\"total_submitted\":%d,\"accepted_total\":%d,"
                    "\"queued\":%d,\"busy\":%d,\"completed\":%d,"
                    "\"updated_at\":\"%s\"}",
                    first ? "" : ",", name ? (const char *)name : "",
                    sqlite3_column_int(st, 1), sqlite3_column_int(st, 2),
                    sqlite3_column_int(st, 3), sqlite3_column_int(st, 4),
                    sqlite3_column_int(st, 5), sqlite3_column_int(st, 6),
                    updated ? (const char *)updated : "");
            first = 0;
        }
        sqlite3_finalize(st);
    }
    pthread_mutex_unlock(&g_db_mu);

    jappend(&jb, "]");
    send_json(fd, 200, "OK", body);
}

static void api_records(int fd, const char *query) {
    char pool[64] = {0};
    int limit = 20;
    if (query) {
        const char *p = strstr(query, "pool=");
        if (p) {
            p += 5;
            size_t i = 0;
            while (*p && *p != '&' && i < sizeof(pool) - 1) pool[i++] = *p++;
            pool[i] = '\0';
        }
        const char *l = strstr(query, "limit=");
        if (l) limit = atoi(l + 6);
    }
    if (limit < 1) limit = 1;
    if (limit > 200) limit = 200;
    if (pool[0] && find_pool(pool) == NULL) {
        send_json_err(fd, 400, "unknown pool");
        return;
    }

    char *sql;
    if (pool[0]) {
        sql = sqlite3_mprintf(
            "SELECT id,pool_name,order_seq,outcome,busy_after,queued_after,"
            "created_at FROM accept_record WHERE pool_name=%Q "
            "ORDER BY id DESC LIMIT %d;", pool, limit);
    } else {
        sql = sqlite3_mprintf(
            "SELECT id,pool_name,order_seq,outcome,busy_after,queued_after,"
            "created_at FROM accept_record ORDER BY id DESC LIMIT %d;", limit);
    }

    jbuf_t jb;
    char body[RESP_BUF_BYTES];
    jb.buf = body; jb.cap = sizeof(body); jb.off = 0;
    jappend(&jb, "[");

    pthread_mutex_lock(&g_db_mu);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        int first = 1;
        while (sqlite3_step(st) == SQLITE_ROW) {
            jappend(&jb,
                "%s{\"id\":%d,\"pool\":\"%s\",\"seq\":%d,\"outcome\":\"%s\","
                "\"busy_after\":%d,\"queued_after\":%d,\"created_at\":\"%s\"}",
                first ? "" : ",",
                sqlite3_column_int(st, 0),
                (const char *)sqlite3_column_text(st, 1),
                sqlite3_column_int(st, 2),
                (const char *)sqlite3_column_text(st, 3),
                sqlite3_column_int(st, 4),
                sqlite3_column_int(st, 5),
                (const char *)sqlite3_column_text(st, 6));
            first = 0;
        }
        sqlite3_finalize(st);
    }
    pthread_mutex_unlock(&g_db_mu);
    sqlite3_free(sql);

    jappend(&jb, "]");
    send_json(fd, 200, "OK", body);
}

/* 从很小的 JSON 请求体里取 "n": 整数；缺省 1，限制 1..1000。 */
static int parse_batch_n(const char *body, int body_len) {
    if (!body || body_len <= 0) return 1;
    const char *p = strstr(body, "\"n\"");
    if (!p) return 1;
    p += 3;
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':')) p++;
    int n = atoi(p);
    if (n < 1) n = 1;
    if (n > 1000) n = 1000;
    return n;
}

static void api_submit(int fd, pool_entry_t *e, const char *body, int body_len) {
    int n = parse_batch_n(body, body_len);
    int immediate, queued;
    tp_stats_t s;
    record_submit_batch(e, n, &immediate, &queued, &s);

    char resp[512];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"pool\":\"%s\",\"action\":\"submit\",\"n\":%d,"
             "\"immediate\":%d,\"queued\":%d,"
             "\"stats\":{\"total\":%d,\"workers\":%d,\"busy\":%d,"
             "\"queued\":%d,\"accepted\":%d,\"completed\":%d}}",
             e->name, n, immediate, queued,
             s.total, s.workers, s.busy, s.queued, s.accepted, s.completed);
    send_json(fd, 200, "OK", resp);
}

static void api_done(int fd, pool_entry_t *e, const char *body, int body_len) {
    int n = parse_batch_n(body, body_len);
    tp_stats_t s;
    record_done_batch(e, n, &s);

    char resp[512];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"pool\":\"%s\",\"action\":\"done\",\"n\":%d,"
             "\"stats\":{\"total\":%d,\"workers\":%d,\"busy\":%d,"
             "\"queued\":%d,\"accepted\":%d,\"completed\":%d}}",
             e->name, n, s.total, s.workers, s.busy, s.queued, s.accepted,
             s.completed);
    send_json(fd, 200, "OK", resp);
}

static void serve_static_index(int fd) {
    const char *dir = env_or("TP_STATIC_DIR", "server/static");
    char path[512];
    snprintf(path, sizeof(path), "%s/index.html", dir);
    FILE *f = fopen(path, "rb");
    if (!f) {
        send_json_err(fd, 404, "index.html missing");
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 1 << 20) { fclose(f); send_json_err(fd, 500, "bad index.html"); return; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); send_json_err(fd, 500, "oom"); return; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    buf[rd] = '\0';
    fclose(f);
    send_response(fd, 200, "OK", "text/html; charset=utf-8", buf);
    free(buf);
}

/* ---------------- 连接处理 ---------------- */

static void handle_client(int fd) {
    char req[MAX_REQ_BYTES + 1];
    size_t len = 0;
    int header_end = -1;
    long content_length = 0;

    while (len < MAX_REQ_BYTES) {
        ssize_t r = recv(fd, req + len, MAX_REQ_BYTES - len, 0);
        if (r <= 0) goto out;
        len += (size_t)r;
        req[len] = '\0';
        char *hend = strstr(req, "\r\n\r\n");
        if (hend) {
            header_end = (int)(hend - req) + 4;
            char *cl = strcasestr(req, "Content-Length:");
            if (cl) content_length = atol(cl + 15);
            size_t body_have = len - (size_t)header_end;
            if (content_length >= 0 && body_have >= (size_t)content_length) break;
        }
    }
    if (header_end < 0) goto out;
    req[len] = '\0';

    char method[16] = {0};
    char target[512] = {0};
    if (sscanf(req, "%15s %511s", method, target) < 2) goto out;

    char *query = NULL;
    char *qmark = strchr(target, '?');
    if (qmark) { *qmark = '\0'; query = qmark + 1; }

    char *body = req + header_end;
    int body_len = (int)(len - (size_t)header_end);
    if (body_len > content_length) body_len = (int)content_length;

    if (strcmp(method, "GET") == 0) {
        if (strcmp(target, "/") == 0 || strcmp(target, "/index.html") == 0) {
            serve_static_index(fd);
        } else if (strcmp(target, "/api/pools") == 0) {
            api_pools(fd);
        } else if (strcmp(target, "/api/records") == 0) {
            api_records(fd, query);
        } else {
            send_json_err(fd, 404, "unknown route");
        }
    } else if (strcmp(method, "POST") == 0) {
        const char prefix[] = "/api/pools/";
        if (strncmp(target, prefix, sizeof(prefix) - 1) == 0) {
            /* 直接在 target 上切分 name/action，拷贝长度有界。 */
            const char *np = target + sizeof(prefix) - 1;
            char name[64];
            size_t nl = 0;
            while (np[nl] != '\0' && np[nl] != '/' && nl < sizeof(name) - 1) {
                name[nl] = np[nl];
                nl++;
            }
            name[nl] = '\0';
            const char *slash = strchr(np, '/');
            const char *action = slash ? slash + 1 : "";
            pool_entry_t *e = find_pool(name);
            if (!e) {
                send_json_err(fd, 404, "unknown pool");
            } else if (strcmp(action, "submit") == 0) {
                api_submit(fd, e, body, body_len);
            } else if (strcmp(action, "done") == 0) {
                api_done(fd, e, body, body_len);
            } else {
                send_json_err(fd, 404, "unknown pool action");
            }
        } else {
            send_json_err(fd, 404, "unknown route");
        }
    } else {
        send_json_err(fd, 405, "method not allowed");
    }

out:
    close(fd);
}

static void *conn_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    handle_client(fd);
    return NULL;
}

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
    /* 冒烟脚本发 SIGTERM 后立即回收；已提交事务均已落盘。 */
    _exit(0);
}

int main(void) {
    setbuf(stdout, NULL);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    const char *port_s = env_or("TPORT", "18091");
    int port = atoi(port_s);
    if (port <= 0 || port > 65535) port = 18091;
    const char *db_path = env_or("TP_DB", "artifacts/runtime/tpool.db");

    if (sqlite3_open(db_path, &g_db) != SQLITE_OK) {
        fprintf(stderr, "[tpool-server] cannot open db %s: %s\n",
                db_path, sqlite3_errmsg(g_db));
        return 1;
    }
    sqlite3_busy_timeout(g_db, 5000);
    db_exec_locked(
        "CREATE TABLE IF NOT EXISTS thread_pool ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " name TEXT NOT NULL UNIQUE,"
        " workers INTEGER NOT NULL,"
        " total_submitted INTEGER NOT NULL,"
        " accepted_total INTEGER NOT NULL,"
        " queued INTEGER NOT NULL,"
        " busy INTEGER NOT NULL,"
        " completed INTEGER NOT NULL,"
        " updated_at TEXT NOT NULL);");
    db_exec_locked(
        "CREATE TABLE IF NOT EXISTS accept_record ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " pool_name TEXT NOT NULL,"
        " order_seq INTEGER NOT NULL,"
        " outcome TEXT NOT NULL,"
        " busy_after INTEGER NOT NULL,"
        " queued_after INTEGER NOT NULL,"
        " created_at TEXT NOT NULL);");

    /* 初始化三个池并把线程表行落库（重启后计数从 0 重新累计，
     * 表结构与历史接单记录保留）。 */
    for (int i = 0; i < MAX_POOLS; i++) {
        tp_init(&g_pools[i].pool, g_pools[i].workers);
        pthread_mutex_lock(&g_db_mu);
        persist_pool_locked(&g_pools[i]);
        pthread_mutex_unlock(&g_db_mu);
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "[tpool-server] bind 127.0.0.1:%d failed: %s\n",
                port, strerror(errno));
        return 1;
    }
    if (listen(srv, 64) != 0) { perror("listen"); return 1; }

    printf("[tpool-server] listening on http://127.0.0.1:%d "
           "(db=%s, pools=%d)\n", port, db_path, MAX_POOLS);

    while (!g_stop) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int fd = accept(srv, (struct sockaddr *)&caddr, &clen);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (g_stop) break;
            perror("accept");
            continue;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, conn_thread, (void *)(intptr_t)fd) == 0) {
            pthread_detach(th);
        } else {
            close(fd);
        }
    }

    close(srv);
    sqlite3_close(g_db);
    for (int i = 0; i < MAX_POOLS; i++) tp_destroy(&g_pools[i].pool);
    return 0;
}
