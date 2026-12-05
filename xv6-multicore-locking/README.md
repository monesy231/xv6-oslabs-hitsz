# xv6 多核锁与磁盘缓冲

课程实验三。把物理页分配和磁盘缓冲区的共享数据拆分，减少多核并发访问时对同一把锁的争用。

## 实现

- 页分配器为每个 CPU 维护一条空闲页链表。优先使用本核空闲页，本核耗尽时从其他 CPU 的链表借页。[kernel/kalloc.c](kernel/kalloc.c)
- 磁盘缓冲区按块号散列到 31 个桶，每个桶有独立的锁。缓存缺失时用淘汰锁协调缓冲区复用，并在插入前再次查找目标块。[kernel/bio.c](kernel/bio.c)
- AI 推理附加题在学生侧完成三项模块并开启开关：每 worker 74 槽位模型与 embedding 缓存、每 worker 单顺序文件（`kvs0`–`kvs2`）KV 持久化与顺序校验恢复，以及基于辅助子进程和双管道的异步 KV 预取。[user/ai_student.c](user/ai_student.c) · [user/ai_student_model.c](user/ai_student_model.c) · [user/ai_student_kv.c](user/ai_student_kv.c) · [user/ai_student_prefetch.c](user/ai_student_prefetch.c)

## 运行与验证

在本目录执行 `make qemu`，然后在 xv6 shell 中运行必做测试：

```sh
kalloctest
bcachetest
usertests sbrkmuch
```

以上测试均已在 QEMU 中通过。按 `Ctrl-a` 再按 `x` 退出 QEMU，在宿主机执行 `make grade` 可运行必做评分脚本（70/70）。[grade-lab-lock](grade-lab-lock)

运行 AI 附加题测试时建议使用干净的 `fs.img`（可在宿主机先执行 `make clean && make qemu`），进入 xv6 shell 后依次运行：

```sh
modelprep
aimodeltest
aikvtest
aiinfer student -w 3 -r 24
aiinfer compare -w 3 -r 24
aiinfer prefetch -w 3 -r 24
```

在宿主机执行 `make grade-ai` 可运行附加题评分脚本（30/30），执行 `python3 tools/grade_ai.py --runs 3 --bonus` 可复现三轮多 worker 性能测量。[grade-ai](grade-ai)

实验报告包含必做题竞争分析、分步实现和原始测试数据；附加题报告记录了 AI 推理实现与三轮性能对比。[实验报告](docs/report.md) · [附加题报告](docs/ai-inference-extra.md) · [性能样本](docs/performance/three-rounds.json)

[源码补丁](docs/submission.patch)基于课程标签 `lock-26-fall-v2`（`ce41e37cf45f101fc0f3e8376c0e7cb8e2b18f8e`，包含基础题与 AI 附加题改动），可在独立检出中用 `git apply` 应用。
