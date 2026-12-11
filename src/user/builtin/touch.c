#include <xjos/types.h>
#include <xjos/stdio.h>
#include <xjos/syscall.h>
#include <xjos/fcntl.h>

int cmd_touch(int argc, char **argv, char **envp) {
    (void)envp;

    if (argc < 2) {
        printf("usage: touch <file>...\n");
        return -1;
    }

    int status = 0;
    for (int i = 1; i < argc; i++) {
        int fd = open(argv[i], O_CREAT | O_WRONLY, 0644);
        if (fd < 0) {
            printf("touch: %s: cannot create\n", argv[i]);
            status = fd;
            continue;
        }
        close(fd);
    }
    return status;
}

#ifndef XJOS_BUSYBOX_APPLET
int main(int argc, char **argv, char **envp) {
    return cmd_touch(argc, argv, envp);
}
#endif
