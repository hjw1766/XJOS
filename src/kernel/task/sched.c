#include <xjos/sched.h>
#include <xjos/task.h>
#include <xjos/printk.h>
#include <xjos/debug.h>
#include <xjos/memory.h>
#include <xjos/assert.h>
#include <xjos/interrupt.h>
#include <xjos/rbtree.h>
#include <xjos/string.h>
#include <xjos/fpu.h>
#ifdef XJOS_KERNEL_SELFTEST
#include <xjos/errno.h>
#include <xjos/timer.h>
#include <xjos/wait_test.h>
#endif

// === Internal CFS Ready Queue ===
static rb_root_t cfs_ready_root = RB_ROOT; // rbtree root
static u32 cfs_task_count = 0; // ready task count
static u64 cfs_min_vruntime = 0ULL; // monotonic min vruntime floor (ns)
static u32 cfs_total_weight = 0; // total weight of ready tasks in tree

// === External Dependencies (from task.c) ===
extern task_t *idle_task;
extern void task_switch(task_t *next);
extern void task_activate(task_t *task);
extern task_t *running_task(void);
#ifdef XJOS_KERNEL_SELFTEST
extern task_t *tasks_table[TASK_NR];
extern int sys_alarm(int sec);
extern time_t sys_time(void);

typedef struct sched_exit_record_t {
    bool valid;
    pid_t pid;
    int nice;
    u32 weight;
    u64 vruntime;
    u32 create_jiffies;
    u32 exit_jiffies;
    u32 run_ticks;
    u32 ready_ticks;
    u32 block_ticks;
    u32 turnaround_ticks;
    u32 wakeup_delay_ticks;
    u32 wakeup_delay_max;
    u32 wakeup_count;
    u32 dispatch_count;
    u32 preempt_count;
    u32 yield_count;
    u32 block_count;
} sched_exit_record_t;

static sched_exit_record_t sched_exit_records[TASK_NR];
static u32 sched_accounting_errors = 0;
static u32 sched_idle_ticks = 0;
static u64 sched_last_min_vruntime = 0ULL;
#endif


// ===================================
//     CFS Weight/Priority Management
// ===================================

// (Cleaned array to avoid "unrecognized token" errors)
static const u32 prio_to_weight[40] = {
    88761, 71755, 56864, 45169, 36357, 29110, 23358, 18788, 15122, 12173,
    9809,  7915,  6387,  5169,  4194,  3355,  2684,  2157,  1737,  1399,
    1024,  820,   655,   524,   420,   335,   268,   215,   172,   137,
    110,   87,    70,    56,    45,    36,    29,    23,    18,    15
};

/**
 * @brief (Public API) nice to weight conversion
 */
u32 sched_nice_to_weight(int nice) {
    if (nice < NICE_MIN) nice = NICE_MIN;
    if (nice > NICE_MAX) nice = NICE_MAX;
    return prio_to_weight[nice - NICE_MIN];
}

/**
 * @brief (Internal) Advance cfs_min_vruntime monotonically.
 */
static void update_min_vruntime(u64 vruntime) {
    if (vruntime > cfs_min_vruntime) {
        cfs_min_vruntime = vruntime;
    }
}

/**
 * @brief (Internal) Calculate and set task timeslice
 */
static void set_timeslice(task_t *task, u32 total_weight) {
    u32 slice_ms = MIN_TIMESLICE_MS; // default min

    if (total_weight > 0) {
        u64 temp = ((u64)task->weight * SCHED_LATENCY_MS) / total_weight;
        slice_ms = (u32)temp;
    }

    if (slice_ms < MIN_TIMESLICE_MS) { // ensure min
        slice_ms = MIN_TIMESLICE_MS;
    }

    task->sched_slice = slice_ms; // save total slice (ms)
    task->ticks = (int)(slice_ms / jiffy); // convert to clock ticks
    if (task->ticks <= 0) { // at least 1 tick
        task->ticks = 1;
    }
}


