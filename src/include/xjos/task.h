#ifndef XJOS_TASK_H
#define XJOS_TASK_H

#include <xjos/types.h>
#include <xjos/bitmap.h>
#include <xjos/list.h>
#include <xjos/rbtree.h>
#include <xjos/signal.h>

#define KERNEL_USER 0
#define NORMAL_USER 1000

#define TASK_NR 64
#define TASK_NAME_LEN 16
#define TASK_FILE_NR 16

// 任务内核栈魔数，用于检测栈溢出
#define XJOS_MAGIC 0x20250901

// --------------------------------------------------------
// 调度器常量 (CFS 相关)
// --------------------------------------------------------
#define NICE_0_WEIGHT 1024
#define NICE_MIN (-20)
#define NICE_MAX (19)
#define NICE_DEFAULT (0)

// --------------------------------------------------------
// 任务状态定义
// --------------------------------------------------------
typedef enum {
    TASK_INIT,          // 初始化中
    TASK_RUNNING,       // 正在CPU上运行
    TASK_READY,         // 就绪 (在 CFS 红黑树中)
    TASK_BLOCKED,       // 阻塞 (等待 IO 或锁)
    TASK_SLEEPING,      // 睡眠 (等待时间到达)
    TASK_WAITING,       // 等待子进程退出 (waitpid)
    TASK_DIED,          // 僵尸状态
    TASK_INTERRUPTIBLE,  // 可被未屏蔽、非忽略信号打断的等待队列
} task_state_t;

typedef enum task_flag_t {
    TASK_FPU_USED = 1,      // 任务使用过 FPU，需要在切换时保存/恢复 FPU 状态
    TASK_FPU_ENABLED = 2,   // 任务当前 FPU 状态已启用 (如果设置了 TASK_FPU_USED)，否则在切换时会禁用 FPU
    TASK_EXITING = 4,       // 任务已进入退出清理流程 (独立于调度状态，防止阻塞唤醒或信号重入干扰)
    TASK_ON_RQ = 8,         // 任务当前位于 CFS 就绪红黑树中
} task_flag_t;

/* +---------------------+ <--- Page End (High Address, e.g., 0x2000)
|                     |
|   Kernel Stack      |
|         |           |
|         v           |
|                     |
|---------------------| <--- 碰撞边界 (Collision Boundary)
|   magic (Canary)    | <--- 应该在这里！
|---------------------|
|   ...               |
|   other members     |
|   ...               |
|---------------------|
|   stack (esp ptr)   | <--- Offset 0
+---------------------+ <--- Page Start (Low Address, e.g., 0x1000) */

#ifdef XJOS_KERNEL_SELFTEST
typedef struct task_sched_stats_t {
    u32 create_jiffies;      // jiffies when task entered initial TASK_READY
    u32 state_since;         // jiffies at most recent scheduling state transition
    u32 run_ticks;           // cumulative jiffies in TASK_RUNNING
    u32 ready_ticks;         // cumulative jiffies in TASK_READY
    u32 block_ticks;         // cumulative jiffies in BLOCKED/SLEEPING/WAITING/INTERRUPTIBLE
    u32 exit_jiffies;        // jiffies when task transitioned to TASK_DIED
    u32 wakeup_jiffies;      // jiffies at most recent task_unblock()
    u32 wakeup_delay_ticks;  // cumulative wakeup-to-run latency (ticks)
    u32 wakeup_delay_max;    // maximum single wakeup-to-run latency (ticks)
    u32 wakeup_count;        // completed wakeups (unblock -> dispatch)
    u32 dispatch_count;      // total dispatches onto CPU
    u32 preempt_count;       // clock-triggered reschedules while RUNNING
    u32 yield_count;         // voluntary task_yield() calls
    u32 block_count;         // RUNNING -> blocked transitions
    bool wakeup_pending;     // true between task_unblock() and next dispatch
    bool active;             // true once task enters lifecycle tracking
} task_sched_stats_t;
#endif

typedef void target_t(); // 任务入口函数类型

