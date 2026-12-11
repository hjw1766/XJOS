# XJOS 合并前测试清单（refactor → main）

适用：当前 `refactor` 分支（HEAD `49a728d` 之后）。全部通过才允许合并。
约定：每条都要有**可复现的命令**和**可保存的证据**（日志/截图/挂载结果）。

## 0. 硬性前置

- [ ] `git status --short` 为空，`build/` 不在版本控制内
- [ ] 远端工具链固定：gcc 16.2.1 / ld 2.47 / nasm 3.02 / qemu 11.1.3
- [ ] 本地与远端工作树一致（`git fetch && git rev-parse HEAD` 相等）

## 1. 自动化门禁（必须全绿）

```
make clean && make          # 0 error / 0 warning
make check                  # PASS: boot reached user shell in < 5s
make fscheck                # PASS: guest fs script clean
make check LDFLAGS='<去掉 -z noseparate-code>'   # 必须报清晰错误并退出非 0（负向门禁）
```

- [ ] 镜像布局未变：`readelf -l build/kernel.bin` 只有 1 个 LOAD，`0x10000` RWX
- [ ] `build/system.bin` < 512000 字节且 `loader.bin` < 2048 字节

## 2. 启动链

- [ ] 冷启动 1.5s 内出现 `[root @ /]#`
- [ ] 串口日志含 `execve jump user /bin/sh`，无 `panic` / `assertion failed` / `EXCEPTION:`
- [ ] 双盘识别：`hda total lba 32768`、`hda1 start lba 2048`
- [ ] 改坏 `boot_info`（临时把 magic 改成 0）→ 内核必须 panic 报 `boot info` 而不是静默跑飞；改回后恢复
- [ ] loader 截断实验：临时把 `KERNEL_MAX_SECTORS` 调小 → 镜像构建必须失败并给出可读错误

## 3. 内存

- [ ] `sys_brk` 扩展/收缩后 `ls` 仍正常；连续 100 次 malloc/free 不崩
- [ ] `fork` 后子写父不改（COW）；`fork` 后父写子不改
- [ ] 空指针写、野指针读 → 该任务被杀并打印 `Invalid memory access`，内核与 shell 存活
- [ ] 栈溢出（递归）→ 任务被杀，不 panic
- [ ] `mmap` 一个可执行文件读、`munmap` 后再访问 → 被拒
- [ ] 同一命令序列跑两遍，`free pages` 差值 ≤ 2 页（无泄漏）

## 4. 中断 / 调度 / 信号

- [ ] 空闲 10s 后时钟 tick 持续增长
- [ ] `sleep`/`yield` 后回到 shell；`nice` 生效（两进程忙等，观察 ticks 比例）
- [ ] `Ctrl-C` 杀死前台进程，shell 恢复
- [ ] 阻塞在键盘/串口/IDE 上的任务被 IRQ 正常唤醒（无 `timeout` 日志）
- [ ] 连续 200 次 spawn/exit 不泄漏任务槽（`ps` 计数稳定）

## 5. 系统调用边界（负向测试，必须全部返回 errno 且系统存活）

- [ ] `read(-1)` / `write(1000)` / `close(-1)` → `-EINVAL`
- [ ] `lseek(fd, -5, SEEK_SET)` / `lseek(fd, 0, 99)` → `-EINVAL`
- [ ] 路径超 1024 字节、单段超 28 字节 → `-ENAMETOOLONG`
- [ ] `execve` 传 100 个 argv、单个 10KB 参数 → `-E2BIG`（或明确拒绝）且 shell 存活
- [ ] `execve` 一个非 ELF 文件（文本）→ `-ENOEXEC`
- [ ] `sigaction` 传非法指针 → 返回错误不崩溃
- [ ] `ioctl` 非法命令 → `-EINVAL`

## 6. VFS / Minix

- [ ] 文件：create/write/read/close/remove，内容与宿主挂载一致
- [ ] 目录：mkdir/rmdir/chdir/getcwd，`rmdir` 后宿主挂载无残留项
- [ ] 路径：`/a/b/../b/file`、`.`、`..`、根目录 `..`、跨挂载点 `..`
- [ ] `unlink` 仍打开的文件：写入可见，关闭后释放
- [ ] 打开文件上限：`TASK_FILE_NR=16`（fd 3..15 共 13 个），第 14 个 `-EMFILE`，关闭后可用
- [ ] 满盘：填满分区后 `write` 返回 `-ENOSPC`，不 panic，`ls` 仍可用
- [ ] `ls -l` 权限/属主/大小正确；`stat` 设备节点
- [ ] `sync` 后断电模拟（直接 quit QEMU）→ 再次启动数据仍在
- [ ] 不 `sync` 直接 quit → 数据可能丢（预期行为，记录即可）

## 7. 管道

- [ ] `cat /hello.txt | cat` 输出正确
- [ ] 传输 100KB 大文件经管道（> 一页），内容校验一致
- [ ] 读端先 `close` 再写 → 写返回 `-EPIPE`
- [ ] 写端先 `close` 后读 → 读到 EOF 立即返回 0
- [ ] 读写交替阻塞不死锁（两端交替写入/读出）

## 8. 驱动

- [ ] IDE PIO 读单扇区、多扇区、>255 扇区分片（`dd` 大文件）内容校验
- [ ] IDE 写 + `sync` + 宿主挂载校验
- [ ] 键盘输入完整（所有可打印字符）、方向键/退格
- [ ] 控制台：`clear`、ANSI 序列、`Ctrl-C`
- [ ] 串口：输出到 `-serial file:` 完整
- [ ] PCI：枚举结果与上次一致（class/vendor 列表）
- [ ] 软盘（如有镜像）：读 BPB，无则不测并记录

## 9. 用户态

- [ ] `ls`/`ls -l`/`ls /mnt`（路径参数正确）
- [ ] `cat`/`cat -n`/`cat >` 重定向
- [ ] `echo >`、`>>` 追加
- [ ] `mkdir`/`rmdir`/`rm`/`touch`/`wc`/`head`/`time`/`alarm`/`ps`/`clear`
- [ ] `mount`/`umount`（ramdisk 或第二分区）
- [ ] `mkfs`（对空分区）
- [ ] 每个程序 `exit code` 正确（`echo $?`）

## 10. 网络（demo 级，能测就测）

- [ ] 网卡初始化无超时日志
- [ ] loopback `ping 127.0.0.1` / 本机 IP
- [ ] ARP 请求/应答
- [ ] UDP 收发（对端用 QEMU 用户态网络或第二台虚拟机）

## 11. 长跑 / 稳定性

- [ ] 30 分钟循环 `ls /mnt; cat /hello.txt; mkdir/rmdir`，结束后 `free pages` 与开始时差 ≤ 4 页，无 panic
- [ ] 进程中反复 `fork`+`exec` 不泄漏（任务槽、页、inode）

## 12. 已知不覆盖（合并时在提交说明中写明）

- DMA 后端：QEMU `if=ide` 盘 MDMA 位为 0，仅编译级验证
- TCP：未实现
- 真机硬件：未验证

## 13. 证据归档

每条通过的项附：命令、关键输出、日期、commit。建议统一放 `note/test-runs/<date>/`。

## 14. 合并门禁

- [ ] 第 1–11 节全部打勾
- [ ] 第 12 节的“未覆盖项”写进合并提交信息
- [ ] 合并后 `main` 上重跑 `make clean && make && make check && make fscheck`
