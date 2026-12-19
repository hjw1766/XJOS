#include <xjos/task.h>
#include <xjos/sched.h>
#include <xjos/printk.h>
#include <xjos/debug.h>
#include <xjos/memory.h>
#include <xjos/assert.h>
#include <xjos/interrupt.h>
#include <xjos/string.h>
#include <xjos/bitmap.h>
#include <xjos/list.h>
#include <xjos/global.h>
#include <xjos/arena.h>
#include <fs/fs.h>
#include <xjos/errno.h>
#include <xjos/timer.h>
#include <drivers/device.h>
#include <xjos/tty.h>
#include <xjos/fpu.h>

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)


extern u32 volatile jiffies;
extern u32 jiffy;
extern bitmap_t kernel_map;
extern tss_t tss;
extern file_t file_table[];

extern void task_switch(task_t *next);
extern void interrupt_exit();

task_t *tasks_table[TASK_NR];   // 任务表
task_t *idle_task;

static list_t block_list;
static list_t sleep_list;


// ----------------------------------------------------------------------------
// 基础辅助函数
// ----------------------------------------------------------------------------

// 获取当前任务 (利用 PCB 位于 4KB 页底的对齐特性)
task_t *running_task() {
    u32 esp;
    asm volatile("movl %%esp, %0" : "=r"(esp));
    return (task_t *)(esp & 0xfffff000);
}

// 寻找空闲任务槽
static task_t *get_free_task() {
    for (int i = 0; i < TASK_NR; i++) {
        if (tasks_table[i] == NULL) {
            // 分配 1 页 (4KB) 用于 PCB + 内核栈
            u32 page = alloc_kpage(1);
            if (page == 0) panic("OOM: task creation");
            
            task_t *task = (task_t *)page;
            memset(task, 0, PAGE_SIZE);
            
            task->pid = i;
            tasks_table[i] = task;
            return task;
        }
    }
    panic("No free task slot");
    return NULL;
}

// pid -> task
task_t *get_task(pid_t pid) {
    for (size_t i = 0; i < TASK_NR; i++) {
        if (tasks_table[i] && tasks_table[i]->pid == pid) {
            return tasks_table[i];
        }
    }
    return NULL;
}

// ----------------------------------------------------------------------------
// 调度状态控制 (Sleep, Wakeup, Block)
// ----------------------------------------------------------------------------

// schedule 在 sched.c 中定义
extern void schedule(); 

void task_sleep(u32 ms) {
    // 睡眠必须在关中断下操作，防止竞态
    assert(!get_interrupt_state());

    if (ms == 0)
        return;
    if (ms > TIMER_MAX_MS)
        ms = TIMER_MAX_MS;

    task_t *task = running_task();
    task_block(task, &sleep_list, TASK_SLEEPING, (int)ms);
}

err_t task_block(task_t *task, list_t *blist, task_state_t state, int timeout_ms) {
    assert(!get_interrupt_state());
    assert(task == running_task());
    assert(task != idle_task);
    assert(task->state == TASK_RUNNING);
    assert(!(task->flags & TASK_ON_RQ));
    assert(state == TASK_BLOCKED || state == TASK_SLEEPING ||
           state == TASK_WAITING || state == TASK_INTERRUPTIBLE);
    if (!blist) blist = &block_list;
    task->wait_result = EOK;
    list_push(blist, &task->node);
    task->state = state;

    // 超时逻辑
    if (timeout_ms > 0) {
        assert(task->block_timer == NULL);
        assert(task->timer == NULL); // 确保没有遗留的定时器
        task->block_timer = timer_add(timeout_ms, NULL, NULL, task);
        task->timer = task->block_timer;
    }

    if (task == running_task()) schedule();

    return task->wait_result;
}

