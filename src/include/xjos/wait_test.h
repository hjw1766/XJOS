#ifndef XJOS_WAIT_TEST_H
#define XJOS_WAIT_TEST_H

#ifdef XJOS_KERNEL_SELFTEST
// Commands for the test image only, via the existing test_cmd syscall.
enum {
    TEST_WAIT_CORE = 16,
    TEST_WAIT_JOIN,
    TEST_WAIT_COUNT,
    TEST_WAIT_ONE,
    TEST_WAIT_ALL,
    TEST_PIPE_PEERS = 64, // add fd, query number waiting at the opposite end
};

#ifdef __KERNEL__
int wait_test_command(u32 cmd);
int pipe_test_peers(fd_t fd);
#endif
#endif
#endif
