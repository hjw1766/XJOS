// Only linked into the self-test image. All waiters are real scheduled tasks.
#ifdef XJOS_KERNEL_SELFTEST
#include <xjos/task.h>
#include <xjos/timer.h>
#include <xjos/interrupt.h>
#include <xjos/wait.h>
#include <xjos/wait_test.h>

extern volatile u32 jiffies;
extern u32 jiffy;

typedef struct {
    wait_queue_t queue;
    int woken;
} wake_probe_t;

static void pulse(timer_t *timer) {
    wake_probe_t *probe = timer->arg;
    probe->woken = wait_queue_wake_one(&probe->queue, EOK);
}

// Fire an IRQ callback before, at, and after the normal timeout. In the tie
// case the callback is inserted first and must cancel the second timer.
static bool timeout_race(u32 event_ticks, u32 timeout_ticks) {
    wake_probe_t probe;
    wait_queue_init(&probe.queue);
    probe.woken = -1;
    timer_t *event = timer_add(event_ticks * jiffy, pulse, &probe, NULL);
    err_t result = wait_queue_sleep_locked(&probe.queue, WAIT_UNINTERRUPTIBLE,
                                           timeout_ticks * jiffy);
    bool early = event_ticks <= timeout_ticks;
    bool clean = wait_queue_empty(&probe.queue) && !running_task()->timer &&
                 !running_task()->block_timer && !get_interrupt_state();

    // Stay asleep beyond both deadlines. Any obsolete timeout must have been
    // removed, and a late callback must find the original queue empty.
    u32 start = jiffies;
    u32 ticks = event_ticks + timeout_ticks + 1;
    task_sleep(ticks * jiffy);
    if (probe.woken < 0) {
        timer_put(event);  // never let a callback outlive its stack argument
        return false;
    }
    return clean && jiffies - start >= ticks && probe.woken == (early ? 1 : 0) &&
           result == (early ? EOK : -ETIME) && wait_queue_empty(&probe.queue);
}

static int test_core(void) {
    wait_queue_t queue;
    wait_queue_init(&queue);
    irqsave_t saved = irqsave();
    bool ok = wait_queue_empty(&queue) && !wait_queue_wake_one(&queue, EOK) &&
              !wait_queue_wake_all(&queue, EOK) && !get_interrupt_state();
    set_interrupt_state(true);
    ok = ok && !wait_queue_wake_one(&queue, EOK) && get_interrupt_state() &&
         !wait_queue_wake_all(&queue, EOK) && get_interrupt_state();
    set_interrupt_state(false);
    ok = ok && wait_queue_sleep_locked(&queue, WAIT_UNINTERRUPTIBLE, 0) == -ETIME &&
         wait_queue_sleep_locked(&queue, WAIT_INTERRUPTIBLE, -2) == -EINVAL &&
         wait_queue_empty(&queue);

    task_t *self = running_task();
    u32 pending = self->signal;
    task_post_signal(self, SIGUSR1);
    ok = ok && wait_queue_sleep_locked(&queue, WAIT_INTERRUPTIBLE, 100) == -EINTR &&
         wait_queue_empty(&queue) && !self->timer;
    self->signal = pending;
    ok = ok && timeout_race(1, 3) && timeout_race(2, 2) && timeout_race(3, 1);
    irqrestore(saved);
    return ok ? EOK : -EIO;
}

int wait_test_command(u32 cmd) {
    static wait_queue_t queue;
    static bool initialized;
    assert(!get_interrupt_state());
    if (!initialized) {
        wait_queue_init(&queue);
        initialized = true;
    }

    switch (cmd) {
    case TEST_KEYBOARD_READERS:
        return keyboard_test_readers();
    case TEST_COM2_RX:
    case TEST_COM2_RLOCK:
    case TEST_COM2_IDLE:
        return serial_test_status(cmd);
    case TEST_WAIT_CORE:
        return test_core();
    case TEST_WAIT_JOIN:
        return wait_queue_sleep_locked(&queue, WAIT_UNINTERRUPTIBLE, 3000);
    case TEST_WAIT_COUNT:
        return list_len(&queue.tasks);
    case TEST_WAIT_ONE:
        return wait_queue_wake_one(&queue, EOK);
    case TEST_WAIT_ALL:
        return wait_queue_wake_all(&queue, -EAGAIN);
    default:
        if (cmd >= TEST_PIPE_PEERS && cmd < TEST_PIPE_PEERS + TASK_FILE_NR)
            return pipe_test_peers(cmd - TEST_PIPE_PEERS);
        return -EINVAL;
    }
}
#endif
