/*
 * newfs 通过 FUSE 提供目录、文件与链接操作，并支持重挂载。
 * 名字存在父目录的目录项（dentry）里，目录项里的编号指向 inode。
 * inode 记录对象的类型、时间和数据块位置。两张位图分别记录哪些 inode 和数据块已被占用。
 * 挂载时从盘上恢复这些记录，运行时在内存中修改，正常卸载时统一写回。
 */
#define _XOPEN_SOURCE 700
#include "newfs.h"
#include "bonus.h"
#include <limits.h>
#include <stddef.h>

/* 一次挂载共用一套内存状态。fd 是打开磁盘后得到的编号，-1 表示没打开。 */
static struct newfs_super super = {.fd = -1};
static struct custom_options options;

/* inode 按固定长度连续存盘。结构体大小变了就让编译报错，避免磁盘和代码的算式对不上。 */
_Static_assert(sizeof(struct newfs_inode_d) == 64, "inode must be 64 bytes");

/*
 * disk_io 接收字节偏移和字节数。write_mode 为 0 时读盘，为 1 时写盘。
 * 文件系统用 1024 B 的逻辑块组织布局，驱动每次只能读写对齐的 512 B。
 * 例如从偏移 510 写 4 B，本轮写前一块的最后 2 B，下一轮写后一块的最前 2 B。
 */
static int disk_io(int offset, void *data, int size, int write_mode)
{
    char block[512];
    char *bytes = data;
    if (offset < 0 || size < 0 || offset > super.disk_size - size)
        return -EINVAL;
    while (size > 0) {
        /* start 是当前 I/O 块的起点，skip 是块内偏移，count 是本轮实际处理的字节数。 */
        int start = offset / super.io_size * super.io_size;
        int skip = offset - start;
        int count = super.io_size - skip;
        if (count > size) count = size;
        /* 只写块的一部分时，先读旧块保留其余字节。整块覆盖时可以省掉这次读。 */
        if (!write_mode || skip != 0 || count != super.io_size) {
            if (ddriver_seek(super.fd, start, SEEK_SET) < 0 ||
                ddriver_read(super.fd, block, super.io_size) != super.io_size)
                return -EIO;
        }
        if (write_mode) {
            memcpy(block + skip, bytes, count);
            /* 刚才的读可能已把驱动的读写位置推进到下一块，写之前要回到本块开头。 */
            if (ddriver_seek(super.fd, start, SEEK_SET) < 0 ||
                ddriver_write(super.fd, block, super.io_size) != super.io_size)
                return -EIO;
        } else {
            memcpy(bytes, block + skip, count);
        }
        offset += count;
        bytes += count;
        size -= count;
    }
    return 0;
}

/*
 * 位图用一位记录一个编号：0 表示空闲，1 表示占用。
 * 每字节有 8 位。编号 10 在 map[1] 的第 2 位，因为 10 ÷ 8 商 1、余 2。
 * 位从 0 数起，1u << 2 只在第 2 位为 1，按位与即可检查这一位。
 * limit 是实际可分配的编号数，位图末尾多出来的位不用。
 */
static int bit_is_set(const uint8_t *map, uint32_t i)
{
    return map[i / 8] & (1u << (i % 8));
}

static int alloc_bit(uint8_t *map, uint32_t first, uint32_t limit)
{
    for (uint32_t i = first; i < limit; i++) {
        if (!bit_is_set(map, i)) {
            /* 只把找到的这一位置为 1，保留同一字节中的其余位。 */
            map[i / 8] |= 1u << (i % 8);
            return i;
        }
    }
    return -ENOSPC;
}

static void free_bit(uint8_t *map, int i)
{
    /* 掩码在目标位置为 0，其余位置为 1。按位与后只清掉目标位。 */
    map[i / 8] &= ~(1u << (i % 8));
}

static int alloc_data(void)
{
    int block = alloc_bit(super.data_map, super.next_data, super.disk.data_blks);
    if (block >= 0) super.next_data = block + 1;
    return block;
}

static void free_data(uint32_t block)
{
    free_bit(super.data_map, block);
    free(super.blocks[block]);
    super.blocks[block] = NULL;
    if (block < super.next_data) super.next_data = block;
}

static int valid_ref(uint32_t ref)
{
    return ref > 0 && ref <= super.disk.data_blks &&
           bit_is_set(super.data_map, ref - 1);
}

static int load_block(uint32_t ref, struct newfs_data_block **result)
{
    if (!valid_ref(ref)) return -EIO;
    uint32_t block = ref - 1;
    if (!super.blocks[block]) {
        struct newfs_data_block *cached = malloc(sizeof(*cached));
        if (!cached) return -ENOMEM;
        int ret = disk_io(super.disk.data_offset + block * NEWFS_BLOCK_SIZE,
                          cached->bytes, NEWFS_BLOCK_SIZE, 0);
        if (ret < 0) {
            free(cached);
            return ret;
        }
        cached->dirty = 0;
        super.blocks[block] = cached;
    }
    *result = super.blocks[block];
    return 0;
}

