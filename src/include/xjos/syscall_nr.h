#ifndef XJOS_SYSCALL_NR_H
#define XJOS_SYSCALL_NR_H

#include <xjos/types.h>
#include <fs/stat.h>
#include <net/socket.h>

#define SYSCALL_SIZE 512

// Syscall numbers shared by kernel dispatcher and user-space wrappers.
typedef enum {
    SYS_NR_TEST,
    SYS_NR_EXIT = 1,
    SYS_NR_FORK = 2,
    SYS_NR_READ = 3,
    SYS_NR_WRITE = 4,
    SYS_NR_OPEN = 5,
    SYS_NR_CLOSE = 6,
    SYS_NR_WAITPID = 7,
    SYS_NR_CREAT = 8,
    SYS_NR_LINK = 9,
    SYS_NR_UNLINK = 10,
    SYS_NR_EXECVE = 11,
    SYS_NR_CHDIR = 12,
    SYS_NR_TIME = 13,
    SYS_NR_MKNOD = 14,
    SYS_NR_STAT = 18,
    SYS_NR_LSEEK = 19,
    SYS_NR_GETPID = 20,
    SYS_NR_MOUNT = 21,
    SYS_NR_UMOUNT = 22,
    SYS_NR_ALARM = 27,
    SYS_NR_FSTAT = 28,
    SYS_NR_STTY = 31,
    SYS_NR_GTTY = 32,
    SYS_NR_SYNC = 36,
    SYS_NR_KILL = 37,
    SYS_NR_MKDIR = 39,
    SYS_NR_RMDIR = 40,
    SYS_NR_DUP = 41,
    SYS_NR_PIPE = 42,
    SYS_NR_BRK = 45,
    SYS_NR_SIGNAL = 48,
    SYS_NR_IOCTL = 54,
    SYS_NR_SETPGID = 57,
    SYS_NR_UMASK = 60,
    SYS_NR_CHROOT = 61,
    SYS_NR_DUP2 = 63,
    SYS_NR_GETPPID = 64,
    SYS_NR_GETPGID = 65,
    SYS_NR_SETSID = 66,
    SYS_NR_SIGACTION = 67,
    SYS_NR_SGETMASK = 68,
    SYS_NR_SSETMASK = 69,
    SYS_NR_READDIR = 89,
    SYS_NR_MMAP = 90,
    SYS_NR_MUNMAP = 91,
    SYS_NR_KSTAT = 157,
    SYS_NR_YIELD = 158,
    SYS_NR_SLEEP = 162,
    SYS_NR_GETCWD = 183,

    SYS_NR_SOCKET = 359,
    SYS_NR_BIND = 361,
    SYS_NR_CONNECT,
    SYS_NR_LISTEN,
    SYS_NR_ACCEPT,
    SYS_NR_GETSOCKOPT,
    SYS_NR_SETSOCKOPT,
    SYS_NR_GETSOCKNAME,
    SYS_NR_GETPEERNAME,
    SYS_NR_SENDTO,
    SYS_NR_SENDMSG,
    SYS_NR_RECVFROM,
    SYS_NR_RECVMSG,
    SYS_NR_SHUTDOWN,

    SYS_NR_MKFS = SYSCALL_SIZE - 1,
} syscall_t;

enum mmap_type_t {
    PROT_NONE = 0,
    PROT_READ = 1,
    PROT_WRITE = 2,
    PROT_EXEC = 4,

    MAP_SHARED = 1,
    MAP_PRIVATE = 2,
    MAP_FIXED = 0x10,
};

#endif /* XJOS_SYSCALL_NR_H */
