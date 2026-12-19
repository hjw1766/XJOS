// Self-test guest. The host only injects input after an explicit handshake.
#include <xjos/types.h>
#include <xjos/stdio.h>
#include <xjos/syscall.h>
#include <xjos/signal.h>
#include <xjos/fcntl.h>
#include <xjos/wait_test.h>

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)

static volatile int caught;

static void handler(int sig) {
    caught = sig;
}

static bool queued(u32 cmd, int count) {
    for (int i = 0; i < 150; ++i) {
        if ((int)test_cmd(cmd) == count)
            return true;
        sleep(10);
    }
    return false;
}

static bool reaped(pid_t pid) {
    int status = -1;
    return waitpid(pid, &status) == pid && status == 0;
}

static pid_t reader(fd_t fd, char expected) {
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGINT, (int)SIG_IGN);
        signal(SIGUSR1, (int)handler);
        ssetmask(SIGMASK(SIGUSR2));
        char byte = 0;
        int n = read(fd, &byte, 1);
        if (expected)
            exit(n == 1 && byte == expected ? 0 : 1);
        exit(n == -EINTR && caught == SIGUSR1 ? 0 : 2);
    }
    return pid;
}

// A masked or ignored signal must leave the task exactly where it was.
static bool cancel(pid_t pid, u32 cmd, int before) {
    return kill(pid, SIGUSR2) == 0 && test_cmd(cmd) == before &&
           kill(pid, SIGINT) == 0 && test_cmd(cmd) == before &&
           kill(pid, SIGUSR1) == 0 && reaped(pid);
}

static int keyboard_wait(void) {
    char buf[8];
    CHECK(read(STDIN_FILENO, buf, 0) == 0);
    pid_t first = reader(STDIN_FILENO, 'a');
    CHECK(first > 0 && queued(TEST_KEYBOARD_READERS, 1));
    pid_t middle = reader(STDIN_FILENO, 0);
    CHECK(middle > 0 && queued(TEST_KEYBOARD_READERS, 2));
    pid_t last = reader(STDIN_FILENO, 'B');
    CHECK(last > 0 && queued(TEST_KEYBOARD_READERS, 3));
    CHECK(cancel(middle, TEST_KEYBOARD_READERS, 3));
    CHECK(test_cmd(TEST_KEYBOARD_READERS) == 2);
    printf("@@IO:FIRST@@\n");
    CHECK(reaped(first) && test_cmd(TEST_KEYBOARD_READERS) == 1);
    printf("@@IO:LAST@@\n");
    CHECK(reaped(last) && test_cmd(TEST_KEYBOARD_READERS) == 0);
    return 0;
}

static int serial_wait(fd_t fd) {
    char buf[8];
    CHECK(read(fd, buf, 0) == 0 && write(fd, buf, 0) == 0);
    pid_t owner = reader(fd, 0);
    CHECK(owner > 0 && queued(TEST_COM2_RX, 1));
    pid_t middle = reader(fd, 0);
    CHECK(middle > 0 && queued(TEST_COM2_RLOCK, 1));
    pid_t last = reader(fd, '\n');
    CHECK(last > 0 && queued(TEST_COM2_RLOCK, 2));
    CHECK(cancel(middle, TEST_COM2_RLOCK, 2));
    CHECK(test_cmd(TEST_COM2_RLOCK) == 1 && test_cmd(TEST_COM2_RX) == 1);
    CHECK(cancel(owner, TEST_COM2_RX, 1));
    CHECK(queued(TEST_COM2_RLOCK, 0) && queued(TEST_COM2_RX, 1));
    printf("@@IO:CR@@\n");
    CHECK(reaped(last) && test_cmd(TEST_COM2_IDLE) == 1);
    return 0;
}

static int serial_writers(fd_t fd) {
    pid_t writers[3];
    for (int i = 0; i < 3; ++i) {
        writers[i] = fork();
        CHECK(writers[i] >= 0);
        if (!writers[i]) {
            char msg[513];
            for (int j = 0; j < sizeof(msg); ++j)
                msg[j] = 'x' + i;
            exit(write(fd, msg, sizeof(msg)) == sizeof(msg) ? 0 : 3);
        }
    }
    for (int i = 0; i < 3; ++i)
        CHECK(reaped(writers[i]));
    CHECK(test_cmd(TEST_COM2_IDLE) == 1);
    return 0;
}

static int check_io(void) {
    int line = keyboard_wait();
    if (line)
        return line;
    fd_t fd = open("/dev/com2", O_RDWR, 0);
    CHECK(fd >= 0);
    line = serial_wait(fd);
    if (line)
        return line;
    line = serial_writers(fd);
    if (line)
        return line;
    close(fd);

    // A consumed Ctrl+C must not become the next reader's NUL.
    char buf[8];
    signal(SIGINT, (int)handler);
    printf("@@IO:CTRL@@\n");
    CHECK(read(STDIN_FILENO, buf, sizeof(buf)) == -EINTR && caught == SIGINT);
    printf("@@IO:RESUME@@\n");
    CHECK(read(STDIN_FILENO, buf, sizeof(buf)) == 1 && buf[0] == '\n');
    return 0;
}

int run_io_wait_tests(void) {
    int line = check_io();
    printf("@@IO:DONE:%d@@\n", line);
    return line != 0;
}
