#ifndef XJOS_COMPLETION_H
#define XJOS_COMPLETION_H

#include <xjos/types.h>
#include <xjos/wait.h>

// Single-shot device operation completion built on wait_queue_t.
// Lifecycle per operation (serialized by the device's own mutex):
//   COMP_IDLE -> completion_reinit() -> COMP_ARMED
//             -> completion_complete() -> COMP_DONE
//             -> completion_wait() consumes -> COMP_IDLE
// On timeout or error rollback, completion_wait() / completion_disarm() returns
// state to COMP_IDLE so late or duplicate IRQs cannot complete a future request.
typedef enum {
    COMP_IDLE = 0,
    COMP_ARMED,
    COMP_DONE,
} completion_state_t;

typedef struct completion_t {
    wait_queue_t waiters;
    u8 state;
    u32 result;
} completion_t;

void completion_init(completion_t *comp);
void completion_reinit(completion_t *comp);
void completion_disarm(completion_t *comp);

// Safe from IRQ or task context; never calls schedule().
// Records result and wakes the waiter on the first COMP_ARMED -> COMP_DONE
// transition only. Returns true iff this call completed the armed operation.
bool completion_complete(completion_t *comp, u32 result);

// Task context only (safe from IF=0 or IF=1; preserves caller IF).
// Waits until COMP_DONE or timeout expires (remaining time on a fixed deadline).
// Returns EOK (and stores captured result if out_result != NULL), -ETIME, or -EINVAL.
// Always leaves the completion in COMP_IDLE with no queued waiter or active timer.
err_t completion_wait(completion_t *comp, int timeout_ms, u32 *out_result);

bool completion_done(completion_t *comp);
bool completion_armed(completion_t *comp);

#endif
