#ifndef NEWFS_TYPES_H
#define NEWFS_TYPES_H

#include <stdint.h>

/*
 * 文件名缓冲区的字节数，包含末尾的 '\0'，所以名字最多占 127 字节。
 * 这里保存单个名字，如 file0，而不是 /dir/file0 这样的完整路径。
 * 中文的 UTF-8 编码通常一个字占多个字节，因此不能按 127 个汉字理解。
 */
#define MAX_NAME_LEN 128

/* 文件系统的逻辑块大小；驱动一次 IO 为 512B，一个逻辑块需要两次 IO。 */
#define NEWFS_BLOCK_SIZE 1024

/* inode 编号范围为 0～511，根目录占用编号 0；普通文件和目录都需要 inode。 */
#define NEWFS_INODE_COUNT 512

/* 目录只用直接块，普通文件还有一个二级间接块。 */
#define NEWFS_DIRECT_COUNT 6
#define NEWFS_INDEX_COUNT (NEWFS_BLOCK_SIZE / sizeof(uint32_t))
#define NEWFS_FILE_BLOCKS (NEWFS_DIRECT_COUNT + NEWFS_INDEX_COUNT * NEWFS_INDEX_COUNT)
#define NEWFS_MAX_FILE_SIZE (NEWFS_FILE_BLOCKS * NEWFS_BLOCK_SIZE)
#define NEWFS_DEFAULT_DISK_SIZE (4 * 1024 * 1024)
#define NEWFS_MODEL_DISK_SIZE (80 * 1024 * 1024)
#define NEWFS_MAX_DISK_BLOCKS (NEWFS_MODEL_DISK_SIZE / NEWFS_BLOCK_SIZE)
#define NEWFS_MAX_MAP_BLOCKS (NEWFS_MAX_DISK_BLOCKS / (NEWFS_BLOCK_SIZE * 8))

/* 512 个 inode × 每个 64B = 32768B，恰好占 32 个 1024B 逻辑块。 */
#define NEWFS_INODE_BLOCKS 32

/*
 * 超级块、inode 位图、数据位图各占 1 块，所以 inode 区从第 3 块开始。
 * 再跳过 32 块 inode 区，数据区就从第 35 个逻辑块开始。
 * 这是“块号”，乘 NEWFS_BLOCK_SIZE 后才得到磁盘中的字节偏移。
 * 若改变 inode 数量或结构大小，要一起检查上述块数、挂载布局和 fs.layout。
 */
#define NEWFS_INODE_START(map_blocks) (2 + (map_blocks))
#define NEWFS_DATA_START(map_blocks) (NEWFS_INODE_START(map_blocks) + NEWFS_INODE_BLOCKS)

/* 命令行选项的保存位置，由 main 中的 fuse_opt_parse 填写。 */
struct custom_options {
    char *device; /* --device=路径；为 NULL 时由驱动选择当前用户的默认虚拟磁盘。 */
};

/*
 * 后缀 _d 表示这份结构会写入磁盘，下次挂载时还要按相同格式读回来。
 * 超级块相当于磁盘的“区域说明表”，保存格式标记和五个区域的位置。
 * 所有 offset 都是从整盘开头计算的字节偏移，所有 blks 都是逻辑块数。
 * uint32_t 固定占 4 字节；磁盘结构不保存运行时的指针或驱动 fd。
 */
struct newfs_super_d {
    uint32_t magic;                         /* 与 NEWFS_MAGIC 对照，判断是否已初始化。 */
    uint32_t blk_size;                      /* 逻辑块大小，当前固定为 1024B。 */
    uint32_t sb_offset, sb_blks;             /* 超级块区：从字节 0 开始，占 1 块。 */
    uint32_t ino_map_offset, ino_map_blks;   /* inode 位图：从字节 1024 开始，占 1 块。 */
    uint32_t data_map_offset, data_map_blks; /* 数据位图：4 MiB 盘占 1 块，80 MiB 盘占 10 块。 */
    uint32_t ino_offset, ino_blks;          /* inode 区紧跟数据位图，占 32 块。 */
    uint32_t data_offset, data_blks;        /* 数据区使用剩余空间。 */
    uint32_t root_ino, max_inodes;          /* 根 inode 编号为 0；inode 总数上限为 512。 */
};

/*
 * inode 描述一个文件本身；文件名放在父目录的目录项里，不保存在 inode 中。
 * 该结构固定占 64B，一个逻辑块放 16 个；newfs.c 中用静态断言检查这个大小。
 * 编号为 ino 的 inode 存在 ino_offset + ino * sizeof(struct newfs_inode_d) 处。
 */