static int alloc_file_block(struct newfs_inode_d *node, uint32_t *ref,
                            struct newfs_data_block **result)
{
    struct newfs_data_block *cached = calloc(1, sizeof(*cached));
    if (!cached) return -ENOMEM;
    int block = alloc_data();
    if (block < 0) {
        free(cached);
        return block;
    }
    cached->dirty = 1;
    super.blocks[block] = cached;
    node->block_count++;
    *ref = block + 1;
    *result = cached;
    return 0;
}

static void free_file_block(struct newfs_inode_d *node, uint32_t *ref)
{
    if (!*ref) return;
    free_data(*ref - 1);
    *ref = 0;
    node->block_count--;
}

static int file_block(struct newfs_inode_d *node, uint32_t logical, int allocate,
                      struct newfs_data_block **result)
{
    struct newfs_data_block *root = NULL, *leaf = NULL;
    int new_root = 0, new_leaf = 0, ret;
    uint32_t *ref;
    *result = NULL;
    if (logical < NEWFS_DIRECT_COUNT) {
        ref = &node->direct[logical];
    } else {
        logical -= NEWFS_DIRECT_COUNT;
        if (!node->indirect && !allocate) return 0;
        new_root = !node->indirect;
        ret = new_root ? alloc_file_block(node, &node->indirect, &root)
                       : load_block(node->indirect, &root);
        if (ret < 0) return ret;
        ref = &root->refs[logical / NEWFS_INDEX_COUNT];
        if (!*ref && !allocate) return 0;
        new_leaf = !*ref;
        ret = new_leaf ? alloc_file_block(node, ref, &leaf) : load_block(*ref, &leaf);
        if (ret < 0) goto rollback;
        if (new_leaf) root->dirty = 1;
        ref = &leaf->refs[logical % NEWFS_INDEX_COUNT];
    }
    if (*ref) return load_block(*ref, result);
    if (!allocate) return 0;
    ret = alloc_file_block(node, ref, result);
    if (ret == 0) {
        if (leaf) leaf->dirty = 1;
        return 0;
    }
rollback:
    if (new_leaf && leaf) free_file_block(node, &root->refs[logical / NEWFS_INDEX_COUNT]);
    if (new_root) free_file_block(node, &node->indirect);
    return ret;
}

static uint32_t blocks_for_size(uint32_t size)
{
    return (size + NEWFS_BLOCK_SIZE - 1) / NEWFS_BLOCK_SIZE;
}

/* 挂载时载入索引块，日后截断和删除可以直接遍历索引，数据块只在读写时加载。 */
static int load_file_index(struct newfs_inode_d *node)
{
    uint32_t limit = blocks_for_size(node->size), count = 0;
    for (uint32_t i = 0; i < NEWFS_DIRECT_COUNT; i++) {
        if (!node->direct[i]) continue;
        if (i >= limit || !valid_ref(node->direct[i])) return -EIO;
        count++;
    }
    if (node->indirect) {
        struct newfs_data_block *root;
        int ret = load_block(node->indirect, &root);
        if (ret < 0) return ret;
        count++;
        for (uint32_t i = 0; i < NEWFS_INDEX_COUNT; i++) {
            if (!root->refs[i]) continue;
            struct newfs_data_block *leaf;
            ret = load_block(root->refs[i], &leaf);
            if (ret < 0) return ret;
            count++;
            for (uint32_t j = 0; j < NEWFS_INDEX_COUNT; j++) {
                if (!leaf->refs[j]) continue;
                if (NEWFS_DIRECT_COUNT + i * NEWFS_INDEX_COUNT + j >= limit ||
                    !valid_ref(leaf->refs[j])) return -EIO;
                count++;
            }
        }
    }
    return count == node->block_count ? 0 : -EIO;
}

static void drop_file_blocks(struct newfs_inode_d *node, uint32_t keep)
{
    for (uint32_t i = keep; i < NEWFS_DIRECT_COUNT; i++)
        free_file_block(node, &node->direct[i]);
    if (!node->indirect) return;

    struct newfs_data_block *root = super.blocks[node->indirect - 1];
    int have_leaves = 0;
    for (uint32_t i = 0; i < NEWFS_INDEX_COUNT; i++) {
        if (!root->refs[i]) continue;
        uint32_t first = NEWFS_DIRECT_COUNT + i * NEWFS_INDEX_COUNT;
        if (first + NEWFS_INDEX_COUNT <= keep) {
            have_leaves = 1;
            continue;
        }
        struct newfs_data_block *leaf = super.blocks[root->refs[i] - 1];
        int have_data = 0;
        for (uint32_t j = 0; j < NEWFS_INDEX_COUNT; j++) {
            if (!leaf->refs[j]) continue;
            if (first + j < keep) have_data = 1;
            else free_file_block(node, &leaf->refs[j]);
        }
        if (have_data) {
            leaf->dirty = 1;
            have_leaves = 1;
        } else {
            free_file_block(node, &root->refs[i]);
            root->dirty = 1;
        }
    }
    if (!have_leaves) free_file_block(node, &node->indirect);
}

