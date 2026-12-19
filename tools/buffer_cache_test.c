// Host-only Linux/i386 deterministic multi-task test for buffer.o.
// Links actual normal-build kernel object files:
//   buffer.o, mutex.o, semaphore.o, wait.o, string.o
// Uses lightweight cooperative i386 coroutines so real concurrent tasks
// interleave across device_request(), mutex_lock(), and buffer_waiters.
#include <drivers/device.h>
#include <fs/buffer.h>
#include <xjos/assert.h>
#include <xjos/debug.h>
#include <xjos/errno.h>
#include <xjos/interrupt.h>
#include <xjos/memory.h>
#include <xjos/mutex.h>
#include <xjos/string.h>
#include <xjos/task.h>
#include <xjos/wait.h>

static noreturn void finish(int status) {
    __asm__ volatile("int $0x80" : : "a"(1), "b"(status));
    __builtin_unreachable();
}

static void *sys_mmap2(void *addr, u32 len, int prot, int flags, int fd, u32 pgoff) {
    int ret;
    __asm__ volatile(
        "pushl %%ebp\n\t"
        "movl %7, %%ebp\n\t"
        "int $0x80\n\t"
        "popl %%ebp\n\t"
        : "=a"(ret)
        : "0"(192), "b"(addr), "c"(len), "d"(prot), "S"(flags), "D"(fd), "m"(pgoff)
        : "memory");
    return (void *)ret;
}

#define CHECK(expr) do { if (!(expr)) finish(__LINE__); } while (0)

// ---------------- Cooperative i386 coroutine runtime ----------------
#define MAX_TASKS 8
#define STACK_SIZE 8192

static task_t tasks[MAX_TASKS];
static u8 stacks[MAX_TASKS][STACK_SIZE] __attribute__((aligned(16)));
static bool task_used[MAX_TASKS];
static task_t *current = &tasks[0];
static bool if_enabled = true;

extern void ctx_switch(u32 **old_sp, u32 *new_sp) __attribute__((noinline));
__asm__(
    ".section .text\n.globl ctx_switch\n"
    "ctx_switch:\n"
    "  pushl %ebp\n"
    "  pushl %ebx\n"
    "  pushl %esi\n"
    "  pushl %edi\n"
    "  movl 20(%esp), %eax\n"
    "  movl %esp, (%eax)\n"
    "  movl 24(%esp), %esp\n"
    "  popl %edi\n"
    "  popl %esi\n"
    "  popl %ebx\n"
    "  popl %ebp\n"
    "  ret\n"
);

static void sched_pick_next(void) {
    int cur = (int)(current - tasks);
    for (int step = 1; step <= MAX_TASKS; step++) {
        int idx = (cur + step) % MAX_TASKS;
        if (task_used[idx] && tasks[idx].state == TASK_READY) {
            task_t *prev = current;
            task_t *next = &tasks[idx];
            if (prev->state == TASK_RUNNING)
                prev->state = TASK_READY;
            next->state = TASK_RUNNING;
            current = next;
            ctx_switch(&prev->stack, next->stack);
            return;
        }
    }
    if (current->state == TASK_RUNNING)
        return;
    // Deadlock detected: no runnable task!
    finish(240);
}

static void (*task_entries[MAX_TASKS])(void *);
static void *task_args[MAX_TASKS];

static void task_trampoline(void) {
    int idx = (int)(current - tasks);
    if_enabled = true;
    task_entries[idx](task_args[idx]);
    irqsave(); current->state = TASK_DIED;
    sched_pick_next();
    finish(241);
}

static task_t *spawn_task(void (*fn)(void *), void *arg) {
    for (int i = 1; i < MAX_TASKS; i++) {
        if (!task_used[i] || tasks[i].state == TASK_DIED) {
            task_used[i] = true;
            memset(&tasks[i], 0, sizeof(task_t));
            tasks[i].pid = i;
            tasks[i].magic = XJOS_MAGIC;
            tasks[i].state = TASK_READY;
            list_node_init(&tasks[i].node);
            task_entries[i] = fn;
            task_args[i] = arg;

            u32 *sp = (u32 *)(stacks[i] + STACK_SIZE);
            *--sp = (u32)task_trampoline; // ret eip
            *--sp = 0; // ebp
            *--sp = 0; // ebx
            *--sp = 0; // esi
            *--sp = 0; // edi
            tasks[i].stack = sp;
            return &tasks[i];
        }
    }
    finish(242);
}