void task_unblock(task_t *task, int reason) {
    assert(!get_interrupt_state());
    assert(task != NULL);
    assert(task != idle_task);
    assert(task->magic == XJOS_MAGIC);
    assert(!(task->flags & TASK_ON_RQ));
    assert(task->state == TASK_BLOCKED || task->state == TASK_SLEEPING ||
           task->state == TASK_WAITING || task->state == TASK_INTERRUPTIBLE);
    if (task->node.next) list_remove(&task->node);

    if (task->timer) {
        timer_t *timer = task->timer;

        task->timer = NULL;
        task->block_timer = NULL;

        if (!timer->active)
            timer_put(timer);
    }

    task->wait_result = reason;
    task->state = TASK_READY;

#ifdef XJOS_KERNEL_SELFTEST
    sched_stats_on_unblock(task);
#endif
    // the sleeper-fairness bonus is applied once, inside sched_wakeup_task()
    sched_wakeup_task(task);
}

void task_yield() {
    irqsave_t intr = irqsave();
#ifdef XJOS_KERNEL_SELFTEST
    sched_stats_on_yield(running_task());
#endif
    schedule();
    irqrestore(intr);
}

bool _inline task_leader(task_t *task) {
    return task->sid == task->pid;
}

void task_activate(task_t *task) {
    assert(task->magic == XJOS_MAGIC);
    assert(task->state != TASK_DIED);
    assert(task->pde == KERNEL_PAGE_DIR || memory_page_refcount(task->pde) > 0);

    // 切换页目录 (如果是用户进程)
    if (task->pde != get_cr3()) set_cr3(task->pde);

    // 如果是用户进程，需要更新 TSS 的 ESP0，以便下次中断能正确切回内核栈
    if (task->uid != KERNEL_USER) tss.esp0 = (u32)task + PAGE_SIZE;
}

// ----------------------------------------------------------------------------
// 核心系统调用: Fork, Exit, Waitpid
// ----------------------------------------------------------------------------

/**
 * sys_fork 的核心实现
 * 注意：必须在用户态(Ring3)下调用 fork 才能正常工作，因为需要 SS/ESP 压栈
 */
