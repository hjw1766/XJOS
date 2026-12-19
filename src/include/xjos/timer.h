#ifndef XJOS_TIMER_H
#define XJOS_TIMER_H


#include <xjos/types.h>
#include <xjos/list.h>


typedef void *handler_t;

// Maximum single timer duration (ms): fits both positive int timeout_ms and
// well inside half the 32-bit jiffies wrap-around range.
#define TIMER_MAX_MS 0x7FFFFFFFu

// Wrap-safe 32-bit jiffies comparisons (modular signed difference).
#define time_after(a, b) ((int32)((u32)(a) - (u32)(b)) > 0)
#define time_before(a, b) ((int32)((u32)(a) - (u32)(b)) < 0)
#define time_after_eq(a, b) ((int32)((u32)(a) - (u32)(b)) >= 0)
#define time_before_eq(a, b) ((int32)((u32)(a) - (u32)(b)) <= 0)

typedef struct timer_t {
    list_node_t node;                  // 链表节点
    struct task_t *task;               // 相关任务
    u32 expires;                       // 超时时间
    void (*handler)(struct timer_t *); // 超时处理函数
    void *arg;                         // 参数
    bool active;                       // 激活状态
} timer_t;

// 添加定时器
timer_t *timer_add(u32 expire_ms, handler_t handler, void *arg, struct task_t *task);
// 释放定时器
void timer_put(timer_t *timer);
// 唤醒定时器
bool timer_wakeup(void);
// 移除 task 相关的全部定时器
void timer_remove(struct task_t *task);
// 更新定时器超时时间
void timer_update(timer_t *timer, u32 expire_ms);
// 毫秒向上取整转换为 tick 数
u32 timer_ms_to_ticks(u32 expire_ms);
// 获取超时时间片
u32 timer_expire_jiffies(u32 expire_ms);
// 判断是否超时
bool timer_is_expires(u32 expires);

#endif // XJOS_TIMER_H
