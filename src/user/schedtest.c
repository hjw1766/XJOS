#ifdef XJOS_KERNEL_SELFTEST
#include <xjos/errno.h>
#include <xjos/stdio.h>
#include <xjos/stdlib.h>
#include <xjos/string.h>
#include <xjos/syscall.h>
#include <xjos/task.h>
#include <xjos/wait_test.h>

static int pass_cnt = 0;
static int fail_cnt = 0;

static void report(const char *name, bool ok, const char *detail) {
    if (ok) {
        pass_cnt++;
        printf("@@CASE_PASS:%s:%s@@\n", name, detail);
    } else {
        fail_cnt++;
        printf("@@CASE_FAIL:%s:%s@@\n", name, detail);
    }
}

static u32 now_jiffies(void) {
    return (u32)test_cmd(TEST_SCHED_JIFFIES);
}

static void spin_for_ticks(u32 target_ticks) {
    u32 start = now_jiffies();
    volatile u32 acc = 0;
    while ((u32)(now_jiffies() - start) < target_ticks) {
        for (int i = 0; i < 4000; i++) {
            acc += (u32)i;
        }
    }
    (void)acc;
}

static int reap_and_stat(pid_t pid, int expected_status) {
    int32 st = -999;
    pid_t wr = waitpid(pid, &st);
    if (wr != pid || st != expected_status)
        return -1;
    return (int)test_cmd(TEST_SCHED_STAT_BASE + (u32)pid);
}

static void case_kernel_core(void) {
    int rc = (int)test_cmd(TEST_SCHED_KERNEL_CORE);
    char msg[64];
    sprintf(msg, "rc=%d", rc);
    report("sched_kernel_core", rc == 0, msg);
}

static void case_cpu_slice(void) {
    pid_t c1 = fork();
    if (c1 == 0) {
        spin_for_ticks(30);
        exit(11);
    }
    pid_t c2 = fork();
    if (c2 == 0) {
        spin_for_ticks(30);
        exit(12);
    }

    bool ok = (c1 > 0 && c2 > 0);
    int r1 = ok ? reap_and_stat(c1, 11) : -1;
    int r2 = ok ? reap_and_stat(c2, 12) : -1;
    int vr = (int)test_cmd(TEST_SCHED_VERIFY);
    ok = ok && r1 > 0 && r2 > 0 && vr == 0;

    char msg[64];
    sprintf(msg, "r1=%d_r2=%d_vr=%d", r1, r2, vr);
    report("sched_cpu_slice", ok, msg);
}

static void case_voluntary_yield(void) {
    pid_t c1 = fork();
    if (c1 == 0) {
        u32 start = now_jiffies();
        volatile u32 acc = 0;
        while ((u32)(now_jiffies() - start) < 20) {
            for (int k = 0; k < 25000; k++) acc += (u32)k;
            yield();
        }
        (void)acc;
        exit(21);
    }
    pid_t c2 = fork();
    if (c2 == 0) {
        u32 start = now_jiffies();
        volatile u32 acc = 0;
        while ((u32)(now_jiffies() - start) < 20) {
            for (int k = 0; k < 25000; k++) acc += (u32)k;
            yield();
        }
        (void)acc;
        exit(22);
    }

    bool ok = (c1 > 0 && c2 > 0);
    int r1 = ok ? reap_and_stat(c1, 21) : -1;
    int r2 = ok ? reap_and_stat(c2, 22) : -1;
    int vr = (int)test_cmd(TEST_SCHED_VERIFY);
    ok = ok && r1 >= 0 && r2 >= 0 && (r1 + r2) > 0 && vr == 0;

    char msg[64];
    sprintf(msg, "r1=%d_r2=%d_vr=%d", r1, r2, vr);
    report("sched_yield", ok, msg);
}

static void case_periodic_sleep(void) {
    pid_t c = fork();
    if (c == 0) {
        u32 z0 = now_jiffies();
        sleep(0);
        if ((u32)(now_jiffies() - z0) > 2)
            exit(91);

        u32 t0 = now_jiffies();
        for (int i = 0; i < 10; i++) {
            u32 s0 = now_jiffies();
            sleep(30);
            if ((u32)(now_jiffies() - s0) < 3)
                exit(92);
        }
        u32 total = now_jiffies() - t0;
        if (total < 30)
            exit(93);
        exit(31);
    }

    bool ok = (c > 0);
    int r = ok ? reap_and_stat(c, 31) : -1;
    int vr = (int)test_cmd(TEST_SCHED_VERIFY);
    ok = ok && r >= 0 && vr == 0;

    char msg[64];
    sprintf(msg, "run=%d_vr=%d", r, vr);
    report("sched_periodic_sleep", ok, msg);
}

