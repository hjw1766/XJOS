#include <xjos/spinlock.h>
#include <xjos/interrupt.h>
#include <xjos/assert.h>


void spin_init(spinlock_t *lock, const char *name) {
    lock->locked = 0;
    lock->name = name;
    lock->holder_cpu = -1;
    lock->intr_state = false;
}


/*
 * Acquire a single-core spinlock while saving and disabling interrupts.
 *
 * The prior IF state is kept in a local variable until lock ownership is
 * established so a contended path never overwrites the current holder's state.
 * Nested distinct spinlocks must be released in reverse (LIFO) order, and
 * callers must not sleep or call schedule() while holding a spinlock.
 */
void spin_lock(spinlock_t *lock) {
    irqsave_t state = irqsave();

    assert(lock->holder_cpu != 0);

    while (__sync_lock_test_and_set(&lock->locked, 1) != 0) {
        asm volatile("pause");
    }

    lock->holder_cpu = 0;
    lock->intr_state = state;
}


/*
 * Release a spinlock and restore the interrupt state saved on acquisition.
 */
void spin_unlock(spinlock_t *lock) {
    assert(lock->locked == 1);
    assert(lock->holder_cpu == 0);

    irqsave_t state = lock->intr_state;
    lock->holder_cpu = -1;

    __sync_lock_release(&lock->locked);

    irqrestore(state);
}