static void join_task(task_t *t) {
    while (t->state != TASK_DIED)
        task_yield();
}

void assertion_failed(char *e, char *f, char *b, int line) {
    (void)e; (void)f; (void)b; (void)line;
    finish(250);
}
void debug(char *file, int line, const char *fmt, ...) { (void)file; (void)line; (void)fmt; }
bool get_interrupt_state(void) { return if_enabled; }
irqsave_t irqsave(void) { bool old = if_enabled; if_enabled = false; return old; }
void irqrestore(irqsave_t old) { if_enabled = old; }
task_t *running_task(void) { return current; }
bool task_signal_pending(task_t *t) { (void)t; return false; }

void task_yield(void) {
    irqsave_t s = irqsave();
    sched_pick_next();
    irqrestore(s);
}

void task_unblock(task_t *task, int reason) {
    CHECK(!if_enabled);
    CHECK(task->state == TASK_BLOCKED || task->state == TASK_INTERRUPTIBLE);
    if (task->node.next)
        list_remove(&task->node);
    task->wait_result = reason;
    task->state = TASK_READY;
}

int task_block(task_t *task, list_t *blist, task_state_t state, int timeout_ms) {
    (void)timeout_ms;
    CHECK(!if_enabled);
    CHECK(task == current && task->state == TASK_RUNNING);
    CHECK(blist != NULL);
    list_push(blist, &task->node);
    task->state = state;
    task->wait_result = EOK;
    sched_pick_next();
    CHECK(!if_enabled && task->state == TASK_RUNNING && !task->node.next && !task->node.prev);
    return task->wait_result;
}

// ---------------- Simulated block device ----------------
#define SIM_BLOCKS 64
static u8 sim_disk[SIM_BLOCKS][BLOCK_SIZE];
static int disk_read_cnt = 0;
static int disk_write_cnt = 0;
static bool fail_next_read = false;
static bool fail_next_write = false;
static bool fail_all_writes = false;
static bool yield_during_io = false;
static void (*io_write_hook)(idx_t blk) = NULL;
static void (*io_read_hook)(idx_t blk) = NULL;

err_t device_request(dev_t dev, void *buf, u8 count, idx_t idx, int flags, u32 type) {
    (void)dev; (void)flags;
    CHECK(count == BLOCK_SECS);
    idx_t blk = idx / BLOCK_SECS;
    if (type == REQ_READ) {
        disk_read_cnt++;
        if (io_read_hook) io_read_hook(blk);
        if (yield_during_io) task_yield();
        if (fail_next_read) {
            fail_next_read = false;
            return -EIO;
        }
        if (blk < SIM_BLOCKS)
            memcpy(buf, sim_disk[blk], BLOCK_SIZE);
        else
            memset(buf, (int)(blk & 0xFF), BLOCK_SIZE);
        return EOK;
    } else {
        disk_write_cnt++;
        if (io_write_hook) io_write_hook(blk);
        if (yield_during_io) task_yield();
        if (fail_all_writes || fail_next_write) {
            fail_next_write = false;
            return -EIO;
        }
        if (blk < SIM_BLOCKS)
            memcpy(sim_disk[blk], buf, BLOCK_SIZE);
        return EOK;
    }
}

// ---------------- Test 1: Concurrent bread on SAME block (zero duplicate buffers) ----------------
static buffer_t *same_bf_a = NULL, *same_bf_b = NULL;
static bool same_b_started = false;

static void task_same_b(void *arg) {
    (void)arg;
    same_b_started = true;
    same_bf_b = bread(1, 5);
    CHECK(same_bf_b != NULL);
    CHECK((u8)same_bf_b->data[0] == 0x55 && same_bf_b->valid);
    brelse(same_bf_b);
}

static void same_read_hook(idx_t blk) {
    (void)blk;
    if (!same_b_started) {
        // Yield while Task A holds bf->lock inside bread() so Task B calls bread(1, 5) concurrently!
        task_yield();
    }
}

