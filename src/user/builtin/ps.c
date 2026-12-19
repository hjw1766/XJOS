#include <xjos/stdio.h>
#include <xjos/kstat.h>

static kstat_t info;

int cmd_ps(int argc, char **argv, char **envp) {
    int rc = kstat(&info);
    if (rc < 0)
        return rc;
    printf("PID  PPID NICE STATE       NAME\n");
    for (u32 i = 0; i < info.count; ++i) {
        task_info_t *t = &info.tasks[i];
        printf("%3d  %4d %4d %-11s %s\n", t->pid, t->ppid, t->nice, t->state, t->name);
    }
    return 0;
}