static void case_mixed_block(void) {
    fd_t p_ab[2], p_ba[2];
    if (pipe(p_ab) != 0 || pipe(p_ba) != 0) {
        report("sched_mixed_block", false, "pipe_failed");
        return;
    }

    pid_t cpu_pid = fork();
    if (cpu_pid == 0) {
        close(p_ab[0]); close(p_ab[1]);
        close(p_ba[0]); close(p_ba[1]);
        spin_for_ticks(30);
        exit(41);
    }

    pid_t slp_pid = fork();
    if (slp_pid == 0) {
        close(p_ab[0]); close(p_ab[1]);
        close(p_ba[0]); close(p_ba[1]);
        for (int i = 0; i < 8; i++)
            sleep(20);
        exit(42);
    }

    pid_t ping_pid = fork();
    if (ping_pid == 0) {
        close(p_ab[0]);
        close(p_ba[1]);
        char ch = 'P', ack = 0;
        for (int i = 0; i < 16; i++) {
            if (write(p_ab[1], &ch, 1) != 1) exit(94);
            if (read(p_ba[0], &ack, 1) != 1 || ack != 'Q') exit(95);
        }
        close(p_ab[1]);
        close(p_ba[0]);
        exit(43);
    }

    pid_t pong_pid = fork();
    if (pong_pid == 0) {
        close(p_ab[1]);
        close(p_ba[0]);
        char got = 0, rep = 'Q';
        for (int i = 0; i < 16; i++) {
            if (read(p_ab[0], &got, 1) != 1 || got != 'P') exit(96);
            if (write(p_ba[1], &rep, 1) != 1) exit(97);
        }
        close(p_ab[0]);
        close(p_ba[1]);
        exit(44);
    }

    close(p_ab[0]); close(p_ab[1]);
    close(p_ba[0]); close(p_ba[1]);

    bool ok = (cpu_pid > 0 && slp_pid > 0 && ping_pid > 0 && pong_pid > 0);
    int r_cpu = ok ? reap_and_stat(cpu_pid, 41) : -1;
    int r_slp = ok ? reap_and_stat(slp_pid, 42) : -1;
    int r_png = ok ? reap_and_stat(ping_pid, 43) : -1;
    int r_pog = ok ? reap_and_stat(pong_pid, 44) : -1;
    int vr = (int)test_cmd(TEST_SCHED_VERIFY);
    ok = ok && r_cpu > 0 && r_slp >= 0 && r_png >= 0 && r_pog >= 0 && vr == 0;

    char msg[80];
    sprintf(msg, "cpu=%d_slp=%d_png=%d_pog=%d_vr=%d", r_cpu, r_slp, r_png, r_pog, vr);
    report("sched_mixed_block", ok, msg);
}

static bool run_nice_pair(int hi_nice, int lo_nice, u32 ticks, int *hi_run_out, int *lo_run_out) {
    fd_t start_pipe[2];
    if (pipe(start_pipe) != 0)
        return false;

    pid_t hi = fork();
    if (hi == 0) {
        close(start_pipe[1]);
        if ((int)test_cmd(TEST_SCHED_NICE_BASE + (u32)(hi_nice - NICE_MIN)) != 0)
            exit(91);
        char go = 0;
        if (read(start_pipe[0], &go, 1) != 1)
            exit(92);
        close(start_pipe[0]);
        spin_for_ticks(ticks);
        exit(51);
    }

    pid_t lo = fork();
    if (lo == 0) {
        close(start_pipe[1]);
        if ((int)test_cmd(TEST_SCHED_NICE_BASE + (u32)(lo_nice - NICE_MIN)) != 0)
            exit(93);
        char go = 0;
        if (read(start_pipe[0], &go, 1) != 1)
            exit(94);
        close(start_pipe[0]);
        spin_for_ticks(ticks);
        exit(52);
    }

    close(start_pipe[0]);
    sleep(30);
    char go[2] = {'G', 'G'};
    (void)write(start_pipe[1], go, 2);
    close(start_pipe[1]);

    int r_hi = reap_and_stat(hi, 51);
    int r_lo = reap_and_stat(lo, 52);
    *hi_run_out = r_hi;
    *lo_run_out = r_lo;
    return r_hi > r_lo && r_lo > 0;
}

static void case_nice_priority(void) {
    int hi1 = -1, lo1 = -1;
    int hi2 = -1, lo2 = -1;
    bool ok1 = run_nice_pair(-10, 10, 35, &hi1, &lo1);
    bool ok2 = run_nice_pair(-20, 0, 45, &hi2, &lo2);
    int vr = (int)test_cmd(TEST_SCHED_VERIFY);

    char msg[80];
    sprintf(msg, "p1=%d/%d_p2=%d/%d_vr=%d", hi1, lo1, hi2, lo2, vr);
    report("sched_nice_priority", ok1 && ok2 && vr == 0, msg);
}

