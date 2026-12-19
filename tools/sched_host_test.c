// Host-only i386 deterministic test for XJOS rbtree, timer, and CFS scheduler.
// Links directly against the real kernel objects (sched.o, rbtree.o, timer.o, string.o).
#include <xjos/assert.h>
#include <xjos/debug.h>
#include <xjos/interrupt.h>
#include <xjos/rbtree.h>
#include <xjos/sched.h>
#include <xjos/string.h>
#include <xjos/task.h>
#include <xjos/timer.h>

static bool intr_enabled = false;
u32 volatile jiffies = 0;
u32 jiffy = 10;

static task_t idle_storage;
task_t *idle_task = &idle_storage;
static task_t *cur_task = &idle_storage;
static task_t *last_switched = NULL;
static int switch_count = 0;

#define POOL_SIZE 128
static timer_t timer_pool[POOL_SIZE];
static bool timer_used[POOL_SIZE];
static int active_allocs = 0;

static noreturn void finish(int status) {
    __asm__ volatile("int $0x80" : : "a"(1), "b"(status));
    __builtin_unreachable();
}

#define CHECK(expr) do { if (!(expr)) finish(__LINE__); } while (0)

void assertion_failed(char *e, char *f, char *b, int line) {
    (void)e; (void)f; (void)b; (void)line;
    finish(250);
}
void debug(char *file, int line, const char *fmt, ...) {
    (void)file; (void)line; (void)fmt;
}

bool get_interrupt_state(void) { return intr_enabled; }
irqsave_t irqsave(void) { bool old = intr_enabled; intr_enabled = false; return old; }
void irqrestore(irqsave_t old) { intr_enabled = old; }

void *kmalloc(size_t size) {
    CHECK(size <= sizeof(timer_t));
    for (int i = 0; i < POOL_SIZE; i++) {
        if (!timer_used[i]) {
            timer_used[i] = true;
            active_allocs++;
            memset(&timer_pool[i], 0, sizeof(timer_t));
            return &timer_pool[i];
        }
    }
    finish(251);
}

void kfree(void *ptr) {
    for (int i = 0; i < POOL_SIZE; i++) {
        if (&timer_pool[i] == ptr) {
            CHECK(timer_used[i]);
            timer_used[i] = false;
            active_allocs--;
            return;
        }
    }
    finish(252);
}

task_t *running_task(void) { return cur_task; }
void fpu_disable(task_t *task) { (void)task; }
void task_activate(task_t *task) {
    CHECK(task != NULL && task->magic == XJOS_MAGIC && task->state != TASK_DIED);
}
void task_switch(task_t *next) {
    cur_task = next;
    last_switched = next;
    switch_count++;
}

static int unblock_calls = 0;
static task_t *last_unblocked = NULL;
static int last_unblock_reason = 0;
void task_unblock(task_t *task, int reason) {
    unblock_calls++;
    last_unblocked = task;
    last_unblock_reason = reason;
}

typedef struct {
    struct rb_node node;
    u64 key;
    u32 id;
} test_node_t;

static int verify_rb_rec(struct rb_node *n, struct rb_node *parent,
                         u32 *cnt, u64 *prev_key, bool *has_prev, struct rb_node **first) {
    if (!n)
        return 1;
    CHECK(rb_parent(n) == parent);
    if (rb_is_red(n)) {
        CHECK(!n->rb_left || rb_is_black(n->rb_left));
        CHECK(!n->rb_right || rb_is_black(n->rb_right));
    }
    int lbh = verify_rb_rec(n->rb_left, n, cnt, prev_key, has_prev, first);
    test_node_t *tn = rb_entry(n, test_node_t, node);
    if (!*first) *first = n;
    if (*has_prev) CHECK(*prev_key <= tn->key);
    *prev_key = tn->key;
    *has_prev = true;
    (*cnt)++;
    int rbh = verify_rb_rec(n->rb_right, n, cnt, prev_key, has_prev, first);
    CHECK(lbh == rbh);
    return lbh + (rb_is_black(n) ? 1 : 0);
}

