#ifdef XJOS
#include <xjos/types.h>
#include <xjos/stdio.h>
#include <xjos/syscall.h>
#include <xjos/string.h>
#include <xjos/fcntl.h>
#else
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#endif


#define BUFLEN 1024

static char buf[BUFLEN];

int cmd_cat(int argc, char **argv, char **envp) {
    (void)envp;

    // no argument: filter stdin, which is what a pipeline needs
    int fd;
    if (argc < 2) {
        fd = 0;
    } else {
        fd = open((char *)argv[1], O_RDONLY, 0);
        if (fd < 0) {
            printf("file %s not exists.\n", argv[1]);
            return fd;
        }
    }

    while (1) {
        int len = read(fd, buf, BUFLEN);
        if (len <= 0) {
            break;
        }
        write(1, buf, len);
    }
    close(fd);
    return 0;
}

#ifndef XJOS_BUSYBOX_APPLET
int main(int argc, char const *argv[], char const *envp[]) {
    return cmd_cat(argc, (char **)argv, (char **)envp);
}
#endif