static int sync_file_blocks(void)
{
    for (uint32_t i = 0; i < super.disk.data_blks; i++) {
        struct newfs_data_block *block = super.blocks[i];
        if (!block || !block->dirty) continue;
        int ret = disk_io(super.disk.data_offset + i * NEWFS_BLOCK_SIZE,
                          block->bytes, NEWFS_BLOCK_SIZE, 1);
        if (ret < 0) return ret;
        block->dirty = 0;
    }
    return 0;
}

static void clear_block_cache(void)
{
    for (uint32_t i = 0; i < super.disk.data_blks; i++) {
        free(super.blocks[i]);
        super.blocks[i] = NULL;
    }
}

/*
 * 把目录项在内存数组和磁盘数据区之间来回搬运。
 * 例如目录有 8 项，第一个块存前 7 项，第二个块存剩下的 1 项，写盘时补零。
 */
static int sync_directories(int write_mode)
{
    for (int ino = 0; ino < NEWFS_INODE_COUNT; ino++) {
        if (!(super.inode_map[ino / 8] & (1u << (ino % 8)))) continue;
        struct newfs_inode_d *dir = &super.inodes[ino];
        if (dir->type != S_IFDIR) continue;
        for (unsigned int b = 0; b < dir->block_count; b++) {
            /* direct[b] 存的是数据区内的编号。编号 0 对应数据区的第一块，当前整盘块号是 35。 */
            unsigned int relative = dir->direct[b];
            if (relative >= super.disk.data_blks ||
                !(super.data_map[relative / 8] & (1u << (relative % 8))))
                return -EIO;
            /* 每块最多放 7 条完整目录项。比如 b = 1 时，从数组下标 7 开始。 */
            unsigned int first = b * NEWFS_DENTRY_PER_BLOCK;
            unsigned int count = dir->dir_count > first ? dir->dir_count - first : 0;
            if (count > NEWFS_DENTRY_PER_BLOCK) count = NEWFS_DENTRY_PER_BLOCK;
            char block[NEWFS_BLOCK_SIZE] = {0};
            int size = count * sizeof(struct newfs_dentry_d);
            if (write_mode) memcpy(block, &super.entries[ino][first], size);
            int ret = disk_io(super.disk.data_offset + relative * NEWFS_BLOCK_SIZE,
                              block, sizeof(block), write_mode);
            if (ret < 0) return ret;
            if (!write_mode) memcpy(&super.entries[ino][first], block, size);
        }
        /* 读回的名字要有字符串结束符，名字指向的 inode 也要在有效范围内且已经分配。 */
        if (!write_mode) {
            for (unsigned int i = 0; i < dir->dir_count; i++) {
                struct newfs_dentry_d *entry = &super.entries[ino][i];
                if (!memchr(entry->name, '\0', MAX_NAME_LEN) ||
                    entry->ino >= NEWFS_INODE_COUNT ||
                    !(super.inode_map[entry->ino / 8] & (1u << (entry->ino % 8))))
                    return -EIO;
            }
        }
    }
    return 0;
}

/* 只查父目录下的直接子项，返回目录项在父目录中的位置。 */
static int find_entry(int parent, const char *name)
{
    struct newfs_inode_d *dir = &super.inodes[parent];
    if (dir->type != S_IFDIR) return -ENOTDIR;
    for (unsigned int i = 0; i < dir->dir_count; i++) {
        struct newfs_dentry_d *entry = &super.entries[parent][i];
        if (!strcmp(entry->name, name)) return i;
    }
    return -ENOENT;
}

/* 查找 /a/b/c 时，从根目录开始逐段找 a、b、c。每找到一段，就用它的编号继续找下一段。 */
static int lookup(const char *path)
{
    char copy[PATH_MAX], *save;
    int ino = super.disk.root_ino;
    if (super.fd < 0) return -EIO;
    if (!path || path[0] != '/') return -EINVAL;
    if (strlen(path) >= sizeof(copy)) return -ENAMETOOLONG;
    /* strtok_r 会插入 '\0' 来分段，所以先复制路径。"/" 没有要查找的名字，直接返回根的编号。 */
    strcpy(copy, path);
    for (char *name = strtok_r(copy, "/", &save); name;
         name = strtok_r(NULL, "/", &save)) {
        if (strlen(name) >= MAX_NAME_LEN) return -ENAMETOOLONG;
        int position = find_entry(ino, name);
        if (position < 0) return position;
        ino = super.entries[ino][position].ino;
    }
    /* 末尾的 '/' 表示要进入目录，不能当成访问普通文件。 */
    if (path[strlen(path) - 1] == '/' && super.inodes[ino].type != S_IFDIR)
        return -ENOTDIR;
    return ino;
}

/*
 * 首次初始化和正常卸载都用这套写回顺序：
 * 先写保存名字的目录数据，再写引用这些块的 inode，最后写占用记录和布局。
 */
static int sync_metadata(void)
{
    int ret = sync_file_blocks();
    if (ret < 0) return ret;
    ret = sync_directories(1);
    if (ret < 0) return ret;
    ret = disk_io(super.disk.ino_offset, super.inodes, sizeof(super.inodes), 1);
    if (ret < 0) return ret;
    ret = disk_io(super.disk.ino_map_offset, super.inode_map, sizeof(super.inode_map), 1);
    if (ret < 0) return ret;
    ret = disk_io(super.disk.data_map_offset, super.data_map,
                  super.disk.data_map_blks * NEWFS_BLOCK_SIZE, 1);
    if (ret < 0) return ret;
    return disk_io(0, &super.disk, sizeof(super.disk), 1);
}

