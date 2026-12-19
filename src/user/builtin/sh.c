#include <xjos/syscall.h>
#include <xjos/string.h>
#include <xjos/stdlib.h>
#include <xjos/stdio.h>
#include <xjos/assert.h>
#include <xjos/fcntl.h>
#include <fs/stat.h>
#include <xjos/tty.h>
#include <xjos/signal.h>


#define MAX_CMD_LEN 256
#define MAX_ARG_NR 16
#define MAX_PATH_LEN 1024
#define BUFLEN 1024

static char cwd[MAX_PATH_LEN];
static char cmd[MAX_CMD_LEN];
static char *args[MAX_ARG_NR];
static char buf[BUFLEN];

typedef void (*cmd_handler_t)(int argc, char *argv[]);

typedef struct {
    const char *name;
    cmd_handler_t handler;
    const char *desc;   // help cmd
} cmd_t;

static const cmd_t cmd_table[];

static char *default_envp[] = {
    "HOME=/",
    "PATH=/bin",
    NULL
};

static char **current_envp = default_envp;

static const char *logo[] = {
        "__  __   _  _____ ____ ",
        "\\ \\/ /  | |/ _ \\ / ___|",
        " \\  /_  | | | | |\\___ \\",
        " /  \\ |_| | |_| |___) |",
        "/_/\\_\\\\___/ \\___/|____/ "
};

static volatile bool interrupt = false;

// ---------- helper function ----------

static const char *basename(const char *path) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        len--;
    }
    while (len > 0 && path[len - 1] != '/') {
        len--;
    }
    return path + len;
}

static void print_prompt() {
    if (getcwd(cwd, MAX_PATH_LEN) < 0) {
        strcpy(cwd, "unknown");
    }
    const char *base = basename(cwd);
    if (*base == '\0') base = "/";
    printf("\033[30;45m[root %s]\033[0m# ", base);
}

void clear() {
    // clear screen by printing ANSI escape code
    printf("\x1b[2J\x1b[0;0H");

}

static pid_t spawn_process(char *filename, char *argv[], fd_t infd, fd_t outfd,
                           fd_t errfd, fd_t unused_read, pid_t *pgid);

// -------- builtin functions --------
static pid_t lookup_and_spawn(char **cmd_argv, fd_t infd, fd_t outfd,
                              fd_t errfd, fd_t unused_read, pid_t *pgid) {
    char *cmd_name = cmd_argv[0];

    stat_t statbuf;

    if (strchr(cmd_name, '/')) {
        if (stat(cmd_name, &statbuf) >= 0) {
            return spawn_process(cmd_name, cmd_argv, infd, outfd, errfd, unused_read, pgid);
        }
    } else {
        sprintf(buf, "/bin/%s", cmd_name);
        if (stat(buf, &statbuf) >= 0) {
            return spawn_process(buf, cmd_argv, infd, outfd, errfd, unused_read, pgid);
        }
    }

    printf("sh: command not found: %s\n", cmd_name);

    return -1;
}

