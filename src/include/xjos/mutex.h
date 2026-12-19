#ifndef XJOS_MUTEX_H
#define XJOS_MUTEX_H

#include <xjos/types.h>
#include <xjos/wait.h>
#include <xjos/task.h>

/*
    mutex signal
*/

typedef struct {
    int8 value;
    wait_queue_t waiters;
}semaphore_t;


void sem_init(semaphore_t *sem);
err_t sem_wait_mode(semaphore_t *sem, wait_mode_t mode);
void sem_wait(semaphore_t *sem);    // P
void sem_post(semaphore_t *sem);    // V

/*
    mutex
*/

typedef struct {
    task_t *holder;
    semaphore_t sem;
    u32 repeat;                     // ref count
}mutex_t;

void mutex_init(mutex_t *lock);
err_t mutex_lock_interruptible(mutex_t *lock); // -EINTR leaves ownership unchanged
void mutex_lock(mutex_t *lock);
void mutex_unlock(mutex_t *lock);



#endif /* XJOS_MUTEX_H */