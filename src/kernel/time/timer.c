#include <xjos/timer.h>
#include <xjos/interrupt.h>
#include <xjos/task.h>
#include <xjos/mutex.h>
#include <xjos/arena.h>
#include <xjos/errno.h>
#include <xjos/debug.h>
#include <xjos/assert.h>


#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

extern u32 volatile jiffies;
extern u32 jiffy;

static list_t timer_list;

static timer_t *timer_get(void) {
    timer_t *timer = (timer_t *)kmalloc(sizeof(timer_t));
    list_node_init(&timer->node);
    return timer;
}

static void timer_insert_sorted(timer_t *timer) {
    assert(timer->node.prev == NULL && timer->node.next == NULL);

    list_node_t *anchor = &timer_list.head;
    for (list_node_t *ptr = timer_list.head.next; ptr != &timer_list.head; ptr = ptr->next) {
        timer_t *entry = element_entry(timer_t, node, ptr);
        if (time_after(entry->expires, timer->expires)) {
            anchor = ptr;
            break;
        }
    }

    list_insert_before(anchor, &timer->node);
}

static void timer_cancel(timer_t **slot) {
    timer_t *timer = *slot;
    if (!timer)
        return;

    *slot = NULL;
    timer_put(timer);
}

void timer_put(timer_t *timer) {
    if (!timer)
        return;
    irqsave_t saved = irqsave();
    if (timer->node.next)
        list_remove(&timer->node);
    irqrestore(saved);
    kfree(timer);
}

void default_timeout(timer_t *timer) {
    task_unblock(timer->task, -ETIME);
}

u32 timer_ms_to_ticks(u32 expire_ms) {
    if (expire_ms == 0)
        return 0;
    if (expire_ms > TIMER_MAX_MS)
        expire_ms = TIMER_MAX_MS;
    assert(jiffy > 0);
    return (expire_ms - 1) / jiffy + 1;
}

timer_t *timer_add(u32 expire_ms, handler_t handler, void *arg, struct task_t *task) {
    timer_t *timer = timer_get();
    irqsave_t saved = irqsave();
    timer->task = task;
    timer->expires = timer_expire_jiffies(expire_ms);
    timer->handler = handler;
    timer->arg = arg;
    timer->active = false;

    timer_insert_sorted(timer);
    irqrestore(saved);

    return timer;
}

// 更新定时器超时
void timer_update(timer_t *timer, u32 expire_ms) {
    irqsave_t saved = irqsave();
    if (timer->node.next)
        list_remove(&timer->node);
    timer->expires = timer_expire_jiffies(expire_ms);
    timer_insert_sorted(timer);
    irqrestore(saved);
}

u32 timer_expires(void) {
    irqsave_t saved = irqsave();
    if (list_empty(&timer_list)) {
        irqrestore(saved);
        return (u32)EOF;
    }

    timer_t *timer = element_entry(timer_t, node, timer_list.head.next);
    u32 expires = timer->expires;
    irqrestore(saved);
    return expires;
}

// 得到超时时间片
u32 timer_expire_jiffies(u32 expire_ms) {
    return jiffies + timer_ms_to_ticks(expire_ms);
}

// 判断是否已经超时
bool timer_is_expires(u32 expires) {
    return time_after(jiffies, expires);
}

void timer_init(void) {
    LOGK("timer init...\n");
    list_init(&timer_list);
}

// 从定时器链表中找到task相关的定时器
void timer_remove(task_t *task) {
    irqsave_t saved = irqsave();
    timer_cancel(&task->block_timer);
    task->timer = NULL;
    timer_cancel(&task->alarm);

    list_t *list = &timer_list;
    for (list_node_t *ptr = list->head.next; ptr != &list->head;) {
        timer_t *timer = element_entry(timer_t, node, ptr);
        ptr = ptr->next;
        if (timer->task != task)
            continue;
        timer_put(timer);
    }
    irqrestore(saved);
}

bool timer_wakeup(void) {
    assert(!get_interrupt_state());
    bool woke = false;
    while (!list_empty(&timer_list)) {
        timer_t *timer = element_entry(timer_t, node, timer_list.head.next);
        if (time_before(jiffies, timer->expires)) {
            break;
        }

        // 1.先摘链表
        list_remove(&timer->node);
        timer->active = true;

        // 2.切断与任务的关系
        if (timer->task && timer->task->block_timer == timer)
            timer->task->block_timer = NULL;
        if (timer->task && timer->task->timer == timer)
            timer->task->timer = NULL;
        if (timer->task && timer->task->alarm == timer)
            timer->task->alarm = NULL;

        // 3.回调
        if (timer->handler) {
            timer->handler(timer);
        } else {
            default_timeout(timer);
        }

        woke = true;
        kfree(timer);
    }
    return woke;
}