// ===================================
//     CFS Core Rbtree Operations
// ===================================

/**
 * @brief (Internal) Raw insert task into CFS ready rbtree.
 * Normalizes vruntime against cfs_min_vruntime.
 */
static void __sched_enqueue_rbt(task_t *task) {
    assert(!get_interrupt_state());
    assert(task != NULL);
    assert(task != idle_task);
    assert(task->magic == XJOS_MAGIC);
    assert(task->state == TASK_READY);
    assert(!(task->flags & TASK_ON_RQ));
    assert(task->weight > 0);

    // vruntime check, update to min if smaller
    if (task->vruntime < cfs_min_vruntime) {
        task->vruntime = cfs_min_vruntime;
    }

    struct rb_node **link = &cfs_ready_root.rb_node;
    struct rb_node *parent = NULL;
    task_t *entry;

    // 1. find insert position
    while (*link) {
        parent = *link;
        entry = rb_entry(parent, task_t, cfs_node);

        if (task->vruntime < entry->vruntime) {
            link = &(*link)->rb_left;
        } else {
            // equal vruntime, insert right
            link = &(*link)->rb_right;
        }
    }

    // 2. link new node
    rb_set_parent(&task->cfs_node, parent);
    task->cfs_node.rb_left = NULL;
    task->cfs_node.rb_right = NULL;
    rb_set_red(&task->cfs_node); // new node is red
    *link = &task->cfs_node;

    // 3. fix rbtree balance
    rb_insert_color(&task->cfs_node, &cfs_ready_root);

    // 4. update membership flag and counters
    task->flags |= TASK_ON_RQ;
    cfs_task_count++;
    cfs_total_weight += task->weight;
}

/**
 * @brief (Internal) Remove task from CFS ready rbtree
 */
static task_t *cfs_dequeue(task_t *task) {
    assert(!get_interrupt_state());
    assert(task != NULL);
    assert(task->flags & TASK_ON_RQ);
    assert(cfs_task_count > 0);
    assert(cfs_total_weight >= task->weight);

    rb_erase(&task->cfs_node, &cfs_ready_root); // remove from tree
    cfs_task_count--;
    cfs_total_weight -= task->weight;
    task->flags &= ~TASK_ON_RQ;

    // clear node pointers
    task->cfs_node.rb_parent_color = 0;
    task->cfs_node.rb_left = NULL;
    task->cfs_node.rb_right = NULL;
    return task;
}

/**
 * @brief (Internal) Pick next best task (tree leftmost node)
 */
static task_t *cfs_pick_next(void) {
    struct rb_node *leftmost = rb_first(&cfs_ready_root);
    if (!leftmost) {
        return NULL; // ready queue empty
    }

    task_t *task = rb_entry(leftmost, task_t, cfs_node);

    // Monotonically advance global min vruntime
    update_min_vruntime(task->vruntime);

    return task;
}


// ===================================
//     Public Scheduler API Implementation
// ===================================

/**
 * @brief (Public API) Initializes the scheduler subsystem.
 */
void sched_init(void) {
    cfs_ready_root = RB_ROOT;
    cfs_task_count = 0;
    cfs_min_vruntime = 0ULL;
    cfs_total_weight = 0;
#ifdef XJOS_KERNEL_SELFTEST
    memset(sched_exit_records, 0, sizeof(sched_exit_records));
    sched_accounting_errors = 0;
    sched_idle_ticks = 0;
    sched_last_min_vruntime = 0ULL;
#endif
}

/**
 * @brief (Public API) Enqueues a new/yielded task. (No bonus)
 */
void sched_enqueue_task(task_t *task) {
    __sched_enqueue_rbt(task);
}

/**
 * @brief (Public API) Wakes up a task, applies bonus, and enqueues.
 */