static int dupfile(int argc, char *argv[], fd_t dupfd[3]) {
    for (size_t i = 0; i < 3; i++) {
        dupfd[i] = EOF;
    }

    int outappend = 0;
    int errappend = 0;

    char *infile = NULL;
    char *outfile = NULL;
    char *errfile = NULL;

    for (int i = 0; i < argc; i++) {
        if (!argv[i]) continue;

        if (!strcmp(argv[i], "<") && (i + 1) < argc && argv[i + 1]) {
            infile = argv[i + 1];
            argv[i] = NULL;
            i++;
            continue;
        }
        if (!strcmp(argv[i], ">") && (i + 1) < argc && argv[i + 1]) {
            outfile = argv[i + 1];
            argv[i] = NULL;
            outappend = 0;
            i++;
            continue;
        }
        if (!strcmp(argv[i], ">>") && (i + 1) < argc && argv[i + 1]) {
            outfile = argv[i + 1];
            argv[i] = NULL;
            outappend = O_APPEND;
            i++;
            continue;
        }
        if (!strcmp(argv[i], "2>") && (i + 1) < argc && argv[i + 1]) {
            errfile = argv[i + 1];
            argv[i] = NULL;
            errappend = 0;
            i++;
            continue;
        }
        if (!strcmp(argv[i], "2>>") && (i + 1) < argc && argv[i + 1]) {
            errfile = argv[i + 1];
            argv[i] = NULL;
            errappend = O_APPEND;
            i++;
            continue;
        }
    }

    if (infile != NULL) {
        fd_t fd = open(infile, O_RDONLY, 0);
        if (fd < 0) {
            printf("sh: open failed: %s\n", infile);
            goto rollback;
        }
        dupfd[0] = fd;
    }

    if (outfile != NULL) {
        int flags = O_WRONLY | O_CREAT | (outappend ? O_APPEND : O_TRUNC);
        fd_t fd = open(outfile, flags, 0755);
        if (fd < 0) {
            printf("sh: open failed: %s\n", outfile);
            goto rollback;
        }
        dupfd[1] = fd;
    }

    if (errfile != NULL) {
        int flags = O_WRONLY | O_CREAT | (errappend ? O_APPEND : O_TRUNC);
        fd_t fd = open(errfile, flags, 0755);
        if (fd < 0) {
            printf("sh: open failed: %s\n", errfile);
            goto rollback;
        }
        dupfd[2] = fd;
    }

    return 0;

rollback:
    for (size_t i = 0; i < 3; i++) {
        if (dupfd[i] != EOF) {
            close(dupfd[i]);
            dupfd[i] = EOF;
        }
    }
    return -1;
}

static int apply_redirect_fds(fd_t dupfd[3], fd_t saved[3]) {
    for (size_t i = 0; i < 3; i++) {
        saved[i] = EOF;
    }

    for (fd_t i = 0; i < 3; i++) {
        if (dupfd[i] == EOF) continue;

        saved[i] = dup(i);
        if (saved[i] < 0) {
            printf("sh: dup failed\n");
            return -1;
        }
        if (dup2(dupfd[i], i) < 0) {
            printf("sh: dup2 failed\n");
            return -1;
        }
        close(dupfd[i]);
        dupfd[i] = EOF;
    }
    return 0;
}

static void restore_redirect_fds(fd_t saved[3]) {
    for (fd_t i = 0; i < 3; i++) {
        if (saved[i] == EOF) continue;
        (void)dup2(saved[i], i);
        close(saved[i]);
        saved[i] = EOF;
    }
}

static void close_redirect_fds(fd_t dupfd[3]) {
    for (size_t i = 0; i < 3; i++) {
        if (dupfd[i] != EOF) {
            close(dupfd[i]);
            dupfd[i] = EOF;
        }
    }
}

static pid_t spawn_process(char *filename, char *argv[], fd_t infd, fd_t outfd,
                              fd_t errfd, fd_t unused_read, pid_t *pgid) {
    pid_t pid = fork();
    if (pid < 0)
        return pid;

    if (pid > 0) {
        if (*pgid == 0)
            *pgid = pid; // PID及组长

        setpgid(pid, *pgid); // 立即设置进程组

        ioctl(STDIN_FILENO, TIOCSPGRP, *pgid); // 设置控制终端的前台进程组为这个组
        return pid;
    }

    // A producer that keeps its own read end can block forever when the
    // downstream process exits early (for example, "cat big | head -n 1").
    if (unused_read >= 0)
        close(unused_read);

    if (*pgid == 0)
        *pgid = getpid(); // 子进程也是组长
    setpgid(0, *pgid); // 设置子进程的进程组

    // 子进程尝试接管
    ioctl(STDIN_FILENO, TIOCSPGRP, *pgid);

    if (infd != EOF && infd != STDIN_FILENO) {
        (void)dup2(infd, STDIN_FILENO);
        close(infd);
    }
    if (outfd != EOF && outfd != STDOUT_FILENO) {
        (void)dup2(outfd, STDOUT_FILENO);
        close(outfd);
    }
    if (errfd != EOF && errfd != STDERR_FILENO) {
        (void)dup2(errfd, STDERR_FILENO);
        close(errfd);
    }

    signal(SIGINT, (int)SIG_DFL); // 恢复默认信号处理，允许子进程被 Ctrl+C 中断

    int i = execve(filename, argv, current_envp);
    printf("sh: command not found or execution failed: %s\n", filename);
    exit(i);    // hlt if execve failed
}


