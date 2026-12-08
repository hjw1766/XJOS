#include <xjos/stdlib.h>
#include <xjos/syscall.h>
#include <xjos/types.h>

int cmd_sync(int argc, char **argv, char **envp) {
    sync();
    return 0;
}

#ifndef XJOS_BUSYBOX_APPLET
int main(int argc, char **argv, char **envp) {
    return cmd_sync(argc, argv, envp);
}
#endif