void sched_wakeup_task(task_t *task) {
    assert(!get_interrupt_state());
    assert(task != NULL);
    assert(!(task->flags & TASK_ON_RQ));

    // Apply "sleeper fairness" bonus.  This is the only place it is applied:
    // task_unblock() used to apply the same correction a second time.
    u32 gran_ms = SCHED_WAKEUP_GRAN_MS;
    u32 weight = task->weight ? task->weight : 1;
    u64 bonus = ((u64)gran_ms * SCHED_VTIME_SCALE * NICE_0_WEIGHT) / weight;
    if (task->vruntime > bonus) {
        task->vruntime -= bonus;
    } else {
        task->vruntime = 0;
    }

    // Enqueue after bonus adjustment
    __sched_enqueue_rbt(task);
}

/**
 * @brief (Public API) Gets the current minimum vruntime.
 */
u64 sched_get_min_vruntime(void) {
    return cfs_min_vruntime;
}

/**
 * @brief (Public API) Gets the current ready task count.
 */
u32 sched_get_task_count(void) {
    return cfs_task_count;
}

/**
 * @brief (Public API) Gets the total weight of ready tasks in the tree.
 */
u32 sched_get_total_weight(void) {
    return cfs_total_weight;
}

/**
 * @brief (Public API) Core Scheduler
 */
void schedule(void) {
    assert(!get_interrupt_state());

    task_t *current = running_task();
    assert(current != NULL);
    assert(current->magic == XJOS_MAGIC);
    assert(!(current->flags & TASK_ON_RQ));
    task_t *next = NULL;
#ifdef XJOS_KERNEL_SELFTEST
    u32 now = jiffies;
#endif

    // --- 1. Update current task vruntime (skip idle and discarded boot task) ---
    if (current != idle_task && current->state != TASK_INIT) {
        u32 total_ticks = current->sched_slice / jiffy;
        if (total_ticks == 0) total_ticks = 1;

        int remaining = current->ticks;
        assert(remaining >= 0 && remaining <= (int)total_ticks);
        u32 ran_ticks = total_ticks - (u32)remaining;
        u32 delta_exec_ms = ran_ticks * jiffy;

        if (delta_exec_ms > 0) {
            if (current->weight == 0) {
                // Safeguard against weight 0
                current->weight = NICE_0_WEIGHT;
            }

            // calc vruntime delta (ns-scaled to preserve precision for high-weight nice)
            u64 vruntime_delta = ((u64)delta_exec_ms * SCHED_VTIME_SCALE * NICE_0_WEIGHT) / current->weight;
            current->vruntime += vruntime_delta;
        }

#ifdef XJOS_KERNEL_SELFTEST
        if (current->stats.active) {
            u32 dt = now - current->stats.state_since;
            if (dt != ran_ticks) {
                sched_accounting_errors++;
            }
            assert(dt == ran_ticks);
            current->stats.run_ticks += dt;
            current->stats.state_since = now;

            if (current->state == TASK_DIED) {
                current->stats.exit_jiffies = now;
                u32 turnaround = current->stats.exit_jiffies - current->stats.create_jiffies;
                u32 sum = current->stats.run_ticks + current->stats.ready_ticks + current->stats.block_ticks;
                if (turnaround != sum) {
                    sched_accounting_errors++;
                }
                assert(turnaround == sum);

                if (current->pid >= 0 && current->pid < TASK_NR) {
                    sched_exit_record_t *rec = &sched_exit_records[current->pid];
                    rec->valid = true;
                    rec->pid = current->pid;
                    rec->nice = current->nice;
                    rec->weight = current->weight;
                    rec->vruntime = current->vruntime;
                    rec->create_jiffies = current->stats.create_jiffies;
                    rec->exit_jiffies = current->stats.exit_jiffies;
                    rec->run_ticks = current->stats.run_ticks;
                    rec->ready_ticks = current->stats.ready_ticks;
                    rec->block_ticks = current->stats.block_ticks;
                    rec->turnaround_ticks = turnaround;
                    rec->wakeup_delay_ticks = current->stats.wakeup_delay_ticks;
                    rec->wakeup_delay_max = current->stats.wakeup_delay_max;
                    rec->wakeup_count = current->stats.wakeup_count;
                    rec->dispatch_count = current->stats.dispatch_count;
                    rec->preempt_count = current->stats.preempt_count;
                    rec->yield_count = current->stats.yield_count;
                    rec->block_count = current->stats.block_count;
                }
            } else if (current->state != TASK_RUNNING) {
                current->stats.block_count++;
            }
        }
#endif
    }

    // --- 2. Put current task back (if RUNNING) ---
    if (current->state == TASK_RUNNING && current != idle_task) {
        current->state = TASK_READY;
        // Use the internal enqueue (no "wakeup" bonus for yielding)
        __sched_enqueue_rbt(current);
    }

    // --- 3. Pick next task (min vruntime) ---
    task_t *candidate = cfs_pick_next();

    u32 current_total_weight = cfs_total_weight;

    if (candidate) {
        // --- 4. Remove from ready queue ---
        next = cfs_dequeue(candidate);
    } else {
        // Queue is empty: advance min_vruntime to current's updated vruntime
        // so blocking/exiting the sole runnable task does not leave min_vruntime stale.
        if (current != idle_task && current->state != TASK_INIT) {
            update_min_vruntime(current->vruntime);
        }
        next = idle_task;
    }

    // --- 5. Set new task timeslice ---
    if (next != idle_task) {
        set_timeslice(next, current_total_weight);
    }

    // --- 6. Switch to next task ---
    assert(next != NULL);
    assert(next->magic == XJOS_MAGIC);
    if (current == idle_task && next != idle_task) {
        idle_task->state = TASK_READY;
    }
    next->state = TASK_RUNNING;

#ifdef XJOS_KERNEL_SELFTEST
    if (next != idle_task && next->stats.active) {
        u32 ready_dt = now - next->stats.state_since;
        next->stats.ready_ticks += ready_dt;
        next->stats.state_since = now;
        next->stats.dispatch_count++;
        if (next->stats.wakeup_pending) {
            u32 wlat = now - next->stats.wakeup_jiffies;
            next->stats.wakeup_delay_ticks += wlat;
            if (wlat > next->stats.wakeup_delay_max) {
                next->stats.wakeup_delay_max = wlat;
            }
            next->stats.wakeup_count++;
            next->stats.wakeup_pending = false;
        }
    }
    assert(sched_verify_invariants());
#endif

    if (next != current) {
        fpu_disable(current); // 当前进程禁用FPU
        task_activate(next);
        task_switch(next);
    }
}