static void case_fork_exit_recycle(void) {
    bool ok = true;
    int total = 0;
    for (int wave = 0; wave < 6 && ok; wave++) {
        pid_t kids[4];
        for (int i = 0; i < 4; i++) {
            kids[i] = fork();
            if (kids[i] < 0) {
                ok = false;
                break;
            }
            if (kids[i] == 0) {
                if (i == 1) yield();
                else if (i == 2) sleep(10);
                else if (i == 3) {
                    yield();
                    sleep(20);
                }
                exit(60 + i);
            }
        }
        for (int i = 0; i < 4; i++) {
            if (kids[i] > 0) {
                int r = reap_and_stat(kids[i], 60 + i);
                if (r < 0) ok = false;
                total++;
            }
        }
        if ((int)test_cmd(TEST_SCHED_VERIFY) != 0)
            ok = false;
    }

    char msg[64];
    sprintf(msg, "reaped=%d", total);
    report("sched_fork_exit_recycle", ok && total == 24, msg);
}


static void case_lifecycle_resources(void) {
    bool ok = true;
    int bad_step = 0;

    // Initialize FPU on parent so step 5 exercises real FPU copy rollback too.
    asm volatile("fninit");

    // 1. Exercise every fork failure rollback point (1=slot, 2=pwd, 3=vmap, 4=vmap_bits, 5=fpu, 6=copy_pde)
    for (int step = 1; step <= 6; step++) {
        if ((int)test_cmd(TEST_FORK_FAIL_BASE + (u32)step) != 0) {
            ok = false;
            bad_step = step;
            break;
        }
        pid_t rc = fork();
        int expect = (step == 1) ? -EAGAIN : -ENOMEM;
        if (rc != expect) {
            ok = false;
            bad_step = step * 100 + (int)(-rc);
            break;
        }
    }
    (void)test_cmd(TEST_FORK_FAIL_BASE); // ensure cleared

    // 2. mmap + execve address space reset (must not leak mapped pages)
    pid_t ex = fork();
    if (ex == 0) {
        void *m = mmap(NULL, 4 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, EOF, 0);
        if ((int)m < 0) exit(91);
        memset(m, 0xAB, 4 * 4096);
        char *av[] = {"regtest", "_exit", "0", NULL};
        char *ev[] = {"HOME=/", "PATH=/bin", NULL};
        execve("/bin/regtest", av, ev);
        exit(92);
    }
    int r_ex = (ex > 0) ? reap_and_stat(ex, 0) : -1;
    if (r_ex < 0) ok = false;

    // 3. Orphan reparenting to init + zombie reaping (verified by schedcheck resource snapshot!)
    pid_t mid = fork();
    if (mid == 0) {
        pid_t g1 = fork();
        if (g1 == 0) exit(1);
        pid_t g2 = fork();
        if (g2 == 0) {
            sleep(60);
            exit(2);
        }
        sleep(20);
        exit(33);
    }
    int r_mid = (mid > 0) ? reap_and_stat(mid, 33) : -1;
    sleep(150); // allow G2 to exit and init (PID 1) to reap both orphans
    int vr = (int)test_cmd(TEST_SCHED_VERIFY);
    ok = ok && r_mid >= 0 && vr == 0;

    char msg[64];
    sprintf(msg, "bad=%d_ex=%d_mid=%d_vr=%d", bad_step, r_ex, r_mid, vr);
    report("sched_lifecycle_resources", ok, msg);
}

static bool vm_recycle(void) {
    const int rw = PROT_READ | PROT_WRITE;
    if (test_cmd(TEST_VM_ROLLBACK) || brk((void *)1) != -EINVAL ||
        munmap((void *)0xfffff000u, 8192) != -EINVAL)
        return false;
    char *p = mmap(NULL, 4096, rw, MAP_PRIVATE, EOF, 0);
    if ((int)p < 0 || *p)
        return false;
    p[0] = 37;
    if ((int)mmap(p, 4096, rw, MAP_PRIVATE, EOF, 0) != -EEXIST || p[0] != 37)
        return false;
    // Cross a PDE boundary, then split and reclaim both page tables.
    char *q = mmap((void *)0x087ff000, 8192, rw, MAP_SHARED, EOF, 0);
    if ((int)q < 0)
        return false;
    pid_t child = fork();
    if (child == 0) {
        p[0] = 51;
        q[4096] = 64;
        exit(p[0] == 51 && !munmap(q, 8192) ? 0 : 1);
    }
    int status = -1;
    if (child < 0 || waitpid(child, &status) != child || status ||
        p[0] != 37 || q[4096] != 64 || munmap(q, 8192) || munmap(p, 4096))
        return false;
    char *again = mmap(NULL, 4096, rw, MAP_PRIVATE, EOF, 0);
    return again == p && !again[0] && !munmap(again, 4096);
}

int run_sched_tests(void) {
    pass_cnt = 0;
    fail_cnt = 0;
    case_kernel_core();
    case_cpu_slice();
    case_voluntary_yield();
    case_periodic_sleep();
    case_mixed_block();
    case_nice_priority();
    case_fork_exit_recycle();
    case_lifecycle_resources();
    report("vm_recycle", vm_recycle(), "rollback_overlap_cow_shared_remap");
    printf("@@SUITE_SUMMARY:sched:%d:%d@@\n", pass_cnt, fail_cnt);
    return fail_cnt ? 1 : 0;
}
#endif
