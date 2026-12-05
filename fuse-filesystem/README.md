# 实验五 · FUSE 用户态文件系统

本实验在 Linux 上使用 FUSE 2 和 `ddriver` 虚拟磁盘。任务一 `demo` 从磁盘的指定逻辑块读取文件名，并通过 `ls` 显示目录项。任务二与四项附加题均在同一套 `newfs` 实现上完成：涵盖目录和文件管理、跨块读写与链接持久化、CheckpointFS 版本检查点、VectorFS 语义检索以及 80 MiB 虚拟盘上的 MNIST 模型训练。

| 内容 | 代码与测试 |
| --- | --- |
| 任务一 `demo` | [FUSE 回调](fs/demo/src/main.c) · [测试镜像](fs/demo/tests/disk2) · [课程测试](fs/demo/tests/test.sh) |
| 任务二与扩展 `newfs` | [文件系统实现](fs/newfs/src/newfs.c) · [磁盘结构定义](fs/newfs/include/types.h) · [布局描述](fs/newfs/include/fs.layout) · [课程测试](fs/newfs/tests/test.sh) |
| 附加题 CheckpointFS 与 VectorFS | [CheckpointFS 实现](fs/newfs/src/checkpointfs.c) · [VectorFS 实现](fs/newfs/src/vectorfs.c) · [附加题框架说明](fs/newfs/bonus/README.md) |
| 附加题模型训练与报告 | [MNIST 训练脚本](fs/newfs/tests/mtrain/) · [附加题实验报告](docs/bonus-report.md) |
| 用户态虚拟磁盘 | [驱动源码](driver/user_ddriver/ddriver.c) |
| 课程参考资料 | [SimpleFS 示例](fs/simplefs/) · [工程模板](fs/template/) · [上游说明](UPSTREAM.md) · [GPL-3.0](LICENSE) |

## 环境与构建

使用 Linux、C 编译器、CMake 和 FUSE 2 开发库。构建前可在 Debian 或 Ubuntu 上准备 `build-essential`、`cmake`、`libfuse-dev` 和 `fuse`。实际挂载需要当前用户可访问 `/dev/fuse`，并能运行 `fusermount`。课程测试还需 Python 3；运行 MNIST 训练负载另需能导入 `torch`、`torchvision`、`numpy` 和 `tqdm` 的 Python 环境。

在本分支的 `fuse-filesystem/` 目录执行。两个 CMake 工程均从源码构建并链接用户态驱动，`newfs` 同时编译 `checkpointfs.c`、`vectorfs.c` 与 `bonus/src/` 下的辅助代码。

```bash
cmake -S fs/demo -B fs/demo/build
cmake --build fs/demo/build
cmake -S fs/newfs -B fs/newfs/build
cmake --build fs/newfs/build
```

## 任务一 · 从磁盘读出目录项

`demo` 打开 `$HOME/ddriver`。驱动的 I/O 单位为 512 B，文件系统逻辑块为 1 KiB。`readdir` 从 `500 × 1024` 字节处发起两次读取，取出以 NUL 结尾的文件名。`getattr` 为根目录和该文件返回属性。

在临时目录中复制并修改镜像，挂载后确认 `ls` 输出 `example.txt`。示例只写该镜像副本。

```bash
test_home=$(mktemp -d)
mkdir "$test_home/mnt"
cp fs/demo/tests/disk2 "$test_home/ddriver"
printf 'example.txt\0' | dd of="$test_home/ddriver" bs=1024 seek=500 conv=notrunc status=none

HOME="$test_home" fs/demo/build/demo "$test_home/mnt"
ls "$test_home/mnt"
fusermount -u "$test_home/mnt"
```

## 任务二与附加题一 · 扩展文件系统与持久化

`newfs` 默认使用 4 MiB 虚拟磁盘，同时支持用于模型训练的 80 MiB 虚拟磁盘。首次挂载新镜像时，建立超级块、inode 位图、数据位图、inode 表和数据区，根目录使用 inode 0。