pid_t task_fork() {
    assert(!get_interrupt_state());
    task_t *parent = running_task();
    task_t *child = get_free_task();
    pid_t pid = child->pid;

    // 1. 复制 PCB (包含内核栈数据)
    // 此时 child->stack 指向的是 parent 的旧地址，是错误的，下面会修正
    memcpy(child, parent, PAGE_SIZE); 

    // -----------------------------------------------------------------------
    // [重构内核栈]
    // 目标：让子进程被调度时，跳过 task_fork 的函数体，直接从中断出口(interrupt_exit)返回
    // -----------------------------------------------------------------------
    
    // A. 定位父进程栈底的 intr_frame (保存了用户态上下文)
    intr_frame_t *parent_iframe = (intr_frame_t *)((u32)parent + PAGE_SIZE - sizeof(intr_frame_t));
    intr_frame_t *child_iframe  = (intr_frame_t *)((u32)child + PAGE_SIZE - sizeof(intr_frame_t));
    
    // B. 复制用户态现场
    // 这一步确保子进程回到用户态时，EIP/ESP/寄存器都和父进程一模一样
    *child_iframe = *parent_iframe;
    
    // C. [核心差异] 子进程返回值为 0
    child_iframe->eax = 0;

    // D. 构造用于 switch_to 切换的 task_frame
    // 我们把它放在 intr_frame 的下面
    task_frame_t *child_task_frame = (task_frame_t *)((u32)child_iframe - sizeof(task_frame_t));
    
    // E. 初始化 task_frame
    memset(child_task_frame, 0, sizeof(task_frame_t));
    
    // F. 设置调度返回地址
    // 当 schedule() 选中子进程并执行 ret 时，CPU 将跳转到 interrupt_exit
    child_task_frame->eip = interrupt_exit; 
    
    // 调试魔数
    child_task_frame->ebp = 0x44444444; 
    child_task_frame->ebx = 0x55555555;

    // G. 修正子进程的栈指针 (ESP)
    // 此时 child->stack 指向我们刚刚伪造好的 task_frame
    child->stack = (u32 *)child_task_frame;

    // -----------------------------------------------------------------------

    // 2. 修正 PCB 属性
    child->pid = pid;
    child->ppid = parent->pid;
    child->state = TASK_READY;
    child->exit_status = 0;
    child->wait_result = EOK;
    child->flags &= ~(TASK_EXITING | TASK_ON_RQ);
    child->block_timer = NULL;
    child->timer = NULL;
    child->alarm = NULL;
    child->magic = XJOS_MAGIC;

    // add, fix ref count
    for (int i = 0; i < TASK_FILE_NR; i++) {
        file_t *file = child->files[i];
        if (file) {
            file->count++;  // 增加引用计数
        }
    }

    // dir ref count
    if (child->ipwd) child->ipwd->count++;
    if (child->iroot) child->iroot->count++;
    if (child->iexec) child->iexec->count++;

    // 深拷贝 pwd
    child->pwd = kmalloc(MAX_PATH_LEN);
    strcpy(child->pwd, parent->pwd);


    // 3. 调度初始化
    child->vruntime = sched_get_min_vruntime();
    child->sched_slice = 0;
    child->ticks = 0;

    list_init(&child->children);
    list_node_init(&child->sibling);
    list_node_init(&child->node);

    // 红黑树内部在插入前会初始化节点，这里清零以防万一
    memset(&child->cfs_node, 0, sizeof(child->cfs_node));

    // 4. 内存空间深拷贝
    // 必须为子进程分配独立的 vmap 结构，但初始内容继承自父进程
    child->vmap = kmalloc(sizeof(bitmap_t));
    if (parent->vmap) {
        memcpy(child->vmap, parent->vmap, sizeof(bitmap_t));
        // 关键：必须深拷贝位图缓冲区，否则父子进程会争抢同一个物理页分配状态
        if (parent->vmap->bits) {
            void *buf = (void *)alloc_kpage(1);
            memcpy(buf, parent->vmap->bits, PAGE_SIZE);
            child->vmap->bits = buf;
        }
    }

    // FPU 状态拷贝 (如果父进程使用了 FPU)
    if(parent->fpu) {
        child->fpu = kmalloc(sizeof(fpu_t));
        memcpy(child->fpu, parent->fpu, sizeof(fpu_t));
    }
 
    // 拷贝页目录 (COW 或 深拷贝由内存管理模块决定)
    child->pde = (u32)copy_pde();

    // 5. 加入就绪队列
    list_pushback(&parent->children, &child->sibling);
#ifdef XJOS_KERNEL_SELFTEST
    sched_stats_on_create(child);
#endif
    sched_enqueue_task(child);

    // 父进程返回子进程 PID
    return child->pid; 
}

// 如果是会话领导者，杀死整个会话
static void task_kill_session(task_t *task) {
    if (!task_leader(task)) return;

    for (size_t i = 0; i < TASK_NR; i++) {
        task_t *child = tasks_table[i];
        if (!child) continue;

        if (task == child || task->sid != child->sid) continue;

        task_post_signal(child, SIGHUP);
    }
}

static void task_free_tty(task_t *task) {
    if (task_leader(task) && task->tty > 0) {
        device_t *device = device_get(task->tty);
        tty_t *tty = (tty_t *)device->ptr;
        tty->pgid = 0; // 解除终端关联
    }
}

// 子进程退出，通知父进程
static void task_notify_parent(task_t *task) {
    if (!task->ppid)
        return;
    for (size_t i = 0; i < TASK_NR; i++) {
        task_t *parent = tasks_table[i];
        if (!parent) continue;
        if (parent->pid != task->ppid) continue;

        // notify parent
        task_post_signal(parent, SIGCHLD);
        return;
    }

    panic("Parent process not found for PID %d", task->pid);
}