static void test_same_block_concurrent(void) {
    memset(sim_disk[5], 0x55, BLOCK_SIZE);
    disk_read_cnt = 0;
    same_b_started = false;
    io_read_hook = same_read_hook;

    task_t *tb = spawn_task(task_same_b, NULL);
    same_bf_a = bread(1, 5);
    CHECK(same_bf_a != NULL && (u8)same_bf_a->data[0] == 0x55);
    brelse(same_bf_a);
    join_task(tb);
    io_read_hook = NULL;

    // Must be the EXACT same buffer_t object and read from disk ONLY ONCE!
    CHECK(same_bf_a == same_bf_b);
    CHECK(disk_read_cnt == 1);
    CHECK(same_bf_a->count == 0);
}

// ---------------- Test 2: bread failure (sole holder & dual holder) ----------------
static buffer_t *fail_bf_b = NULL;
static int fail_dual_reads = 0;

static void task_fail_dual_b(void *arg) {
    (void)arg;
    // Task A is currently blocked in device_request for block 6 (which will fail).
    // Task B gets a cache hit on block 6, waits on bf->lock, then retries when A unlocks!
    fail_bf_b = bread(1, 6);
    CHECK(fail_bf_b != NULL && (u8)fail_bf_b->data[0] == 0x66 && fail_bf_b->valid);
    brelse(fail_bf_b);
}

static void fail_dual_hook(idx_t blk) {
    (void)blk;
    fail_dual_reads++;
    if (fail_dual_reads == 1)
        task_yield(); // let Task B attach to block 6 before our first read fails
}

static void test_bread_failure_paths(void) {
    memset(sim_disk[6], 0x66, BLOCK_SIZE);
    memset(sim_disk[7], 0x77, BLOCK_SIZE);

    // 2a. Sole holder read failure -> returns NULL, NO double-decrement panic, clean recovery
    fail_next_read = true;
    CHECK(bread(1, 7) == NULL);
    buffer_t *bf7 = bread(1, 7);
    CHECK(bf7 != NULL && (u8)bf7->data[0] == 0x77 && bf7->count == 1);
    brelse(bf7);
    CHECK(bf7->count == 0);

    // 2b. Dual holder read failure -> A fails without unhashing B's ref; B retries & succeeds!
    fail_dual_reads = 0;
    fail_next_read = true;
    io_read_hook = fail_dual_hook;
    task_t *tb = spawn_task(task_fail_dual_b, NULL);
    buffer_t *bf6_a = bread(1, 6);
    CHECK(bf6_a == NULL);
    join_task(tb);
    io_read_hook = NULL;
    CHECK(fail_dual_reads == 2 && fail_bf_b != NULL && fail_bf_b->count == 0);
}

// ---------------- Test 3: Exhaustion, non-deadlocking cache_lock, relay & dirty-victim re-dirty ----------------
static buffer_t *pinned[4096];
static int pinned_cnt = 0;
static buffer_t *waiter1_res = NULL, *waiter2_res = NULL;
static bool waiter1_done = false, waiter2_done = false;

static void task_waiter_miss1(void *arg) {
    (void)arg;
    waiter1_res = getblk(1, 50000);
    CHECK(waiter1_res != NULL && waiter1_res->count == 1);
    waiter1_done = true;
    brelse(waiter1_res);
}

static void task_waiter_miss2(void *arg) {
    (void)arg;
    waiter2_res = getblk(1, 50001);
    CHECK(waiter2_res != NULL && waiter2_res->count == 1);
    waiter2_done = true;
    brelse(waiter2_res);
}

static void task_relay_block(void *arg) {
    idx_t blk = (idx_t)(u32)arg;
    buffer_t *b = getblk(1, blk);
    CHECK(b != NULL && b->block == blk);
    brelse(b);
}

static bool redirty_injected = false;
static buffer_t *dirty_victim_ptr = NULL;

static void dirty_evict_write_hook(idx_t blk) {
    if (!redirty_injected && blk == 10) {
        redirty_injected = true;
        // While Task A is writing dirty victim (block 10) outside cache_lock,
        // another task gets a cache hit on block 10, modifies it, marks it dirty
        // (bumping dirty_seq!), and releases it!
        buffer_t *hit = getblk(1, 10);
        CHECK(hit == dirty_victim_ptr && hit->count == 2);
        hit->data[0] = (char)0xEE;
        bdirty(hit, true);
        brelse(hit);
        CHECK(hit->count == 1);
    }
}

