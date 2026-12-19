// Guest-side tests for the self-test image. Each blocked-peer check observes
// the actual wait list through test_cmd, never an inferred order after sleep.
#include <xjos/types.h>
#include <xjos/stdio.h>
#include <xjos/string.h>
#include <xjos/syscall.h>
#include <xjos/signal.h>
#include <xjos/wait_test.h>

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define PEERS 4
#define CAPACITY 4095  // one 4 KiB FIFO page with a reserved slot
#define TRANSFER (3 * CAPACITY + 73)

static char payload[TRANSFER];

static bool await_count(u32 cmd, int expected) {
    for (int tries = 0; tries < 150; tries++) {
        int count = (int)test_cmd(cmd);
        if (count == expected)
            return true;
        if (count < 0)
            return false;
        sleep(10);
    }
    return false;
}

static bool reaped(pid_t pid, int expected) {
    int32 status = -1;
    return waitpid(pid, &status) == pid && status == expected;
}

static int read_exact(fd_t fd, char *data, int bytes) {
    int got = 0;
    while (got < bytes) {
        int n = read(fd, data + got, bytes - got);
        if (n <= 0)
            return n;
        got += n;
    }
    return got;
}

static int core(void) {
    CHECK((int)test_cmd(TEST_WAIT_CORE) == 0);
    return 0;
}

static int fifo_order(void) {
    pid_t kids[PEERS];
    CHECK(test_cmd(TEST_WAIT_COUNT) == 0);
    for (int i = 0; i < PEERS; i++) {
        kids[i] = fork();
        CHECK(kids[i] >= 0);
        if (!kids[i]) {
            int rc = (int)test_cmd(TEST_WAIT_JOIN);
            exit(rc == 0 ? 10 : (rc == -EAGAIN ? 20 : 30));
        }
        CHECK(await_count(TEST_WAIT_COUNT, i + 1));
    }
    // Reap the oldest first; waking a younger task would leave the oldest
    // to time out and report the wrong exit status.
    for (int i = 0; i < 2; i++) {
        CHECK(test_cmd(TEST_WAIT_ONE) == 1);
        CHECK(test_cmd(TEST_WAIT_COUNT) == PEERS - i - 1);
        CHECK(reaped(kids[i], 10));
    }
    CHECK(test_cmd(TEST_WAIT_ALL) == PEERS - 2);
    CHECK(test_cmd(TEST_WAIT_ALL) == 0 && test_cmd(TEST_WAIT_ONE) == 0);
    for (int i = 2; i < PEERS; i++)
        CHECK(reaped(kids[i], 20));
    return 0;
}

static int short_io_dup(void) {
    fd_t p[2], other[2];
    char data[8];
    CHECK(pipe(p) == 0 && pipe(other) == 0);
    CHECK(read(p[0], data, 0) == 0 && write(p[1], data, 0) == 0);
    fd_t copy = dup(p[1]);
    CHECK(copy >= 0);
    close(p[1]);
    CHECK(dup2(copy, copy) == copy);
    CHECK(dup2(-1, copy) < 0);
    CHECK(dup2(copy, other[1]) == other[1]);
    CHECK(read(other[0], data, 1) == 0);  // replaced its last writer
    close(other[0]);
    close(copy);
    CHECK(write(other[1], "abc", 3) == 3);
    CHECK(read(p[0], data, sizeof(data)) == 3 && !memcmp(data, "abc", 3));
    CHECK(write(other[1], "z", 1) == 1);
    close(other[1]);
    CHECK(read(p[0], data, 2) == 1 && data[0] == 'z');
    CHECK(read(p[0], data, 1) == 0);
    close(p[0]);

    CHECK(pipe(p) == 0);
    copy = dup(p[0]);
    CHECK(copy >= 0);
    close(p[0]);
    CHECK(write(p[1], "x", 1) == 1);
    close(copy);
    CHECK(write(p[1], "x", 0) == 0 && write(p[1], "x", 1) == -EPIPE);
    close(p[1]);
    return 0;
}

static int rollback(void) {
    fd_t held[32], p[2] = {-5, -6};
    int n = 0;
    while (n < 32) {
        fd_t fd = dup(STDIN_FILENO);
        if (fd < 0)
            break;
        held[n++] = fd;
    }
    CHECK(n >= 2 && n < 32);
    CHECK(pipe(p) == -EMFILE && p[0] == -5 && p[1] == -6);
    close(held[--n]);  // just one descriptor available
    for (int i = 0; i < 70; i++)
        CHECK(pipe(p) == -EMFILE && p[0] == -5 && p[1] == -6);
    close(held[--n]);
    CHECK(pipe(p) == 0);
    close(p[0]);
    close(p[1]);
    while (n)
        close(held[--n]);
    return 0;
}

