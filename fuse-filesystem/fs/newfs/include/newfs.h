#ifndef NEWFS_H
#define NEWFS_H

/* 使用 FUSE 2.6 的接口声明，让 fuse.h 与下面的回调函数签名一致。 */
#define FUSE_USE_VERSION 26
#include <fuse.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "ddriver.h"
#include "types.h"

/* 写进超级块的格式标记，用于识别由 newfs 初始化过的磁盘。 */
#define NEWFS_MAGIC 0x4e465335

/* 八进制 0777 表示所有者、同组用户和其他用户都可读、写、执行。 */
#define NEWFS_DEFAULT_PERM 0777

/*
 * 除 init/destroy 的特殊原型外，下面的操作成功返回 0，失败返回负的 errno，
 * 例如 -ENOENT 表示找不到路径，-EEXIST 表示重名，-ENOSPC 表示容量不足。
 * FUSE 回调中的 path 从本文件系统的根开始。访问挂载目录下的 a/file0 时，传入 /a/file0。
 */

/* 打开 device 指定的虚拟盘，由 newfs_init 调用。 */
int newfs_mount(const char *device);

/* 写回磁盘并关闭驱动，由 newfs_destroy 调用。 */
int newfs_umount(void);

/*
 * FUSE 在挂载时调用 .init。它的返回值用来传递私有数据。
 * 本实现用全局变量保存状态，所以挂载成功时返回 NULL。失败时打印原因并退出进程。
 */
void *newfs_init(struct fuse_conn_info *conn);

/*
 * FUSE 在卸载时调用 .destroy。返回类型是 void，写盘出错时通过终端输出报告。
 */
void newfs_destroy(void *data);

/* mkdir 的回调。mode 是上层请求的权限，本实现统一使用默认权限。 */
int newfs_mkdir(const char *path, mode_t mode);

/* touch 创建空文件时可走这个回调。dev 用于创建设备文件，本实验的普通文件用不到它。 */
int newfs_mknod(const char *path, mode_t mode, dev_t dev);

/* 把路径对应的属性填入 st，供 stat、ls -l 等操作使用。 */
int newfs_getattr(const char *path, struct stat *st);

/*
 * 通过 filler 向 FUSE 的缓冲区 buf 交付目录里的名字。
 * offset 是目录项的数组下标。fi 是文件打开信息，本实现未使用。
 */
int newfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                  off_t offset, struct fuse_file_info *fi);

/* 更新时间。tv 为 NULL 时两项均取当前时间，指定时间时只保存秒。 */
int newfs_utimens(const char *path, const struct timespec tv[2]);

int newfs_read(const char *path, char *buf, size_t size, off_t offset,
               struct fuse_file_info *fi);
int newfs_write(const char *path, const char *buf, size_t size, off_t offset,
                struct fuse_file_info *fi);
int newfs_truncate(const char *path, off_t size);
int newfs_unlink(const char *path);
int newfs_rmdir(const char *path);
int newfs_link(const char *source, const char *target);
int newfs_rename(const char *source, const char *target);

#endif
