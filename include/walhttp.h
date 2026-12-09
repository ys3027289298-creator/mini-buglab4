#pragma once
#include "walsrv.h"

/* 极简 HTTP 接口（单线程事件循环，无第三方依赖）：
 *   GET  /status?limit=N   每条校验结果，JSON
 *   GET  /stats            通过/拒绝计数，JSON
 *   POST /records          JSON 或二进制帧，body 见 main 说明
 *   GET  /                 前端页面
 */
typedef struct wal_http wal_http;

wal_http *whttp_serve(walsrv *s, const char *web_dir, int port, int sig_fd);
void      whttp_stop(wal_http *h);

/* 进程内测试入口：不监听端口，用 socketpair 驱动单连接。 */
wal_http *whttp_new(walsrv *s, const char *web_dir);
void      whttp_free(wal_http *h);
void      whttp_handle_fd(wal_http *h, int fd);