// First put all four children to sleep on a single pipe. Either let them
// pass one wakeup along, or make the last close release the entire queue.
static int group(bool readers, bool last_close) {
    fd_t p[2];
    pid_t kids[PEERS];
    CHECK(pipe(p) == 0);
    fd_t parent = p[readers ? 1 : 0], child = p[readers ? 0 : 1];
    if (!readers) {
        memset(payload, 'F', CAPACITY);
        CHECK(write(p[1], payload, CAPACITY) == CAPACITY);
    }
    for (int i = 0; i < PEERS; i++) {
        kids[i] = fork();
        CHECK(kids[i] >= 0);
        if (!kids[i]) {
            close(parent);
            char byte = 'Q';
            int rc = readers ? read(child, &byte, 1) : write(child, &byte, 1);
            int want = last_close ? (readers ? 0 : -EPIPE) : 1;
            exit(rc == want && (!readers || last_close || byte == 'Q') ? 0 : 1);
        }
    }
    close(child);
    CHECK(await_count(TEST_PIPE_PEERS + parent, PEERS));
    if (last_close) {
        fd_t copy = dup(parent);
        CHECK(copy >= 0);
        close(parent);
        CHECK(test_cmd(TEST_PIPE_PEERS + copy) == PEERS);
        close(copy);
    } else if (readers) {
        CHECK(write(parent, "QQQQ", PEERS) == PEERS);
    } else {
        CHECK(read(parent, payload, PEERS) == PEERS);
        CHECK(!memcmp(payload, "FFFF", PEERS));
    }
    for (int i = 0; i < PEERS; i++)
        CHECK(reaped(kids[i], 0));
    if (!last_close) {
        CHECK(test_cmd(TEST_PIPE_PEERS + parent) == 0);
        if (!readers) {
            CHECK(read_exact(parent, payload, CAPACITY) == CAPACITY);
            for (int i = 0; i < CAPACITY; i++)
                CHECK(payload[i] == (i < CAPACITY - PEERS ? 'F' : 'Q'));
            CHECK(read(parent, payload, 1) == 0);
        }
        close(parent);
    }
    return 0;
}

static int readers(void) { return group(true, false); }
static int writers(void) { return group(false, false); }
static int broadcast_eof(void) { return group(true, true); }
static int broadcast_epipe(void) { return group(false, true); }

static int partial_write(void) {
    fd_t p[2];
    CHECK(pipe(p) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(p[0]);
        int n = write(p[1], payload, TRANSFER);
        exit(n == CAPACITY ? 0 : 1);
    }
    close(p[1]);
    CHECK(await_count(TEST_PIPE_PEERS + p[0], 1));
    close(p[0]);
    CHECK(reaped(child, 0));
    return 0;
}

static volatile int caught;
static void handler(int sig) {
    caught = sig;
}

static int interrupted_read(void) {
    fd_t p[2];
    CHECK(pipe(p) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(p[1]);
        signal(SIGUSR1, (int)handler);
        signal(SIGINT, (int)SIG_IGN);
        ssetmask(SIGMASK(SIGUSR2));
        char byte;
        int n = read(p[0], &byte, 1);
        exit(n == -EINTR && caught == SIGUSR1 ? 0 : 1);
    }
    close(p[0]);
    u32 peers = TEST_PIPE_PEERS + p[1];
    CHECK(await_count(peers, 1));
    CHECK(kill(child, SIGUSR2) == 0 && test_cmd(peers) == 1);
    CHECK(kill(child, SIGINT) == 0 && test_cmd(peers) == 1);
    CHECK(kill(child, SIGUSR1) == 0 && test_cmd(peers) == 0);
    CHECK(reaped(child, 0));
    CHECK(write(p[1], "x", 1) == -EPIPE);
    close(p[1]);
    return 0;
}

// With a full FIFO, a signal returns -EINTR before any progress and the
// exact byte count after a partial transfer. The pipe remains usable.
static int interrupted_write(void) {
    for (int partial = 0; partial <= 1; partial++) {
        fd_t p[2];
        CHECK(pipe(p) == 0);
        memset(payload, 'W', CAPACITY);
        if (!partial)
            CHECK(write(p[1], payload, CAPACITY) == CAPACITY);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            close(p[0]);
            signal(SIGUSR1, (int)handler);
            int n = write(p[1], payload, TRANSFER);
            exit(n == (partial ? CAPACITY : -EINTR) && caught == SIGUSR1 ? 0 : 1);
        }
        close(p[1]);
        CHECK(await_count(TEST_PIPE_PEERS + p[0], 1));
        CHECK(kill(child, SIGUSR1) == 0);
        CHECK(reaped(child, 0));
        CHECK(read_exact(p[0], payload, CAPACITY) == CAPACITY);
        for (int i = 0; i < CAPACITY; i++)
            CHECK(payload[i] == 'W');
        CHECK(read(p[0], payload, 1) == 0);
        close(p[0]);
    }
    return 0;
}

