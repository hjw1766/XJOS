#include <xjos/mutex.h>
#include <xjos/interrupt.h>
#include <xjos/assert.h>


void mutex_init(mutex_t *lock) {
    lock->holder = NULL;
    lock->repeat = 0;
    sem_init(&lock->sem);
}


static err_t lock_mode(mutex_t *lock, wait_mode_t mode) {
    irqsave_t intr = irqsave();

    // try get lock
    task_t *current = running_task();
    if (lock->holder != current) {
        err_t rc = sem_wait_mode(&lock->sem, mode);
        if (rc < EOK) {
            irqrestore(intr);
            return rc;
        }
        // get success, set holder
        assert(lock->repeat == 0 && lock->holder == NULL);
        lock->holder = current;
        lock->repeat = 1;
    } else {
        lock->repeat++;       // ref count
    }

    irqrestore(intr);
    return EOK;
}

void mutex_lock(mutex_t *lock) {
    err_t rc = lock_mode(lock, WAIT_UNINTERRUPTIBLE);
    assert(rc == EOK);
}

err_t mutex_lock_interruptible(mutex_t *lock) {
    return lock_mode(lock, WAIT_INTERRUPTIBLE);
}


void mutex_unlock(mutex_t *lock) {
    irqsave_t intr = irqsave();

    task_t *current = running_task();

    assert(lock->holder == current);

    if (lock->repeat > 1) {
        lock->repeat--;
    } else {
        assert(lock->repeat == 1);
        // only one holder, release lock
        lock->holder = NULL;
        lock->repeat = 0;
        sem_post(&lock->sem);
    }

    irqrestore(intr);
}