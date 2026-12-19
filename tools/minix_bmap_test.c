// Host-only Linux/i386 deterministic test for src/kernel/fs/minix/minix.c:minix_bmap().
// Links real minix.c, bitmap.o, mutex.o, semaphore.o, wait.o, string.o.
// Exercises L1 & L2 indirect blocks with stale data, bread() failure rollback,
// bitmap reclamation, single-task re-entry, true 2-task concurrent extension
// via i386 coroutines, and ENOSPC rollback.
#include "minix.h"
#include <xjos/assert.h>
#include <xjos/bitmap.h>
#include <xjos/debug.h>
#include <xjos/errno.h>
#include <xjos/interrupt.h>
#include <xjos/mutex.h>
#include <xjos/string.h>
#include <xjos/task.h>

extern idx_t minix_bmap(inode_t *inode, idx_t block, bool create);

static noreturn void finish(int status) {
    __asm__ volatile("int $0x80" : : "a"(1), "b"(status));
    __builtin_unreachable();
}

#define CHECK(expr) do { if (!(expr)) finish(__LINE__); } while (0)

// ---------------- Cooperative i386 coroutine runtime ----------------
#define MAX_TASKS 4
#define STACK_SIZE 8192

static task_t tasks[MAX_TASKS];
static u8 stacks[MAX_TASKS][STACK_SIZE] __attribute__((aligned(16)));
static bool task_used[MAX_TASKS];
static task_t *current = &tasks[0];
static bool if_enabled = true;

extern void ctx_switch(u32 **old_sp, u32 *new_sp) __attribute__((noinline));
__asm__(
    ".section .text\n"
    ".globl ctx_switch\n"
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
    finish(240);
}

static void (*task_entries[MAX_TASKS])(void *);
static void *task_args[MAX_TASKS];

static void task_trampoline(void) {
    int idx = (int)(current - tasks);
    if_enabled = true;
    task_entries[idx](task_args[idx]);
    irqsave();
    current->state = TASK_DIED;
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
            *--sp = (u32)task_trampoline;
            *--sp = 0; *--sp = 0; *--sp = 0; *--sp = 0;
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
    list_push(blist, &task->node);
    task->state = state;
    task->wait_result = EOK;
    sched_pick_next();
    CHECK(!if_enabled && task->state == TASK_RUNNING);
    return task->wait_result;
}

// ---------------- Simulated disk, bitmap, and buffer pool ----------------
#define SIM_ZONES 128
#define FIRST_DATA_ZONE 10
#define INODE_BUF_BLK 8
#define ZMAP_BLK 2

static minix_super_t sb_desc;
static super_t sb;
static minix_inode_t mi;
static inode_t ino;
static buffer_t sim_bufs[SIM_ZONES];
static u8 sim_data[SIM_ZONES][BLOCK_SIZE];

static idx_t fail_bread_zone = -1;
static bool fail_bread_once = false;
static void (*bread_hook)(idx_t blk) = NULL;
static int bread_calls = 0;

static void reset_fs(u32 max_zones) {
    memset(&sb_desc, 0, sizeof(sb_desc));
    sb_desc.zones = max_zones;
    sb_desc.zmap_blocks = 1;
    sb_desc.imap_blocks = 0;
    sb_desc.firstdatazone = FIRST_DATA_ZONE;

    memset(&sb, 0, sizeof(sb));
    sb.desc = &sb_desc;
    sb.dev = 1;

    memset(&mi, 0, sizeof(mi));
    memset(&ino, 0, sizeof(ino));
    ino.dev = 1;
    ino.desc = &mi;
    ino.super = &sb;
    ino.buf = &sim_bufs[INODE_BUF_BLK];
    mutex_init(&ino.lock);

    memset(sim_bufs, 0, sizeof(sim_bufs));
    memset(sim_data, 0, sizeof(sim_data));
    for (int i = 0; i < SIM_ZONES; i++) {
        sim_bufs[i].dev = 1;
        sim_bufs[i].block = i;
        sim_bufs[i].data = (char *)sim_data[i];
        sim_bufs[i].valid = true;
    }
    sim_bufs[INODE_BUF_BLK].count = 1; // held by ino

    // Pre-fill all data zones >= 20 with stale non-zero u16 patterns (simulating deleted file data!)
    for (int z = 20; z < SIM_ZONES; z++) {
        u16 *slots = (u16 *)sim_data[z];
        slots[0] = (u16)(42 + (z - 20) * 2);
        slots[1] = (u16)(43 + (z - 20) * 2);
        slots[511] = 0xBEEF;
    }

    // Mark zones 9..19 allocated in zmap so first allocated zone is 20
    bitmap_t bm;
    bitmap_make(&bm, (char *)sim_data[ZMAP_BLK], BLOCK_SIZE, FIRST_DATA_ZONE - 1);
    for (int z = FIRST_DATA_ZONE - 1; z < 20; z++)
        bitmap_set(&bm, z, 1);

    fail_bread_zone = -1;
    fail_bread_once = false;
    bread_hook = NULL;
    bread_calls = 0;
}

