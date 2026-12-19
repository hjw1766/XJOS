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

#ifdef XJOS_KERNEL_SELFTEST
static int fork_fail_step = 0;

void task_fork_set_fail_step(int step) {
    fork_fail_step = step;
}

static bool fork_inject_fail(int step) {
    if (fork_fail_step == step) {
        fork_fail_step = 0;
        return true;
    }
    return false;
}
#endif

// 公共资源清理辅助：释放 FPU 状态与用户虚拟位图
void task_release_fpu(task_t *task) {
    if (task->fpu) {
        fpu_disable(task);
        kfree(task->fpu);
        task->fpu = NULL;
    }
    task->flags &= ~(TASK_FPU_USED | TASK_FPU_ENABLED);
}

void task_release_vmap(task_t *task) {
    if (task->vmap && task->vmap != &kernel_map) {
        if (task->vmap->bits) {
            free_kpage((u32)task->vmap->bits, 1);
            task->vmap->bits = NULL;
        }
        kfree(task->vmap);
        task->vmap = &kernel_map;
    }
}

// 可失败分配空闲任务槽与 PCB 页（不提前发布到 tasks_table，由调用方在初始化完成后发布）
static task_t *try_alloc_task_slot(pid_t *pid_out, err_t *err_out) {
    for (int i = 0; i < TASK_NR; i++) {
        if (tasks_table[i] == NULL) {
            u32 page = try_alloc_kpage(1);
            if (page == 0) {
                if (err_out) *err_out = -ENOMEM;
                return NULL;
            }
            task_t *task = (task_t *)page;
            memset(task, 0, PAGE_SIZE);
            task->pid = i;
            if (pid_out) *pid_out = i;
            if (err_out) *err_out = EOK;
            return task;
        }
    }
    if (err_out) *err_out = -EAGAIN;
    return NULL;
}

