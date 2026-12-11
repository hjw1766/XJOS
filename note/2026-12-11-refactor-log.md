# XJOS 底层重构记录（refactor 分支）

目标：从引导层到文件系统，把隐式契约、panic 式校验、重复实现和死代码清掉，
每一层都可验证，而不是只“能编过”。

## 已完成

### M0 可验证基线
- `9b174ef` linker script `src/kernel/kernel.ld`（固定 0x10000 起、丢弃 `.eh_frame`，体积从 134MB 降到 135KB）；`-MMD -MP` 头文件依赖；`syscall_check` 删除、`sys_default` 返回 `-ENOSYS`（handler.asm 内联范围检查）；`tools/smoke.py` 无头启动检查 + `make check`。

### M1 引导契约
- `2eac268` `boot_info_t`（magic/version/ARDS 指针与数量/内核大小），`src/boot/defs.inc`、`pio.asm` 共用 PIO 读盘（带 DRQ/ERR 超时）；boot loader 走读-校验-重读，不再硬编码 4 扇区；loader 校验 E820 `SMAP` 标志并设早期 IDT；`start.asm` 统一在 0x10000 栈，`memory_init(boot_info_t*)`。

### M2 CI
- `6d796e5` 版本 tag 触发 GitHub Actions：安装依赖、`make`、`make check`、上传镜像。
- `1601464` 用 `truncate` 建空镜像（Ubuntu 24.04 没有 bximage）；runner 安装 `fdisk`（`sfdisk` 在其中，而非 util-linux）。

### M3 物理内存
- `aafb72b` 单一分配器 + 双池：内核池 `[start_page,16MB)` 恒等映射、用户池 `[16MB,total)`；`free_pages` 单一口径；`entry_init` 默认 `user=0`，仅 `is_user_vaddr()` 置用户位；`copy_page` 改 fixmap `0xFF800000`（原来把新页映到 VA 0，`src/kernel/mm/memory.c` 的 `!bug` 注释）；`link_page/map_page/map_area/copy_on_write` 返回 `err_t`；`sys_brk/mmap/munmap` 范围校验；缺页不再 panic 而是 `task_exit(-1)`。

### M4 系统调用边界
- `e222bff` `fd_check` 拒绝负 fd；`sys_lseek` 校验 whence/范围返回 `-EINVAL`；`abspath` 返回 `err_t` + `-ENAMETOOLONG`；`execve` 的 argv/envp 受 `MAX_ARGS`/`ARG_MAX`/栈大小约束、校验 ELF 程序头表，返回 `-E2BIG/-ENOEXEC`；`task_signal` 忽略内核任务。

### M5 文件系统
- `1ba9ef3`/`bb67a3e` minix 错误返回化、目录项安全拷贝、unlink/nlinks 修正、映射重叠检测。
- `55a041a` inode 延迟释放 + 目录项落盘（修 stale dentry）；新增 `sync` applet。
- `5e23630` `copy_page` 改按页基址拷贝（修 `ls` 触发的内核态缺页）；`smoke.py` 增加用户态探针。
- `7c1974b`/`7d49c77` 管道端计数（读端关闭后写返回 `-EPIPE`、读到 EOF）+ 关闭时唤醒等待者；`sh` 父进程关闭读端。
- `f11bad3` 6 处未判空的 `bread()`；`bfe12ad` 缓冲缓存互斥（只在链表操作期间持有）。

### M6 用户态与驱动
- `a6cc89e` `cat` 无参读 stdin（管道此前永久阻塞的真因）；`406c19a` `ls` 支持路径参数；`c1c923f` `ls -l` 用被列目录拼路径取元数据、`cd` 无参去 `/`。
- `5f765f0` 删除死 dentry 缓存（122 行）；
- `8c6d6ce` 调度 sleeper-fairness 补偿去重；
- `7c95255` `device_ops_t` 取代三个 `void *` 回调（按值存入 device，避免 compound literal 悬垂）。

## 验证

- `make check`：无头 QEMU，靠串口标记判断到达 shell，再发 `ls` 探针，任何 panic/assert 即失败。
- `make fscheck`：guest 内跑 create/read/rm/mkdir/rmdir/sync 脚本，检查串口有无崩溃。
- 磁盘级验证：`sudo losetup --partscan build/master.img && sudo mount -o ro /dev/loop0p1 /tmp/xm`。

## 待办

1. `irqsave_t` 统一中断保存/恢复（当前 30+ 处手写 `interrupt_disable/set_interrupt_state`），并合并 keyboard/tty/device 的等待队列。
2. 驱动签名归一化（floppy/ide/ramdisk 仍靠注册处 cast）。
3. `ide.c` 拆成 ata 寄存器 / PIO / DMA 三块（现 884 行）。
4. 真 runner 上跑一次 CI（当前只在 ubuntu:24.04 容器里验证过，无 KVM 时启动很慢）。
5. 构建系统迁移 CMake（可选）；补 README 的架构与运行说明。

## v1.0 定版（2026-12-11）

从 `main` 拉出 `refactor` 后完成 M0–M7 的底层重构，主线合并为 v1.0。

已验证：`make` 无错误、`make check`（无头启动 + `ls` 探针）PASS、`make fscheck`（guest 内建/读/删/同步脚本）PASS、宿主机 mount 校验镜像内容一致。

已知限制（`2026-12-11` 收尾更新）：

已解决：
- IDE 读、写、DMA 三条路径统一走 `ide_completion_t`：命令前 arm，IRQ 记录状态，
  超时和 ERR/DWF 都返回 `-EIO`；`ide_ctrl_t.waiter` 已删除（`b3b526c`、`cf5c4cc`）。
- `ide.c` 拆为 `ide_core.c`（IRQ/reset/identify/分区/init）、`ide_pio.c`（PIO 与块设备
  回调）、`ide_dma.c`（总线主控/PRD/UDMA）和 `ide_internal.h`（`b24ef29`）。
- 块设备请求不再受 255 扇区限制：PIO 读写按命令上限自动分片（`fbd5027`）。
- busybox 增加 `touch`、`wc`、`head`：客态实测 `wc /hello.txt` → `1 2 14`、
  `head -n 1` → `hello xjos!!!`、`touch` 建空文件成功。

仍存在：
- DMA 路径在测试盘上不会被走到（`make check/fscheck` 用 PIO），只有编译级验证。
- 网络栈是 demo 级（ARP/IP/ICMP/UDP + socket 壳），无 TCP。
- CI 工作流只在 `ubuntu:24.04` 容器里验证过，未在真实 runner 上跑过；
  容器无 KVM 时启动很慢，60s 超时可能不够。
- 用户态命令集仍有限（无 `cp`/`mv`/`grep`/`ps` 等）。

## 2026-12-11 续：收尾

`refactor` 分支在定版之后继续推进（仅本分支，未合并、未动 `main`）：

- `b3b526c` PIO 写路径改用完成对象；
- `cf5c4cc` DMA 并入同一个完成对象，删除 `ide_ctrl_t.waiter` 与 `ide_clear_waiter()`；
- `b24ef29` 拆分 `ide.c` → core / pio / dma / internal header；
- `fbd5027` 大块传输按 255 扇区分片；
- busybox 新增 `touch` / `wc` / `head`。

验证：`make clean && make` 无错误，`make check` PASS（3.6s），`make fscheck` PASS，
客态脚本另外覆盖 `touch`/`wc`/`head` 并在宿主机 mount 校验产物。