/* 挂载先读超级块。magic 是磁盘格式的标记，识别到本格式才从已有布局恢复。 */
int newfs_mount(const char *device)
{
    if (super.fd >= 0) return -EBUSY;
    memset(&super, 0, sizeof(super));
    super.fd = ddriver_open((char *)device);
    if (super.fd < 0) return super.fd;
    int ret = -EIO;
    /* 两种盘共用 512 B 驱动接口，较大的盘需要更多数据位图块。 */
    if (ddriver_ioctl(super.fd, IOC_REQ_DEVICE_IO_SZ, &super.io_size) < 0 ||
        ddriver_ioctl(super.fd, IOC_REQ_DEVICE_SIZE, &super.disk_size) < 0 ||
        super.io_size != 512 ||
        (super.disk_size != NEWFS_DEFAULT_DISK_SIZE && super.disk_size != NEWFS_MODEL_DISK_SIZE))
        goto fail;
    uint32_t total = super.disk_size / NEWFS_BLOCK_SIZE;
    uint32_t map_blocks = (total + NEWFS_BLOCK_SIZE * 8 - 1) / (NEWFS_BLOCK_SIZE * 8);
    struct newfs_super_d layout = {
        .magic = NEWFS_MAGIC, .blk_size = NEWFS_BLOCK_SIZE,
        .sb_offset = 0, .sb_blks = 1,
        .ino_map_offset = NEWFS_BLOCK_SIZE, .ino_map_blks = 1,
        .data_map_offset = 2 * NEWFS_BLOCK_SIZE, .data_map_blks = map_blocks,
        .ino_offset = NEWFS_INODE_START(map_blocks) * NEWFS_BLOCK_SIZE,
        .ino_blks = NEWFS_INODE_BLOCKS,
        .data_offset = NEWFS_DATA_START(map_blocks) * NEWFS_BLOCK_SIZE,
        .data_blks = total - NEWFS_DATA_START(map_blocks),
        .root_ino = 0, .max_inodes = NEWFS_INODE_COUNT
    };
    ret = disk_io(0, &super.disk, sizeof(super.disk), 0);
    if (ret < 0) goto fail;
    if (super.disk.magic != NEWFS_MAGIC) {
        super.disk = layout;
        /* 空盘也要有根目录，占用 inode 位图的第 0 位。根目录还没有子项，暂时用不到数据块。 */
        super.inode_map[0] = 1;
        super.inodes[0] = (struct newfs_inode_d) {
            .ino = 0, .type = S_IFDIR, .atime = time(NULL), .mtime = time(NULL)
        };
        ret = sync_metadata();
    } else {
        /* 先确认盘上布局和当前代码一致，再按盘上记录的偏移读位图和 inode 表。 */
        if (memcmp(&super.disk, &layout, sizeof(layout))) {
            ret = -EINVAL;
            goto fail;
        }
        ret = disk_io(super.disk.ino_map_offset, super.inode_map, sizeof(super.inode_map), 0);
        if (ret < 0) goto fail;
        ret = disk_io(super.disk.data_map_offset, super.data_map,
                      map_blocks * NEWFS_BLOCK_SIZE, 0);
        if (ret < 0) goto fail;
        ret = disk_io(super.disk.ino_offset, super.inodes, sizeof(super.inodes), 0);
        if (ret < 0) goto fail;
        /* 只检查已经分配的 inode。目录项总数还要装得进它已经占用的数据块。 */
        for (int i = 0; i < NEWFS_INODE_COUNT; i++) {
            if (!bit_is_set(super.inode_map, i)) continue;
            struct newfs_inode_d *node = &super.inodes[i];
            if (node->ino != (unsigned int)i ||
                (node->type != S_IFDIR && node->type != S_IFREG && node->type != S_IFLNK) ||
                node->block_count > super.disk.data_blks ||
                (node->type == S_IFDIR &&
                 (node->block_count > NEWFS_DIRECT_COUNT ||
                  node->block_count != (node->dir_count + NEWFS_DENTRY_PER_BLOCK - 1) /
                                       NEWFS_DENTRY_PER_BLOCK)) ||
                (node->type != S_IFDIR && node->size > NEWFS_MAX_FILE_SIZE)) {
                ret = -EIO;
                goto fail;
            }
            if (node->type != S_IFDIR) {
                ret = load_file_index(node);
                if (ret < 0) goto fail;
                /* 基础版的空普通文件还没有记录链接计数。 */
                if (!node->nlink) node->nlink = 1;
            }
        }
        if (!(super.inode_map[0] & 1) || super.inodes[0].type != S_IFDIR) {
            ret = -EIO;
            goto fail;
        }
        /* 两张位图和 inode 表齐备后，才知道哪些目录存在，以及该去哪里读它们的名字。 */
        ret = sync_directories(0);
    }
    if (ret == 0) return 0;
fail:
    /* 只用确认过的布局清理，避免损坏镜像中的块数被当成数组长度。 */
    if (super.disk.data_blks <= NEWFS_MAX_DISK_BLOCKS) clear_block_cache();
    ddriver_close(super.fd);
    super.fd = -1;
    return ret;
}