static void verify_rb_tree(rb_root_t *root, u32 expected_cnt) {
    if (expected_cnt == 0) {
        CHECK(root->rb_node == NULL);
        CHECK(rb_first(root) == NULL);
        return;
    }
    CHECK(root->rb_node != NULL);
    CHECK(rb_is_black(root->rb_node));
    u32 cnt = 0;
    u64 prev = 0;
    bool has_prev = false;
    struct rb_node *first = NULL;
    verify_rb_rec(root->rb_node, NULL, &cnt, &prev, &has_prev, &first);
    CHECK(cnt == expected_cnt);
    CHECK(rb_first(root) == first);
}

static void rb_insert_test(rb_root_t *root, test_node_t *tn) {
    struct rb_node **link = &root->rb_node;
    struct rb_node *parent = NULL;
    while (*link) {
        parent = *link;
        test_node_t *cur = rb_entry(parent, test_node_t, node);
        if (tn->key < cur->key)
            link = &(*link)->rb_left;
        else
            link = &(*link)->rb_right;
    }
    rb_set_parent(&tn->node, parent);
    tn->node.rb_left = NULL;
    tn->node.rb_right = NULL;
    rb_set_red(&tn->node);
    *link = &tn->node;
    rb_insert_color(&tn->node, root);
}

static void test_rbtree_stress(void) {
    static test_node_t nodes[64];
    rb_root_t root = RB_ROOT;

    for (u32 i = 0; i < 64; i++) {
        memset(&nodes[i], 0, sizeof(nodes[i]));
        nodes[i].key = i * 10;
        nodes[i].id = i;
        rb_insert_test(&root, &nodes[i]);
        verify_rb_tree(&root, i + 1);
    }
    for (u32 i = 0; i < 64; i++) {
        struct rb_node *first = rb_first(&root);
        CHECK(first == &nodes[i].node);
        rb_erase(first, &root);
        verify_rb_tree(&root, 63 - i);
    }

    for (u32 i = 0; i < 32; i++) {
        memset(&nodes[i], 0, sizeof(nodes[i]));
        nodes[i].key = 500;
        nodes[i].id = i;
        rb_insert_test(&root, &nodes[i]);
        verify_rb_tree(&root, i + 1);
    }
    for (u32 i = 0; i < 32; i++) {
        struct rb_node *first = rb_first(&root);
        CHECK(rb_entry(first, test_node_t, node)->id == i);
        rb_erase(first, &root);
        verify_rb_tree(&root, 31 - i);
    }

    u32 seed = 0x12345678u;
    for (u32 i = 0; i < 64; i++) {
        seed = seed * 1664525u + 1013904223u;
        memset(&nodes[i], 0, sizeof(nodes[i]));
        nodes[i].key = (seed >> 16) % 20;
        nodes[i].id = i;
        rb_insert_test(&root, &nodes[i]);
        verify_rb_tree(&root, i + 1);
    }
    for (u32 step = 0; step < 64; step++) {
        u32 idx = (step * 17 + 5) & 63;
        rb_erase(&nodes[idx].node, &root);
        verify_rb_tree(&root, 63 - step);
    }
}

static int fire_order[8];
static int fire_cnt = 0;
static void record_cb(timer_t *t) {
    CHECK(fire_cnt < 8);
    fire_order[fire_cnt++] = (int)(u32)t->arg;
}

