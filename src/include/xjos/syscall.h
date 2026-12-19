#ifndef XJOS_SYSCALL_H
#define XJOS_SYSCALL_H
#include <xjos/syscall_nr.h>

// Syscall wrapper declarations are user-space only.
// Kernel code should call internal sys_* handlers directly.
#ifndef __KERNEL__
u32 test();
u32 test_cmd(u32 cmd);
void yield();
void sleep(u32 ms);

pid_t waitpid(pid_t pid, int32 *status);

pid_t getpid();
pid_t getppid();

/* process group */
pid_t setpgrp();
int setpgid(int pid, int pgid);

pid_t getpgrp();
/* session */
pid_t setsid();

int stty();
int gtty();

int ioctl(fd_t fd, int cmd, int args);

pid_t fork();

void exit(int status);

int brk(void *addr);
void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int munmap(void *addr, size_t length);

fd_t open(char *filename, int flags, int mode);

fd_t creat(char *filename, int mode);

void close(fd_t fd);

fd_t dup(fd_t oldfd);
fd_t dup2(fd_t oldfd, fd_t newfd);

int pipe(fd_t pipefd[2]);

int read(fd_t fd, char *buf, int len);
int write(fd_t fd, char *buf, int len);
int lseek(fd_t fd, off_t offset, int whence);
int readdir(fd_t fd, void *dir, int count);

int execve(char *filename, char *argv[], char *envp[]);

char *getcwd(char *buf, size_t size);
int chdir(char *pathname);
int chroot(char *pathname);

int mkdir(char *pathname, mode_t mode);
int rmdir(char *pathname);

int link(char *oldname, char *newname);
int unlink(char *filename);

int mount(char *devname, char *dirname, int flags);
int umount(char *target);

int mknod(char *filename, int mode, int dev);

time_t time();

mode_t umask(mode_t mask);

void sync();

int stat(char *filename, stat_t *statbuf);
int fstat(fd_t fd, stat_t *statbuf);

int mkfs(char *devname, int icount);

int kill(pid_t pid, int sig);

int alarm(int sec);

// 套接字
int socket(int domain, int type, int protocol);
int listen(int fd, int backlog);
int accept(int fd, sockaddr_t *addr, int *addrlen);
int bind(int fd, const sockaddr_t *name, int namelen);
int connect(int fd, const sockaddr_t *name, int namelen);
int shutdown(int fd, int how);

int getpeername(int fd, sockaddr_t *name, int *namelen);
int getsockname(int fd, sockaddr_t *name, int *namelen);
int getsockopt(int fd, int level, int optname, void *optval, int *optlen);
int setsockopt(int fd, int level, int optname, const void *optval, int optlen);

int recv(int fd, void *data, int size, u32 flags);
int recvfrom(int fd, void *data, int size, u32 flags, sockaddr_t *from, int *fromlen);
int recvmsg(int fd, msghdr_t *msg, u32 flags);

int send(int fd, const void *data, int size, u32 flags);
int sendto(int fd, const void *data, int size, u32 flags, const sockaddr_t *to, int tolen);
int sendmsg(int fd, msghdr_t *msg, u32 flags);

#endif

#endif /* XJOS_SYSCALL_H */