struct newfs_inode_d {
    uint32_t ino;                       /* inode 编号，也是内存 inodes 数组的下标。 */
    uint32_t type;                      /* S_IFDIR、S_IFREG 或 S_IFLNK。 */
    union {
        uint32_t dir_count;             /* 目录中的有效子项数。 */
        uint32_t indirect;              /* 文件二级间接块引用。 */
    };
    uint32_t block_count;               /* 已分配块数，包含文件的索引块。 */
    /*
     * direct[b] 保存第 b 个块在“数据区内”的相对编号，不是整盘块号或内存地址。
     * 其磁盘字节偏移 = data_offset + direct[b] * NEWFS_BLOCK_SIZE。
     * 目录的前 block_count 项保存原始编号。普通文件和软链接的引用统一加 1，
     * 使 0 能表示未分配的块，也保留了相对编号 0 作为实际可用的数据块。
     */
    uint32_t direct[NEWFS_DIRECT_COUNT]; /* 最多 6 个直接块，使用范围由 block_count 决定。 */
    int64_t atime, mtime;               /* 访问、修改时间；以秒计，取当前时间或 utimens 给定的值。 */
    uint32_t size;                      /* 普通文件字节数或软链接目标长度。 */
    uint32_t nlink;                     /* 非目录 inode 的引用计数，旧版空文件的值为 0。 */
};

/*
 * 目录项表示“这个名字对应哪个 inode”，保存在父目录的数据块里。
 * 例如 /a/file0 中，a 目录的一条目录项保存名字 file0 和它的 inode 编号。
 * 类型等属性再从该编号对应的 inode 读取；此结构不保存内存指针。
 */
struct newfs_dentry_d {
    char name[MAX_NAME_LEN]; /* 以 '\0' 结尾的单个文件名，最多 127 字节。 */
    uint32_t ino;           /* 子文件或子目录的 inode 编号，不是父目录编号。 */
};

/*
 * 目录项大小为 128 + 4 = 132B，整数除法得到每块最多放 7 项。
 * 每块剩余的 100B 不再放目录项，写回时补零，避免一条目录项跨逻辑块存放。
 * 因此一个目录最多保存 6 × 7 = 42 项，且不创建 . 和 .. 两个特殊项。
 */
#define NEWFS_DENTRY_PER_BLOCK (NEWFS_BLOCK_SIZE / sizeof(struct newfs_dentry_d))

struct newfs_data_block {
    union {
        uint32_t refs[NEWFS_INDEX_COUNT];
        char bytes[NEWFS_BLOCK_SIZE];
    };
    int dirty;
};

/*
 * 这份超级块只在内存中使用，把驱动状态和已经读入的文件系统信息放在一起。
 * 挂载时从磁盘恢复位图、inode 表和目录项，创建/查询时访问这些内存缓存。
 * 卸载时分别写回 disk、位图、inode 和目录数据，不把整个 newfs_super 原样写盘。
 */
struct newfs_super {
    int fd;                       /* ddriver_open 返回的描述符；-1 表示当前未打开磁盘。 */
    int io_size, disk_size;        /* 驱动的对齐单位和磁盘容量。 */
    struct newfs_super_d disk;     /* 磁盘超级块的内存副本，保存各区域偏移和大小。 */
    /*
     * 每张位图占 1024B。位值 0 表示空闲，1 表示已分配。
     * 编号 i 对应 map[i / 8] 的第 i % 8 位；inode_map 的 i 是 inode 编号，
     * data_map 的 i 则是数据区相对块号。扫描只到实际 inode/数据块数量为止。
     */
    uint8_t inode_map[NEWFS_BLOCK_SIZE];
    uint8_t data_map[NEWFS_MAX_MAP_BLOCKS * NEWFS_BLOCK_SIZE];
    uint32_t next_data;            /* 下次扫描数据位图的起点。释放低编号块时回退。 */
    struct newfs_data_block *blocks[NEWFS_MAX_DISK_BLOCKS];
    /* inodes[ino] 缓存编号为 ino 的 inode；是否已分配由 inode_map 判断。 */
    struct newfs_inode_d inodes[NEWFS_INODE_COUNT];
    /*
     * entries[父目录inode编号][该目录内的子项序号]，每个目录预留 42 个内存位置。
     * 只有前 inodes[父目录编号].dir_count 项有效；普通文件不使用这一行。
     * 子项序号 / 7 得到它在 direct 中的块下标，子项序号 % 7 得到块内位置。
     * 这里预留数组只是占用内存，不代表磁盘已分配 42 个目录项或 6 个数据块。
     */
    struct newfs_dentry_d entries[NEWFS_INODE_COUNT]
                                [NEWFS_DIRECT_COUNT * NEWFS_DENTRY_PER_BLOCK];
};

#endif
