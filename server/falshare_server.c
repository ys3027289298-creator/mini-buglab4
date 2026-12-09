#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "falshare.h"

/*
 * 统计接口服务：把 falshare 计数器接到服务端统计路径。
 *
 * 工作线程模型：
 *   - 启动时起 W 个工作线程，线程 w 只写 cnt_t.slot[w]（每槽独占一条缓存行）。
 *   - 外部请求把待累加的次数投进每个线程自己的任务槽；请求返回不等待累加。
 *   - 每次请求同时把“本请求投给每个线程的次数”记进内存账本，供快照核对。
 *   - 每次加计数后由线程自己把累计值写数据库的计数表（线程级 upsert）。
 *   - 另起一个汇总线程，周期性把四个（或 W 个）计数器的值写成一条快照记录。
 *
 * 接口：
 *   GET  /api/counters        每个线程当前计数 + 总量 + 指标
 *   POST /api/incr            { "n": 100000 }  给每个线程各加 n 次
 *   GET  /api/counter_log?limit=50
 *   GET  /                     前端页面
 *
 * 环境：
 *   FALSHARE_THREADS  工作线程数，默认 4，范围 [2, 64]
 *   FALSHARE_PORT     监听端口，默认 18092
 *   FALSHARE_DB       SQLite 文件，默认 artifacts/runtime/falshare.db
 */

#define MAX_THREADS 64
#define MAX_BODY 4096
#define QUERY_PENDING 200000000L  /* 单次请求最多投给每个线程两亿次 */

typedef struct {
    long long pending;     /* 该线程待累加的次数（由请求线程写） */
    long long processed;   /* 已并入计数器的次数（由该线程写） */
    pthread_t tid;
    int index;
} worker_t;

typedef struct {
    cnt_t counters;            /* 每线程一个计数器，彼此不同缓存行 */
    worker_t w[MAX_THREADS];
    int nthreads;
    _Atomic long long submitted;   /* 累计投递次数（每个线程各算一次） */
    _Atomic int stop;
    pthread_mutex_t db_lock;
    sqlite3 *db;
    char db_path[512];
} state_t;

static state_t S;

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---------- SQLite ---------- */

static int db_open(const char *path) {
    if (sqlite3_open(path, &S.db) != SQLITE_OK) {
        fprintf(stderr, "sqlite open %s: %s\n", path, sqlite3_errmsg(S.db));
        return -1;
    }
    const char *schema =
        "CREATE TABLE IF NOT EXISTS counter_thread ("
        "  thread_id INTEGER PRIMARY KEY,"
        "  value     INTEGER NOT NULL,"
        "  updated_ms INTEGER NOT NULL);"
        "CREATE TABLE IF NOT EXISTS counter_log ("
        "  id        INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  ts_ms     INTEGER NOT NULL,"
        "  total     INTEGER NOT NULL,"
        "  nthreads  INTEGER NOT NULL,"
        "  per_thread TEXT NOT NULL);"
        "CREATE TABLE IF NOT EXISTS counter_event ("
        "  id        INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  ts_ms     INTEGER NOT NULL,"
        "  n         INTEGER NOT NULL,"
        "  threads   INTEGER NOT NULL);";
    char *err = NULL;
    if (sqlite3_exec(S.db, schema, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "sqlite schema: %s\n", err ? err : "?");
        sqlite3_free(err);
        return -1;
    }
    return 0;
}

/* 线程自己落库：只写自己那一行，不与其他线程争锁以外的东西。 */
static void db_store_thread(int id, long long value) {
    pthread_mutex_lock(&S.db_lock);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(S.db,
            "INSERT INTO counter_thread(thread_id,value,updated_ms) VALUES(?,?,?) "
            "ON CONFLICT(thread_id) DO UPDATE SET value=excluded.value,"
            "updated_ms=excluded.updated_ms;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, id);
        sqlite3_bind_int64(st, 2, value);
        sqlite3_bind_int64(st, 3, now_ms());
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&S.db_lock);
}

static void db_store_event(long long n) {
    pthread_mutex_lock(&S.db_lock);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(S.db,
            "INSERT INTO counter_event(ts_ms,n,threads) VALUES(?,?,?);",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, now_ms());
        sqlite3_bind_int64(st, 2, n);
        sqlite3_bind_int(st, 3, S.nthreads);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&S.db_lock);
}

static void db_store_snapshot(long long total) {
    char buf[1024];
    size_t off = 0;
    off += snprintf(buf + off, sizeof(buf) - off, "[");
    for (int i = 0; i < S.nthreads && off < sizeof(buf) - 16; i++) {
        long v = cnt_get(&S.counters, i);
        off += snprintf(buf + off, sizeof(buf) - off, "%s[%d,%ld]", i ? "," : "", i, v);
    }
    snprintf(buf + off, sizeof(buf) - off, "]");
    pthread_mutex_lock(&S.db_lock);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(S.db,
            "INSERT INTO counter_log(ts_ms,total,nthreads,per_thread) VALUES(?,?,?,?);",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, now_ms());
        sqlite3_bind_int64(st, 2, total);
        sqlite3_bind_int(st, 3, S.nthreads);
        sqlite3_bind_text(st, 4, buf, -1, SQLITE_STATIC);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&S.db_lock);
}