static void test_timer_wraparound_and_rounding(void) {
    extern void timer_init(void);
    timer_init();
    intr_enabled = false;

    CHECK(timer_ms_to_ticks(0) == 0);
    CHECK(timer_ms_to_ticks(1) == 1);
    CHECK(timer_ms_to_ticks(9) == 1);
    CHECK(timer_ms_to_ticks(10) == 1);
    CHECK(timer_ms_to_ticks(11) == 2);
    CHECK(timer_ms_to_ticks(15) == 2);
    CHECK(timer_ms_to_ticks(100) == 10);
    CHECK(timer_ms_to_ticks(TIMER_MAX_MS) == (TIMER_MAX_MS - 1) / 10 + 1);
    CHECK(timer_ms_to_ticks(0xFFFFFFFFu) == (TIMER_MAX_MS - 1) / 10 + 1);

    // Signed-int boundary (0x7FFFFFFE -> 0x80000003)
    jiffies = 0x7FFFFFFEu;
    fire_cnt = 0;
    timer_add(50, record_cb, (void *)3, NULL);
    timer_add(10, record_cb, (void *)1, NULL);
    timer_add(30, record_cb, (void *)2, NULL);
    CHECK(active_allocs == 3);

    CHECK(!timer_wakeup());
    jiffies = 0x7FFFFFFFu;
    CHECK(timer_wakeup() && fire_cnt == 1 && fire_order[0] == 1);
    jiffies = 0x80000000u;
    CHECK(!timer_wakeup() && fire_cnt == 1);
    jiffies = 0x80000001u;
    CHECK(timer_wakeup() && fire_cnt == 2 && fire_order[1] == 2);
    jiffies = 0x80000003u;
    CHECK(timer_wakeup() && fire_cnt == 3 && fire_order[2] == 3);
    CHECK(active_allocs == 0);

    // 32-bit wrap-around boundary (0xFFFFFFFC -> 0x00000004)
    jiffies = 0xFFFFFFFCu;
    fire_cnt = 0;
    u32 poll_exp = timer_expire_jiffies(60);
    CHECK(poll_exp == 0x00000002u);
    CHECK(!timer_is_expires(poll_exp));

    timer_t *t_late = timer_add(60, record_cb, (void *)30, NULL);
    timer_t *t_cancel = timer_add(40, record_cb, (void *)99, NULL);
    timer_t *t_early = timer_add(20, record_cb, (void *)10, NULL);
    timer_t *t_upd = timer_add(80, record_cb, (void *)20, NULL);
    timer_put(t_cancel);
    timer_update(t_upd, 50);
    (void)t_late; (void)t_early;
    CHECK(active_allocs == 3);

    jiffies = 0xFFFFFFFDu;
    CHECK(!timer_wakeup() && !timer_is_expires(poll_exp));
    jiffies = 0xFFFFFFFEu;
    CHECK(timer_wakeup() && fire_cnt == 1 && fire_order[0] == 10);
    jiffies = 0x00000000u;
    CHECK(!timer_wakeup() && !timer_is_expires(poll_exp));
    jiffies = 0x00000001u;
    CHECK(timer_wakeup() && fire_cnt == 2 && fire_order[1] == 20 && !timer_is_expires(poll_exp));
    jiffies = 0x00000002u;
    CHECK(timer_wakeup() && fire_cnt == 3 && fire_order[2] == 30 && !timer_is_expires(poll_exp));
    jiffies = 0x00000003u;
    CHECK(timer_is_expires(poll_exp));
    CHECK(active_allocs == 0);
}

static void init_fake_task(task_t *t, pid_t pid, int nice) {
    memset(t, 0, sizeof(*t));
    t->pid = pid;
    t->state = TASK_READY;
    t->nice = nice;
    t->weight = sched_nice_to_weight(nice);
    t->vruntime = sched_get_min_vruntime();
    t->magic = XJOS_MAGIC;
}

