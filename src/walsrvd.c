#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "walobj.h"
#include "walsrv.h"
#include "walhttp.h"

static int g_sigfd[2];
static void on_term(int sig) {
    (void)sig;
    unsigned char x = 1;
    ssize_t r = write(g_sigfd[1], &x, 1);   /* 异步信号安全；信号里无法处理失败，有意忽略 */
    (void)r;
}

static void usage(const char *p) {
    fprintf(stderr,
        "usage: %s --db <sqlite> --obj <dir> --web <dir>"
        " [--cap 32..4096] [--port N] [--rotate N] [--start-seq N]\n", p);
}

int main(int argc, char **argv) {
    const char *db = NULL, *objdir = NULL, *web = NULL;
    uint32_t cap = 32, port = 8080, rotate = 0, start_seq = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--db") && i + 1 < argc) db = argv[++i];
        else if (!strcmp(argv[i], "--obj") && i + 1 < argc) objdir = argv[++i];
        else if (!strcmp(argv[i], "--web") && i + 1 < argc) web = argv[++i];
        else if (!strcmp(argv[i], "--cap") && i + 1 < argc) cap = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rotate") && i + 1 < argc) rotate = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--start-seq") && i + 1 < argc) start_seq = (uint32_t)atoi(argv[++i]);
        else { usage(argv[0]); return 2; }
    }
    if (!db || !objdir || !web) { usage(argv[0]); return 2; }

    wal_obj_store *obj = wobj_open(objdir);
    if (!obj) { perror("wobj_open"); return 1; }
    walsrv_cfg cfg = { db, obj, cap, rotate, start_seq };
    walsrv *srv = wsrv_open(&cfg);
    if (!srv) { fprintf(stderr, "wsrv_open failed\n"); return 1; }

    if (pipe(g_sigfd) != 0) { perror("pipe"); return 1; }
    fcntl(g_sigfd[1], F_SETFL, O_NONBLOCK);
    signal(SIGINT, on_term);
    signal(SIGTERM, on_term);
    signal(SIGPIPE, SIG_IGN);
    fprintf(stderr, "walsrvd: cap=%u port=%u db=%s obj=%s\n",
            cap, port, db, objdir);
    wal_http *h = whttp_serve(srv, web, (int)port, g_sigfd[0]);
    whttp_stop(h);
    wsrv_close(srv);
    wobj_close(obj);
    return 0;
}