static bool zone_is_alloc(idx_t z) {
    bitmap_t bm;
    bitmap_make(&bm, (char *)sim_data[ZMAP_BLK], BLOCK_SIZE, FIRST_DATA_ZONE - 1);
    return bitmap_test(&bm, z);
}

static int count_alloc_zones_from(int start) {
    int n = 0;
    for (int z = start; z < (int)sb_desc.zones; z++) {
        if (zone_is_alloc(z))
            n++;
    }
    return n;
}

void bdirty(buffer_t *bf, bool dirty) {
    CHECK(bf != NULL);
    bf->dirty = dirty;
}

void brelse(buffer_t *bf) {
    if (!bf) return;
    CHECK(bf->count > 0);
    bf->count--;
}

buffer_t *getblk(dev_t d, idx_t blk) {
    CHECK(d == 1 && blk >= 0 && blk < SIM_ZONES);
    sim_bufs[blk].count++;
    return &sim_bufs[blk];
}

buffer_t *bread(dev_t d, idx_t blk) {
    CHECK(d == 1 && blk >= 0 && blk < SIM_ZONES);
    bread_calls++;
    if (bread_hook)
        bread_hook(blk);
    if (fail_bread_zone == blk) {
        if (fail_bread_once)
            fail_bread_zone = -1;
        return NULL;
    }
    sim_bufs[blk].count++;
    return &sim_bufs[blk];
}

// ---------------- Test 1: L1 normal + stale data zeroed ----------------
static void test_l1_stale_zeroed(void) {
    reset_fs(SIM_ZONES);
    idx_t z = minix_bmap(&ino, 7, true);
    CHECK(z == 21);
    CHECK(mi.zone[7] == 20);
    u16 *l1 = (u16 *)sim_data[20];
    CHECK(l1[0] == 21 && l1[1] == 0 && l1[511] == 0);
    CHECK(count_alloc_zones_from(20) == 2);
    CHECK(sim_bufs[INODE_BUF_BLK].count == 1 && sim_bufs[20].count == 0);
}

// ---------------- Test 2: L1 bread failure rollback + retry (Codex MODE 1) ----------------
static void test_l1_fail_and_retry(void) {
    reset_fs(SIM_ZONES);
    fail_bread_zone = 20;
    fail_bread_once = true;

    // First attempt fails during indirect block bread(20):
    // MUST NOT publish mi.zone[7], MUST free zone 20 in bitmap!
    CHECK(minix_bmap(&ino, 7, true) == EOF);
    CHECK(mi.zone[7] == 0);
    CHECK(!zone_is_alloc(20));
    CHECK(count_alloc_zones_from(20) == 0);
    CHECK(sim_bufs[INODE_BUF_BLK].count == 1);

    // Retry must reallocate 20, zero [42, 43], publish zone[7]=20, and return 21 (NOT 42!)
    idx_t z = minix_bmap(&ino, 7, true);
    CHECK(z == 21 && mi.zone[7] == 20);
    u16 *l1 = (u16 *)sim_data[20];
    CHECK(l1[0] == 21 && l1[1] == 0 && l1[511] == 0);
    CHECK(count_alloc_zones_from(20) == 2);
}