// Each writer owns a disjoint byte range. Each reader emits a histogram to
// its own result pipe. Neither reads nor writes need to align to any record.
static char sample(int writer, int offset) {
    return (char)(writer * 64 + ((offset * 13 + offset / 101) % 64));
}

static int concurrent(void) {
    fd_t data[2], results[PEERS][2];
    pid_t rx[PEERS], tx[PEERS];
    CHECK(pipe(data) == 0);
    for (int i = 0; i < PEERS; i++) {
        CHECK(pipe(results[i]) == 0);
        rx[i] = fork();
        CHECK(rx[i] >= 0);
        if (!rx[i]) {
            close(data[1]);
            for (int j = 0; j <= i; j++)
                close(results[j][0]);
            u16 bins[256] = {0};
            char bytes[257];
            int n;
            while ((n = read(data[0], bytes, sizeof(bytes))) > 0) {
                for (int k = 0; k < n; k++)
                    bins[(u8)bytes[k]]++;
            }
            close(data[0]);
            exit(n == 0 && write(results[i][1], (char *)bins, sizeof(bins)) == sizeof(bins) ? 0 : 1);
        }
        close(results[i][1]);
    }
    CHECK(await_count(TEST_PIPE_PEERS + data[1], PEERS));
    for (int i = 0; i < PEERS; i++) {
        tx[i] = fork();
        CHECK(tx[i] >= 0);
        if (!tx[i]) {
            close(data[0]);
            for (int j = 0; j < PEERS; j++)
                close(results[j][0]);
            for (int k = 0; k < TRANSFER; k++)
                payload[k] = sample(i, k);
            // Last writer exits without an explicit close; task_exit must
            // notify all remaining readers once this file has no references.
            exit(write(data[1], payload, TRANSFER) == TRANSFER ? 0 : 2);
        }
    }
    close(data[0]);
    close(data[1]);
    int counts[256] = {0};
    for (int i = 0; i < PEERS; i++) {
        u16 bins[256];
        CHECK(read_exact(results[i][0], (char *)bins, sizeof(bins)) == sizeof(bins));
        close(results[i][0]);
        CHECK(reaped(rx[i], 0) && reaped(tx[i], 0));
        for (int k = 0; k < 256; k++)
            counts[k] += bins[k];
    }
    for (int i = 0; i < PEERS; i++)
        for (int k = 0; k < TRANSFER; k++)
            counts[(u8)sample(i, k)]--;
    for (int k = 0; k < 256; k++)
        CHECK(counts[k] == 0);
    return 0;
}

static int recycle(void) {
    for (int i = 0; i < 32; i++) {
        fd_t p[2];
        CHECK(pipe(p) == 0);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            close(p[0]);
            exit(write(p[1], "done", 4) == 4 ? 7 : 8);
        }
        close(p[1]);
        char data[4];
        CHECK(read_exact(p[0], data, 4) == 4 && !memcmp(data, "done", 4));
        CHECK(read(p[0], data, 1) == 0);
        close(p[0]);
        CHECK(reaped(child, 7));
    }
    return 0;
}

int run_wait_tests(void) {
    static const struct {
        const char *name;
        int (*run)(void);
    } cases[] = {
        {"wait_core", core},
        {"wait_fifo_order", fifo_order},
        {"pipe_short_io_dup", short_io_dup},
        {"pipe_fd_rollback", rollback},
        {"pipe_four_readers", readers},
        {"pipe_four_writers", writers},
        {"pipe_broadcast_eof", broadcast_eof},
        {"pipe_broadcast_epipe", broadcast_epipe},
        {"pipe_partial_write", partial_write},
        {"pipe_signal", interrupted_read},
        {"pipe_write_signal", interrupted_write},
        {"pipe_4x4", concurrent},
        {"pipe_recycle", recycle},
    };

    unsigned passed = 0;
    for (; passed < sizeof(cases) / sizeof(cases[0]); passed++) {
        int line = cases[passed].run();
        if (line) {
            printf("@@CASE_FAIL:%s:waittest.c_line_%d@@\n", cases[passed].name, line);
            printf("@@SUITE_SUMMARY:wait:%d:1@@\n", passed);
            return 1;
        }
        printf("@@CASE_PASS:%s:ok@@\n", cases[passed].name);
    }
    printf("@@SUITE_SUMMARY:wait:%d:0@@\n", passed);
    return 0;
}
