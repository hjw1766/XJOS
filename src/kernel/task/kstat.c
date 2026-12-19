#include <xjos/kstat.h>
#include <xjos/task.h>
#include <xjos/sched.h>
#include <xjos/memory.h>
#include <xjos/string.h>
#include <xjos/interrupt.h>

extern task_t *idle_task;
extern task_t *tasks_table[TASK_NR];
extern volatile u32 jiffies;
extern u32 jiffy;

static const char *const states[] = {
    [TASK_INIT] = "init", [TASK_RUNNING] = "running", [TASK_READY] = "ready",
    [TASK_BLOCKED] = "blocked", [TASK_SLEEPING] = "sleep", [TASK_WAITING] = "waiting",
    [TASK_DIED] = "zombie", [TASK_INTERRUPTIBLE] = "interrupt"
};

int sys_kstat(kstat_t *out, size_t size) {
    _Static_assert(TASK_NR <= sizeof(out->tasks) / sizeof(task_info_t), "kstat ABI capacity");
    if (size != sizeof(*out))
        return -EINVAL;
    if (!memory_access(out, size, true, true))
        return -EFAULT;

    // Supervisor writes can bypass read-only COW mappings on this kernel.
    for (u32 page = (u32)out & ~(PAGE_SIZE - 1); page < (u32)out + size; page += PAGE_SIZE)
        if (copy_on_write(page) < 0)
            return -ENOMEM;

    irqsave_t intr = irqsave();
    memset(out, 0, size);
    out->ticks = jiffies;
    out->tick_ms = jiffy;
    out->free_pages = memory_free_pages();
    out->ready = sched_get_task_count();
    out->weight = sched_get_total_weight();
    for (int i = 0; i < TASK_NR; ++i) {
        task_t *t = tasks_table[i];
        if (!t)
            continue;
        task_info_t *row = &out->tasks[out->count++];
        row->pid = t->pid;
        row->ppid = t->ppid;
        row->nice = t->nice;
        strlcpy(row->name, t->name, sizeof(row->name));
        const char *state = states[t->state];
        if (t == idle_task)
            state = "idle";
        else if (t->state == TASK_WAITING && t->waitpid)
            state = "waitpid";
        strlcpy(row->state, state, sizeof(row->state));
    }
    irqrestore(intr);
    return EOK;
}
