#include <xjos/types.h>
#include <xjos/string.h>
#include <xjos/stdio.h>
#include <xjos/syscall.h>

#include "applets.h"

static const char *bb_basename(const char *path) {
    const char *ptr = strrchr(path, '/');
    return ptr ? (ptr + 1) : path;
}

static int bb_streq(const char *a, const char *b) {
    return strcmp(a, b) == 0;
}

typedef int (*applet_fn_t)(int argc, char **argv, char **envp);

typedef struct {
    const char *name;
    applet_fn_t fn;
} applet_t;

static const applet_t applets[] = {
    {"ls", cmd_ls},
    {"cat", cmd_cat},
    {"echo", cmd_echo},
    {"env", cmd_env},
    {"pwd", cmd_pwd},
    {"clear", cmd_clear},
    {"date", cmd_date},
    {"mkdir", cmd_mkdir},
    {"rmdir", cmd_rmdir},
    {"rm", cmd_rm},
    {"mount", cmd_mount},
    {"umount", cmd_umount},
    {"mkfs", cmd_mkfs},
    {"sh", cmd_sh},
    {"dup", cmd_dup},
    {"alarm", cmd_alarm},
    {"kill", cmd_kill},
    {"float", cmd_float},
    {"player", cmd_player},
    {"pkt", cmd_pkt},
    {"server", cmd_server},
    {"ping", cmd_ping},
    {"client", cmd_client},
    {"sync", cmd_sync},
    {"touch", cmd_touch},
    {"head", cmd_head},
    {"wc", cmd_wc},
    {"ps", cmd_ps},
    {"kstat", cmd_kstat},
    {NULL, NULL},
};

static void usage(void) {
    printf("usage:\n");
    printf("  busybox <applet> [args...]\n");
    printf("  <applet> [args...]   (via hardlink name)\n");
    printf("applets: ls cat echo env pwd clear date" 
        "mkdir rmdir rm mount umount mkfs sh dup alarm kill float player pkt"
        "server ping client sync touch head wc ps kstat\n");
}

int main(int argc, char **argv, char **envp) {
    if (argc <= 0 || argv == NULL || argv[0] == NULL) {
        usage();
        return -1;
    }

    const char *self = bb_basename(argv[0]);
    const char *applet = self;

    // If invoked as busybox, the applet is argv[1].
    if (bb_streq(self, "busybox") || bb_streq(self, "busybox.out")) {
        if (argc < 2) {
            usage();
            return -1;
        }
        applet = argv[1];
        argv += 1;
        argc -= 1;
    }

    for (const applet_t *it = applets; it->name; it++) {
        if (bb_streq(applet, it->name)) {
            return it->fn(argc, argv, envp);
        }

        // accept applet.out
        size_t an = strlen(it->name);
        if (strlen(applet) == an + 4 &&
            memcmp(applet, it->name, an) == 0 &&
            memcmp(applet + an, ".out", 4) == 0) {
            return it->fn(argc, argv, envp);
        }
    }

    printf("busybox: unknown applet: %s\n", applet);
    usage();
    return -1;
}