#ifdef XJOS_KERNEL_SELFTEST
void sched_stats_on_create(task_t *task) {
    assert(!get_interrupt_state());
    memset(&task->stats, 0, sizeof(task->stats));
    u32 now = jiffies;
    task->stats.create_jiffies = now;
    task->stats.state_since = now;
    task->stats.active = true;
    if (task->pid >= 0 && task->pid < TASK_NR) {
        sched_exit_records[task->pid].valid = false;
    }
}

void sched_stats_on_unblock(task_t *task) {
    assert(!get_interrupt_state());
    if (!task->stats.active)
        return;
    u32 now = jiffies;
    u32 block_dt = now - task->stats.state_since;
    task->stats.block_ticks += block_dt;
    task->stats.state_since = now;
    task->stats.wakeup_jiffies = now;
    task->stats.wakeup_pending = true;
}

void sched_stats_on_yield(task_t *task) {
    assert(!get_interrupt_state());
    if (task && task->stats.active) {
        task->stats.yield_count++;
    }
}

void sched_stats_on_preempt(task_t *task) {
    assert(!get_interrupt_state());
    if (task && task->stats.active) {
        task->stats.preempt_count++;
    }
}

void sched_stats_on_idle_tick(void) {
    sched_idle_ticks++;
}

static bool rb_verify_subtree(struct rb_node *node, struct rb_node *expected_parent,
                              u32 *count_out, u32 *weight_out,
                              task_t **prev_out, task_t **first_out, int *bh_out) {
    if (!node) {
        *bh_out = 1;
        return true;
    }
    if (rb_parent(node) != expected_parent)
        return false;
    if (rb_is_red(node)) {
        if (node->rb_left && rb_is_red(node->rb_left))
            return false;
        if (node->rb_right && rb_is_red(node->rb_right))
            return false;
    }

    int left_bh = 0;
    if (!rb_verify_subtree(node->rb_left, node, count_out, weight_out, prev_out, first_out, &left_bh))
        return false;

    task_t *task = rb_entry(node, task_t, cfs_node);
    if (task == idle_task || task->magic != XJOS_MAGIC ||
        task->state != TASK_READY || !(task->flags & TASK_ON_RQ) || task->weight == 0)
        return false;

    if (!*first_out)
        *first_out = task;
    if (*prev_out && (*prev_out)->vruntime > task->vruntime)
        return false;
    *prev_out = task;
    (*count_out)++;
    *weight_out += task->weight;

    int right_bh = 0;
    if (!rb_verify_subtree(node->rb_right, node, count_out, weight_out, prev_out, first_out, &right_bh))
        return false;

    if (left_bh != right_bh)
        return false;
    *bh_out = left_bh + (rb_is_black(node) ? 1 : 0);
    return true;
}

