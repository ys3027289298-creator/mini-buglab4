#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "walobj.h"

typedef struct { char dir[512]; } local_ctx;

static char *join_path(local_ctx *c, const char *key, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s/%s", c->dir, key);
    if (n < 0 || (size_t)n >= cap) { errno = ENAMETOOLONG; return NULL; }
    return out;
}

static int local_put(void *ctx, const char *key, const void *buf, size_t n) {
    local_ctx *c = ctx;
    char path[600];
    if (!join_path(c, key, path, sizeof path)) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    const unsigned char *p = buf;
    size_t left = n;
    while (left) {
        ssize_t w = write(fd, p, left);
        if (w <= 0) { if (errno == EINTR) continue; close(fd); return -1; }
        p += w; left -= (size_t)w;
    }
    if (fsync(fd) != 0) { close(fd); return -1; }
    return close(fd);
}

static int local_get(void *ctx, const char *key, void *buf, size_t n) {
    local_ctx *c = ctx;
    char path[600];
    if (!join_path(c, key, path, sizeof path)) return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    unsigned char *p = buf;
    size_t left = n;
    while (left) {
        ssize_t r = read(fd, p, left);
        if (r == 0) { close(fd); errno = EIO; return -1; }   /* 短读即损坏对象 */
        if (r < 0) { if (errno == EINTR) continue; close(fd); return -1; }
        p += r; left -= (size_t)r;
    }
    return close(fd);
}

static int local_size(void *ctx, const char *key, size_t *n) {
    local_ctx *c = ctx;
    char path[600];
    if (!join_path(c, key, path, sizeof path)) return -1;
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    *n = (size_t)st.st_size;
    return 0;
}

static const wal_obj_ops local_ops = {
    .put = local_put, .get = local_get, .size = local_size,
};

wal_obj_store *wobj_open(const char *dir) {
    local_ctx *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    if (snprintf(c->dir, sizeof c->dir, "%s", dir) >= (int)sizeof c->dir) {
        free(c); errno = ENAMETOOLONG; return NULL;
    }
    if (mkdir(c->dir, 0700) != 0 && errno != EEXIST) { free(c); return NULL; }
    wal_obj_store *s = calloc(1, sizeof *s);
    if (!s) { free(c); return NULL; }
    s->ops = &local_ops;
    s->ctx = c;
    return s;
}

void wobj_close(wal_obj_store *s) {
    if (!s) return;
    free(s->ctx);
    free(s);
}

int wobj_put(wal_obj_store *s, const char *key, const void *buf, size_t n) {
    return s->ops->put(s->ctx, key, buf, n);
}
int wobj_get(wal_obj_store *s, const char *key, void *buf, size_t n) {
    return s->ops->get(s->ctx, key, buf, n);
}
int wobj_size(wal_obj_store *s, const char *key, size_t *n) {
    return s->ops->size(s->ctx, key, n);
}
