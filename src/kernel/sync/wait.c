#include <xjos/wait.h>
#include <xjos/interrupt.h>
#include <xjos/task.h>
#include <xjos/assert.h>

void wait_queue_init(wait_queue_t *queue) {
    list_init(&queue->tasks);
}

bool wait_queue_empty(wait_queue_t *queue) {
    irqsave_t saved = irqsave();
    bool empty = list_empty(&queue->tasks);
    irqrestore(saved);
    return empty;
}

err_t wait_queue_sleep_locked(wait_queue_t *queue, wait_mode_t mode, int timeout_ms) {
    assert(!get_interrupt_state());
    task_t *task = running_task();
    assert(task->state == TASK_RUNNING);
    assert(!task->node.next && !task->node.prev);
    if (timeout_ms < TIMELESS || (mode != WAIT_INTERRUPTIBLE && mode != WAIT_UNINTERRUPTIBLE))
        return -EINVAL;
    if (timeout_ms == 0)
        return -ETIME;

    task_state_t state = TASK_BLOCKED;
    if (mode == WAIT_INTERRUPTIBLE) {
        if (task_signal_pending(task))
            return -EINTR;
        state = TASK_INTERRUPTIBLE;
    }

    // All wake paths (including signal and timeout) converge on task_unblock.
    err_t result = task_block(task, &queue->tasks, state, timeout_ms);
    assert(!get_interrupt_state());
    assert(!task->node.next && !task->node.prev);
    assert(!task->block_timer && !task->timer);
    return result;
}

static u32 wake(wait_queue_t *queue, err_t reason, bool all) {
    irqsave_t saved = irqsave();
    u32 count = 0;
    while (!list_empty(&queue->tasks)) {
        // list_push inserts at the head. Peek at the tail; task_unblock owns
        // removal, timer cancellation and the single enqueue into CFS.
        task_t *task = list_entry(queue->tasks.head.prev, task_t, node);
        assert(task->state == TASK_INTERRUPTIBLE || task->state == TASK_BLOCKED);
        task_unblock(task, reason);
        count++;
        if (!all)
            break;
    }
    irqrestore(saved);
    return count;
}

u32 wait_queue_wake_one(wait_queue_t *queue, err_t reason) {
    return wake(queue, reason, false);
}

u32 wait_queue_wake_all(wait_queue_t *queue, err_t reason) {
    return wake(queue, reason, true);
}