/* 先尝试写回，再关闭设备。两步都失败时，优先返回写回的错误。 */
int newfs_umount(void)
{
    if (super.fd < 0) return -EINVAL;
    int ret = sync_metadata();
    int close_ret = ddriver_close(super.fd);
    clear_block_cache();
    super.fd = -1;
    return ret < 0 ? ret : close_ret;
}

/* 解析父目录和最后一段名字。路径本身的存在性由操作决定。 */
static int resolve_parent(const char *path, struct newfs_dentry_d *entry)
{
    char parent_path[PATH_MAX];
    if (!path || path[0] != '/') return -EINVAL;
    if (strlen(path) >= sizeof(parent_path)) return -ENAMETOOLONG;
    strcpy(parent_path, path);
    size_t len = strlen(parent_path);
    /* 去掉末尾的 '/' 再找最后一个名字。单独的 "/" 是已经存在的根目录。 */
    while (len > 1 && parent_path[len - 1] == '/') parent_path[--len] = '\0';
    if (len == 1) return -EBUSY;
    char *name = strrchr(parent_path, '/') + 1;
    /* 名字数组要给 '\0' 留一字节。必做部分也不建立 "." 和 ".." 两种目录项。 */
    if (strlen(name) >= MAX_NAME_LEN) return -ENAMETOOLONG;
    if (!strcmp(name, ".") || !strcmp(name, "..")) return -EINVAL;
    strcpy(entry->name, name);
    /* 先保存名字再截断。/ball 的父路径要保留为 "/"，/box/ball 的父路径是 "/box"。 */
    if (name == parent_path + 1) parent_path[1] = '\0';
    else name[-1] = '\0';
    return lookup(parent_path);
}

/* 原有 0、7、14… 项时，添加子项还需要给父目录再分一块。 */
static int insert_entry(int parent, const struct newfs_dentry_d *entry)
{
    struct newfs_inode_d *dir = &super.inodes[parent];
    if (dir->dir_count >= NEWFS_DIRECT_COUNT * NEWFS_DENTRY_PER_BLOCK)
        return -ENOSPC;
    if (dir->dir_count % NEWFS_DENTRY_PER_BLOCK == 0) {
        int block = alloc_data();
        if (block < 0) return block;
        dir->direct[dir->block_count++] = block;
    }
    super.entries[parent][dir->dir_count++] = *entry;
    dir->mtime = time(NULL);
    return 0;
}

static void remove_entry(int parent, uint32_t position)
{
    struct newfs_inode_d *dir = &super.inodes[parent];
    struct newfs_dentry_d *entries = super.entries[parent];
    dir->dir_count--;
    memmove(&entries[position], &entries[position + 1],
            (dir->dir_count - position) * sizeof(*entries));
    memset(&entries[dir->dir_count], 0, sizeof(*entries));
    if (dir->dir_count % NEWFS_DENTRY_PER_BLOCK == 0) {
        uint32_t block = --dir->block_count;
        free_data(dir->direct[block]);
        dir->direct[block] = 0;
    }
    dir->mtime = time(NULL);
}

/* mkdir 和 mknod 先分配 inode，再把名字和编号一起存进父目录。 */
static int create_node(const char *path, uint32_t type)
{
    struct newfs_dentry_d entry = {0};
    int parent = resolve_parent(path, &entry);
    if (parent < 0) return parent == -EBUSY ? -EEXIST : parent;
    int ret = find_entry(parent, entry.name);
    if (ret != -ENOENT) return ret >= 0 ? -EEXIST : ret;
    int ino = alloc_bit(super.inode_map, 0, NEWFS_INODE_COUNT);
    if (ino < 0) return ino;
    entry.ino = ino;
    ret = insert_entry(parent, &entry);
    if (ret < 0) {
        free_bit(super.inode_map, ino);
        return ret;
    }
    super.inodes[ino] = (struct newfs_inode_d) {
        .ino = ino, .type = type, .nlink = 1, .atime = time(NULL), .mtime = time(NULL)
    };
    return ino;
}

/* mkdir 传入目录类型。权限由 getattr 统一返回，所以这里不使用 mode。 */
int newfs_mkdir(const char *path, mode_t mode)
{
    (void)mode;
    int ret = create_node(path, S_IFDIR);
    return ret < 0 ? ret : 0;
}

/* touch 创建新文件时可走这个入口。本实验这里只接受普通文件。 */
int newfs_mknod(const char *path, mode_t mode, dev_t dev)
{
    (void)dev;
    if (!S_ISREG(mode)) return -EINVAL;
    int ret = create_node(path, S_IFREG);
    return ret < 0 ? ret : 0;
}

