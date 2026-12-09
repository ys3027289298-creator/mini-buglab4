#pragma once
#include <stddef.h>

/* 对象存储抽象：日志段以对象为单位整体写入。
 * 这里给本地文件系统实现，换成 S3/OSS 时只需另写一个 wal_obj_ops。 */
typedef struct wal_obj_store wal_obj_store;

typedef struct wal_obj_ops {
    int  (*put)(void *ctx, const char *key, const void *buf, size_t n);
    int  (*get)(void *ctx, const char *key, void *buf, size_t n);   /* 精确读 n 字节 */
    int  (*size)(void *ctx, const char *key, size_t *n);
} wal_obj_ops;

struct wal_obj_store {
    const wal_obj_ops *ops;
    void *ctx;
};

/* 打开本地目录型对象存储，dir 不存在会创建 */
wal_obj_store *wobj_open(const char *dir);
void           wobj_close(wal_obj_store *s);
/* 经 ops 表的通用调用 */
int  wobj_put(wal_obj_store *s, const char *key, const void *buf, size_t n);
int  wobj_get(wal_obj_store *s, const char *key, void *buf, size_t n);
int  wobj_size(wal_obj_store *s, const char *key, size_t *n);