bool sched_verify_invariants(void) {
    assert(!get_interrupt_state());
    if (sched_accounting_errors != 0)
        return false;
    if (cfs_min_vruntime < sched_last_min_vruntime)
        return false;
    sched_last_min_vruntime = cfs_min_vruntime;

    if (!cfs_ready_root.rb_node) {
        if (cfs_task_count != 0 || cfs_total_weight != 0)
            return false;
    } else {
        if (!rb_is_black(cfs_ready_root.rb_node))
            return false;
        u32 node_count = 0;
        u32 weight_sum = 0;
        task_t *prev = NULL;
        task_t *first = NULL;
        int bh = 0;
        if (!rb_verify_subtree(cfs_ready_root.rb_node, NULL,
                               &node_count, &weight_sum, &prev, &first, &bh))
            return false;
        if (node_count != cfs_task_count || weight_sum != cfs_total_weight)
            return false;
        struct rb_node *leftmost = rb_first(&cfs_ready_root);
        if (!leftmost || rb_entry(leftmost, task_t, cfs_node) != first)
            return false;
    }

    u32 table_on_rq = 0;
    for (u32 i = 0; i < TASK_NR; i++) {
        task_t *t = tasks_table[i];
        if (!t)
            continue;
        if (t == idle_task && (t->flags & TASK_ON_RQ))
            return false;
        if (t->state == TASK_DIED && (t->flags & TASK_ON_RQ))
            return false;
        if (t->flags & TASK_ON_RQ) {
            if (t->state != TASK_READY)
                return false;
            table_on_rq++;
        }
    }
    if (table_on_rq != cfs_task_count)
        return false;
    return true;
}