// --------------------------------------------------------
// 任务控制块 (PCB)
// 注意：task_t 位于内核栈所在页的低地址，栈从高地址向下增长。
// --------------------------------------------------------
typedef struct task_t {
    // === 1. 核心上下文 (Offset 0) ===
    // 必须在最前面，因为汇编(task_switch)中通常假定它是偏移0
    u32 *stack;              // 内核栈顶指针 (esp)
    
    // === 2. 标识符与状态 ===
    pid_t pid;               // 进程 ID
    pid_t ppid;              // 父进程 ID
    pid_t pgid;              // 进程组 ID
    pid_t sid;               // 会话 ID
    dev_t tty;              // 关联的终端设备号
    task_state_t state;      // 当前状态
    u32 uid;                 // 用户 ID
    u32 gid;                 // 组 ID
    char name[TASK_NAME_LEN];// 任务名称
    int32 exit_status;       // 进程最终退出状态码 (仅由 task_exit 发布, task_waitpid 读取)
    err_t wait_result;       // 阻塞唤醒返回值 (仅由 task_unblock 写入, task_block 返回)
    pid_t waitpid;           // 正在等待的子进程 PID
    char *pwd;              // 当前工作目录路径字符串
    u32 text;               // 代码段起始地址
    u32 data;               // 数据段起始地址
    u32 end;                // BSS 段结束地址
    struct timer_t *block_timer; // 阻塞定时器
    u32 signal;                 // 进程信号位图
    u32 blocked;                // 被阻塞的信号位图
    sigaction_t actions[MAXSIG];    // 信号处理函数数组
    struct timer_t *alarm;          // 定时器 (alarm)
    struct timer_t *timer;          // 超时定时器
    struct fpu_t *fpu;                // FPU 状态指针 (如果 TASK_FPU_USED)
    u32 flags;                 // 任务标志 (task_flag_t)

    // === 3. 内存管理 ===
    u32 pde;                 // 页目录表物理地址 (CR3)
    bitmap_t *vmap;          // 虚拟内存位图 (用户态内存分配)
    u32 brk;                 // 用户堆顶 (Heap Top)

    // === 4. 文件系统 ===
    struct inode_t *ipwd;    // 当前工作目录
    struct inode_t *iroot;   // 根目录
    struct inode_t *iexec;   // 可执行文件 inode
    u16 umask;               // 创建文件权限掩码
    struct file_t *files[TASK_FILE_NR]; // 进程文件表

    // === 5. 调度器 (CFS) ===
    int nice;                // 静态优先级 (-20 ~ 19)
    u32 weight;              // 权重 (由 nice 导出)
    u64 vruntime;            // 虚拟运行时间 (调度核心依据)
    u32 sched_slice;         // 物理时间片 (ms)
    int ticks;               // 剩余时间片 (tick)
    u32 wakeup_time;         // 睡眠唤醒时间 (jiffies)
    struct rb_node cfs_node; // 红黑树节点 (连接到 cfs_ready_root)

    // === 6. 链表关系 ===
    list_node_t node;        // 通用链表节点 (用于 sleep_list, block_list 等)
    list_t children;         // 子进程链表头
    list_node_t sibling;     // 兄弟进程节点 (连接到父进程的 children 链表)
    
#ifdef XJOS_KERNEL_SELFTEST
    task_sched_stats_t stats; // 轻量级调度生命周期时间统计 (仅 KERNEL_SELFTEST)
#endif

    // === 7. 边界哨兵 (必须在最后) ===
    // 如果内核栈溢出，栈是从高地址向低地址增长的，最先覆盖的就是这个字段。
    u32 magic;               

} task_t;

_Static_assert(__builtin_offsetof(task_t, stack) == 0,
               "task_t.stack must remain at offset 0 for task_switch");
_Static_assert(sizeof(task_t) < 2048,
               "task_t must leave sufficient kernel stack space inside 4KB page");
_Static_assert((__builtin_offsetof(task_t, cfs_node) & 3) == 0,
               "task_t.cfs_node must be 4-byte aligned for rbtree color bits");

// --------------------------------------------------------
// 栈帧定义
// --------------------------------------------------------

typedef struct {
    u32 edi;
    u32 esi;
    u32 ebx;
    u32 ebp;
    void (*eip)(void);
} task_frame_t;


// 中断栈帧 (Interrupt Stack)
// 对应中断进入时的压栈顺序
typedef struct {
    u32 vector;         // 中断向量号
    u32 edi;
    u32 esi;
    u32 ebp;
    u32 esp_dummy;      // pusha 压入的 esp (被忽略)
    u32 ebx;
    u32 edx;
    u32 ecx;
    u32 eax;
    u32 gs;
    u32 fs;
    u32 es;
    u32 ds;
    u32 vector0;        // 某些中断/异常可能会有的额外错误码
    u32 error;          // 错误码
    u32 eip;
    u32 cs;
    u32 eflags;
    u32 esp;            // 特权级切换时压入的 esp
    u32 ss;             // 特权级切换时压入的 ss
} intr_frame_t;


// --------------------------------------------------------
// 函数声明
// --------------------------------------------------------

task_t *get_task(pid_t pid);
void task_init();
task_t *running_task();

task_t *task_create_packet(target_t target, const char *name, int nice);

void schedule();
void task_yield();
void task_sleep(u32 ms);

int task_block(task_t *task, list_t *blist, task_state_t state, int timeout_ms);
void task_unblock(task_t *task, int reason);
void task_activate(task_t *task);
bool task_signal_pending(task_t *task);
void task_post_signal(task_t *task, int sig);

pid_t task_fork();
void task_exit(int status);
pid_t task_waitpid(pid_t pid, int32 *status);

pid_t sys_getpid();
pid_t sys_getppid();
void task_prepare_user_mode();
void task_to_user_mode(target_t target);


bool task_leader(task_t *task);
void task_release_fpu(task_t *task);
void task_release_vmap(task_t *task);

#endif /* XJOS_TASK_H */