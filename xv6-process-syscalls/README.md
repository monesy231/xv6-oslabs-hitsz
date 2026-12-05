# xv6 进程系统调用与调度

课程实验二。围绕进程退出、等待与主动让出 CPU，观察用户程序怎样经由系统调用进入内核。

## 实现

- `exit` 在回收流程中输出退出进程的父进程和子进程信息，便于观察进程状态与父子关系。[kernel/proc.c](kernel/proc.c)
- `wait(status, flags)` 先检查并回收已退出的子进程。实验约定 `flags = 1` 时没有可回收子进程便立即返回 `-1`，`flags = 0` 时可阻塞等待。[kernel/proc.c](kernel/proc.c)
- `yield` 输出内核上下文存储范围、当前进程及候选进程的 PID 和用户程序计数器，再进入调度器。[kernel/sysproc.c](kernel/sysproc.c)
- `seccomp_ctl` / `seccomp_getlog` 实现附加题沙箱：64 位系统调用白名单拦截、32 条环形审计日志与同时存在的未回收子进程配额，子进程继承掩码与限额，孤儿由 `init` 收养时不占用 `init` 自身的 `fork` 配额。[kernel/syscall.c](kernel/syscall.c) · [kernel/sysproc.c](kernel/sysproc.c) · [kernel/proc.c](kernel/proc.c) · [kernel/proc.h](kernel/proc.h)

## 运行与验证

在本目录执行 `make qemu CPUS=1`，与评分脚本针对 `yield` 的单核配置一致。在 xv6 shell 中运行：

```sh
exittest
waittest
yieldtest
seccomptest
```

以上四项测试均已在单核 QEMU 中验证。按 `Ctrl-a` 再按 `x` 退出 QEMU，在宿主机执行 `make grade` 可运行必做评分脚本（100/100），执行 `make grade-extra` 可运行附加题评分脚本（20/20）。[grade-lab-syscall](grade-lab-syscall) · [grade-lab-syscall-extra](grade-lab-syscall-extra) · [user/seccomptest.c](user/seccomptest.c)

设计笔记记录了必做题调用链和进程状态处理，附加题说明记录了沙箱实现、思考题与边界验证。[设计笔记](docs/design-notes.md) · [附加题说明](docs/sandbox-extra.md)

[源码补丁](docs/submission.patch)基于课程标签 `syscall-26-fall-v2`（包含基础题与附加题改动），可在该标签的独立检出中用 `git apply` 应用。