// 创建内核线程的辅助函数
static task_t *task_create(target_t target, const char *name, int nice, u32 uid) {
    task_t *task = get_free_task();

    strlcpy(task->name, name, TASK_NAME_LEN);
    task->uid = uid;
    task->gid = 0;
    task->pgid = 0;
    task->sid = 0;  
    task->state = TASK_READY;
    task->exit_status = 0;
    task->wait_result = EOK;
    task->flags = 0;
    task->magic = XJOS_MAGIC;

    task->block_timer = NULL;
    task->timer = NULL;
    task->alarm = NULL;
    
    // 内核线程共享内核页表和位图
    task->vmap = &kernel_map;
    task->pde = KERNEL_PAGE_DIR;
    
    task->brk = USER_EXEC_ADDR;     // 待分配
    task->text = USER_EXEC_ADDR;
    task->data = USER_EXEC_ADDR;
    task->end  = USER_EXEC_ADDR;
    task->iexec = NULL;
    task->iroot = task->ipwd = get_root_inode();
    task->iroot->count += 2; // 引用计数增加

    task->pwd = kmalloc(MAX_PATH_LEN);
    strcpy(task->pwd, "/");
    
    task->umask = 0022;
    
    task->files[STDIN_FILENO] = &file_table[STDIN_FILENO];
    task->files[STDOUT_FILENO] = &file_table[STDOUT_FILENO];
    task->files[STDERR_FILENO] = &file_table[STDERR_FILENO];
    file_table[STDIN_FILENO].count++;
    file_table[STDOUT_FILENO].count++;
    file_table[STDERR_FILENO].count++;

    task->nice = nice;
    task->weight = sched_nice_to_weight(nice);
    task->vruntime = sched_get_min_vruntime();

    // init signal
    task->signal = 0;
    task->blocked = 0;
    for (size_t i = 0; i < MAXSIG; i++) {
        sigaction_t *action = &task->actions[i];
        action->flags = 0;
        action->mask = 0;
        action->handler = SIG_DFL;
        action->restorer = NULL;
    }

    list_init(&task->children);
    list_node_init(&task->sibling);
    list_node_init(&task->node);

    // 构造内核线程的初始栈
    u32 stack = (u32)task + PAGE_SIZE;
    stack -= sizeof(task_frame_t);
    task_frame_t *frame = (task_frame_t *)stack;
    memset(frame, 0, sizeof(task_frame_t));
    
    frame->eip = (void *)target; // 线程入口函数
    frame->ebx = 0x11111111;
    frame->esi = 0x22222222;
    frame->edi = 0x33333333;
    frame->ebp = 0x44444444;
    
    task->stack = (u32 *)frame;

    if (strcmp(name, "idle") != 0) {
        irqsave_t saved = irqsave();
#ifdef XJOS_KERNEL_SELFTEST
        sched_stats_on_create(task);
#endif
        sched_enqueue_task(task);
        irqrestore(saved);
    }

    return task;
}

task_t *task_create_packet(target_t target, const char *name, int nice) {
    u32 uid = running_task()->uid;

    // 约束 nice 值范围
    if (nice < -20) nice = -20;
    if (nice > 19) nice = 19;

    return task_create(target, name, nice, uid);
}

extern void sys_close();

