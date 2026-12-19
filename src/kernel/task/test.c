#include <xjos/string.h>
#include <xjos/types.h>
#include <xjos/cpu.h>
#include <xjos/printk.h>
#include <xjos/debug.h>
#include <xjos/errno.h>
#include <xjos/interrupt.h>
#include <xjos/spinlock.h>
#include <xjos/task.h>
#include <xjos/wait_test.h>
#include <xjos/memory.h>
#include <xjos/assert.h>
#include <xjos/net.h>
#include <fs/stat.h>
#include <fs/fs.h>

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

#ifdef XJOS_KERNEL_SELFTEST
extern task_t *tasks_table[TASK_NR];
extern u32 file_active_count(void);
extern u32 inode_active_count(void);

static int kirq_pass = 0;
static int kirq_fail = 0;
static volatile int exit_hook_armed = 0;

static void kirq_report(const char *name, bool ok) {
    if (ok) {
        kirq_pass++;
        LOGK("@@KIRQ_PASS:%s@@\n", name);
    } else {
        kirq_fail++;
        LOGK("@@KIRQ_FAIL:%s@@\n", name);
    }
}

static err_t run_irq_selftest(void) {
    kirq_pass = 0;
    kirq_fail = 0;

    // Preserve syscall entry interrupt state (interrupt gate enters with IF=0).
    irqsave_t outer = irqsave();

    // 1. Initial IF=1: irqsave disables IF and returns true; irqrestore re-enables IF.
    bool ok1 = true;
    set_interrupt_state(true);
    if (!get_interrupt_state()) ok1 = false;
    irqsave_t s1 = irqsave();
    if (!s1 || get_interrupt_state()) ok1 = false;
    irqrestore(s1);
    if (!get_interrupt_state()) ok1 = false;
    set_interrupt_state(false);
    kirq_report("irq_if1_restore", ok1);

    // 2. Initial IF=0: irqsave returns false and keeps IF=0; irqrestore keeps IF=0.
    bool ok2 = true;
    set_interrupt_state(false);
    if (get_interrupt_state()) ok2 = false;
    irqsave_t s2 = irqsave();
    if (s2 || get_interrupt_state()) ok2 = false;
    irqrestore(s2);
    if (get_interrupt_state()) ok2 = false;
    kirq_report("irq_if0_keep_off", ok2);

    // 3. 2-level and 3-level nested irqsave/irqrestore starting from IF=1 and IF=0.
    bool ok3 = true;
    set_interrupt_state(true);
    irqsave_t n1 = irqsave();
    if (!n1 || get_interrupt_state()) ok3 = false;
    irqsave_t n2 = irqsave();
    if (n2 || get_interrupt_state()) ok3 = false;
    irqrestore(n2);
    if (get_interrupt_state()) ok3 = false;
    irqsave_t n2b = irqsave();
    irqsave_t n3 = irqsave();
    if (n2b || n3 || get_interrupt_state()) ok3 = false;
    irqrestore(n3);
    if (get_interrupt_state()) ok3 = false;
    irqrestore(n2b);
    if (get_interrupt_state()) ok3 = false;
    irqrestore(n1);
    if (!get_interrupt_state()) ok3 = false;
    set_interrupt_state(false);

    irqsave_t z1 = irqsave();
    irqsave_t z2 = irqsave();
    irqsave_t z3 = irqsave();
    if (z1 || z2 || z3 || get_interrupt_state()) ok3 = false;
    irqrestore(z3);
    if (get_interrupt_state()) ok3 = false;
    irqrestore(z2);
    if (get_interrupt_state()) ok3 = false;
    irqrestore(z1);
    if (get_interrupt_state()) ok3 = false;
    kirq_report("irq_nested_2_and_3", ok3);

    // 4. Nested distinct spinlocks released in reverse (LIFO) order from IF=1 and IF=0.
    bool ok4 = true;
    spinlock_t lock_a, lock_b;
    spin_init(&lock_a, "selftest_a");
    spin_init(&lock_b, "selftest_b");

    set_interrupt_state(true);
    spin_lock(&lock_a);
    if (lock_a.locked != 1 || get_interrupt_state() || !lock_a.intr_state) ok4 = false;
    spin_lock(&lock_b);
    if (lock_b.locked != 1 || get_interrupt_state() || lock_b.intr_state) ok4 = false;
    spin_unlock(&lock_b);
    if (lock_b.locked != 0 || lock_a.locked != 1 || get_interrupt_state()) ok4 = false;
    spin_unlock(&lock_a);
    if (lock_a.locked != 0 || !get_interrupt_state()) ok4 = false;

    set_interrupt_state(false);
    spin_lock(&lock_a);
    spin_lock(&lock_b);
    if (get_interrupt_state()) ok4 = false;
    spin_unlock(&lock_b);
    if (get_interrupt_state()) ok4 = false;
    spin_unlock(&lock_a);
    if (get_interrupt_state()) ok4 = false;
    kirq_report("spinlock_nested_lifo", ok4);

    irqrestore(outer);
    LOGK("@@KIRQ_SUMMARY:%d:%d@@\n", kirq_pass, kirq_fail);
    return kirq_fail == 0 ? EOK : -EIO;
}

