#include <xjos/stdio.h>
#include <xjos/kstat.h>

static kstat_t info;

int cmd_kstat(int argc, char **argv, char **envp) {
    int rc = kstat(&info);
    if (rc < 0)
        return rc;
    printf("ticks=%u tick_ms=%u free_pages=%u tasks=%u ready=%u ready_weight=%u\n",
           info.ticks, info.tick_ms, info.free_pages, info.count, info.ready, info.weight);
    return 0;
}