| 区域 | 4 MiB 盘逻辑块号 | 80 MiB 盘逻辑块号 | 用途 |
| --- | --- | --- | --- |
| 超级块 | 0 | 0 | 魔数、布局、根目录 inode 编号 |
| inode 位图 | 1 | 1 | 记录已分配的 inode |
| 数据块位图 | 2 | 2–11 | 记录已分配的数据块 |
| inode 表 | 3–34 | 12–43 | 512 个 64 B 的 inode |
| 数据区 | 35–4095 | 44–81919 | 目录项、文件数据块、索引块与软链接目标 |

目录按需分配最多 6 个直接块，每块存放 7 条目录项（每目录上限 42 项）。普通文件使用 6 个直接块和 1 个二级间接块（每级索引块存 256 个 32 位块引用，单文件逻辑容量上限 64 MiB + 6 KiB），支持跨块读写、追加、截断、稀疏写入、硬链接（`link`）、软链接（`symlink`/`readlink`）、删除（`unlink`/`rmdir`）和重命名（`rename`）。运行时按需分配并缓存数据块，卸载时写回修改过的数据块、目录块、inode 表、位图和超级块，重挂载时校验并恢复这些结构，同时兼容旧版 4 MiB 镜像。

继续在同一终端执行。`--device` 指向另一张临时镜像。`-f` 让文件系统进程保持在前台模式，脚本将它放到后台并用 `wait` 等待卸载写回完成。

```bash
mount_newfs() {
    fs/newfs/build/newfs -f --device="$test_home/newfs.img" "$test_home/mnt" &
    newfs_pid=$!
    for attempt in $(seq 1 50); do
        mountpoint -q "$test_home/mnt" && return 0
        kill -0 "$newfs_pid" 2>/dev/null || return 1
        sleep 0.1
    done
    return 1
}

mount_newfs &&
mkdir "$test_home/mnt/docs" &&
printf 'hello newfs\n' > "$test_home/mnt/docs/notes.txt" &&
ls "$test_home/mnt/docs" &&
fusermount -u "$test_home/mnt" &&
wait "$newfs_pid" &&
mount_newfs &&
cat "$test_home/mnt/docs/notes.txt" &&
fusermount -u "$test_home/mnt" &&
wait "$newfs_pid"
```

卸载重挂载后应读回 `hello newfs`。确认已卸载后，可删除 `test_home` 所指的临时目录。

## 附加题二与三 · CheckpointFS 与 VectorFS

`newfs` 在启动时通过 `bonus_register` 接入附加题路径路由：

- **CheckpointFS**（[checkpointfs.c](fs/newfs/src/checkpointfs.c)）：`create` 复用普通文件读写分段复制出独立 inode；`restore` 先将历史版本独立复制为新检查点，再通过 `unlink` 与 `link` 将工作路径硬链接到新分支 inode，保证历史检查点只读不变而新分支与工作文件共享写入。
- **VectorFS**（[vectorfs.c](fs/newfs/src/vectorfs.c)）：在 `/.search/<query>` 下提供动态语义检索，递归遍历 `/documents` 后按余弦相似度降序（同分按相对路径排序）返回前 10 项指向 `../../documents/<相对路径>` 的虚拟软链接；普通写入、截断、改名和删除会自动使检索缓存失效。

附加题验收脚本会在 `fs/newfs/tests/.lab5-test-*` 下自动编译并使用独立临时磁盘与挂载点运行，结束后自动卸载并清理，不触碰 `$HOME/ddriver`。在 `fuse-filesystem/` 目录执行：

```bash
bash fs/newfs/tests/test.sh checkpoint
bash fs/newfs/tests/test.sh vector
bash fs/newfs/tests/test.sh all
```

## 附加题四 · 在 newfs 上训练 MNIST 模型

