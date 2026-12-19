#ifndef XJOS_KSTAT_H
#define XJOS_KSTAT_H
#include <xjos/types.h>

// User ABI. Only scalar fields and bounded strings cross the boundary.
typedef struct {
    pid_t pid, ppid;
    int nice;
    char state[12], name[16];
} task_info_t;

typedef struct {
    u32 ticks, tick_ms, free_pages, ready, weight, count;
    task_info_t tasks[64];
} kstat_t;

#ifdef __KERNEL__
int sys_kstat(kstat_t *out, size_t size);
#else
int kstat(kstat_t *out);
#endif
#endif