static int sched_run_kernel_core_test(void) {
    assert(!get_interrupt_state());
    if (!sched_verify_invariants())
        return -EIO;

    // 1. nice -> weight boundary & monotonicity
    u32 prev_w = sched_nice_to_weight(NICE_MIN - 5);
    if (prev_w != sched_nice_to_weight(NICE_MIN))
        return -EIO;
    for (int n = NICE_MIN + 1; n <= NICE_MAX; n++) {
        u32 w = sched_nice_to_weight(n);
        if (w == 0 || w >= prev_w)
            return -EIO;
        prev_w = w;
    }
    if (sched_nice_to_weight(NICE_DEFAULT) != NICE_0_WEIGHT)
        return -EIO;
    if (sched_nice_to_weight(NICE_MAX + 5) != sched_nice_to_weight(NICE_MAX))
        return -EIO;

    // 2. sleep(0) must return immediately without hanging
    u32 t0 = jiffies;
    task_sleep(0);
    if ((u32)(jiffies - t0) > 1)
        return -EIO;

    // 3. Sub-jiffy sleep(1) rounds up to >= 1 tick; sleep(15) rounds up to >= 2 ticks; sleep(30) >= 3 ticks
    t0 = jiffies;
    task_sleep(1);
    u32 d1 = jiffies - t0;
    if (d1 < 1)
        return -EIO;

    t0 = jiffies;
    task_sleep(15);
    u32 d15 = jiffies - t0;
    if (d15 < 2)
        return -EIO;

    u32 idle_before = sched_idle_ticks;
    t0 = jiffies;
    task_sleep(50);
    u32 d50 = jiffies - t0;
    if (d50 < 5)
        return -EIO;
    // System is quiet during core test so idle task should have accumulated ticks
    if (sched_idle_ticks <= idle_before)
        return -EIO;

    // 4. alarm(5) then alarm(0) cancels cleanly with task->alarm == NULL
    task_t *self = running_task();
    sys_alarm(5);
    if (self->alarm == NULL)
        return -EIO;
    sys_alarm(0);
    if (self->alarm != NULL)
        return -EIO;

    // 5. sys_time() sanity
    if (sys_time() <= 0)
        return -EIO;

    // 6. Final invariants & zero accounting errors
    if (!sched_verify_invariants() || sched_accounting_errors != 0)
        return -EIO;

    DEBUGK("@@SCHED_KCORE:d1=%u:d15=%u:d50=%u:idle_delta=%u:acct_err=%u@@\n",
           d1, d15, d50, (u32)(sched_idle_ticks - idle_before), sched_accounting_errors);
    return EOK;
}

int sched_test_command(u32 cmd) {
    assert(!get_interrupt_state());
    if (cmd == TEST_SCHED_VERIFY) {
        return sched_verify_invariants() ? EOK : -EIO;
    }
    if (cmd == TEST_SCHED_KERNEL_CORE) {
        return sched_run_kernel_core_test();
    }
    if (cmd == TEST_SCHED_JIFFIES) {
        return (int)jiffies;
    }
    if (cmd >= TEST_SCHED_NICE_BASE && cmd < TEST_SCHED_NICE_BASE + 40) {
        int nice = (int)(cmd - TEST_SCHED_NICE_BASE) + NICE_MIN;
        // Flush accumulated ticks under old weight before changing weight.
        schedule();
        task_t *self = running_task();
        self->nice = nice;
        self->weight = sched_nice_to_weight(nice);
        // Re-schedule so set_timeslice() takes effect immediately with new weight.
        schedule();
        return EOK;
    }
    if (cmd >= TEST_SCHED_STAT_BASE && cmd < TEST_SCHED_STAT_BASE + TASK_NR) {
        u32 pid = cmd - TEST_SCHED_STAT_BASE;
        sched_exit_record_t *rec = &sched_exit_records[pid];
        if (!rec->valid)
            return -ENOENT;
        if (rec->turnaround_ticks != rec->run_ticks + rec->ready_ticks + rec->block_ticks)
            return -EIO;
        if (sched_accounting_errors != 0)
            return -EIO;
        u32 vrun_us = (u32)(rec->vruntime / 1000ULL);
        DEBUGK("@@SCHEDSTAT:pid=%d:nice=%d:weight=%u:run=%u:ready=%u:block=%u:turn=%u:"
               "wcnt=%u:wsum=%u:wmax=%u:disp=%u:preempt=%u:yield=%u:blkcnt=%u:vrun_us=%u@@\n",
               rec->pid, rec->nice, rec->weight,
               rec->run_ticks, rec->ready_ticks, rec->block_ticks, rec->turnaround_ticks,
               rec->wakeup_count, rec->wakeup_delay_ticks, rec->wakeup_delay_max,
               rec->dispatch_count, rec->preempt_count, rec->yield_count,
               rec->block_count, vrun_us);
        return (int)rec->run_ticks;
    }
    return -EINVAL;
}
#endif