static void builtin_logo(int argc, char *argv[]) {
    (void)argc;
    (void)argv;
    clear();

    int terminal_width = 80;
    int logo_width = 23;
    int padding = (terminal_width - logo_width) / 2;

    printf("\033[1;36m");

    for (int i = 0; i < 5; i++) {
        for (int j = 0; j < padding; j++) {
            printf(" ");
        }
        printf("%s\n", logo[i]);
    }

    printf("\033[0m\n");
}

static void builtin_test(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    test();
}

static void builtin_help(int argc, char *argv[]) {
    (void)argc;
    (void)argv;
    printf("Available commands:\n");
    const cmd_t *ptr = cmd_table;
    while (ptr->name) {
        printf("  %-8s - %s\n", ptr->name, ptr->desc);
        ptr++;
    }
}


static void builtin_cd(int argc, char *argv[]) {
    // no argument goes home, which is the root of this system
    char *path = (argc < 2) ? "/" : argv[1];

    if (chdir(path) < 0) {
        printf("cd: %s: No such file or directory\n", path);
    }
}

static void builtin_exit(int argc, char *argv[]) {
    int code = 0;
    if (argc == 2) code = atoi(argv[1]); // string to int
    exit(code);
}

// -------- command table --------

static const cmd_t cmd_table[] = {
    {"test", builtin_test, "Run system test"},
    {"logo", builtin_logo, "Display system logo"},
    {"cd",   builtin_cd,   "Change directory"},
    {"exit", builtin_exit, "Exit the shell"},
    {"help", builtin_help, "Display this help message"},
    {NULL, NULL, NULL}
};

static void execute(int argc, char *argv[]) {
    if (argc == 0) return;

    // 1. handle redirection
    fd_t dupfd[3];
    if (dupfile(argc, argv, dupfd) < 0) {
        return;
    }

    // 2. check pipe or not
    bool has_pipe = false;
    for (int i = 0; i < argc; i++) {
        if (argv[i] && !strcmp(argv[i], "|")) {
            has_pipe = true;
            break;
        }
    }

    // 3. no pipe, execute single command
    if (!has_pipe) {
        const cmd_t *ptr = cmd_table;
        while (ptr->name) {
            if (!strcmp(argv[0], ptr->name)) {
                fd_t saved[3];
                if (apply_redirect_fds(dupfd, saved) == 0) {
                    ptr->handler(argc, argv);
                    restore_redirect_fds(saved);
                }
                close_redirect_fds(dupfd);
                return;
            }
            ptr++;
        }
    }

    // 4. has pipe, execute piped commands
    fd_t input_fd = (dupfd[0] == EOF) ? STDIN_FILENO : dupfd[0];
    fd_t error_fd = (dupfd[2] == EOF) ? STDERR_FILENO : dupfd[2];

    char **current_cmd = argv;
    int pids[MAX_ARG_NR];
    int pid_count = 0;

    pid_t pgid = 0;

    for (int i = 0; i <= argc; i++) {
        if (!argv[i]) continue;

        if (strcmp(argv[i], "|") == 0) {
            argv[i] = NULL;

            fd_t pipefd[2];
            if (pipe(pipefd) < 0) {
                printf("sh: pipe failed\n");
                goto wait_children;
            }

            // in -> input_fd, out -> pipefd[1]
            pid_t pid = lookup_and_spawn(current_cmd, input_fd, pipefd[1], error_fd, pipefd[0], &pgid);
            if (pid > 0) pids[pid_count++] = pid;

            // the shell must not keep either end of the pipe: an open write
            // end in the parent would keep the next reader waiting for ever
            close(pipefd[1]);
            if (input_fd != STDIN_FILENO)
                close(input_fd);

            input_fd = pipefd[0];

            current_cmd = &argv[i + 1];
        }
    }

    // 5. execute last command
    // in -> prev pipe read, out -> dupfd[1] or STDOUT
    fd_t final_out = (dupfd[1] == EOF) ? STDOUT_FILENO : dupfd[1];

    if (current_cmd[0] != NULL) {
        pid_t pid = lookup_and_spawn(current_cmd, input_fd, final_out, error_fd, EOF, &pgid);
        if (pid > 0) pids[pid_count++] = pid;
    }

wait_children:
    // execute() owns the parent's copies, including failed lookups/forks.
    if (input_fd != STDIN_FILENO)
        close(input_fd);
    if (dupfd[1] != EOF)
        close(dupfd[1]);
    if (dupfd[2] != EOF)
        close(dupfd[2]);

    // 6. wait for all child processes
    for (int i = 0; i < pid_count; i++) {
        int status;
        waitpid(pids[i], &status);

        // todo: 
        // check status, print message if process terminated abnormally
    }

    ioctl(STDIN_FILENO, TIOCSPGRP, getpid()); // 恢复控制终端的前台进程组为shell
}

