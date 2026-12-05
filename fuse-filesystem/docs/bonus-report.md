# Lab 5 附加题实验报告

> 原始实验记录。文中的测试数据与校验值对应当时的环境与交付件；命令中的相对路径基于独立的 `user-land-filesystem` 仓库根目录，在当前归档中请在 `fuse-filesystem/` 目录下执行，完整说明见本目录的 [README](../README.md)。

实验日期为 2026 年 12 月 5 日。四项附加题在同一套 `newfs` 实现上完成，使用 Linux FUSE 和独立虚拟磁盘验证。官方 `all` 验收共通过 25 步。

## 一、扩展普通文件系统功能

普通文件支持跨块读写、追加、截断和稀疏写入。读取未分配的区间时返回零，截断释放超出文件末尾的块，并清零最后一个保留块中被截掉的字节。硬链接的目录项共享 inode，删除一个名称时只减少链接计数。删除最后一个名称后才回收文件数据块、索引块和 inode。重命名支持同目录改名、跨目录移动和覆盖。普通软链接在 inode 中记录目标字节长度，`readlink` 从数据块中返回目标路径。

inode 仍为 64 B，数据块为 1 KiB。普通文件使用 6 个直接引用和 1 个二级间接引用。每级索引块容纳 256 个 32 位块引用，单文件逻辑容量为 64 MiB + 6 KiB，实际可写空间受磁盘剩余块数限制。原 4 MiB 镜像使用原有布局，80 MiB 专用盘使用 10 个数据位图块。运行时按需分配并缓存数据块，写回时只刷出被修改的文件数据块和索引块。

实测一个 1,475,629 字节的文件跨越直接块和多个间接块，重挂载后 SHA-256 一致。用 `stat` 验证两个硬链接的 inode 相同、链接数为 2。另验证了覆盖重命名、相对软链接、目录移动、非空目录删除拒绝、稀疏写入、截断后扩展、磁盘写满返回 `ENOSPC`、回收块复用，以及旧版 4 MiB 镜像的读取与升级写入。

## 二、CheckpointFS

`create` 复用普通文件的创建、读取和写入，分段复制出独立 inode。复制失败时删除未完成的副本。`restore` 先把历史版本复制到新分支，再用 `unlink` 和 `link` 让工作路径指向新分支 inode。历史文件仍有自己的 inode。工作路径与新分支的链接计数为 2，从工作路径修改内容时，新分支同步变化。

官方测试覆盖尾块、重复 ID、不存在的历史版本、空文件和多次恢复。测试中通过 `ls -li` 观察到新分支的链接计数为 2，并用 `cat` 验证了分支内容。重挂载后再次核对了历史内容、新分支内容和 inode 关系。

## 三、VectorFS

`/.search/<query>` 使用 `getattr`、`readdir` 和 `readlink` 提供动态查询。读取并递归遍历 `/documents` 后，按余弦相似度降序排列，同分按文档相对路径排序，最多返回十项。每个结果是指向原文的相对软链接。普通写入、截断、改名和删除会使缓存失效。

官方测试确认查询结果 `1.000000__00` 的 `readlink` 输出为 `../../documents/a.txt`，经该链接读取原文得到 `aaaa`。嵌套文档也正确参与排序。修改、改名和删除文档后，检索即时反映变化。重挂载后可根据持久化文档再次检索。

```bash
bash fs/newfs/tests/test.sh all
```

![官方附加题验收终端输出节选](bonus-acceptance.png)

## 四、在 newfs 上训练 MNIST 模型

从本地 `origin/model`（`960b25e`）提取指导书配套的 `mtrain`，用 PyTorch 2.4.1 CPU 版和 torchvision 0.19.1 在 80 MiB FUSE 挂载点运行。训练脚本在挂载点生成 10 个训练分片和 10 个测试分片。样本分片 `scaled_mnist_train_0.pt` 为 1,007,654 字节，`model.pth` 为 26,652 字节。

首轮训练 5 个 epoch，第 5 个 epoch 的测试准确率为 93.13%。再次从已有权重训练 5 个 epoch，第 5 个 epoch 的测试准确率为 95.00%。权重 SHA-256 从 `ec70888a…` 变为 `a379e1d3…`，确认续训覆盖了模型文件。

正常卸载后用同一虚拟盘重新挂载。课程评估脚本读取了保存的权重和测试分片，得到测试损失 0.1978，准确率 95.00%。20 个分片及 `model.pth` 共 21 个文件的 SHA-256 与卸载前完全一致。

从仓库根目录复现。先准备能导入 `torch`、`torchvision`、`numpy` 和 `tqdm` 的 Python 环境。首次运行时，课程脚本会准备 MNIST 原始数据。

```bash
cmake -S fs/newfs -B fs/newfs/build
cmake --build fs/newfs/build

lab5_bin="$PWD/fs/newfs/build/newfs"
lab5_work=$(mktemp -d)
lab5_mnt="$lab5_work/mnt"
lab5_train="$lab5_work/mtrain"
mkdir "$lab5_mnt"
if [ -f fs/newfs/tests/mtrain/Makefile ]; then
    cp -a fs/newfs/tests/mtrain "$lab5_train"
else
    git archive origin/model fs/template/tests/mtrain | tar -x -C "$lab5_work"
    mv "$lab5_work/fs/template/tests/mtrain" "$lab5_train"
fi
truncate -s 80M "$lab5_work/model.disk"

lab5_mount() {
    "$lab5_bin" --device="$lab5_work/model.disk" -f "$lab5_mnt" &
    lab5_pid=$!
    until mountpoint -q "$lab5_mnt"; do
        kill -0 "$lab5_pid" || return 1
        sleep 0.1
    done
}

lab5_mount
make -C "$lab5_train" train WORKDIR="$lab5_mnt"
(cd "$lab5_train" && python train.py "$lab5_mnt")
(cd "$lab5_mnt" && sha256sum trimmed/*.pt model/model.pth) > "$lab5_work/before.sha256"
fusermount -u "$lab5_mnt" && wait "$lab5_pid"

lab5_mount
make -C "$lab5_train" eval WORKDIR="$lab5_mnt"
(cd "$lab5_mnt" && sha256sum -c "$lab5_work/before.sha256")
fusermount -u "$lab5_mnt" && wait "$lab5_pid"
```

![模型训练、重挂载和校验终端输出节选](model-training.png)