static err_t log_kernel_resources(void) {
    u32 tasks = 0;
    for (size_t i = 0; i < TASK_NR; i++) {
        if (tasks_table[i] != NULL)
            tasks++;
    }
    u32 files = file_active_count();
    u32 inodes = inode_active_count();
    u32 pages = memory_free_pages();
    LOGK("@@KRES:free_pages=%d:tasks=%d:files=%d:inodes=%d@@\n",
         (int)pages, (int)tasks, (int)files, (int)inodes);
    return EOK;
}

u32 task_exit_selftest_pre_pde(task_t *task) {
    if (!exit_hook_armed || task->uid == KERNEL_USER)
        return 0;

    u32 old_pde = task->pde;
    irqsave_t intr = irqsave();
    task_sleep(20);
    err_t wait_res = task->wait_result;
    bool pde_ok = (get_cr3() == old_pde && memory_page_refcount(old_pde) > 0);
    irqrestore(intr);

    LOGK("@@KEXIT_HOOK:pre_pde:pid=%d:wait_res=%d:pde_ok=%d@@\n",
         task->pid, wait_res, pde_ok ? 1 : 0);
    return old_pde;
}

void task_exit_selftest_post_pde(task_t *task, u32 old_pde) {
    if (!old_pde || !exit_hook_armed)
        return;

    exit_hook_armed = 0;

    // Verify CR3 and task->pde switched to KERNEL_PAGE_DIR and old_pde is freed,
    // then sleep/reschedule so task_activate() executes after old_pde was freed.
    irqsave_t intr = irqsave();
    assert(task->pde == KERNEL_PAGE_DIR);
    assert(get_cr3() == KERNEL_PAGE_DIR);
    u8 ref_before = memory_page_refcount(old_pde);
    task_sleep(10);
    u32 cr3_after = get_cr3();
    u8 ref_after = memory_page_refcount(old_pde);
    irqrestore(intr);

    LOGK("@@KEXIT_HOOK:post_pde:pid=%d:cr3=0x%x:old_pde_ref=%d:%d@@\n",
         task->pid, cr3_after, (int)ref_before, (int)ref_after);
}
#endif

err_t sys_test(u32 cmd) {
#ifdef XJOS_KERNEL_SELFTEST
    if (cmd == 0)
        return run_irq_selftest();
    if (cmd == 1) {
        exit_hook_armed = 1;
        return EOK;
    }
    if (cmd == 2)
        return log_kernel_resources();
    return wait_test_command(cmd);
#else
    (void)cmd;
    char *ch = (char *)0xB8000;
    *ch = 'X';
    return EOK;
#endif
}