static void readline(char *buf, int count) {
    char *ptr = buf;
    u32 idx = 0;

    while (idx < (u32)(count - 1)) {
        int ret = read(STDIN_FILENO, ptr + idx, 1);
        if (ret <= 0) break;

        char ch = ptr[idx];

        if (ch == '\0') continue;   // ignore null char

        if (ch == '\n' || ch == '\r') {
            ptr[idx] = '\0';
            write(STDOUT_FILENO, "\n", 1);
            return;
        } else if (ch == '\b' || ch == 0x7F) {
            if (idx > 0) {
                idx--;
                write(STDOUT_FILENO, "\b \b", 3);  // left, printf ' ', left
            }
        } else if (ch == '\t') {
            continue;
        } else {
            write(STDOUT_FILENO, &ch, 1);
            idx++;
        }
    }
    buf[idx] = '\0';
}

static int cmd_parse(char *cmd, char *argv[], char token) {
    int argc = 0;
    char *next = cmd;

    while (*next && argc < MAX_ARG_NR - 1) {
        // skip token
        while (*next == token) next++;
        if (*next == '\0') break;

        argv[argc++] = next;    // store arg ptr

        // exp. "ls -l", next -> ' ', skip word
        while (*next && *next != token) next++;
        if (*next) {
            *next = 0;   // terminate arg, ' ' -> '\0'
            next++;
        }
    }

    argv[argc] = NULL;
    return argc;
}

static int signal_handler(int sig) {
    signal(SIGINT, (int)signal_handler); // 重新注册信号处理函数
    interrupt = true;
}

int cmd_sh(int argc, char **argv, char **envp) {
    (void)argc;
    (void)argv;

    current_envp = envp ? envp : default_envp;

    signal(SIGINT, (int)signal_handler); // 注册 SIGINT 信号处理函数

    setsid(); // create a new session, make this process the session leader

    ioctl(STDIN_FILENO, TIOCSPGRP, getpid()); // set controlling terminal's foreground process group to this session

    memset(cmd, 0, sizeof(cmd));
    getcwd(cwd, MAX_PATH_LEN);

    builtin_logo(0, NULL);

    while (true) {
        print_prompt();
        readline(cmd, sizeof(cmd));
        if (interrupt) {
            // 按下 Ctrl+C 后，清空当前输入的命令并重新显示提示符
            interrupt = false;
            printf("\n"); // 打印换行，清除当前输入
            continue;
        }

        if (cmd[0] == 0) continue;

        int cargc = cmd_parse(cmd, args, ' ');
        if (cargc > 0) {
            execute(cargc, args);
        } else {
            printf("sh: parse command failed\n");
        }
    }

    return 0;
}

#ifndef XJOS_BUSYBOX_APPLET
int main(int argc, char **argv, char **envp) {
    return cmd_sh(argc, argv, envp);
}
#endif