/* stat 和 ls -l 会查询这里。lookup 根据路径找到 inode，再把类型、大小和时间等填进 st。 */
int newfs_getattr(const char *path, struct stat *st)
{
    int ino = lookup(path);
    if (ino < 0) return ino;
    struct newfs_inode_d *node = &super.inodes[ino];
    memset(st, 0, sizeof(*st));
    st->st_ino = ino + 1;
    /* st_mode 既要有目录或普通文件的类型位，也要有权限位。 */
    st->st_mode = node->type | NEWFS_DEFAULT_PERM;
    st->st_nlink = node->nlink;
    if (node->type == S_IFDIR) {
        st->st_nlink = 2;
        for (uint32_t i = 0; i < node->dir_count; i++) {
            if (super.inodes[super.entries[ino][i].ino].type == S_IFDIR)
                st->st_nlink++;
        }
    }
    st->st_uid = getuid();
    st->st_gid = getgid();
    /* st_size 填有效目录项的总字节数，空文件为 0。st_blocks 填已分配的空间，每 512 B 算 1。 */
    st->st_size = node->type == S_IFDIR
                ? node->dir_count * sizeof(struct newfs_dentry_d) : node->size;
    st->st_blksize = NEWFS_BLOCK_SIZE;
    st->st_blocks = node->block_count * (NEWFS_BLOCK_SIZE / 512);
    st->st_atime = node->atime;
    /* 这个简化版只保存访问时间和修改时间，用 mtime 同时作为 ctime 的显示值。 */
    st->st_mtime = st->st_ctime = node->mtime;
    return 0;
}

/* filler 由 FUSE 提供。每调用一次就把一个子项的名字放进结果缓冲区。 */
int newfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                  off_t offset, struct fuse_file_info *fi)
{
    (void)fi;
    if (offset < 0) return -EINVAL;
    int ino = lookup(path);
    if (ino < 0) return ino;
    struct newfs_inode_d *dir = &super.inodes[ino];
    if (dir->type != S_IFDIR) return -ENOTDIR;
    /* 前两个位置保留给 . 和 ..，它们不占用磁盘上的目录空间。 */
    if (offset == 0 && filler(buf, ".", NULL, 1)) return 0;
    if (offset <= 1 && filler(buf, "..", NULL, 2)) return 0;
    for (off_t i = offset < 2 ? 2 : offset; i < dir->dir_count + 2; i++) {
        const struct newfs_dentry_d *entry = &super.entries[ino][i - 2];
        if (filler(buf, entry->name, NULL, i + 1)) break;
    }
    return 0;
}

/* 对已有文件执行 touch 时，只修改时间，沿用原有的 inode 编号。 */
int newfs_utimens(const char *path, const struct timespec tv[2])
{
    int ino = lookup(path);
    if (ino < 0) return ino;
    int64_t now = time(NULL);
    /* tv[0] 是访问时间，tv[1] 是修改时间。UTIME_OMIT 保留原值，UTIME_NOW 用当前时间。 */
    if (!tv || tv[0].tv_nsec != UTIME_OMIT)
        super.inodes[ino].atime = !tv || tv[0].tv_nsec == UTIME_NOW ? now : tv[0].tv_sec;
    if (!tv || tv[1].tv_nsec != UTIME_OMIT)
        super.inodes[ino].mtime = !tv || tv[1].tv_nsec == UTIME_NOW ? now : tv[1].tv_sec;
    return 0;
}

static int regular_file(const char *path)
{
    int ino = lookup(path);
    if (ino < 0) return ino;
    if (super.inodes[ino].type == S_IFDIR) return -EISDIR;
    return super.inodes[ino].type == S_IFREG ? ino : -ELOOP;
}

static int newfs_open(const char *path, struct fuse_file_info *fi)
{
    (void)fi;
    int ino = regular_file(path);
    return ino < 0 ? ino : 0;
}

static int newfs_opendir(const char *path, struct fuse_file_info *fi)
{
    (void)fi;
    int ino = lookup(path);
    if (ino < 0) return ino;
    return super.inodes[ino].type == S_IFDIR ? 0 : -ENOTDIR;
}

static int newfs_access(const char *path, int mask)
{
    /* getattr 对所有 inode 返回 0777，所以任何有效掩码都允许访问现有对象。 */
    (void)mask;
    int ino = lookup(path);
    return ino < 0 ? ino : 0;
}

static int read_bytes(struct newfs_inode_d *node, char *buf, size_t size, off_t offset)
{
    if (offset < 0) return -EINVAL;
    if (offset >= node->size) return 0;
    size_t remaining = node->size - offset;
    if (size > remaining) size = remaining;
    size_t done = 0;
    while (done < size) {
        uint32_t position = offset + done;
        size_t skip = position % NEWFS_BLOCK_SIZE;
        size_t count = NEWFS_BLOCK_SIZE - skip;
        if (count > size - done) count = size - done;
        struct newfs_data_block *block;
        int ret = file_block(node, position / NEWFS_BLOCK_SIZE, 0, &block);
        if (ret < 0) return done ? (int)done : ret;
        if (block) memcpy(buf + done, block->bytes + skip, count);
        else memset(buf + done, 0, count);
        done += count;
    }
    return done;
}