// ---------------- Test 3: L1 re-entrant peer during bread(20) (Codex MODE 2) ----------------
static bool reent_fired = false;
static idx_t reent_peer = -1;

static void reent_hook(idx_t blk) {
    if (!reent_fired && blk == 20) {
        reent_fired = true;
        // Same task re-enters minix_bmap(8, true) BEFORE block 20 is zeroed/published!
        reent_peer = minix_bmap(&ino, 8, true);
    }
}

static void test_l1_reentrant(void) {
    reset_fs(SIM_ZONES);
    reent_fired = false;
    reent_peer = -1;
    bread_hook = reent_hook;

    idx_t z7 = minix_bmap(&ino, 7, true);
    bread_hook = NULL;

    // Peer must NEVER see stale 43; outer must NEVER see stale 42 or overwrite peer's zone[7]!
    CHECK(reent_fired && reent_peer == 22);
    CHECK(mi.zone[7] == 21);
    u16 *l1 = (u16 *)sim_data[21];
    CHECK(l1[1] == 22 && l1[0] == z7 && z7 != 42 && z7 != 43 && z7 != 21 && z7 != 22);
    // Only 3 zones allocated total (1 indirect + 2 data); discarded block 20 was recycled!
    CHECK(count_alloc_zones_from(20) == 3);
    CHECK(sim_bufs[INODE_BUF_BLK].count == 1 && sim_bufs[20].count == 0 && sim_bufs[21].count == 0);
}

// ---------------- Test 4: True 2-task concurrent extension on L1 (distinct & same block) ----------------
static bool yield_on_20 = false;
static idx_t peer_res = -1;

static void peer_bmap_task(void *arg) {
    idx_t blk = (idx_t)(u32)arg;
    peer_res = minix_bmap(&ino, blk, true);
}

static void yield_20_hook(idx_t blk) {
    if (yield_on_20 && blk == 20) {
        yield_on_20 = false;
        task_yield(); // let Task B run while Task A holds inode->lock mid-bread(20)!
    }
}

static void test_l1_two_task_concurrent(void) {
    // 4a. Concurrent extension of blocks 7 and 8 -> serialized by inode->lock, single L1 block 20!
    reset_fs(SIM_ZONES);
    yield_on_20 = true;
    peer_res = -1;
    bread_hook = yield_20_hook;

    task_t *tb = spawn_task(peer_bmap_task, (void *)8);
    idx_t z7 = minix_bmap(&ino, 7, true);
    join_task(tb);
    bread_hook = NULL;

    CHECK(mi.zone[7] == 20 && z7 == 21 && peer_res == 22);
    u16 *l1 = (u16 *)sim_data[20];
    CHECK(l1[0] == 21 && l1[1] == 22 && l1[2] == 0);
    CHECK(count_alloc_zones_from(20) == 3);

    // 4b. Concurrent extension of the EXACT SAME logical block 7 -> BOTH get same data zone 21!
    reset_fs(SIM_ZONES);
    yield_on_20 = true;
    peer_res = -1;
    bread_hook = yield_20_hook;

    tb = spawn_task(peer_bmap_task, (void *)7);
    z7 = minix_bmap(&ino, 7, true);
    join_task(tb);
    bread_hook = NULL;

    CHECK(mi.zone[7] == 20 && z7 == 21 && peer_res == 21);
    CHECK(count_alloc_zones_from(20) == 2); // strictly 1 indirect + 1 data block!
}