void task_exit(int status) {
    task_t *task = running_task();
    assert(!(task->flags & TASK_EXITING));
    task->flags |= TASK_EXITING;

    // 1. Disassociate session/tty and cancel pending timers.
    task_kill_session(task);
    task_free_tty(task);
    timer_remove(task);

    // 2. Release potentially-blocking resources (open files, VFS inodes,
    //    kernel heap objects, user vmap) *before* destroying the address space
    //    so any block/wakeup inside bwrite()/mutex_lock() runs with a valid PDE.
    for (size_t i = 0; i < TASK_FILE_NR; i++) {
        file_t *file = task->files[i];
        if (file) {
            sys_close(i);
        }
    }

    if (task->ipwd) {
        iput(task->ipwd);
        task->ipwd = NULL;
    }
    if (task->iroot) {
        iput(task->iroot);
        task->iroot = NULL;
    }
    if (task->iexec) {
        iput(task->iexec);
        task->iexec = NULL;
    }
    if (task->pwd) {
        kfree(task->pwd);
        task->pwd = NULL;
    }

    if (task->fpu) {
        kfree(task->fpu);
        task->fpu = NULL;
        task->flags &= ~(TASK_FPU_USED | TASK_FPU_ENABLED);
    }

    if (task->vmap && task->vmap != &kernel_map) {
        if (task->vmap->bits) {
            free_kpage((u32)task->vmap->bits, 1);
        }
        kfree(task->vmap);
        task->vmap = &kernel_map;
    }

#ifdef XJOS_KERNEL_SELFTEST
    extern u32 task_exit_selftest_pre_pde(task_t *task);
    extern void task_exit_selftest_post_pde(task_t *task, u32 old_pde);
    u32 selftest_old_pde = task_exit_selftest_pre_pde(task);
#endif

    // 3. Destroy user address space and switch CR3 & task->pde to KERNEL_PAGE_DIR
    //    atomically before releasing the old page directory frame.
    free_pde();

#ifdef XJOS_KERNEL_SELFTEST
    task_exit_selftest_post_pde(task, selftest_old_pde);
#endif

    LOGK("task %s 0x%p exit...\n", task->name, task);

    // 4. Atomic zombie transition (no further blocking): reparent children,
    //    publish final exit_status, enter TASK_DIED, notify parent (SIGCHLD
    //    and waitpid wakeup), then schedule away permanently.
    (void)irqsave();

    task_t *parent = tasks_table[task->ppid];
    if (!parent) parent = tasks_table[1]; // Fallback to Init
    task->ppid = parent->pid;

    bool adopted_zombie = false;
    while (!list_empty(&task->children)) {
        list_node_t *node = list_pop(&task->children);
        task_t *child = list_entry(node, task_t, sibling);
        child->ppid = parent->pid;
        list_pushback(&parent->children, &child->sibling);
        if (child->state == TASK_DIED)
            adopted_zombie = true;
    }

    task->exit_status = status;
    task->state = TASK_DIED;

    task_notify_parent(task);

    if (parent->state == TASK_WAITING &&
       (parent->waitpid == -1 || parent->waitpid == task->pid ||
        (adopted_zombie && parent->waitpid == -1))) {
        task_unblock(parent, EOK);
    }

    schedule();
    panic("task_exit: schedule returned to dead task %s\n", task->name);
}

pid_t task_waitpid(pid_t pid, int32 *status) {
    irqsave_t intr = irqsave();
    task_t *task = running_task();
    task_t *child = NULL;

    while (true) {
        bool has_child = false;

        list_node_t *node;
        // 遍历所有子进程
        list_for_each(node, &task->children) {
            task_t *ptr = list_entry(node, task_t, sibling);

            // 如果指定了 PID 且不匹配，跳过
            if (pid != -1 && ptr->pid != pid) continue;

            has_child = true;

            // 发现僵尸进程 (ZOMBIE/DIED)
            if (ptr->state == TASK_DIED) {
                child = ptr;
                goto found;
            }
        }

        // 如果有子进程但都在运行，则阻塞当前进程等待
        if (has_child) {
            task->waitpid = pid;
            task_block(task, NULL, TASK_WAITING, TIMELESS);
            continue; // 被唤醒后重新扫描
        }

        // 没有符合条件的子进程 (ECHILD)
        break;
    }
    irqrestore(intr);
    return -1;

found:
    if (status) *status = child->exit_status;
    pid_t ret = child->pid;

    // 彻底销毁子进程 PCB 与内核栈
    assert(!(child->flags & TASK_ON_RQ));
    tasks_table[child->pid] = NULL;
    list_remove(&child->sibling);
    free_kpage((u32)child, 1);

    irqrestore(intr);
    return ret;
}

