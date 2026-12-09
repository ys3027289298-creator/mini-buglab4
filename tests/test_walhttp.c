#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include "walobj.h"
#include "walsrv.h"
#include "walhttp.h"

static int fails = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok  %s\n", msg); } \
    else { printf("FAIL  %s (%s:%d)\n", msg, __FILE__, __LINE__); fails++; } \
} while (0)

/* 起一个绑定到 socketpair 一端的服务，向另一端发原始 HTTP 请求并收回响。 */
static wal_http *g_h;

/* 暴露一个按 fd 处理单连接的测试入口（实现里把 handle_conn 包一层）。 */
extern void whttp_handle_fd(wal_http *h, int fd);

static char *roundtrip(const char *req, size_t *out_n) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return NULL;
    if (write(sv[1], req, strlen(req)) < 0) { close(sv[0]); close(sv[1]); return NULL; }
    shutdown(sv[1], SHUT_WR);
    whttp_handle_fd(g_h, sv[0]);
    close(sv[0]);
    static char buf[16384];
    ssize_t n = read(sv[1], buf, sizeof buf - 1);
    close(sv[1]);
    if (n < 0) n = 0;
    buf[n] = 0;
    if (out_n) *out_n = (size_t)n;
    return buf;
}

static const char *body_of(const char *http) {
    const char *p = strstr(http, "\r\n\r\n");
    return p ? p + 4 : http;
}

static char *b64(const unsigned char *in, size_t n, char *out) {
    static const char T[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        int pad = 0;
        if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8; else pad++;
        if (i + 2 < n) v |= (uint32_t)in[i + 2];      else pad++;
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = pad > 1 ? '=' : T[(v >> 6) & 63];
        out[o++] = pad ? '=' : T[v & 63];
    }
    out[o] = 0;
    return out;
}

int main(void) {
    setbuf(stdout, NULL);
    char dir[128];
    snprintf(dir, sizeof dir, "/tmp/walhttp-test-%d", (int)getpid());
    char db[200], objdir[200], webdir[200];
    snprintf(db, sizeof db, "%s/state.db", dir);
    snprintf(objdir, sizeof objdir, "%s/objects", dir);
    snprintf(webdir, sizeof webdir, "%s/web", dir);
    mkdir(dir, 0700);
    mkdir(webdir, 0700);
    char idxpath[260];
    snprintf(idxpath, sizeof idxpath, "%s/index.html", webdir);
    FILE *f = fopen(idxpath, "w");
    if (f) { fputs("<html>ui</html>", f); fclose(f); }

    wal_obj_store *obj = wobj_open(objdir);
    walsrv *srv = wsrv_open(&(walsrv_cfg){ db, obj, 32, 0, 0 });
    g_h = whttp_new(srv, webdir);
    CHECK(g_h != NULL, "构造 HTTP 处理对象（不监听端口）");

    char enc[128];
    unsigned char payload[40];
    char req[512];

    printf("== POST /records 经 JSON+base64 走完整写入路径 ==\n");
    for (uint32_t i = 0; i < 32; i++) payload[i] = (unsigned char)(i + 1);
    b64(payload, 16, enc);
    snprintf(req, sizeof req,
        "POST /records HTTP/1.1\r\nContent-Length: %zu\r\n\r\n"
        "{\"seq\":0,\"len\":16,\"body_b64\":\"%s\"}",
        strlen("{\"seq\":0,\"len\":16,\"body_b64\":\"\"}") + strlen(enc), enc);
    CHECK(strstr(body_of(roundtrip(req, NULL)), "\"result\":0") != NULL, "seq0 len16 通过");

    b64(payload, 32, enc);
    snprintf(req, sizeof req,
        "POST /records HTTP/1.1\r\n\r\n{\"seq\":1,\"len\":32,\"body_b64\":\"%s\"}", enc);
    CHECK(strstr(body_of(roundtrip(req, NULL)), "\"result\":0") != NULL, "seq1 len==32 通过");

    b64(payload, 33, enc);   /* 33 字节，超 cap */
    snprintf(req, sizeof req,
        "POST /records HTTP/1.1\r\n\r\n{\"seq\":2,\"len\":33,\"body_b64\":\"%s\"}", enc);
    CHECK(strstr(body_of(roundtrip(req, NULL)), "length-over-cap") != NULL, "len33 超长拒绝");

    b64(payload, 5, enc);
    snprintf(req, sizeof req,
        "POST /records HTTP/1.1\r\n\r\n{\"seq\":99,\"len\":5,\"body_b64\":\"%s\"}", enc);
    CHECK(strstr(body_of(roundtrip(req, NULL)), "seq-mismatch") != NULL, "跳号拒绝");

    printf("== GET 接口 ==\n");
    char *st = roundtrip("GET /stats HTTP/1.1\r\n\r\n", NULL);
    CHECK(st && strstr(body_of(st), "\"accepted\":2") != NULL, "stats 计数正确");
    char *sl = roundtrip("GET /status?limit=10 HTTP/1.1\r\n\r\n", NULL);
    CHECK(sl && strstr(body_of(sl), "\"reason\"") != NULL &&
          strstr(body_of(sl), "length-over-cap") != NULL, "status 含每条状态与原因");
    char *ui = roundtrip("GET / HTTP/1.1\r\n\r\n", NULL);
    CHECK(ui && strstr(ui, "200 OK") != NULL && strstr(body_of(ui), "<html>") != NULL,
          "前端页面返回 200 与 HTML");
    char *nf = roundtrip("GET /nope HTTP/1.1\r\n\r\n", NULL);
    CHECK(nf && strstr(nf, "404") != NULL, "未知路径 404");

    whttp_free(g_h);
    wsrv_close(srv);
    wobj_close(obj);
    if (fails) { printf("\nwalhttp: %d 项失败\n", fails); return 1; }
    printf("\nwalhttp: 全部断言通过\n");
    return 0;
}
