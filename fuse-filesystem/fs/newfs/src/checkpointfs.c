#include "checkpointfs.h"
#include "bonus.h"
#include "newfs.h"

#include <errno.h>
#include <string.h>

static void parent_path(const char *path, char *parent)
{
    strcpy(parent, path);
    char *slash = strrchr(parent, '/');
    if (slash == parent)
        slash[1] = '\0';
    else
        *slash = '\0';
}

static int work_path(const char *source, char path[CHECKPOINTFS_PATH_MAX])
{
    CHECK(normalize_path(source, path, CHECKPOINTFS_PATH_MAX));

    /* 控制请求只能指定普通工作文件，内部检查点由本模块自己寻址。 */
    const size_t length = sizeof(CHECKPOINTFS_STORAGE_DIR) - 1;
    if (strncmp(path, CHECKPOINTFS_STORAGE_DIR, length) == 0 &&
        (path[length] == '/' || path[length] == '\0'))
        return -ENOENT;
    return 0;
}

static int file_stat(const char *path, struct stat *st)
{
    CHECK(newfs_getattr(path, st));
    return S_ISREG(st->st_mode) ? 0 : -EISDIR;
}

static int copy_file(const char *source, const char *target)
{
    struct stat st;
    CHECK(file_stat(source, &st));
    CHECK(newfs_mknod(target, S_IFREG | 0644, 0));

    char buf[4096];
    struct fuse_file_info fi = {0};
    off_t offset = 0;
    int ret;
    while (offset < st.st_size) {
        off_t remaining = st.st_size - offset;
        size_t chunk = remaining < (off_t)sizeof(buf) ? (size_t)remaining : sizeof(buf);
        int bytes_read = newfs_read(source, buf, chunk, offset, &fi);
        if (bytes_read <= 0) {
            ret = bytes_read < 0 ? bytes_read : -EIO;
            goto discard;
        }

        int written = 0;
        while (written < bytes_read) {
            int bytes_written = newfs_write(target, buf + written,
                                            (size_t)(bytes_read - written),
                                            offset + written, &fi);
            if (bytes_written <= 0) {
                ret = bytes_written < 0 ? bytes_written : -EIO;
                goto discard;
            }
            written += bytes_written;
        }
        offset += bytes_read;
    }
    return 0;

discard:
    newfs_unlink(target);
    return ret;
}

int checkpointfs_create(const char *source, const char *id)
{
    char work[CHECKPOINTFS_PATH_MAX];
    char target[CHECKPOINTFS_PATH_MAX];
    char directory[CHECKPOINTFS_PATH_MAX];
    CHECK(work_path(source, work));
    CHECK(checkpointfs_path(work, id, target, sizeof(target)));
    parent_path(target, directory);

    struct stat st;
    int ret = newfs_getattr(directory, &st);
    if (ret == -ENOENT) {
        CHECK(file_stat(work, &st));
        CHECK(newfs_mkdir(directory, 0755));
    } else {
        CHECK(ret);
        if (!S_ISDIR(st.st_mode))
            return -ENOTDIR;
    }
    return copy_file(work, target);
}

int checkpointfs_copy(const char *source, const char *source_id, const char *target_id)
{
    char historical[CHECKPOINTFS_PATH_MAX];
    char target[CHECKPOINTFS_PATH_MAX];
    CHECK(checkpointfs_path(source, source_id, historical, sizeof(historical)));
    CHECK(checkpointfs_path(source, target_id, target, sizeof(target)));
    return copy_file(historical, target);
}

int checkpointfs_restore(const char *source, const char *hist_id, const char *new_id)
{
    char work[CHECKPOINTFS_PATH_MAX];
    char target[CHECKPOINTFS_PATH_MAX];
    struct stat st;
    CHECK(work_path(source, work));
    CHECK(file_stat(work, &st));
    CHECK(checkpointfs_path(work, new_id, target, sizeof(target)));
    CHECK(checkpointfs_copy(work, hist_id, new_id));

    /* 历史内容完整复制后，才切换工作路径的链接。 */
    CHECK(newfs_unlink(work));
    return newfs_link(target, work);
}
