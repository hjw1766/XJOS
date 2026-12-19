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
    TEST_KEYBOARD_READERS,
    TEST_COM2_RX,
    TEST_COM2_RLOCK,
    TEST_COM2_IDLE,
    TEST_COMP_CORE = 32,
    TEST_IO_IDLE,
    TEST_BUF_CORE,
    TEST_BUF_EXHAUST_BEGIN,
    TEST_BUF_EXHAUST_MISS,
    TEST_BUF_WAITERS,
    TEST_BUF_HIT_CHECK,
    TEST_BUF_RELEASE_ONE,
    TEST_BUF_EXHAUST_END,
    TEST_BUF_SAME_BLOCK,
    TEST_PIPE_PEERS = 64, // add fd, query number waiting at the opposite end
    TEST_SCHED_VERIFY = 96,
    TEST_SCHED_KERNEL_CORE,
    TEST_SCHED_JIFFIES,
    TEST_VM_ROLLBACK,
    TEST_SCHED_NICE_BASE = 128, // + (nice - NICE_MIN), 40 slots [128..167]
    TEST_SCHED_STAT_BASE = 192, // + pid, 64 slots [192..255]
    TEST_FORK_FAIL_BASE = 256,  // + step [0..6] one-shot fork fault injection
};

#ifdef __KERNEL__
int memory_test_rollback(void);
int wait_test_command(u32 cmd);
int keyboard_test_readers(void);
int serial_test_status(u32 cmd);
int pipe_test_peers(fd_t fd);
int device_test_all_idle(void);
int ide_test_all_idle(void);
int buffer_test_command(u32 cmd);
void task_fork_set_fail_step(int step);
#endif
#endif
#endif