归档已收录指导书配套的 `mtrain` 脚本（[fs/newfs/tests/mtrain/](fs/newfs/tests/mtrain/)）。创建 80 MiB 虚拟盘镜像并挂载 `newfs` 后，可在挂载点内生成 10 个训练分片和 10 个测试分片、使用 PyTorch CPU 训练 TinyVGG（两轮各 5 个 epoch，测试准确率由 93.13% 提升至 95.00%），并在卸载重挂载后重新评估权重并核对全部 21 个文件的 SHA-256。完整复现命令与实测记录见[附加题实验报告](docs/bonus-report.md)。

## 课程测试

任务一的课程脚本会把随机文件名写入测试镜像 `disk2`，挂载后检查 `ls` 输出。任务二选择 `N`（基础功能）或 `E`（含读写与拷贝的进阶测试）时，脚本会调用 `ddriver -r` 清空 `$HOME/ddriver`，并用 `umount` 卸载文件系统。

在 Git 检出的 `fuse-filesystem/` 目录执行。以下命令使用当前提交的临时副本，并为测试准备独立的虚拟磁盘。

```bash
course_workspace=$(mktemp -d)
git -C .. archive HEAD fuse-filesystem | tar -x -C "$course_workspace"
mkdir "$course_workspace/demo-home" "$course_workspace/newfs-home"
cd "$course_workspace/fuse-filesystem"

(
    cd fs/demo/tests
    env HOME="$course_workspace/demo-home" bash test.sh
)

env HOME="$course_workspace/newfs-home" DDRIVER_TYPE=u \
    PATH="$PWD/driver/user_ddriver/bin:$PATH" bash fs/newfs/tests/test.sh
# 出现提示后输入 N（基础测试）或 E（进阶测试）

bash fs/newfs/tests/test.sh all
```

若任务二报 `ddriver: command not found`，检查 `PATH` 是否包含本副本的 `driver/user_ddriver/bin`。清盘失败会让前面用例分配的 inode 留在镜像中，造成位图检查失败。

## 验证结果

2026-12-05 在 Linux 5.15、FUSE 2.9.9 环境中，用当前归档源码的独立副本与临时镜像实际挂载并复跑了全部课程测试；MNIST 模型训练与重挂载校验结果同步记录于实验报告。

| 任务 | 测评结果 | 验证内容 |
| --- | --- | --- |
| `demo` | `Test Pass!!!` | 读取第 500 个逻辑块，挂载后的 `ls` 显示随机写入的文件名，并正常卸载 |
| `newfs`（`N` 基础测试） | `Score: 30/30` | 挂载、创建多级目录和空文件、列目录、卸载后重挂载，以及 inode 和数据块位图检查 |
| `newfs`（`E` 进阶测试） | `Score: 34/34` | 基础测试全部项目，叠加文件内容读写（`rw`）与文件拷贝（`cp`） |
| `newfs`（`all` 附加题验收） | `PASS: all`（25/25 步） | 跨块读写、硬链接与覆盖重命名、CheckpointFS 创建/恢复/分支共享写、VectorFS 排序/软链接/缓存失效，以及重挂载持久化 |
| MNIST 模型训练（80 MiB 盘） | 评估 95.00%，21/21 文件 SHA-256 一致 | 首轮 5 epoch（93.13%）与续训 5 epoch（95.00%），重挂载后权重评估与 20 个分片 + `model.pth` 校验 |

## 报告与来源

- 四项附加题的实现说明、验收截图和 MNIST 训练复现步骤见[附加题实验报告](docs/bonus-report.md)。
- `newfs` 未实现崩溃恢复（依赖正常卸载写回元数据与脏块）。
- 课程代码源自 HITSZ [用户态文件系统实验框架](https://gitee.com/ftutorials/user-land-filesystem)。从[实验总览](../README.md)可查看本分支收录的其他四项实验。
