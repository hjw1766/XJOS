#include <xjos/mutex.h>
#include <xjos/interrupt.h>
#include <xjos/assert.h>

void sem_init(semaphore_t *sem) {
    sem->value = 1;
    wait_queue_init(&sem->waiters);
}

err_t sem_wait_mode(semaphore_t *sem, wait_mode_t mode) {
    irqsave_t intr = irqsave();
    while (sem->value == 0) {
        err_t rc = wait_queue_sleep_locked(&sem->waiters, mode, TIMELESS);
        if (rc < EOK) {
            irqrestore(intr);
            return rc;
        }
    }
    assert(sem->value == 1);
    sem->value = 0;
    irqrestore(intr);
    return EOK;
}

void sem_wait(semaphore_t *sem) {
    err_t rc = sem_wait_mode(sem, WAIT_UNINTERRUPTIBLE);
    assert(rc == EOK);
}

void sem_post(semaphore_t *sem) {
    irqsave_t intr = irqsave();
    assert(sem->value == 0);
    sem->value = 1;
    // Preserve the existing task-context handoff after releasing the permit.
    if (wait_queue_wake_one(&sem->waiters, EOK))
        task_yield();
    irqrestore(intr);
}