// 内核启动期创建系统线程用（不可恢复失败时 panic）
static task_t *get_free_task() {
    pid_t pid = 0;
    err_t err = EOK;
    task_t *task = try_alloc_task_slot(&pid, &err);
    if (!task) {
        if (err == -ENOMEM) panic("OOM: task creation");
        panic("No free task slot");
    }
    tasks_table[pid] = task;
    return task;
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
    if (parent->uid == KERNEL_USER)
        return -EPERM;

    pid_t pid = 0;
    err_t err = EOK;
#ifdef XJOS_KERNEL_SELFTEST
    if (fork_inject_fail(1))
        return -EAGAIN;
#endif
    task_t *child = try_alloc_task_slot(&pid, &err);
    if (!child)
        return err;

    // 1. 复制父进程 PCB（不提前发布至 tasks_table，也不提前递增共享引用计数）
    memcpy(child, parent, sizeof(task_t));

    // 重构子进程内核栈：切入后直接跳转至 interrupt_exit 返回用户态 (eax = 0)
    intr_frame_t *parent_iframe = (intr_frame_t *)((u32)parent + PAGE_SIZE - sizeof(intr_frame_t));
    intr_frame_t *child_iframe  = (intr_frame_t *)((u32)child + PAGE_SIZE - sizeof(intr_frame_t));
    *child_iframe = *parent_iframe;
    child_iframe->eax = 0;

    task_frame_t *child_task_frame = (task_frame_t *)((u32)child_iframe - sizeof(task_frame_t));
    memset(child_task_frame, 0, sizeof(task_frame_t));
    child_task_frame->eip = interrupt_exit;
    child_task_frame->ebp = 0x44444444;
    child_task_frame->ebx = 0x55555555;
    child->stack = (u32 *)child_task_frame;

    // 2. 修正独立属性（待回滚指针先置安全值）
    child->pid = pid;
    child->ppid = parent->pid;
    child->state = TASK_INIT;
    child->exit_status = 0;
    child->wait_result = EOK;
    child->waitpid = 0;
    child->signal = 0; // POSIX: 未决信号不跨 fork 继承
    child->flags &= ~(TASK_EXITING | TASK_ON_RQ | TASK_FPU_ENABLED);
    child->block_timer = NULL;
    child->timer = NULL;
    child->alarm = NULL;
    child->pwd = NULL;
    child->vmap = &kernel_map;
    child->fpu = NULL;
    child->pde = KERNEL_PAGE_DIR;
    child->magic = XJOS_MAGIC;

    list_init(&child->children);
    list_node_init(&child->sibling);
    list_node_init(&child->node);
    memset(&child->cfs_node, 0, sizeof(child->cfs_node));

    // 3. 依次分配所有可失败资源；任何一步失败均完整回滚，不污染父进程或引用计数
    char *pwd = NULL;
    bitmap_t *vmap = NULL;
    void *vmap_bits = NULL;
    fpu_t *fpu = NULL;
    page_entry_t *new_pde = NULL;

#ifdef XJOS_KERNEL_SELFTEST
    if (fork_inject_fail(2))
        goto rollback;
#endif
    pwd = (char *)try_kmalloc(MAX_PATH_LEN);
    if (!pwd)
        goto rollback;
    strcpy(pwd, parent->pwd ? parent->pwd : "/");
    child->pwd = pwd;

#ifdef XJOS_KERNEL_SELFTEST
    if (fork_inject_fail(3))
        goto rollback;
#endif
    vmap = (bitmap_t *)try_kmalloc(sizeof(bitmap_t));
    if (!vmap)
        goto rollback;
    memset(vmap, 0, sizeof(bitmap_t));
    if (parent->vmap) {
        memcpy(vmap, parent->vmap, sizeof(bitmap_t));
        vmap->bits = NULL;
        if (parent->vmap->bits) {
#ifdef XJOS_KERNEL_SELFTEST
            if (fork_inject_fail(4)) {
                kfree(vmap);
                goto rollback;
            }
#endif
            vmap_bits = (void *)try_alloc_kpage(1);
            if (!vmap_bits) {
                kfree(vmap);
                goto rollback;
            }
            memcpy(vmap_bits, parent->vmap->bits, PAGE_SIZE);
            vmap->bits = vmap_bits;
        }
    }
    child->vmap = vmap;

    if (parent->fpu) {
#ifdef XJOS_KERNEL_SELFTEST
        if (fork_inject_fail(5))
            goto rollback;
#endif
        fpu = (fpu_t *)try_kmalloc(sizeof(fpu_t));
        if (!fpu)
            goto rollback;
        memcpy(fpu, parent->fpu, sizeof(fpu_t));
        child->fpu = fpu;
    }

#ifdef XJOS_KERNEL_SELFTEST
    if (fork_inject_fail(6))
        goto rollback;
#endif
    new_pde = copy_pde();
    if (!new_pde)
        goto rollback;
    child->pde = (u32)new_pde;

    // 4. 提交点：此后不再有可失败操作，递增共享引用计数并发布任务
    for (int i = 0; i < TASK_FILE_NR; i++) {
        file_t *file = child->files[i];
        if (file) {
            file->count++;
        }
    }
    if (child->ipwd) child->ipwd->count++;
    if (child->iroot) child->iroot->count++;
    if (child->iexec) child->iexec->count++;

    child->vruntime = sched_get_min_vruntime();
    child->sched_slice = 0;
    child->ticks = 0;
    child->state = TASK_READY;

    tasks_table[pid] = child;
    list_pushback(&parent->children, &child->sibling);
#ifdef XJOS_KERNEL_SELFTEST
    sched_stats_on_create(child);
#endif
    sched_enqueue_task(child);

    return child->pid;

rollback:
    task_release_fpu(child);
    task_release_vmap(child);
    if (child->pwd) {
        kfree(child->pwd);
        child->pwd = NULL;
    }
    free_kpage((u32)child, 1);
    return -ENOMEM;
}

// 如果是会话领导者，杀死整个会话
static void task_kill_session(task_t *task) {
    if (!task_leader(task)) return;

    for (size_t i = 0; i < TASK_NR; i++) {
        task_t *child = tasks_table[i];
        if (!child || child->state == TASK_DIED) continue;

        if (task == child || task->sid != child->sid) continue;

        task_post_signal(child, SIGHUP);
    }
}