/* ---------- 工作线程 ---------- */

static void *worker_main(void *arg) {
    worker_t *w = (worker_t *)arg;
    long long last_db = 0;
    while (!S.stop) {
        long long p = __atomic_exchange_n(&w->pending, 0, __ATOMIC_ACQ_REL);
        if (p <= 0) {
            struct timespec ts = {0, 200000}; /* 0.2 ms 轮询，空闲时几乎不耗 CPU */
            nanosleep(&ts, NULL);
            continue;
        }
        /* 热路径：只写自己那条缓存行里的计数器。 */
        for (long long i = 0; i < p; i++) cnt_inc(&S.counters, w->index);
        __atomic_add_fetch(&w->processed, p, __ATOMIC_RELAXED);

        long long v = cnt_get(&S.counters, w->index);
        /* 每累计约 50 万次落一次库，避免把数据库写放大到热路径上。 */
        if (v - last_db >= 500000) {
            db_store_thread(w->index, v);
            last_db = v;
        }
    }
    db_store_thread(w->index, cnt_get(&S.counters, w->index));
    return NULL;
}

static void *snapshot_main(void *arg) {
    (void)arg;
    while (!S.stop) {
        /* 先落一条再睡：启动后立刻有基线快照可供接口/前端读取。 */
        long long total = 0;
        for (int i = 0; i < S.nthreads; i++) total += cnt_get(&S.counters, i);
        db_store_snapshot(total);
        struct timespec ts = {1, 0};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

/* ---------- HTTP ---------- */

static void http_reply(int fd, int code, const char *ctype, const char *body,
                       size_t len) {
    char head[512];
    const char *reason = code == 200 ? "OK" : code == 404 ? "Not Found" : "Bad Request";
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                     code, reason, ctype, len);
    if (send(fd, head, (size_t)n, 0) < 0) return;
    if (len) send(fd, body, len, 0);
}

static void read_file(const char *path, char **out, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) { *out = NULL; *len = 0; return; }
    char *b = malloc(1 << 20);
    size_t n = fread(b, 1, (1 << 20) - 1, f);
    fclose(f);
    b[n] = '\0';
    *out = b;
    *len = n;
}

/* 从 JSON 体里取 "n" 字段，没有则返回固定值。 */
static long long parse_n(const char *body) {
    const char *p = strstr(body, "\"n\"");
    if (!p) return 0;
    p = strchr(p, ':');
    if (!p) return 0;
    return strtoll(p + 1, NULL, 10);
}

/* 每线程投递同一批次数，返回投递总量。 */
static long long dispatch(long long n) {
    if (n <= 0 || n > QUERY_PENDING) return -1;
    for (int i = 0; i < S.nthreads; i++)
        __atomic_add_fetch(&S.w[i].pending, n, __ATOMIC_RELAXED);
    __atomic_add_fetch(&S.submitted, n * S.nthreads, __ATOMIC_RELAXED);
    db_store_event(n);
    return n * S.nthreads;
}