static void test_exhaustion_and_dirty_eviction(void) {
    // Pin EVERY buffer in the 4MB buffer cache!
    pinned_cnt = 0;
    // First pin block 10 explicitly so we know its pointer
    buffer_t *b10 = getblk(1, 10);
    CHECK(b10 != NULL);
    b10->valid = true;
    b10->data[0] = (char)0xAA;
    pinned[pinned_cnt++] = b10;

    // Allocate all remaining buffers in the pool by requesting distinct blocks.
    // To know when pool is full without sleeping yet, check buffer_count?
    // Even simpler: compute exact capacity from buffer.c layout:
    // buffer_init allocates hash_table (4096 * 8 = 32768 bytes), remaining ~4161536 bytes,
    // each buffer takes sizeof(buffer_t) + 1024 bytes.
    // We can pin up to exact exhaustion by letting a helper task block on the very next miss!
    u32 cap = (KERNEL_BUFFER_SIZE - 4096 * sizeof(list_t)) / (sizeof(buffer_t) + BLOCK_SIZE);
    // Pin cap - 20 blocks first; check exact last few using a probe?
    // Actually we know exact formula:
    // buffer_ptr starts at KERNEL_BUFFER_MEM + hash_size*sizeof(list_t),
    // buffer_data starts at KERNEL_BUFFER_MEM + KERNEL_BUFFER_SIZE - BLOCK_SIZE.
    u32 max_bufs = KERNEL_BUFFER_SIZE / (sizeof(buffer_t) + BLOCK_SIZE);
    u32 hash_sz = 1;
    while (hash_sz < max_bufs) hash_sz <<= 1;
    u32 ptr = KERNEL_BUFFER_MEM + hash_sz * sizeof(list_t);
    u32 data = KERNEL_BUFFER_MEM + KERNEL_BUFFER_SIZE - BLOCK_SIZE;
    u32 exact_total = 0;
    while (ptr + sizeof(buffer_t) <= data) {
        exact_total++;
        ptr += sizeof(buffer_t);
        data -= BLOCK_SIZE;
    }
    CHECK(exact_total > 100 && exact_total < 4096);
    (void)cap;

    // Remember tests 1 & 2 already allocated 3 buffers (blocks 5, 6, 7) sitting on free_list!
    // Pin blocks 5, 6, 7 first, then allocate remaining exact_total - 4 fresh buffers!
    pinned[pinned_cnt++] = getblk(1, 5);
    pinned[pinned_cnt++] = getblk(1, 6);
    pinned[pinned_cnt++] = getblk(1, 7);
    for (u32 blk = 100; (u32)pinned_cnt < exact_total; blk++) {
        buffer_t *b = getblk(1, blk);
        CHECK(b != NULL);
        pinned[pinned_cnt++] = b;
    }
    CHECK((u32)pinned_cnt == exact_total);

    // Now EVERY SINGLE BUFFER is pinned (free_list is 100% EMPTY)!
    // 3a. Spawn 2 waiters that MUST sleep on buffer_waiters without holding cache_lock!
    waiter1_done = waiter2_done = false;
    task_t *tw1 = spawn_task(task_waiter_miss1, NULL);
    task_t *tw2 = spawn_task(task_waiter_miss2, NULL);
    task_yield();
    task_yield();
    CHECK(tw1->state == TASK_BLOCKED && tw2->state == TASK_BLOCKED);

    // Prove cache_lock is NOT held by sleeping waiters: cache hit on pinned[0] succeeds immediately!
    buffer_t *hit = getblk(1, 10);
    CHECK(hit == b10 && hit->count == 2);
    brelse(hit);
    CHECK(hit->count == 1);

    // Release 1 buffer -> wakes tw1 -> tw1 finishes & brelses -> wakes tw2 -> tw2 finishes!
    brelse(pinned[--pinned_cnt]);
    join_task(tw1);
    join_task(tw2);
    CHECK(waiter1_done && waiter2_done);

    // Re-pin that 1 free buffer (now block 50001) so free_list is empty again
    pinned[pinned_cnt++] = getblk(1, 50001);

    // 3b. Dirty victim eviction + concurrent re-dirty (dirty_seq preservation!)
    // Make b10 (pinned[0]) the ONLY idle buffer on free_list, and mark it DIRTY!
    bdirty(b10, true);
    dirty_victim_ptr = b10;
    brelse(b10); // b10 is now count==0, dirty==true, ONLY item on free_list!
    pinned[0] = NULL;

    // First test dirty victim write failure -> must return NULL & NOT leak b10!
    fail_next_write = true;
    CHECK(getblk(1, 60000) == NULL);
    CHECK(b10->count == 0 && b10->dirty == true); // NOT leaked, still dirty!

    // Now test dirty victim eviction with concurrent re-dirty during bwrite()!
    redirty_injected = false;
    disk_write_cnt = 0;
    io_write_hook = dirty_evict_write_hook;
    buffer_t *b60k = getblk(1, 60000);
    io_write_hook = NULL;
    CHECK(b60k == b10); // eventually reclaimed b10 after flushing BOTH 0xAA and 0xEE!
    CHECK(redirty_injected == true);
    CHECK(disk_write_cnt == 2); // wrote 0xAA, saw dirty_seq bumped by 0xEE, wrote 0xEE!
    CHECK((u8)sim_disk[10][0] == 0xEE); // newest data preserved on disk!
    CHECK(b60k->dev == 1 && b60k->block == 60000 && !b60k->dirty && b60k->count == 1);
    pinned[0] = b60k;

    // 3c. bsync() under persistent disk failure -> bounded pass, never infinite loop!
    bdirty(pinned[1], true);
    bdirty(pinned[2], true);
    fail_all_writes = true;
    disk_write_cnt = 0;
    bsync();
    fail_all_writes = false;
    CHECK(disk_write_cnt == 2); // attempted each dirty buffer exactly once!
    CHECK(pinned[1]->dirty && pinned[2]->dirty);

    // Now bsync() succeeds cleanly and clears dirty!
    disk_write_cnt = 0;
    bsync();
    CHECK(disk_write_cnt == 2 && !pinned[1]->dirty && !pinned[2]->dirty);

    // 3d. Hash-hit wakeup relay test:
    //     With free_list empty, queue 3 waiters (70001, 70002, 70003).
    //     Release pA -> wakes w1 (70001); main steals pA for 70001 (pinned).
    //     Release pB -> puts pB on free_list and wakes w2 (70002); w3 is still BLOCKED.
    //     When w1 runs first, it gets a hash hit on pinned 70001 (!from_free && !list_empty(free_list))
    //     and MUST relay a wakeup to w3!
    task_t *rw1 = spawn_task(task_relay_block, (void *)70001);
    task_t *rw2 = spawn_task(task_relay_block, (void *)70002);
    task_t *rw3 = spawn_task(task_relay_block, (void *)70003);
    task_yield(); task_yield(); task_yield();
    CHECK(rw1->state == TASK_BLOCKED && rw2->state == TASK_BLOCKED && rw3->state == TASK_BLOCKED);

    brelse(pinned[--pinned_cnt]); // wakes rw1
    CHECK(rw1->state == TASK_READY && rw2->state == TASK_BLOCKED && rw3->state == TASK_BLOCKED);
    buffer_t *b70001 = getblk(1, 70001); // consumes the free buffer and pins 70001
    CHECK(b70001 != NULL && b70001->count == 1);

    brelse(pinned[--pinned_cnt]); // puts 1 buffer on free_list, wakes rw2; rw3 still BLOCKED
    CHECK(rw2->state == TASK_READY && rw3->state == TASK_BLOCKED);

    // Yield once -> rw1 runs, hits pinned 70001, relays wakeup to rw3!
    task_yield();
    CHECK(rw3->state != TASK_BLOCKED);

    join_task(rw1);
    join_task(rw2);
    join_task(rw3);
    brelse(b70001);

    // Release all pinned buffers cleanly
    for (int i = 0; i < pinned_cnt; i++) {
        if (pinned[i])
            brelse(pinned[i]);
    }
}

void _start(void) {
    // Map 4MB KERNEL_BUFFER_MEM at 0x800000
    void *mem = sys_mmap2((void *)KERNEL_BUFFER_MEM, KERNEL_BUFFER_SIZE, 3, 0x32, -1, 0);
    CHECK(mem == (void *)KERNEL_BUFFER_MEM);

    task_used[0] = true;
    tasks[0].pid = 0;
    tasks[0].magic = XJOS_MAGIC;
    tasks[0].state = TASK_RUNNING;
    current = &tasks[0];

    buffer_init();

    test_same_block_concurrent();
    test_bread_failure_paths();
    test_exhaustion_and_dirty_eviction();

    finish(0);
}
