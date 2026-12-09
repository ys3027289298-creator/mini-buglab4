#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "walhttp.h"

#define MAX_CONN 64
#define REQ_MAX  (16 * 1024)

struct wal_http {
    walsrv *srv;
    char    web[512];
    int     lfd;
    int     sigfd;
    int     stop;
};

static const char B64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_decode(const char *in, size_t n, unsigned char *out, size_t cap,
                      size_t *out_len) {
    uint32_t val = 0;
    int bits = 0;
    size_t len = 0;
    for (size_t i = 0; i < n; i++) {
        char c = in[i];
        if (c == '=' || c == '\r' || c == '\n' || c == ' ') continue;
        const char *p = strchr(B64, c);
        if (!p) return -1;
        val = (val << 6) | (uint32_t)(p - B64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (len >= cap) return -1;
            out[len++] = (unsigned char)((val >> bits) & 0xFF);
        }
    }
    *out_len = len;
    return 0;
}

static void b64_encode(const unsigned char *in, size_t n, char *out) __attribute__((unused));
static void b64_encode(const unsigned char *in, size_t n, char *out) {
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        int pad = 0;
        if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8; else pad++;
        if (i + 2 < n) v |= (uint32_t)in[i + 2];      else pad++;
        out[o++] = B64[(v >> 18) & 63];
        out[o++] = B64[(v >> 12) & 63];
        out[o++] = pad > 1 ? '=' : B64[(v >> 6) & 63];
        out[o++] = pad ? '=' : B64[v & 63];
    }
    out[o] = 0;
}

/* 从 JSON 里取一个非负整数字段 */
static int json_uint(const char *j, const char *key, uint32_t *v) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(j, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    if (*p < '0' || *p > '9') return -1;
    uint32_t x = 0;
    while (*p >= '0' && *p <= '9') { x = x * 10 + (uint32_t)(*p - '0'); p++; }
    *v = x;
    return 0;
}

/* j 必须是可写缓冲：就地把字符串结尾引号换成 '\0'，返回值不含两侧引号。 */
static char *json_str(char *j, const char *key) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    char *p = strstr(j, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    if (*p != '"') return NULL;
    char *start = p + 1;
    char *end = strchr(start, '"');              /* 找结尾引号 */
    if (!end) return NULL;
    *end = '\0';
    return start;
}

static int send_all(int fd, const char *buf, size_t n) {
    while (n) {
        ssize_t w = send(fd, buf, n, MSG_NOSIGNAL);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; return -1; }
        buf += w; n -= (size_t)w;
    }
    return 0;
}

static void respond(int fd, int code, const char *ctype,
                    const char *body, size_t n) {
    char hdr[256];
    const char *status = code == 200 ? "OK" : code == 404 ? "Not Found" : "Bad Request";
    int hn = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Connection: close\r\n\r\n", code, status, ctype, n);
    if (send_all(fd, hdr, (size_t)hn) == 0) send_all(fd, body, n);
}

static void json_escape(char *out, size_t cap, const char *in) {
    size_t o = 0;
    for (const char *p = in; *p && o + 2 < cap; p++) {
        if (*p == '"' || *p == '\\') { if (o + 2 >= cap) break; out[o++] = '\\'; }
        out[o++] = *p;
    }
    out[o] = 0;
}

static void handle_status(wal_http *h, int fd) {
    wsrv_row rows[200];
    int n = wsrv_list(h->srv, 200, rows, 200);
    char *body = malloc(65536);
    if (!body) { respond(fd, 500, "application/json", "{}", 2); return; }
    size_t o = (size_t)snprintf(body, 65536, "{\"cap\":%u,\"rows\":[", wsrv_cap(h->srv));
    for (int i = 0; i < n; i++) {
        char seg[128], reason[64];
        json_escape(seg, sizeof seg, rows[i].segment);
        json_escape(reason, sizeof reason, rows[i].reason);
        o += (size_t)snprintf(body + o, 65536 - o,
            "%s{\"id\":%ld,\"seq\":%u,\"len\":%u,\"result\":%d,"
            "\"reason\":\"%s\",\"segment\":\"%s\"}",
            i ? "," : "", rows[i].id, rows[i].seq, rows[i].len,
            rows[i].result, reason, seg);
    }
    o += (size_t)snprintf(body + o, 65536 - o, "]}");
    respond(fd, 200, "application/json", body, o);
    free(body);
}

static void handle_stats(wal_http *h, int fd) {
    long ok = wsrv_count(h->srv, 0);
    long bad_len = wsrv_count(h->srv, -1);
    long bad_seq = wsrv_count(h->srv, -2);
    long bad_crc = wsrv_count(h->srv, -3);
    long short_f = wsrv_count(h->srv, -5);
    char body[512];
    int n = snprintf(body, sizeof body,
        "{\"accepted\":%ld,\"rejected_len\":%ld,\"rejected_seq\":%ld,"
        "\"rejected_crc\":%ld,\"truncated\":%ld}",
        ok, bad_len, bad_seq, bad_crc, short_f);
    respond(fd, 200, "application/json", body, (size_t)n);
}