static void handle(int fd, const char *root) {
    char buf[8192];
    /* 带超时的读：请求行与头通常一次到齐；慢客户端也不会把服务卡住。 */
    ssize_t got = recv(fd, buf, sizeof(buf) - 1, 0);
    if (got <= 0) return;
    buf[got] = '\0';

    char method[16], path[256];
    if (sscanf(buf, "%15s %255s", method, path) != 2) {
        http_reply(fd, 400, "text/plain", "bad request", 11);
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/") == 0) {
        char page[1024];
        snprintf(page, sizeof(page), "%s/static/index.html", root);
        char *body = NULL; size_t len = 0;
        read_file(page, &body, &len);
        if (!body) { http_reply(fd, 404, "text/plain", "no page", 7); return; }
        http_reply(fd, 200, "text/html; charset=utf-8", body, len);
        free(body);
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/counters") == 0) {
        /* 一遍读出所有线程值并拍照成 JSON。 */
        long vals[MAX_THREADS];
        int n = S.nthreads;
        long long total = 0;
        long long processed = 0;
        for (int i = 0; i < n; i++) {
            vals[i] = cnt_get(&S.counters, i);
            total += vals[i];
            processed += __atomic_load_n(&S.w[i].processed, __ATOMIC_RELAXED);
        }
        char out[2048];
        size_t off = 0;
        off += snprintf(out + off, sizeof(out) - off, "{\"threads\":[");
        for (int i = 0; i < n; i++)
            off += snprintf(out + off, sizeof(out) - off, "%s{\"id\":%d,\"value\":%ld}",
                            i ? "," : "", i, vals[i]);
        snprintf(out + off, sizeof(out) - off,
                 "],\"total\":%lld,\"processed\":%lld,\"submitted\":%lld,"
                 "\"pending_total\":%lld,\"nthreads\":%d,\"cacheline\":%d}\n",
                 total, processed,
                 (long long)__atomic_load_n(&S.submitted, __ATOMIC_RELAXED),
                 total - processed, n, CNT_CACHELINE);
        http_reply(fd, 200, "application/json", out, strlen(out));
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/incr") == 0) {
        const char *body = strstr(buf, "\r\n\r\n");
        long long n = parse_n(body ? body : buf);
        long long dispatched = dispatch(n);
        char out[256];
        if (dispatched < 0) {
            snprintf(out, sizeof(out), "{\"ok\":false,\"error\":\"n 必须在 1..%ld 之间\"}\n",
                     (long)QUERY_PENDING);
            http_reply(fd, 400, "application/json", out, strlen(out));
        } else {
            snprintf(out, sizeof(out),
                     "{\"ok\":true,\"dispatched\":%lld,\"per_thread\":%lld}\n",
                     dispatched, n);
            http_reply(fd, 200, "application/json", out, strlen(out));
        }
        return;
    }

    if (strcmp(method, "GET") == 0 && strncmp(path, "/api/counter_log", 16) == 0) {
        int limit = 20;
        const char *q = strstr(path, "limit=");
        if (q) limit = atoi(q + 6);
        if (limit < 1) limit = 1;
        if (limit > 200) limit = 200;

        char out[8192];
        size_t off = 0;
        off += snprintf(out + off, sizeof(out) - off, "{\"rows\":[");
        pthread_mutex_lock(&S.db_lock);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(S.db,
                "SELECT ts_ms,total,nthreads,per_thread FROM counter_log "
                "ORDER BY id DESC LIMIT ?;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int(st, 1, limit);
            int first = 1;
            while (sqlite3_step(st) == SQLITE_ROW && off < sizeof(out) - 512) {
                off += snprintf(out + off, sizeof(out) - off,
                                 "%s{\"ts_ms\":%lld,\"total\":%lld,\"nthreads\":%d,"
                                 "\"per_thread\":%s}",
                                 first ? "" : ",", (long long)sqlite3_column_int64(st, 0),
                                 (long long)sqlite3_column_int64(st, 1),
                                 sqlite3_column_int(st, 2),
                                 sqlite3_column_text(st, 3));
                first = 0;
            }
        }
        sqlite3_finalize(st);
        pthread_mutex_unlock(&S.db_lock);
        off += snprintf(out + off, sizeof(out) - off, "]}\n");
        http_reply(fd, 200, "application/json", out, strlen(out));
        return;
    }

    http_reply(fd, 404, "text/plain", "not found", 9);
}

/* ---------- main ---------- */

static volatile int g_stop = 0;
static void on_signal(int s) { (void)s; g_stop = 1; }

static long long getenv_int(const char *name, long long dflt) {
    const char *v = getenv(name);
    if (!v || !*v) return dflt;
    return strtoll(v, NULL, 10);
}

int main(int argc, char **argv) {
    const char *root = argc > 1 ? argv[1] : ".";
    int nthreads = (int)getenv_int("FALSHARE_THREADS", 4);
    int port = (int)getenv_int("FALSHARE_PORT", 18092);
    const char *db_path = getenv("FALSHARE_DB");
    if (!db_path) db_path = "artifacts/runtime/falshare.db";
    if (nthreads < 2) nthreads = 2;
    if (nthreads > MAX_THREADS) nthreads = MAX_THREADS;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    memset(&S, 0, sizeof(S));
    S.nthreads = nthreads;
    /* 栈/静态已按 _Alignas 对齐；再兜底检查一遍。 */
    if ((uintptr_t)&S.counters % CNT_CACHELINE != 0) {
        fprintf(stderr, "计数器基址未按 %d 字节对齐\n", CNT_CACHELINE);
        return 1;
    }
    cnt_init(&S.counters);
    pthread_mutex_init(&S.db_lock, NULL);
    snprintf(S.db_path, sizeof(S.db_path), "%s", db_path);
    if (db_open(S.db_path) != 0) return 1;

    for (int i = 0; i < nthreads; i++) {
        S.w[i].index = i;
        S.w[i].pending = 0;
        S.w[i].processed = 0;
        pthread_create(&S.w[i].tid, NULL, worker_main, &S.w[i]);
    }
    pthread_t snap;
    pthread_create(&snap, NULL, snapshot_main, NULL);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = inet_addr("127.0.0.1");
    sa.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        perror("bind"); return 1;
    }
    listen(srv, 64);
    printf("falshare server: http://127.0.0.1:%d/  threads=%d db=%s\n",
           port, nthreads, S.db_path);
    fflush(stdout);

    while (!g_stop) {
        struct timeval tv = {0, 200000};
        setsockopt(srv, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        int c = accept(srv, NULL, NULL);
        if (c < 0) continue;
        /* 会话套接字读超时，避免半开连接长期占着单线程服务。 */
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        handle(c, root);
        close(c);
    }

    S.stop = 1;
    for (int i = 0; i < nthreads; i++) pthread_join(S.w[i].tid, NULL);
    pthread_join(snap, NULL);
    close(srv);
    pthread_mutex_destroy(&S.db_lock);
    sqlite3_close(S.db);
    return 0;
}
