/* 任务一：挂载后执行 ls，从虚拟磁盘读出根目录里唯一的文件名。 */
#define _XOPEN_SOURCE 700

#define FUSE_USE_VERSION 26
#include "stdio.h"
#include "fuse.h"
#include "../include/ddriver.h"
#include <linux/fs.h>
#include "pwd.h"
#include "unistd.h"
#include "string.h"
#include <errno.h>
#include <stdlib.h>

#define DEMO_DEFAULT_PERM        0777


/* 本例的超级块只存在内存中。挂载时记下设备信息，读目录时用它计算位置。 */
struct demo_super
{
    int     driver_fd;  /* 驱动打开磁盘后返回的文件描述符，-1 表示未打开 */

    int     sz_io;      /* 驱动一次读写的字节数 */
    int     sz_disk;    /* 磁盘容量大小，单位B */
    int     sz_blks;    /* 逻辑块大小，单位B */
};

/* 目录项是目录里的一条记录；任务一的记录只包含文件名。 */
struct demo_dentry
{
    char    fname[128];
}; 

struct demo_super super = { .driver_fd = -1 };

#define DEVICE_NAME "ddriver"

/*
 * FUSE 挂载后调用这个初始化回调，后续的 ls 共用这里打开的磁盘。
 * 挂载目录只是访问入口，文件系统的实际内容仍保存在虚拟磁盘文件中。
 */
static void* demo_mount(struct fuse_conn_info * conn_info){
    (void)conn_info;
    char device_path[4096];
    /* 测评把名字写到 ~/ddriver，这里也要打开同一张盘。 */
    const char *home = getenv("HOME");
    if (!home || !*home) home = getpwuid(getuid())->pw_dir;
    snprintf(device_path, sizeof(device_path), "%s/" DEVICE_NAME, home);
    super.driver_fd = ddriver_open(device_path);
    if (super.driver_fd < 0) {
        fprintf(stderr, "打开虚拟磁盘失败：%d\n", super.driver_fd);
        exit(EXIT_FAILURE);
    }

    /*
     * I/O 块是驱动单次读写的单位，本实验为 512 B；逻辑块是文件系统管理空间的单位。
     * 任务一规定两个 I/O 块组成一个逻辑块，因此这里得到 1024 B，不能混用两种块号。
     */
    ddriver_ioctl(super.driver_fd, IOC_REQ_DEVICE_IO_SZ, &super.sz_io);
    ddriver_ioctl(super.driver_fd, IOC_REQ_DEVICE_SIZE, &super.sz_disk);
    super.sz_blks = 2 * super.sz_io;

    return 0;
}

/* demo 只读盘，卸载时关闭设备即可。 */
static void demo_umount(void* p){
    (void)p;
    ddriver_close(super.driver_fd);
    super.driver_fd = -1;
}

/* 测评会换文件名，存放位置固定在逻辑块号 500 的开头。 */
static int demo_read_dentry(struct demo_dentry *dentry)
{
    char block[1024];
    if (super.sz_io != 512 || super.sz_blks != sizeof(block))
        return -EIO;
    /* seek 接收字节偏移。块号从 0 开始，块 500 的起点就是 500 × 1024 = 512000。 */
    if (ddriver_seek(super.driver_fd, 500 * super.sz_blks, SEEK_SET) < 0)
        return -EIO;

    /*
     * 两次读取分别从 block[0] 和 block[512] 开始填，拼成完整的逻辑块。
     * 驱动读取后会推进磁盘位置，不必再次 seek；少读或读取失败都返回 I/O 错误，
     * 避免把未填满的缓冲区误当成有效目录项。
     */
    for (int i = 0; i < super.sz_blks; i += super.sz_io) {
        if (ddriver_read(super.driver_fd, block + i, super.sz_io) != super.sz_io)
            return -EIO;
    }
    /* 目录项放在块的开头，只拷贝结构体所占的 128 B，不把整个 1024 B 写入小结构体。 */
    memcpy(dentry, block, sizeof(*dentry));
    /* 名字接下来会作为 C 字符串使用，末尾补 '\0' 可避免读取数组外的字节。 */
    dentry->fname[sizeof(dentry->fname) - 1] = '\0';
    return 0;
}

/*
 * ls 请 FUSE 列出目录时，会进入这个函数。
 * 本任务只列根目录的一个名字，不处理目录分页，因此未使用 path、offset 和 fi。
 */
static int demo_readdir(const char* path, void* buf, fuse_fill_dir_t filler, off_t offset, struct fuse_file_info* fi)
{
    (void)path;
    (void)offset;
    (void)fi;
    struct demo_dentry dentry;
    int ret = demo_read_dentry(&dentry);
    if (ret < 0)
        return ret;
    /*
     * filler 是 FUSE 提供的函数：每调用一次，就向 buf 登记一个名字，由 FUSE 返回给 ls。
     * 这里不直接打印文件名；属性参数传 NULL，文件类型等信息由 getattr 回调提供。
     */
    filler(buf, dentry.fname, NULL, 0);
    return 0;
}

/*
 * FUSE 也会按路径询问文件属性，例如 ls -l 需要知道它是目录还是普通文件。
 * path 相对于挂载的文件系统：宿主机上的 tests/mnt 对应这里的根路径 "/"。
 */
static int demo_getattr(const char* path, struct stat *stbuf)
{
    memset(stbuf, 0, sizeof(*stbuf));
    if(strcmp(path, "/") == 0) {
        stbuf->st_mode = DEMO_DEFAULT_PERM | S_IFDIR;  /* 把权限和目录类型一起写入 st_mode */
        stbuf->st_nlink = 2;  /* 本 demo 返回的目录链接计数，不表示要额外列出两个文件 */
    } else {
        struct demo_dentry dentry;
        int ret = demo_read_dentry(&dentry);
        if (ret < 0)
            return ret;
        /* 例如路径是 "/ball"，盘上只存 "ball"。跳过 '/' 后仍不匹配，就报告文件不存在。 */
        if (path[0] != '/' || strcmp(path + 1, dentry.fname) != 0)
            return -ENOENT;
        stbuf->st_mode = DEMO_DEFAULT_PERM | S_IFREG;            /* 返回普通文件类型及访问权限 */
        stbuf->st_nlink = 1;
    }
    stbuf->st_uid = getuid();
    stbuf->st_gid = getgid();
    stbuf->st_blksize = super.sz_blks;
    return 0;
}

/* 回调表把 FUSE 操作与实现函数关联起来，FUSE 收到请求后自动调用相应函数。 */
static struct fuse_operations ops = {
	.init = demo_mount,
	.destroy = demo_umount,
	.getattr = demo_getattr,
	.readdir = demo_readdir,
};

int main(int argc, char *argv[])
{
    int ret = 0;
    /* 命令行参数包含挂载目录等选项；fuse_main 负责挂载并处理请求，卸载后才返回。 */
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
    ret = fuse_main(args.argc, args.argv, &ops, NULL);
    fuse_opt_free_args(&args);
    return ret;
}