static void test_cfs_scheduler(void) {
    intr_enabled = false;
    memset(&idle_storage, 0, sizeof(idle_storage));
    idle_storage.magic = XJOS_MAGIC;
    idle_storage.state = TASK_RUNNING;
    cur_task = &idle_storage;

    sched_init();
    CHECK(sched_get_task_count() == 0);
    CHECK(sched_get_total_weight() == 0);
    CHECK(sched_get_min_vruntime() == 0);

    CHECK(sched_nice_to_weight(-100) == sched_nice_to_weight(-20));
    CHECK(sched_nice_to_weight(0) == NICE_0_WEIGHT);
    CHECK(sched_nice_to_weight(100) == sched_nice_to_weight(19));
    for (int n = NICE_MIN; n < NICE_MAX; n++) {
        CHECK(sched_nice_to_weight(n) > sched_nice_to_weight(n + 1));
    }

    static task_t t1, t2;
    init_fake_task(&t1, 1, 0);
    t1.vruntime = 0;
    sched_wakeup_task(&t1);
    CHECK(t1.vruntime == 0);
    CHECK(sched_get_task_count() == 1);
    CHECK(sched_get_total_weight() == NICE_0_WEIGHT);

    schedule();
    CHECK(cur_task == &t1);
    CHECK(t1.state == TASK_RUNNING);
    CHECK(sched_get_task_count() == 0 && sched_get_total_weight() == 0);
    CHECK(t1.sched_slice == SCHED_LATENCY_MS && t1.ticks == 10);

    // Run 3 ticks and yield
    t1.ticks -= 3;
    schedule();
    CHECK(cur_task == &t1);
    CHECK(t1.vruntime == 30ULL * SCHED_VTIME_SCALE);
    CHECK(t1.ticks == 10);

    // Sub-tick yield (0 ticks elapsed -> 0 charge, no underflow)
    schedule();
    CHECK(cur_task == &t1);
    CHECK(t1.vruntime == 30ULL * SCHED_VTIME_SCALE);

    // Full slice exhaustion (10 ticks)
    t1.ticks = 0;
    schedule();
    CHECK(cur_task == &t1);
    CHECK(t1.vruntime == 130ULL * SCHED_VTIME_SCALE);

    // Sole task blocks -> min_vruntime advances to t1.vruntime
    t1.ticks -= 4;
    t1.state = TASK_SLEEPING;
    schedule();
    CHECK(cur_task == idle_task);
    CHECK(t1.vruntime == 170ULL * SCHED_VTIME_SCALE);
    CHECK(sched_get_min_vruntime() == 170ULL * SCHED_VTIME_SCALE);
    CHECK(sched_get_task_count() == 0 && sched_get_total_weight() == 0);

    // nice = -20 vs nice = 0: non-zero vruntime delta and no starvation
    sched_init();
    cur_task = idle_task;
    idle_task->state = TASK_RUNNING;
    init_fake_task(&t1, 1, -20);
    init_fake_task(&t2, 2, 0);
    sched_enqueue_task(&t1);
    sched_enqueue_task(&t2);
    CHECK(sched_get_task_count() == 2);
    CHECK(sched_get_total_weight() == t1.weight + t2.weight);

    u32 run1 = 0, run2 = 0;
    u64 prev_min = 0;
    schedule();
    for (int tick = 0; tick < 200; tick++) {
        jiffies++;
        if (cur_task == &t1) run1++;
        else if (cur_task == &t2) run2++;
        else finish(253);

        if (cur_task->ticks > 0) cur_task->ticks--;
        if (cur_task->ticks <= 0) {
            schedule();
            u64 cur_min = sched_get_min_vruntime();
            CHECK(cur_min >= prev_min);
            prev_min = cur_min;
        }
    }
    CHECK(t1.vruntime > 0);
    CHECK(run1 > run2 * 5);
    CHECK(run2 >= 2);
    CHECK(sched_get_task_count() == 1);
    CHECK(sched_get_total_weight() == (cur_task == &t1 ? t2.weight : t1.weight));
}

void _start(void) {
    test_rbtree_stress();
    test_timer_wraparound_and_rounding();
    test_cfs_scheduler();
    finish(0);
}