static int write_bytes(struct newfs_inode_d *node, const char *buf, size_t size, off_t offset)
{
    if (offset < 0) return -EINVAL;
    if (size == 0) return 0;
    if (offset >= (off_t)NEWFS_MAX_FILE_SIZE) return -EFBIG;
    if (size > NEWFS_MAX_FILE_SIZE - offset) size = NEWFS_MAX_FILE_SIZE - offset;
    size_t done = 0;
    while (done < size) {
        uint32_t position = offset + done;
        size_t skip = position % NEWFS_BLOCK_SIZE;
        size_t count = NEWFS_BLOCK_SIZE - skip;
        if (count > size - done) count = size - done;
        struct newfs_data_block *block;
        int ret = file_block(node, position / NEWFS_BLOCK_SIZE, 1, &block);
        if (ret < 0) {
            if (!done) return ret;
            break;
        }
        memcpy(block->bytes + skip, buf + done, count);
        block->dirty = 1;
        done += count;
    }
    if (offset + (off_t)done > node->size) node->size = offset + done;
    node->mtime = time(NULL);
    return done;
}

int newfs_read(const char *path, char *buf, size_t size, off_t offset,
               struct fuse_file_info *fi)
{
    (void)fi;
    int ino = regular_file(path);
    if (ino < 0) return ino;
    return read_bytes(&super.inodes[ino], buf, size, offset);
}

int newfs_write(const char *path, const char *buf, size_t size, off_t offset,
                struct fuse_file_info *fi)
{
    int ino = regular_file(path);
    if (ino < 0) return ino;
    struct newfs_inode_d *node = &super.inodes[ino];
    if (fi && (fi->flags & O_APPEND)) offset = node->size;
    return write_bytes(node, buf, size, offset);
}

int newfs_truncate(const char *path, off_t size)
{
    int ino = regular_file(path);
    if (ino < 0) return ino;
    if (size < 0) return -EINVAL;
    if (size > (off_t)NEWFS_MAX_FILE_SIZE) return -EFBIG;
    struct newfs_inode_d *node = &super.inodes[ino];
    if (size < node->size) {
        uint32_t tail = size % NEWFS_BLOCK_SIZE;
        if (tail) {
            struct newfs_data_block *last;
            int ret = file_block(node, size / NEWFS_BLOCK_SIZE, 0, &last);
            if (ret < 0) return ret;
            if (last) {
                memset(last->bytes + tail, 0, NEWFS_BLOCK_SIZE - tail);
                last->dirty = 1;
            }
        }
        drop_file_blocks(node, blocks_for_size(size));
    }
    node->size = size;
    node->mtime = time(NULL);
    return 0;
}

/* 只有最后一个文件名消失时才回收 inode。目录在移除前已确认没有子项。 */
static void drop_node(uint32_t ino)
{
    struct newfs_inode_d *node = &super.inodes[ino];
    if (node->type != S_IFDIR) {
        if (--node->nlink) return;
        drop_file_blocks(node, 0);
    }
    memset(node, 0, sizeof(*node));
    free_bit(super.inode_map, ino);
}

static int remove_node(const char *path, int directory)
{
    struct newfs_dentry_d name = {0};
    int parent = resolve_parent(path, &name);
    if (parent < 0) return parent;
    int position = find_entry(parent, name.name);
    if (position < 0) return position;
    uint32_t ino = super.entries[parent][position].ino;
    struct newfs_inode_d *node = &super.inodes[ino];
    if (directory && node->type != S_IFDIR) return -ENOTDIR;
    if (!directory && node->type == S_IFDIR) return -EISDIR;
    if (directory && node->dir_count) return -ENOTEMPTY;
    remove_entry(parent, position);
    drop_node(ino);
    return 0;
}

int newfs_unlink(const char *path)
{
    return remove_node(path, 0);
}

int newfs_rmdir(const char *path)
{
    return remove_node(path, 1);
}

int newfs_link(const char *source, const char *target)
{
    int ino = lookup(source);
    if (ino < 0) return ino;
    struct newfs_inode_d *node = &super.inodes[ino];
    if (node->type == S_IFDIR) return -EPERM;
    struct newfs_dentry_d entry = {.ino = ino};
    int parent = resolve_parent(target, &entry);
    if (parent < 0) return parent == -EBUSY ? -EEXIST : parent;
    int ret = find_entry(parent, entry.name);
    if (ret != -ENOENT) return ret >= 0 ? -EEXIST : ret;
    ret = insert_entry(parent, &entry);
    if (ret < 0) return ret;
    node->nlink++;
    return 0;
}

static int contains_directory(uint32_t ancestor, uint32_t candidate)
{
    if (ancestor == candidate) return 1;
    const struct newfs_inode_d *dir = &super.inodes[ancestor];
    for (uint32_t i = 0; i < dir->dir_count; i++) {
        uint32_t child = super.entries[ancestor][i].ino;
        if (super.inodes[child].type == S_IFDIR && contains_directory(child, candidate))
            return 1;
    }
    return 0;
}