// ---------------- Test 5: L2 double indirect boundary, failures & 2-task concurrency ----------------
static void test_l2_indirect_and_rollback(void) {
    // Logical block 519 = DIRECT_BLOCK(7) + INDIRECT1_BLOCK(512) -> L2[0]->L1[0]
    // Logical block 1031 = 519 + 512 -> L2[1]->L1[0]
    reset_fs(SIM_ZONES);

    // 5a. Failure on L2 root bread(20) -> rollback zone 20, mi.zone[8] stays 0
    fail_bread_zone = 20;
    fail_bread_once = true;
    CHECK(minix_bmap(&ino, 519, true) == EOF);
    CHECK(mi.zone[8] == 0 && !zone_is_alloc(20) && count_alloc_zones_from(20) == 0);

    // 5b. Failure on L2->L1 child bread(21) -> L2 root (20) is zeroed & valid, l2[0] stays 0, zone 21 freed!
    fail_bread_zone = 21;
    fail_bread_once = true;
    CHECK(minix_bmap(&ino, 519, true) == EOF);
    CHECK(mi.zone[8] == 20 && zone_is_alloc(20));
    u16 *l2 = (u16 *)sim_data[20];
    CHECK(l2[0] == 0 && l2[1] == 0 && l2[511] == 0);
    CHECK(!zone_is_alloc(21) && count_alloc_zones_from(20) == 1);

    // 5c. Retry block 519 succeeds: reuses 21 as L1, allocates 22 as data block!
    idx_t z519 = minix_bmap(&ino, 519, true);
    CHECK(z519 == 22 && mi.zone[8] == 20 && l2[0] == 21);
    u16 *l1_0 = (u16 *)sim_data[21];
    CHECK(l1_0[0] == 22 && l1_0[1] == 0 && l1_0[511] == 0);
    CHECK(count_alloc_zones_from(20) == 3);

    // 5d. Concurrent 2-task extension on L2 second L1 table (block 1031 & 1032)
    yield_on_20 = false;
    peer_res = -1;
    task_t *tb = spawn_task(peer_bmap_task, (void *)1032);
    idx_t z1031 = minix_bmap(&ino, 1031, true);
    join_task(tb);

    CHECK(l2[1] == 23);
    u16 *l1_1 = (u16 *)sim_data[23];
    CHECK((z1031 == 24 && peer_res == 25) || (z1031 == 25 && peer_res == 24));
    CHECK(l1_1[0] == z1031 && l1_1[1] == peer_res && l1_1[511] == 0);
    CHECK(count_alloc_zones_from(20) == 6); // 20(L2), 21(L1_0), 22(d519), 23(L1_1), 24, 25

    // Verify read-only bmap on unallocated sparse L2 slot returns 0 without allocating
    CHECK(minix_bmap(&ino, 2000, false) == 0);
    CHECK(count_alloc_zones_from(20) == 6);
}

// ---------------- Test 6: ENOSPC bitmap exhaustion rollback ----------------
static void test_enospc_rollback(void) {
    // Only 1 free zone (zone 20): L1 indirect succeeds (20), data block fails -> L1 stays valid zeroed
    reset_fs(21); // zones [0..20], so only zone 20 is free!
    CHECK(minix_bmap(&ino, 7, true) == EOF);
    CHECK(mi.zone[7] == 20 && zone_is_alloc(20));
    u16 *l1 = (u16 *)sim_data[20];
    CHECK(l1[0] == 0 && l1[1] == 0 && l1[511] == 0); // cleanly zeroed, safe for truncate!

    // Zero free zones (zones == 20): returns EOF cleanly, mi.zone[7] remains 0
    reset_fs(20);
    CHECK(minix_bmap(&ino, 7, true) == EOF);
    CHECK(mi.zone[7] == 0 && count_alloc_zones_from(20) == 0);
    CHECK(minix_bmap(&ino, 519, true) == EOF);
    CHECK(mi.zone[8] == 0 && count_alloc_zones_from(20) == 0);
}

void _start(void) {
    task_used[0] = true;
    tasks[0].pid = 0;
    tasks[0].magic = XJOS_MAGIC;
    tasks[0].state = TASK_RUNNING;
    current = &tasks[0];

    test_l1_stale_zeroed();
    test_l1_fail_and_retry();
    test_l1_reentrant();
    test_l1_two_task_concurrent();
    test_l2_indirect_and_rollback();
    test_enospc_rollback();
    finish(0);
}
