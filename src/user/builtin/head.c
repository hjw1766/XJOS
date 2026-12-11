#include <xjos/types.h>
#include <xjos/stdio.h>
#include <xjos/syscall.h>
#include <xjos/string.h>
#include <xjos/fcntl.h>

#define BUFLEN 1024

static char buf[BUFLEN];

int cmd_head(int argc, char **argv, char **envp) {
    (void)envp;

    int lines = 10;
    int arg = 1;

    if (argc > 2 && strcmp(argv[1], "-n") == 0) {
        lines = atoi(argv[2]);
        if (lines <= 0)
            return 0;
        arg = 3;
    }

    int fd;
    if (arg < argc) {
        fd = open(argv[arg], O_RDONLY, 0);
        if (fd < 0) {
            printf("head: %s: not found\n", argv[arg]);
            return fd;
        }
    } else {
        fd = 0;
    }

    int left = lines;
    while (left > 0) {
        int len = read(fd, buf, BUFLEN);
        if (len <= 0)
            break;
        for (int i = 0; i < len; i++) {
            char ch = buf[i];
            write(1, &ch, 1);
            if (ch == '\n' && --left == 0)
                break;
        }
    }

    close(fd);
    return 0;
}

#ifndef XJOS_BUSYBOX_APPLET
int main(int argc, char **argv, char **envp) {
    return cmd_head(argc, argv, envp);
}
#endif