// ----------------------------------------------------------------------------
// 其他辅助
// ----------------------------------------------------------------------------

void task_prepare_user_mode() {
    task_t *task = running_task();

    task->nice = NICE_DEFAULT;
    task->weight = sched_nice_to_weight(task->nice);

    if (task->vmap == &kernel_map) {
        // 为用户进程分配独立的内存位图
        task->vmap = kmalloc(sizeof(bitmap_t));
        void *buf = (void *)alloc_kpage(1);
        bitmap_init(task->vmap, buf, USER_MMAP_SIZE / PAGE_SIZE / 8, USER_MMAP_ADDR / PAGE_SIZE);

        // 复制页表并切换
        task->pde = (u32)copy_pde();
    }

    set_cr3(task->pde);
}

void task_to_user_mode(target_t target) {
    task_t *task = running_task();
    
    // 重置内核栈顶
    // 注意：这里只是为了清理栈空间，真正切换靠 iret

    task_prepare_user_mode();

    // 构造 Ring3 中断帧
    u32 stack_top = (u32)task + PAGE_SIZE;
    stack_top -= sizeof(intr_frame_t);
    intr_frame_t *iframe = (intr_frame_t *)stack_top;

    // memset(iframe, 0, sizeof(intr_frame_t)); // ! error dont zero
    
    iframe->vector = 0x20; // 这里的 vector 意义不大，主要是为了对齐
    iframe->cs = USER_CODE_SELECTOR | 3;
    iframe->ds = USER_DATA_SELECTOR | 3;
    iframe->es = USER_DATA_SELECTOR | 3;
    iframe->fs = USER_DATA_SELECTOR | 3;
    iframe->gs = USER_DATA_SELECTOR | 3;
    iframe->ss = USER_DATA_SELECTOR | 3;
    
    iframe->eip = (u32)target;
    iframe->esp = USER_STACK_TOP; // 用户栈顶
    iframe->eflags = (0x200 | 0x2); // IF=1 (开中断), IOPL=0

    // 暴力修改 ESP 并跳转到中断退出函数
    // 这样执行 iret 时就会弹出我们构造的 Ring3 上下文
    asm volatile (
        "movl %0, %%esp \n"
        "jmp interrupt_exit \n"
        : : "r"(iframe) : "memory"
    );
}

pid_t sys_getpid() { return running_task()->pid; }
pid_t sys_getppid() { return running_task()->ppid; }


extern void idle_thread();
extern void init_thread();
extern void sync_thread();

// 修复启动时的崩溃：初始化 0号任务 (Boot Task)
static void task_setup() {
    // 1. 获取当前(Boot)任务的 PCB 地址 (位于 boot 栈页底，仅清零 PCB 区域，不触及当前栈帧)
    task_t *task = running_task();
    assert((u32)&task > (u32)task + sizeof(task_t));
    memset(task, 0, sizeof(task_t));

    // 2. 显式初始化 Boot 任务字段，避免依赖未清零的物理内存
    task->state = TASK_INIT;
    task->nice = NICE_DEFAULT;
    task->weight = sched_nice_to_weight(NICE_DEFAULT);
    task->sched_slice = jiffy;
    task->ticks = 1;
    task->magic = XJOS_MAGIC;

    // 3. 清空任务表
    memset(tasks_table, 0, sizeof(tasks_table));
}

void task_init() {
    list_init(&block_list);
    list_init(&sleep_list);
    sched_init();

    // 1. 初始化当前所在的 Boot 任务
    task_setup();

    // 2. 创建系统级任务
    idle_task = task_create(idle_thread, "idle", NICE_MAX, KERNEL_USER);
    task_create(init_thread, "init", NICE_DEFAULT, NORMAL_USER);
    task_create(sync_thread, "sync", NICE_DEFAULT, NORMAL_USER);
}