int newfs_rename(const char *source, const char *target)
{
    struct newfs_dentry_d from = {0}, to = {0};
    int src_parent = resolve_parent(source, &from);
    if (src_parent < 0) return src_parent;
    int src_pos = find_entry(src_parent, from.name);
    if (src_pos < 0) return src_pos;
    int dst_parent = resolve_parent(target, &to);
    if (dst_parent < 0) return dst_parent;
    int dst_pos = find_entry(dst_parent, to.name);
    if (dst_pos < 0 && dst_pos != -ENOENT) return dst_pos;

    to.ino = super.entries[src_parent][src_pos].ino;
    int directory = super.inodes[to.ino].type == S_IFDIR;
    if (directory && contains_directory(to.ino, dst_parent)) return -EINVAL;
    if (dst_pos >= 0) {
        uint32_t replaced = super.entries[dst_parent][dst_pos].ino;
        if (replaced == to.ino) return 0;
        struct newfs_inode_d *node = &super.inodes[replaced];
        if (directory && node->type != S_IFDIR) return -ENOTDIR;
        if (!directory && node->type == S_IFDIR) return -EISDIR;
        if (directory && node->dir_count) return -ENOTEMPTY;
        super.entries[dst_parent][dst_pos].ino = to.ino;
        super.inodes[dst_parent].mtime = time(NULL);
        drop_node(replaced);
    } else if (src_parent == dst_parent) {
        super.entries[src_parent][src_pos] = to;
        super.inodes[src_parent].mtime = time(NULL);
        return 0;
    } else {
        int ret = insert_entry(dst_parent, &to);
        if (ret < 0) return ret;
    }
    remove_entry(src_parent, src_pos);
    return 0;
}

static int newfs_symlink(const char *target, const char *path)
{
    size_t length = strlen(target);
    if (!length) return -ENOENT;
    if (length >= PATH_MAX) return -ENAMETOOLONG;
    int ino = create_node(path, S_IFLNK);
    if (ino < 0) return ino;
    int ret = write_bytes(&super.inodes[ino], target, length, 0);
    if (ret == (int)length) return 0;
    newfs_unlink(path);
    return ret < 0 ? ret : -ENOSPC;
}

static int newfs_readlink(const char *path, char *buf, size_t size)
{
    int ino = lookup(path);
    if (ino < 0) return ino;
    if (super.inodes[ino].type != S_IFLNK || !size) return -EINVAL;
    size_t length = super.inodes[ino].size;
    if (length >= size) length = size - 1;
    int ret = read_bytes(&super.inodes[ino], buf, length, 0);
    if (ret < 0) return ret;
    if ((size_t)ret != length) return -EIO;
    buf[ret] = '\0';
    return 0;
}

static int newfs_fsync(const char *path, int data_only, struct fuse_file_info *fi)
{
    (void)path;
    (void)data_only;
    (void)fi;
    int ret = sync_metadata();
    if (ret < 0) return ret;
    return fsync(super.fd) < 0 ? -errno : 0;
}

void *newfs_init(struct fuse_conn_info *conn)
{
    (void)conn;
    int ret = newfs_mount(options.device);
    if (ret < 0) {
        fprintf(stderr, "挂载失败：%s\n", strerror(-ret));
        exit(EXIT_FAILURE);
    }
    return NULL;
}

void newfs_destroy(void *data)
{
    (void)data;
    int ret = newfs_umount();
    if (ret < 0) fprintf(stderr, "卸载写回失败：%s\n", strerror(-ret));
}

/* FUSE 用这张回调表找到各个操作对应的 C 函数。 */
static struct fuse_operations operations = {
    .init = newfs_init, .destroy = newfs_destroy,
    .mkdir = newfs_mkdir, .mknod = newfs_mknod,
    .getattr = newfs_getattr, .readdir = newfs_readdir,
    .utimens = newfs_utimens, .open = newfs_open, .opendir = newfs_opendir,
    .access = newfs_access, .read = newfs_read, .write = newfs_write,
    .truncate = newfs_truncate, .unlink = newfs_unlink, .rmdir = newfs_rmdir,
    .rename = newfs_rename, .link = newfs_link, .symlink = newfs_symlink,
    .readlink = newfs_readlink, .fsync = newfs_fsync
};

int main(int argc, char **argv)
{
    const struct fuse_opt spec[] = {
        {"--device=%s", offsetof(struct custom_options, device), 1},
        FUSE_OPT_END
    };
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
    /* --device 可指定另一张虚拟盘，默认用当前用户的 ~/ddriver。 */
    int ret = 1;
    if (fuse_opt_parse(&args, &options, spec, NULL) < 0) goto cleanup;
    /* -s 让 FUSE 一次只处理一个请求，避免两个请求交叉 seek 后读错位置，也避免同时改位图。 */
    if (fuse_opt_add_arg(&args, "-s") < 0 ||
        /* 虚拟搜索结果随文档修改即时变化，内核不能沿用旧的属性和路径查询结果。 */
        fuse_opt_add_arg(&args, "-ouse_ino,attr_timeout=0,entry_timeout=0,negative_timeout=0") < 0 ||
        bonus_register(&operations) < 0) goto cleanup;
    ret = fuse_main(args.argc, args.argv, &operations, NULL);
cleanup:
    fuse_opt_free_args(&args);
    free(options.device);
    return ret;
}
