#include <xjos/task.h>
#include <xjos/timer.h>
#include <xjos/interrupt.h>


extern int sys_kill();

static void task_alarm(timer_t *timer) {
    timer->task->alarm = NULL; // 解除任务的闹钟关联
    sys_kill(timer->task->pid, SIGALRM); // 向任务发送 SIGALRM 信号
}

int sys_alarm(int sec) {
    irqsave_t saved = irqsave();
    task_t *task = running_task();
    if (task->alarm) {
        timer_put(task->alarm); // 取消之前的闹钟
        task->alarm = NULL;
    }

    if (sec <= 0) {
        irqrestore(saved);
        return 0;
    }

    u32 max_sec = TIMER_MAX_MS / 1000;
    u32 expire_ms = ((u32)sec > max_sec) ? TIMER_MAX_MS : ((u32)sec * 1000);
    task->alarm = timer_add(expire_ms, task_alarm, NULL, task); // 设置新的闹钟
    irqrestore(saved);
    return 0;
}
