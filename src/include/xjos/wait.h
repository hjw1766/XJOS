#ifndef XJOS_WAIT_H
#define XJOS_WAIT_H

#include <xjos/types.h>
#include <xjos/list.h>

// Intrusive FIFO. task_block links the running task's existing node at the front.
typedef struct wait_queue_t {
    list_t tasks;
} wait_queue_t;

typedef enum {
    WAIT_UNINTERRUPTIBLE,
    WAIT_INTERRUPTIBLE,
} wait_mode_t;

void wait_queue_init(wait_queue_t *queue);
bool wait_queue_empty(wait_queue_t *queue);

// Task context only, with IF=0 across condition check, sleep and recheck.
// Sleep once. A successful wake is a hint, not ownership of the resource.
// TIMELESS waits indefinitely; 0 polls (-ETIME); positive values are ms.
// Callers retrying a finite wait must use the time left on the same deadline.
err_t wait_queue_sleep_locked(wait_queue_t *queue, wait_mode_t mode, int timeout_ms);

// Safe from IRQ or task context. Return the number made ready, never schedule.
u32 wait_queue_wake_one(wait_queue_t *queue, err_t reason);
u32 wait_queue_wake_all(wait_queue_t *queue, err_t reason);

#endif