static void task_free_tty(task_t *task) {
    if (task_leader(task) && task->tty > 0) {
        device_t *device = device_get(task->tty);
        if (device && device->ptr) {
            tty_t *tty = (tty_t *)device->ptr;
            tty->pgid = 0; // 解除终端关联
        }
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

    task_release_fpu(task);
    task_release_vmap(task);

#ifdef XJOS_KERNEL_SELFTEST
    extern u32 task_exit_selftest_pre_pde(task_t *task);
    extern void task_exit_selftest_post_pde(task_t *task, u32 old_pde);
    u32 selftest_old_pde = task_exit_selftest_pre_pde(task);
#endif

    // 3. Destroy user address space and switch CR3 & task->pde to KERNEL_PAGE_DIR
    //    atomically before releasing the old page directory frame.
    if (task->pde != KERNEL_PAGE_DIR)
        free_pde();

#ifdef XJOS_KERNEL_SELFTEST
    task_exit_selftest_post_pde(task, selftest_old_pde);
#endif

    LOGK("task %s 0x%p exit...\n", task->name, task);

    // 4. Atomic zombie transition (no further blocking): reparent orphaned
    //    children to init (PID 1), publish final exit_status, enter TASK_DIED,
    //    notify reaper/parent (SIGCHLD and waitpid wakeup), then schedule away.
    (void)irqsave();

    task_t *reaper = tasks_table[1];
    task_t *parent = (task->ppid > 0 && task->ppid < TASK_NR) ? tasks_table[task->ppid] : NULL;
    if (!parent || parent->state == TASK_DIED) {
        parent = reaper;
        if (parent && parent != task) {
            task->ppid = parent->pid;
            if (!task->sibling.next)
                list_pushback(&parent->children, &task->sibling);
        }
    }

    bool adopted_zombie = false;
    if (reaper && task != reaper) {
        while (!list_empty(&task->children)) {
            list_node_t *node = list_pop(&task->children);
            task_t *child = list_entry(node, task_t, sibling);
            child->ppid = reaper->pid;
            list_pushback(&reaper->children, &child->sibling);
            if (child->state == TASK_DIED)
                adopted_zombie = true;
        }
    }

    task->exit_status = status;
    task->state = TASK_DIED;

    if (adopted_zombie && reaper && reaper != parent) {
        task_post_signal(reaper, SIGCHLD);
        if (reaper->state == TASK_WAITING && reaper->waitpid == -1) {
            task_unblock(reaper, EOK);
        }
    }

    if (parent && parent != task) {
        task_notify_parent(task);
        if (parent->state == TASK_WAITING &&
           (parent->waitpid == -1 || parent->waitpid == task->pid)) {
            task_unblock(parent, EOK);
        }
    }

    schedule();
    panic("task_exit: schedule returned to dead task %s\n", task->name);
}

static void task_reap_child(task_t *child) {
    assert(!get_interrupt_state());
    assert(child->state == TASK_DIED);
    assert(!(child->flags & TASK_ON_RQ));
    assert(!child->node.next && !child->node.prev);
    assert(!child->block_timer && !child->timer && !child->alarm);

    tasks_table[child->pid] = NULL;
    if (child->sibling.next)
        list_remove(&child->sibling);
    free_kpage((u32)child, 1);
}

pid_t task_waitpid(pid_t pid, int32 *status) {
    task_t *task = running_task();
    if (status && task->uid != KERNEL_USER &&
        !memory_access(status, sizeof(int32), true, true)) {
        return -EFAULT;
    }
    if (pid != -1 && pid <= 0) {
        return -ECHILD;
    }

    irqsave_t intr = irqsave();
    task_t *child = NULL;

    while (true) {
        bool has_child = false;

        list_node_t *node;
        list_for_each(node, &task->children) {
            task_t *ptr = list_entry(node, task_t, sibling);

            if (pid != -1 && ptr->pid != pid) continue;

            has_child = true;

            if (ptr->state == TASK_DIED) {
                child = ptr;
                goto found;
            }
        }

        if (has_child) {
            if (task_signal_pending(task)) {
                irqrestore(intr);
                return -EINTR;
            }
            task->waitpid = pid;
            err_t wret = task_block(task, NULL, TASK_WAITING, TIMELESS);
            task->waitpid = 0;
            if (wret == -EINTR) {
                irqrestore(intr);
                return -EINTR;
            }
            continue;
        }

        break;
    }
    irqrestore(intr);
    return -ECHILD;

found:
    if (status) *status = child->exit_status;
    pid_t ret = child->pid;
    task_reap_child(child);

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
        page_entry_t *new_pde = copy_pde();
        if (!new_pde) panic("OOM: init pde");
        task->pde = (u32)new_pde;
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