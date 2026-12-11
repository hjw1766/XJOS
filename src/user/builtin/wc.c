#include <xjos/types.h>
#include <xjos/stdio.h>
#include <xjos/syscall.h>
#include <xjos/fcntl.h>

#define BUFLEN 1024

static char buf[BUFLEN];

int cmd_wc(int argc, char **argv, char **envp) {
    (void)envp;

    int fd;
    if (argc > 1) {
        fd = open(argv[1], O_RDONLY, 0);
        if (fd < 0) {
            printf("wc: %s: not found\n", argv[1]);
            return fd;
        }
    } else {
        fd = 0;
    }

    long lines = 0, words = 0, bytes = 0;
    int in_word = 0;

    while (1) {
        int len = read(fd, buf, BUFLEN);
        if (len <= 0)
            break;
        bytes += len;
        for (int i = 0; i < len; i++) {
            char ch = buf[i];
            if (ch == '\n')
                lines++;
            if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
                in_word = 0;
            } else if (!in_word) {
                in_word = 1;
                words++;
            }
        }
    }

    close(fd);
    if (argc > 1)
        printf("%d %d %d %s\n", (int)lines, (int)words, (int)bytes, argv[1]);
    else
        printf("%d %d %d\n", (int)lines, (int)words, (int)bytes);
    return 0;
}

#ifndef XJOS_BUSYBOX_APPLET
int main(int argc, char **argv, char **envp) {
    return cmd_wc(argc, argv, envp);
}
#endif
