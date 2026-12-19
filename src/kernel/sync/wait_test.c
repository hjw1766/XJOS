// Only linked into the self-test image. All waiters are real scheduled tasks.
#ifdef XJOS_KERNEL_SELFTEST
#include <xjos/task.h>
#include <xjos/timer.h>
#include <xjos/interrupt.h>
#include <xjos/wait.h>
#include <xjos/completion.h>
#include <xjos/wait_test.h>
#include <xjos/errno.h>
#include <xjos/sched.h>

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
        timer_put(event); // never let a callback outlive its stack argument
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

typedef struct {
    completion_t comp;
    u32 payload;
    int first_ok;
    int dup_ok;
    bool fired;
} comp_probe_t;

static void comp_pulse(timer_t *timer) {
    comp_probe_t *probe = timer->arg;
    probe->first_ok = completion_complete(&probe->comp, probe->payload) ? 1 : 0;
    // Duplicate completion in same IRQ must be ignored and never overwrite payload.
    probe->dup_ok = completion_complete(&probe->comp, 0xDEAD0000) ? 1 : 0;
    probe->fired = true;
}

static bool comp_timeout_race(u32 event_ticks, u32 timeout_ticks, bool start_if) {
    comp_probe_t probe;
    completion_init(&probe.comp);
    probe.payload = 0x5A00 + event_ticks;
    probe.first_ok = -1;
    probe.dup_ok = -1;
    probe.fired = false;

    irqsave_t outer = irqsave();
    completion_reinit(&probe.comp);
    timer_t *event = timer_add(event_ticks * jiffy, comp_pulse, &probe, NULL);
    set_interrupt_state(start_if);

    u32 got = 0;
    err_t rc = completion_wait(&probe.comp, (int)(timeout_ticks * jiffy), &got);
    bool if_ok = (get_interrupt_state() == start_if);
    set_interrupt_state(false);

    bool early = event_ticks <= timeout_ticks;
    bool clean = !completion_armed(&probe.comp) && !completion_done(&probe.comp) &&
                 wait_queue_empty(&probe.comp.waiters) &&
                 !running_task()->timer && !running_task()->block_timer;

    // Sleep past both deadlines to verify obsolete timers are cancelled and any
    // late completion callback finds COMP_IDLE and is ignored.
    u32 start = jiffies;
    u32 wait_ticks = event_ticks + timeout_ticks + 1;
    task_sleep(wait_ticks * jiffy);
    if (!probe.fired) {
        timer_put(event);
        irqrestore(outer);
        return false;
    }

    irqrestore(outer);
    return if_ok && clean && (jiffies - start >= wait_ticks) &&
           probe.dup_ok == 0 &&
           probe.first_ok == (early ? 1 : 0) &&
           rc == (early ? EOK : -ETIME) &&
           (!early || got == probe.payload) &&
           !completion_armed(&probe.comp) && !completion_done(&probe.comp);
}

static int test_comp_core(void) {
    irqsave_t outer = irqsave();
    completion_t comp;
    completion_init(&comp);
    bool ok = !completion_armed(&comp) && !completion_done(&comp) &&
              wait_queue_empty(&comp.waiters);

    // Repeat with IF=0 and IF=1 entry states, reusing the same completion_t object.
    for (int i = 0; i < 4 && ok; i++) {
        bool start_if = (i & 1) != 0;
        set_interrupt_state(start_if);

        // 1. Complete before wait + duplicate ignored
        completion_reinit(&comp);
        ok = ok && completion_armed(&comp) && completion_complete(&comp, 0x100 + (u32)i);
        ok = ok && !completion_complete(&comp, 0xBAD);
        ok = ok && completion_done(&comp) && (get_interrupt_state() == start_if);
        u32 val = 0;
        ok = ok && completion_wait(&comp, 500, &val) == EOK && val == (0x100 + (u32)i);
        ok = ok && !completion_armed(&comp) && !completion_done(&comp) &&
             wait_queue_empty(&comp.waiters) && (get_interrupt_state() == start_if);

        // 2. Late completion while IDLE is ignored
        ok = ok && !completion_complete(&comp, 0x999) && !completion_done(&comp);

        // 3. Poll (0) and invalid timeout (-2)
        completion_reinit(&comp);
        ok = ok && completion_wait(&comp, 0, &val) == -ETIME && !completion_armed(&comp);
        completion_reinit(&comp);
        ok = ok && completion_wait(&comp, -2, &val) == -EINVAL && !completion_armed(&comp);
        ok = ok && (get_interrupt_state() == start_if);
    }

    set_interrupt_state(false);
    // 4. Real scheduled timer races: before timeout, same-tick tie, after timeout (late IRQ)
    ok = ok && comp_timeout_race(1, 3, false) && comp_timeout_race(1, 3, true);
    ok = ok && comp_timeout_race(2, 2, false) && comp_timeout_race(2, 2, true);
    ok = ok && comp_timeout_race(3, 1, false) && comp_timeout_race(3, 1, true);

    irqrestore(outer);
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
    case TEST_VM_ROLLBACK:
        return memory_test_rollback();
    case TEST_WAIT_JOIN:
        return wait_queue_sleep_locked(&queue, WAIT_UNINTERRUPTIBLE, 3000);
    case TEST_WAIT_COUNT:
        return list_len(&queue.tasks);
    case TEST_WAIT_ONE:
        return wait_queue_wake_one(&queue, EOK);
    case TEST_WAIT_ALL:
        return wait_queue_wake_all(&queue, -EAGAIN);
    case TEST_COMP_CORE:
        return test_comp_core();
    case TEST_IO_IDLE:
        if (device_test_all_idle() != EOK)
            return -EBUSY;
        if (ide_test_all_idle() != EOK)
            return -EBUSY;
        return buffer_test_command(TEST_IO_IDLE);
    case TEST_BUF_CORE:
    case TEST_BUF_EXHAUST_BEGIN:
    case TEST_BUF_EXHAUST_MISS:
    case TEST_BUF_WAITERS:
    case TEST_BUF_HIT_CHECK:
    case TEST_BUF_RELEASE_ONE:
    case TEST_BUF_EXHAUST_END:
    case TEST_BUF_SAME_BLOCK:
        return buffer_test_command(cmd);
    default:
        if (cmd >= TEST_PIPE_PEERS && cmd < TEST_PIPE_PEERS + TASK_FILE_NR)
            return pipe_test_peers(cmd - TEST_PIPE_PEERS);
        if (cmd >= TEST_FORK_FAIL_BASE && cmd <= TEST_FORK_FAIL_BASE + 6) {
            task_fork_set_fail_step((int)(cmd - TEST_FORK_FAIL_BASE));
            return EOK;
        }
        if (cmd >= TEST_SCHED_VERIFY)
            return sched_test_command(cmd);
        return -EINVAL;
    }
}
#endif
