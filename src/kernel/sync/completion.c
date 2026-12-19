#include <xjos/completion.h>
#include <xjos/interrupt.h>
#include <xjos/task.h>
#include <xjos/timer.h>
#include <xjos/errno.h>
#include <xjos/assert.h>

extern volatile u32 jiffies;
extern u32 jiffy;

void completion_init(completion_t *comp) {
    assert(comp != NULL);
    wait_queue_init(&comp->waiters);
    comp->state = COMP_IDLE;
    comp->result = 0;
}

void completion_reinit(completion_t *comp) {
    assert(comp != NULL);
    irqsave_t saved = irqsave();
    assert(list_empty(&comp->waiters.tasks));
    comp->state = COMP_ARMED;
    comp->result = 0;
    irqrestore(saved);
}

void completion_disarm(completion_t *comp) {
    assert(comp != NULL);
    irqsave_t saved = irqsave();
    assert(list_empty(&comp->waiters.tasks));
    comp->state = COMP_IDLE;
    comp->result = 0;
    irqrestore(saved);
}

bool completion_complete(completion_t *comp, u32 result) {
    assert(comp != NULL);
    irqsave_t saved = irqsave();
    if (comp->state != COMP_ARMED) {
        irqrestore(saved);
        return false;
    }

    comp->result = result;
    comp->state = COMP_DONE;
    wait_queue_wake_one(&comp->waiters, EOK);
    irqrestore(saved);
    return true;
}

err_t completion_wait(completion_t *comp, int timeout_ms, u32 *out_result) {
    assert(comp != NULL);
    irqsave_t saved = irqsave();
    assert(comp->state == COMP_ARMED || comp->state == COMP_DONE);

    if (comp->state == COMP_DONE) {
        if (out_result)
            *out_result = comp->result;
        comp->state = COMP_IDLE;
        assert(list_empty(&comp->waiters.tasks));
        irqrestore(saved);
        return EOK;
    }

    if (timeout_ms < TIMELESS) {
        comp->state = COMP_IDLE;
        assert(list_empty(&comp->waiters.tasks));
        irqrestore(saved);
        return -EINVAL;
    }

    if (timeout_ms == 0) {
        comp->state = COMP_IDLE;
        assert(list_empty(&comp->waiters.tasks));
        irqrestore(saved);
        return -ETIME;
    }

    u32 deadline = 0;
    if (timeout_ms > 0)
        deadline = (u32)timer_expire_jiffies((u32)timeout_ms);

    int remain_ms = timeout_ms;
    while (comp->state == COMP_ARMED) {
        err_t rc = wait_queue_sleep_locked(&comp->waiters, WAIT_UNINTERRUPTIBLE, remain_ms);
        if (comp->state == COMP_DONE) {
            if (out_result)
                *out_result = comp->result;
            comp->state = COMP_IDLE;
            assert(list_empty(&comp->waiters.tasks));
            irqrestore(saved);
            return EOK;
        }

        if (rc == -ETIME) {
            comp->state = COMP_IDLE;
            assert(list_empty(&comp->waiters.tasks));
            irqrestore(saved);
            return -ETIME;
        }

        if (rc < EOK) {
            comp->state = COMP_IDLE;
            assert(list_empty(&comp->waiters.tasks));
            irqrestore(saved);
            return rc;
        }

        if (timeout_ms > 0) {
            int32 ticks_left = (int32)(deadline - jiffies);
            if (ticks_left <= 0) {
                comp->state = COMP_IDLE;
                assert(list_empty(&comp->waiters.tasks));
                irqrestore(saved);
                return -ETIME;
            }
            remain_ms = (int)((u32)ticks_left * jiffy);
        }
    }

    if (out_result)
        *out_result = comp->result;
    comp->state = COMP_IDLE;
    assert(list_empty(&comp->waiters.tasks));
    irqrestore(saved);
    return EOK;
}

bool completion_done(completion_t *comp) {
    assert(comp != NULL);
    irqsave_t saved = irqsave();
    bool done = (comp->state == COMP_DONE);
    irqrestore(saved);
    return done;
}

bool completion_armed(completion_t *comp) {
    assert(comp != NULL);
    irqsave_t saved = irqsave();
    bool armed = (comp->state == COMP_ARMED);
    irqrestore(saved);
    return armed;
}