static void handle_post(wal_http *h, int fd, char *req) {
    char *body = strstr(req, "\r\n\r\n");
    if (!body) { respond(fd, 400, "application/json", "{\"error\":\"no body\"}", 19); return; }
    body += 4;

    uint32_t len = 0, seq = 0;
    if (json_uint(body, "len", &len) != 0 || json_uint(body, "seq", &seq) != 0) {
        respond(fd, 400, "application/json", "{\"error\":\"bad json\"}", 18);
        return;
    }
    uint32_t cap = wsrv_cap(h->srv);
    char *b64 = json_str(body, "body_b64");
    /* 按声明 len 解码而不是按 cap：超长记录也要完整到达服务端，
     * 由 wsrv_append 的长度检查拒绝，不能在 HTTP 层被静默吞掉。
     * 解码缓冲有界，挡住异常巨大的 len。 */
    if (len > WAL_CAP_MAX) {
        respond(fd, 400, "application/json", "{\"error\":\"len beyond max\"}", 23);
        return;
    }
    unsigned char raw[WAL_CAP_MAX];
    size_t raw_n = 0;
    if (b64 && b64_decode(b64, strlen(b64), raw, len, &raw_n) != 0) {
        respond(fd, 400, "application/json", "{\"error\":\"bad base64\"}", 21);
        return;
    }
    wal_t *rec = wal_alloc(cap);
    if (!rec) { respond(fd, 500, "application/json", "{}", 2); return; }
    rec->len = len;
    rec->seq = seq;
    /* 只拷实际解码出且装得下的字节；len>cap 时 wsrv_append 先判长度、绝不读 body。 */
    size_t copy = raw_n;
    if (copy > cap) copy = cap;
    memcpy(rec->body, raw, copy);

    int rc = wsrv_append(h->srv, rec);
    free(rec);
    char out[128];
    int n = snprintf(out, sizeof out, "{\"result\":%d,\"reason\":\"%s\"}",
                     rc, wal_strerror(rc));
    respond(fd, 200, "application/json", out, (size_t)n);
}

static void handle_index(wal_http *h, int fd) {
    char path[600];
    snprintf(path, sizeof path, "%s/index.html", h->web);
    int f = open(path, O_RDONLY);
    if (f < 0) { respond(fd, 404, "text/plain", "no frontend", 11); return; }
    char buf[8192];
    ssize_t n = read(f, buf, sizeof buf);
    close(f);
    if (n < 0) n = 0;
    respond(fd, 200, "text/html; charset=utf-8", buf, (size_t)n);
}

static void handle_conn(wal_http *h, int cfd) {
    char *req = calloc(1, REQ_MAX + 1);
    size_t total = 0;
    while (total < REQ_MAX) {
        ssize_t r = recv(cfd, req + total, REQ_MAX - total, 0);
        if (r <= 0) break;
        total += (size_t)r;
        if (strstr(req, "\r\n\r\n")) {
            const char *cl = strstr(req, "Content-Length:");
            if (!cl) cl = strstr(req, "content-length:");
            long want = 0;
            if (cl) want = strtol(cl + 15, NULL, 10);
            if (want > 0 && total < (size_t)want + (strstr(req, "\r\n\r\n") - req) + 4)
                continue;
            break;
        }
    }
    if (strncmp(req, "GET /status", 11) == 0) handle_status(h, cfd);
    else if (strncmp(req, "GET /stats", 10) == 0) handle_stats(h, cfd);
    else if (strncmp(req, "GET / ", 6) == 0 || strncmp(req, "GET /\r\n", 7) == 0)
        handle_index(h, cfd);
    else if (strncmp(req, "POST /records", 13) == 0) handle_post(h, cfd, req);
    else respond(cfd, 404, "text/plain", "not found", 9);
    free(req);
}

/* 构造不绑定端口的处理对象，供进程内测试经 socketpair 驱动。 */
wal_http *whttp_new(walsrv *srv, const char *web_dir) {
    wal_http *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->srv = srv;
    h->lfd = -1;
    h->sigfd = -1;
    snprintf(h->web, sizeof h->web, "%s", web_dir);
    return h;
}

void whttp_free(wal_http *h) { free(h); }

/* 在已建立连接的 fd 上处理一个请求，测试入口。 */
void whttp_handle_fd(wal_http *h, int cfd) { handle_conn(h, cfd); }

wal_http *whttp_serve(walsrv *srv, const char *web_dir, int port, int sig_fd) {
    wal_http *h = whttp_new(srv, web_dir);
    if (!h) return NULL;
    h->sigfd = sig_fd;
    h->lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (h->lfd < 0) { free(h); return NULL; }
    int one = 1;
    setsockopt(h->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(h->lfd, (struct sockaddr *)&addr, sizeof addr) != 0 ||
        listen(h->lfd, 16) != 0) {
        close(h->lfd); free(h); return NULL;
    }
    struct pollfd pf[2];
    while (!h->stop) {
        pf[0].fd = h->lfd;  pf[0].events = POLLIN;
        pf[1].fd = h->sigfd; pf[1].events = POLLIN;
        int nfd = poll(pf, 2, 500);
        if (nfd < 0) { if (errno == EINTR) continue; break; }
        if (pf[1].revents & POLLIN) break;                    /* 收到退出信号 */
        if (!(pf[0].revents & POLLIN)) continue;
        int cfd = accept(h->lfd, NULL, NULL);
        if (cfd < 0) continue;
        handle_conn(h, cfd);
        close(cfd);
    }
    close(h->lfd);
    free(h);
    return NULL;
}

void whttp_stop(wal_http *h) { if (h) h->stop = 1; }
