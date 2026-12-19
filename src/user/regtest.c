#include <xjos/types.h>
#include <xjos/stdio.h>
#include <xjos/stdlib.h>
#include <xjos/string.h>
#include <xjos/syscall.h>
#include <xjos/fcntl.h>
#include <xjos/errno.h>
#include <fs/stat.h>
#include <xjos/signal.h>

static char *default_envp[] = {
    "HOME=/",
    "PATH=/bin",
    NULL,
};

static int passed_cnt = 0;
static int failed_cnt = 0;

static void report_pass(const char *name, const char *detail) {
    passed_cnt++;
    printf("@@CASE_PASS:%s:%s@@\n", name, detail);
}

static void report_fail(const char *name, const char *detail) {
    failed_cnt++;
    printf("@@CASE_FAIL:%s:%s@@\n", name, detail);
}

static int read_all_file(const char *path, char *buf, int maxlen) {
    fd_t fd = open((char *)path, O_RDONLY, 0);
    if (fd < 0)
        return fd;
    int total = 0;
    while (total < maxlen - 1) {
        int n = read(fd, buf + total, maxlen - 1 - total);
        if (n == 0 || n == EOF)
            break;
        if (n < 0) {
            close(fd);
            return n;
        }
        total += n;
    }
    close(fd);
    buf[total] = '\0';
    return total;
}

static void test_fs_crud(void) {
    const char *path = "/mnt/rt_crud.txt";
    char buf[128];
    char msg[128];

    (void)unlink((char *)path);

    fd_t fd = open((char *)path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) {
        sprintf(msg, "open_create=%d", fd);
        report_fail("fs_crud", msg);
        return;
    }
    const char *p1 = "alpha_123\n";
    int w1 = write(fd, (char *)p1, 10);
    close(fd);
    if (w1 != 10) {
        sprintf(msg, "write1=%d", w1);
        report_fail("fs_crud", msg);
        return;
    }

    int r1 = read_all_file(path, buf, sizeof(buf));
    if (r1 != 10 || strcmp(buf, "alpha_123\n") != 0) {
        sprintf(msg, "read1=%d", r1);
        report_fail("fs_crud", msg);
        return;
    }

    fd = open((char *)path, O_WRONLY | O_APPEND, 0644);
    if (fd < 0) {
        sprintf(msg, "open_append=%d", fd);
        report_fail("fs_crud", msg);
        return;
    }
    const char *p2 = "beta_456\n";
    int w2 = write(fd, (char *)p2, 9);
    close(fd);
    if (w2 != 9) {
        sprintf(msg, "write2=%d", w2);
        report_fail("fs_crud", msg);
        return;
    }

    int r2 = read_all_file(path, buf, sizeof(buf));
    if (r2 != 19 || strcmp(buf, "alpha_123\nbeta_456\n") != 0) {
        sprintf(msg, "read2=%d", r2);
        report_fail("fs_crud", msg);
        return;
    }

    int ur = unlink((char *)path);
    if (ur != 0) {
        sprintf(msg, "unlink=%d", ur);
        report_fail("fs_crud", msg);
        return;
    }

    fd = open((char *)path, O_RDONLY, 0);
    if (fd >= 0) {
        close(fd);
        report_fail("fs_crud", "file_still_exists_after_unlink");
        return;
    }

    report_pass("fs_crud", "create_write_read_append_unlink_ok");
}

static void test_fs_dir(void) {
    const char *dir = "/mnt/rt_dir";
    const char *sub = "/mnt/rt_dir/sub.txt";
    char cwd[128];
    char msg[128];
    stat_t st;

    (void)unlink((char *)sub);
    (void)rmdir((char *)dir);

    int mr = mkdir((char *)dir, 0755);
    if (mr != 0) {
        sprintf(msg, "mkdir=%d", mr);
        report_fail("fs_dir", msg);
        return;
    }

    int sr = stat((char *)dir, &st);
    if (sr != 0 || !ISDIR(st.mode)) {
        sprintf(msg, "stat=%d_mode=%d", sr, (int)st.mode);
        report_fail("fs_dir", msg);
        return;
    }

    if (chdir((char *)dir) != 0) {
        report_fail("fs_dir", "chdir_into_dir_failed");
        return;
    }

    memset(cwd, 0, sizeof(cwd));
    if (getcwd(cwd, sizeof(cwd)) < 0 || strcmp(cwd, dir) != 0) {
        (void)chdir("/");
        sprintf(msg, "getcwd=%s", cwd);
        report_fail("fs_dir", msg);
        return;
    }

    fd_t fd = open((char *)sub, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) {
        (void)chdir("/");
        sprintf(msg, "open_sub=%d", fd);
        report_fail("fs_dir", msg);
        return;
    }
    (void)write(fd, "x", 1);
    close(fd);

    (void)chdir("/");

    int rmdir_nonempty = rmdir((char *)dir);
    if (rmdir_nonempty == 0) {
        report_fail("fs_dir", "rmdir_nonempty_unexpectedly_succeeded");
        return;
    }

    if (unlink((char *)sub) != 0) {
        report_fail("fs_dir", "unlink_sub_failed");
        return;
    }

    int rr = rmdir((char *)dir);
    if (rr != 0) {
        sprintf(msg, "rmdir=%d", rr);
        report_fail("fs_dir", msg);
        return;
    }

    if (stat((char *)dir, &st) == 0) {
        report_fail("fs_dir", "dir_still_exists_after_rmdir");
        return;
    }

    report_pass("fs_dir", "mkdir_chdir_nonempty_rmdir_ok");
}

static void test_fs_pipe_eof(void) {
    fd_t p[2];
    char msg[128];
    const int total_bytes = 8192;

    if (pipe(p) != 0) {
        report_fail("fs_pipe_eof", "pipe_failed");
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        report_fail("fs_pipe_eof", "fork_failed");
        return;
    }

    if (pid == 0) {
        close(p[0]);
        char wbuf[512];
        int sent = 0;
        while (sent < total_bytes) {
            int chunk = total_bytes - sent;
            if (chunk > (int)sizeof(wbuf))
                chunk = (int)sizeof(wbuf);
            for (int i = 0; i < chunk; i++) {
                wbuf[i] = (char)(((sent + i) * 31 + 7) & 0x7f);
            }
            int w = write(p[1], wbuf, chunk);
            if (w <= 0) {
                close(p[1]);
                exit(10);
            }
            sent += w;
        }
        close(p[1]);
        exit(0);
    }

    close(p[1]);
    char rbuf[512];
    int got = 0;
    int mismatch = 0;
    int eof_seen = 0;

    while (1) {
        int n = read(p[0], rbuf, sizeof(rbuf));
        if (n < 0) {
            close(p[0]);
            int32 st = 0;
            (void)waitpid(pid, &st);
            sprintf(msg, "read_err=%d", n);
            report_fail("fs_pipe_eof", msg);
            return;
        }
        if (n == 0) {
            eof_seen = 1;
            break;
        }
        for (int i = 0; i < n; i++) {
            char expect = (char)(((got + i) * 31 + 7) & 0x7f);
            if (rbuf[i] != expect)
                mismatch++;
        }
        got += n;
    }
    close(p[0]);

    int32 st = -1;
    pid_t wr = waitpid(pid, &st);
    if (!eof_seen || got != total_bytes || mismatch != 0 || wr != pid || st != 0) {
        sprintf(msg, "eof=%d_got=%d_mm=%d_wr=%d_st=%d", eof_seen, got, mismatch, wr, st);
        report_fail("fs_pipe_eof", msg);
        return;
    }

    report_pass("fs_pipe_eof", "8192B_transfer_and_eof_ok");
}

static void test_fs_pipe_epipe(void) {
    fd_t p[2];
    char msg[128];

    if (pipe(p) != 0) {
        report_fail("fs_pipe_epipe", "pipe_failed");
        return;
    }
    close(p[0]);
    int w = write(p[1], "z", 1);
    close(p[1]);

    if (w != -EPIPE) {
        sprintf(msg, "write_ret=%d_expect=%d", w, -EPIPE);
        report_fail("fs_pipe_epipe", msg);
        return;
    }

    report_pass("fs_pipe_epipe", "closed_reader_returns_epipe");
}

static void test_proc_fork_exec_wait(char **envp) {
    const char *out_path = "/mnt/rt_exec.txt";
    char buf[64];
    char msg[128];

    (void)unlink((char *)out_path);

    pid_t pid = fork();
    if (pid < 0) {
        report_fail("proc_fork_exec_wait", "fork_failed");
        return;
    }

    if (pid == 0) {
        fd_t fd = open((char *)out_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (fd < 0)
            exit(91);
        if (dup2(fd, STDOUT_FILENO) < 0)
            exit(92);
        close(fd);

        char *echo_argv[] = {"echo", "FORK_EXEC_OK", NULL};
        execve("/bin/echo", echo_argv, envp);
        exit(93);
    }

    int32 st = -1;
    pid_t wr = waitpid(pid, &st);
    int r = read_all_file(out_path, buf, sizeof(buf));
    (void)unlink((char *)out_path);

    if (wr != pid || st != 0 || r != 13 || strcmp(buf, "FORK_EXEC_OK\n") != 0) {
        sprintf(msg, "wr=%d_pid=%d_st=%d_r=%d", wr, pid, st, r);
        report_fail("proc_fork_exec_wait", msg);
        return;
    }

    report_pass("proc_fork_exec_wait", "fork_exec_echo_waitpid_ok");
}

static void test_proc_exit_status(char **envp) {
    char msg[128];
    const int codes[6] = {0, 1, 7, 19, 42, 123};
    const char *code_strs[6] = {"0", "1", "7", "19", "42", "123"};

    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < 6; i++) {
            pid_t pid = fork();
            if (pid < 0) {
                report_fail("proc_exit_status", "fork_failed");
                return;
            }
            if (pid == 0) {
                exit(codes[i]);
            }
            int32 st = -999;
            pid_t wr = waitpid(pid, &st);
            if (wr != pid || st != codes[i]) {
                sprintf(msg, "direct_r%d_code=%d_wr=%d_st=%d", round, codes[i], wr, st);
                report_fail("proc_exit_status", msg);
                return;
            }
        }
    }

    for (int i = 0; i < 6; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            report_fail("proc_exit_status", "fork_exec_failed");
            return;
        }
        if (pid == 0) {
            char *argv[] = {"regtest", "_exit", (char *)code_strs[i], NULL};
            execve("/bin/regtest", argv, envp);
            exit(99);
        }
        int32 st = -999;
        pid_t wr = waitpid(pid, &st);
        if (wr != pid || st != codes[i]) {
            sprintf(msg, "exec_code=%d_wr=%d_st=%d", codes[i], wr, st);
            report_fail("proc_exit_status", msg);
            return;
        }
    }

    report_pass("proc_exit_status", "direct_x2_and_exec_0_1_7_19_42_123_ok");
}

static void test_proc_exit_dirty_file(void) {
    char msg[128];
    char buf[64];

    // Part A: keep newly written file descriptor open and exit(7) directly.
    (void)unlink("/mnt/rt_dirty.txt");
    pid_t pid = fork();
    if (pid < 0) {
        report_fail("proc_exit_dirty_file", "fork_a_failed");
        return;
    }
    if (pid == 0) {
        fd_t fd = open("/mnt/rt_dirty.txt", O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (fd < 0) exit(91);
        if (write(fd, "DIRTY_EXIT_OK\n", 14) != 14) exit(92);
        // Intentionally leave fd open so task_exit closes it.
        exit(7);
    }
    int32 st = -999;
    pid_t wr = waitpid(pid, &st);
    int r = read_all_file("/mnt/rt_dirty.txt", buf, sizeof(buf));
    (void)unlink("/mnt/rt_dirty.txt");
    if (wr != pid || st != 7 || r != 14 || strcmp(buf, "DIRTY_EXIT_OK\n") != 0) {
        sprintf(msg, "partA_wr=%d_st=%d_r=%d", wr, st, r);
        report_fail("proc_exit_dirty_file", msg);
        return;
    }

    // Part B: unlink while fd stays open, forcing task_exit -> sys_close ->
    // minix_close -> minix_truncate -> bwrite -> ide_pio_write -> task_block!
    const int bcodes[3] = {7, 19, 42};
    for (int i = 0; i < 3; i++) {
        pid_t cpid = fork();
        if (cpid < 0) {
            report_fail("proc_exit_dirty_file", "fork_b_failed");
            return;
        }
        if (cpid == 0) {
            fd_t fd = open("/mnt/rt_unlk.txt", O_CREAT | O_WRONLY | O_TRUNC, 0644);
            if (fd < 0) exit(93);
            if (write(fd, "UNLINK_BLOCK\n", 13) != 13) exit(94);
            if (unlink("/mnt/rt_unlk.txt") != 0) exit(95);
            exit(bcodes[i]);
        }
        st = -999;
        wr = waitpid(cpid, &st);
        if (wr != cpid || st != bcodes[i]) {
            sprintf(msg, "partB_code=%d_wr=%d_st=%d", bcodes[i], wr, st);
            report_fail("proc_exit_dirty_file", msg);
            return;
        }
        fd_t chk = open("/mnt/rt_unlk.txt", O_RDONLY, 0);
        if (chk >= 0) {
            close(chk);
            report_fail("proc_exit_dirty_file", "unlinked_file_still_exists");
            return;
        }
    }

    report_pass("proc_exit_dirty_file", "open_dirty_7_and_unlink_block_7_19_42_ok");
}

static void test_proc_exit_concurrent(void) {
    char msg[128];
    const int n = 6;
    const int codes[6] = {1, 7, 19, 42, 77, 123};
    const int reap_order[6] = {5, 2, 0, 4, 1, 3};
    pid_t pids[6];

    for (int i = 0; i < n; i++) {
        char path[32];
        sprintf(path, "/mnt/rt_c%d.txt", i);
        (void)unlink(path);
    }

    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            report_fail("proc_exit_concurrent", "fork_failed");
            return;
        }
        if (pid == 0) {
            char path[32];
            char upath[32];
            char payload[16];
            sprintf(path, "/mnt/rt_c%d.txt", i);
            int plen = sprintf(payload, "C%d_OK\n", i);
            fd_t fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
            if (fd < 0) exit(91);
            if (write(fd, payload, plen) != plen) exit(92);

            // Half the children also hold an unlinked open file so exit cleanup
            // blocks on IDE bwrite concurrently with siblings exiting.
            if ((i & 1) == 0) {
                sprintf(upath, "/mnt/rt_u%d.txt", i);
                fd_t ufd = open(upath, O_CREAT | O_WRONLY | O_TRUNC, 0644);
                if (ufd < 0) exit(93);
                (void)write(ufd, "TMP\n", 4);
                (void)unlink(upath);
            }

            sleep((u32)((n - i) * 20));
            exit(codes[i]);
        }
        pids[i] = pid;
    }

    for (int k = 0; k < n; k++) {
        int idx = reap_order[k];
        int32 st = -999;
        pid_t wr = waitpid(pids[idx], &st);
        if (wr != pids[idx] || st != codes[idx]) {
            sprintf(msg, "idx=%d_expect=%d_wr=%d_st=%d", idx, codes[idx], wr, st);
            report_fail("proc_exit_concurrent", msg);
            return;
        }
    }

    for (int i = 0; i < n; i++) {
        char path[32];
        char expect[16];
        char buf[32];
        sprintf(path, "/mnt/rt_c%d.txt", i);
        sprintf(expect, "C%d_OK\n", i);
        int r = read_all_file(path, buf, sizeof(buf));
        (void)unlink(path);
        if (r <= 0 || strcmp(buf, expect) != 0) {
            sprintf(msg, "file_c%d_mismatch_r=%d", i, r);
            report_fail("proc_exit_concurrent", msg);
            return;
        }
    }

    report_pass("proc_exit_concurrent", "6_concurrent_children_pid_status_files_ok");
}

static void test_proc_resource_recycle(char **envp) {
    char msg[128];
    const int rounds = 20;
    const char *code_strs[4] = {"1", "7", "19", "42"};
    const int code_vals[4] = {1, 7, 19, 42};

    for (int i = 0; i < rounds; i++) {
        int idx = i & 3;

        // 1. fork + execve + exit + waitpid
        pid_t pid = fork();
        if (pid < 0) {
            sprintf(msg, "exec_fork_failed_i=%d", i);
            report_fail("proc_resource_recycle", msg);
            return;
        }
        if (pid == 0) {
            char *argv[] = {"regtest", "_exit", (char *)code_strs[idx], NULL};
            execve("/bin/regtest", argv, envp);
            exit(99);
        }
        int32 st = -999;
        pid_t wr = waitpid(pid, &st);
        if (wr != pid || st != code_vals[idx]) {
            sprintf(msg, "exec_i=%d_wr=%d_st=%d_exp=%d", i, wr, st, code_vals[idx]);
            report_fail("proc_resource_recycle", msg);
            return;
        }

        // 2. fork + open/write/unlink-while-open + exit + waitpid
        pid = fork();
        if (pid < 0) {
            sprintf(msg, "file_fork_failed_i=%d", i);
            report_fail("proc_resource_recycle", msg);
            return;
        }
        if (pid == 0) {
            fd_t fd = open("/mnt/rt_rec.txt", O_CREAT | O_WRONLY | O_TRUNC, 0644);
            if (fd < 0) exit(91);
            (void)write(fd, "REC\n", 4);
            (void)unlink("/mnt/rt_rec.txt");
            exit(code_vals[idx]);
        }
        st = -999;
        wr = waitpid(pid, &st);
        if (wr != pid || st != code_vals[idx]) {
            sprintf(msg, "file_i=%d_wr=%d_st=%d_exp=%d", i, wr, st, code_vals[idx]);
            report_fail("proc_resource_recycle", msg);
            return;
        }
    }

    report_pass("proc_resource_recycle", "40_fork_exec_file_exit_cycles_ok");
}

static void test_proc_waitpid_order(void) {
    char msg[128];

    pid_t pid_a = fork();
    if (pid_a < 0) {
        report_fail("proc_waitpid_order", "fork_a_failed");
        return;
    }
    if (pid_a == 0) {
        sleep(150);
        exit(11);
    }

    pid_t pid_b = fork();
    if (pid_b < 0) {
        int32 dummy = 0;
        (void)waitpid(pid_a, &dummy);
        report_fail("proc_waitpid_order", "fork_b_failed");
        return;
    }
    if (pid_b == 0) {
        exit(22);
    }

    int32 st_b = -1, st_a = -1;
    pid_t wr_b = waitpid(pid_b, &st_b);
    pid_t wr_a = waitpid(pid_a, &st_a);

    if (wr_b != pid_b || st_b != 22 || wr_a != pid_a || st_a != 11) {
        sprintf(msg, "b=(%d,%d)_a=(%d,%d)", wr_b, st_b, wr_a, st_a);
        report_fail("proc_waitpid_order", msg);
        return;
    }

    report_pass("proc_waitpid_order", "selective_waitpid_order_ok");
}

static void test_proc_waitpid_nochild(void) {
    char msg[128];
    int32 st = 0;
    pid_t wr = waitpid(-1, &st);
    if (wr >= 0) {
        sprintf(msg, "unexpected_wr=%d", wr);
        report_fail("proc_waitpid_nochild", msg);
        return;
    }
    report_pass("proc_waitpid_nochild", "no_child_returns_negative");
}


static volatile int wait_sig_caught = 0;

static void wait_sig_handler(int sig) {
    (void)sig;
    wait_sig_caught = 1;
}

static void test_proc_exec_fail_recovery(char **envp) {
    char msg[128];
    const char *bad1 = "/mnt/rt_bad1";
    const char *bad2 = "/mnt/rt_bad2";
    volatile u32 guard_a = 0x5A5A1234u;
    char stack_buf[24];
    strcpy(stack_buf, "STACK_INTACT");
    pid_t my_pid = getpid();

    // 1. ENOENT
    char *av_missing[] = {"no_such", NULL};
    int r_noent = execve("/bin/no_such_binary_p3", av_missing, envp);

    // 2. EPERM on directory
    char *av_dir[] = {"mnt", NULL};
    int r_dir = execve("/mnt", av_dir, envp);

    // 3. ENOEXEC on garbage file
    (void)unlink((char *)bad1);
    fd_t fd = open((char *)bad1, O_CREAT | O_WRONLY | O_TRUNC, 0755);
    if (fd >= 0) {
        (void)write(fd, "NOT_AN_ELF_FILE\n", 16);
        close(fd);
    }
    char *av_b1[] = {"rt_bad1", NULL};
    int r_bad1 = execve((char *)bad1, av_b1, envp);
    (void)unlink((char *)bad1);

    // 4. ENOEXEC on malformed ELF with out-of-range PT_LOAD vaddr (0x1000)
    (void)unlink((char *)bad2);
    u8 fake_elf[128];
    memset(fake_elf, 0, sizeof(fake_elf));
    fake_elf[0] = 0x7f; fake_elf[1] = 'E'; fake_elf[2] = 'L'; fake_elf[3] = 'F';
    fake_elf[4] = 1; fake_elf[5] = 1; fake_elf[6] = 1; // 32-bit LE v1
    *(u16 *)(fake_elf + 16) = 2;      // ET_EXEC
    *(u16 *)(fake_elf + 18) = 3;      // EM_386
    *(u32 *)(fake_elf + 20) = 1;      // EV_CURRENT
    *(u32 *)(fake_elf + 24) = 0x1001000; // e_entry
    *(u32 *)(fake_elf + 28) = 52;     // e_phoff
    *(u16 *)(fake_elf + 42) = 32;     // e_phentsize
    *(u16 *)(fake_elf + 44) = 1;      // e_phnum
    // PT_LOAD with illegal vaddr 0x1000 (< USER_EXEC_ADDR)
    *(u32 *)(fake_elf + 52 + 0) = 1;       // PT_LOAD
    *(u32 *)(fake_elf + 52 + 4) = 0;       // p_offset
    *(u32 *)(fake_elf + 52 + 8) = 0x1000;  // p_vaddr (illegal)
    *(u32 *)(fake_elf + 52 + 16) = 64;     // p_filesz
    *(u32 *)(fake_elf + 52 + 20) = 0x1000; // p_memsz
    *(u32 *)(fake_elf + 52 + 28) = 0x1000; // p_align
    fd = open((char *)bad2, O_CREAT | O_WRONLY | O_TRUNC, 0755);
    if (fd >= 0) {
        (void)write(fd, (char *)fake_elf, sizeof(fake_elf));
        close(fd);
    }
    char *av_b2[] = {"rt_bad2", NULL};
    int r_bad2 = execve((char *)bad2, av_b2, envp);
    (void)unlink((char *)bad2);

    // 5. E2BIG on > 64 arguments
    char *big_av[67];
    for (int i = 0; i < 66; i++) big_av[i] = "a";
    big_av[66] = NULL;
    int r_big = execve("/bin/echo", big_av, envp);

    bool stack_ok = (guard_a == 0x5A5A1234u && strcmp(stack_buf, "STACK_INTACT") == 0 && getpid() == my_pid);

    // 6. Successful execve resets caught handler (SIGUSR1 -> SIG_DFL) and preserves SIG_IGN (SIGUSR2)
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGUSR1, (int)wait_sig_handler);
        signal(SIGUSR2, (int)SIG_IGN);
        char *sig_av[] = {"regtest", "_exec_sigcheck", NULL};
        execve("/bin/regtest", sig_av, envp);
        exit(99);
    }
    int32 sig_st = -1;
    pid_t wr = (pid > 0) ? waitpid(pid, &sig_st) : -1;
    bool sig_ok = (pid > 0 && wr == pid && sig_st == (int32)SIGMASK(SIGUSR1));

    if (r_noent != -ENOENT || r_dir != -EPERM || r_bad1 != -ENOEXEC ||
        r_bad2 != -ENOEXEC || r_big != -E2BIG || !stack_ok || !sig_ok) {
        sprintf(msg, "e=%d,%d,%d,%d,%d_stk=%d_sig=%d(%d)",
                r_noent, r_dir, r_bad1, r_bad2, r_big, stack_ok ? 1 : 0, sig_ok ? 1 : 0, (int)sig_st);
        report_fail("proc_exec_fail_recovery", msg);
        return;
    }
    report_pass("proc_exec_fail_recovery", "enoent_eperm_enoexec_e2big_stack_sig_ok");
}

static void test_proc_orphan_reparent(void) {
    char msg[128];
    pid_t mid = fork();
    if (mid < 0) {
        report_fail("proc_orphan_reparent", "fork_mid_failed");
        return;
    }
    if (mid == 0) {
        // G1 exits immediately -> becomes zombie before mid exits (adopted zombie)
        pid_t g1 = fork();
        if (g1 == 0) exit(1);
        // G2 sleeps 80ms -> exits after mid exits (adopted live orphan)
        pid_t g2 = fork();
        if (g2 == 0) {
            sleep(80);
            exit(2);
        }
        sleep(20);
        exit(33); // exit WITHOUT waiting for G1 or G2
    }

    int32 st = -1;
    pid_t wr = waitpid(mid, &st);
    // Give G2 time to exit and PID 1 (/bin/init) time to reap both orphans
    sleep(160);
    int32 dummy = 0;
    pid_t extra = waitpid(-1, &dummy);

    if (wr != mid || st != 33 || extra != -ECHILD) {
        sprintf(msg, "wr=%d_mid=%d_st=%d_extra=%d", wr, mid, (int)st, extra);
        report_fail("proc_orphan_reparent", msg);
        return;
    }
    report_pass("proc_orphan_reparent", "zombie_and_live_orphan_reparented_to_init");
}

static void test_proc_waitpid_edge_and_signal(void) {
    char msg[128];
    int32 st = 0;

    pid_t r_inv1 = waitpid(9999, &st);
    pid_t r_inv2 = waitpid(0, &st);
    pid_t r_inv3 = waitpid(-5, &st);
    pid_t r_fault = waitpid(-1, (int32 *)0x1234);

    wait_sig_caught = 0;
    signal(SIGUSR1, (int)wait_sig_handler);
    pid_t helper = fork();
    if (helper < 0) {
        signal(SIGUSR1, (int)SIG_DFL);
        report_fail("proc_waitpid_edge_and_signal", "fork_failed");
        return;
    }
    if (helper == 0) {
        sleep(40);
        kill(getppid(), SIGUSR1);
        sleep(60);
        exit(44);
    }

    int32 hst = -1;
    pid_t r_eintr = waitpid(helper, &hst);
    int caught = wait_sig_caught;
    pid_t r_reap = waitpid(helper, &hst);
    signal(SIGUSR1, (int)SIG_DFL);

    if (r_inv1 != -ECHILD || r_inv2 != -ECHILD || r_inv3 != -ECHILD ||
        r_fault != -EFAULT || r_eintr != -EINTR || !caught ||
        r_reap != helper || hst != 44) {
        sprintf(msg, "inv=%d,%d,%d_flt=%d_intr=%d_c=%d_reap=%d_st=%d",
                r_inv1, r_inv2, r_inv3, r_fault, r_eintr, caught, r_reap, (int)hst);
        report_fail("proc_waitpid_edge_and_signal", msg);
        return;
    }
    report_pass("proc_waitpid_edge_and_signal", "echild_efault_eintr_and_reap_ok");
}

static void test_proc_fork_slot_exhaust(void) {
    char msg[128];
    fd_t p[2];
    if (pipe(p) != 0) {
        report_fail("proc_fork_slot_exhaust", "pipe_failed");
        return;
    }

    pid_t kids[64];
    int n = 0;
    pid_t fail_rc = 0;
    while (n < 64) {
        pid_t pid = fork();
        if (pid < 0) {
            fail_rc = pid;
            break;
        }
        if (pid == 0) {
            close(p[1]);
            char b = 0;
            (void)read(p[0], &b, 1);
            close(p[0]);
            exit(0);
        }
        kids[n++] = pid;
    }

    // Wake all blocked children via pipe EOF and reap every one
    close(p[1]);
    int reaped = 0;
    for (int i = 0; i < n; i++) {
        int32 st = -1;
        if (waitpid(kids[i], &st) == kids[i] && st == 0)
            reaped++;
    }
    close(p[0]);

    // Confirm task slots are immediately reusable after reaping
    pid_t probe = fork();
    int32 pst = -1;
    bool reuse_ok = false;
    if (probe == 0) exit(7);
    if (probe > 0 && waitpid(probe, &pst) == probe && pst == 7)
        reuse_ok = true;

    if (fail_rc != -EAGAIN || n <= 0 || reaped != n || !reuse_ok) {
        sprintf(msg, "rc=%d_n=%d_reaped=%d_reuse=%d", fail_rc, n, reaped, reuse_ok ? 1 : 0);
        report_fail("proc_fork_slot_exhaust", msg);
        return;
    }
    sprintf(msg, "exhausted_%d_slots_eagain_reused_ok", n);
    report_pass("proc_fork_slot_exhaust", msg);
}

static void test_proc_sleep_wakeup(void) {
    char msg[128];

    time_t t0 = time();
    sleep(1500);
    time_t t1 = time();
    long dt = (long)(t1 - t0);

    if (dt < 1 || dt > 10) {
        sprintf(msg, "sleep_dt=%d", (int)dt);
        report_fail("proc_sleep_wakeup", msg);
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        report_fail("proc_sleep_wakeup", "fork_failed");
        return;
    }
    if (pid == 0) {
        sleep(400);
        exit(19);
    }

    int32 st = -1;
    pid_t wr = waitpid(pid, &st);
    if (wr != pid || st != 19) {
        sprintf(msg, "child_sleep_wr=%d_st=%d", wr, st);
        report_fail("proc_sleep_wakeup", msg);
        return;
    }

    sprintf(msg, "parent_dt=%ds_child_sleep_st=19", (int)dt);
    report_pass("proc_sleep_wakeup", msg);
}


static int read_serial_line(fd_t fd, char *out, int maxlen) {
    int pos = 0;
    while (pos < maxlen - 1) {
        char ch = 0;
        int n = read(fd, &ch, 1);
        if (n <= 0)
            return n;
        if (ch == '\n')
            break;
        if (ch != '\r')
            out[pos++] = ch;
    }
    out[pos] = '\0';
    return pos;
}

static int write_all_fd(fd_t fd, const char *buf, int len) {
    int sent = 0;
    while (sent < len) {
        int n = write(fd, (char *)(buf + sent), len - sent);
        if (n <= 0)
            return n;
        sent += n;
    }
    return sent;
}

static int run_serial_echo(const char *dev, int count) {
    fd_t fd = open((char *)dev, O_RDWR, 0);
    if (fd < 0) {
        printf("@@SER_ECHO_FAIL:%s:open=%d@@\n", dev, fd);
        return 1;
    }
    printf("@@SER_ECHO_READY:%s@@\n", dev);

    char line[128];
    char reply[160];
    for (int i = 0; i < count; i++) {
        int n = read_serial_line(fd, line, sizeof(line));
        if (n < 0) {
            close(fd);
            printf("@@SER_ECHO_FAIL:%s:read=%d@@\n", dev, n);
            return 1;
        }
        int rlen = sprintf(reply, "ECHO:%s\n", line);
        if (write_all_fd(fd, reply, rlen) != rlen) {
            close(fd);
            printf("@@SER_ECHO_FAIL:%s:write@@\n", dev);
            return 1;
        }
    }

    close(fd);
    printf("@@SER_ECHO_DONE:%s:%d@@\n", dev, count);
    return 0;
}

static int run_serial_block_rx(const char *dev) {
    fd_t fd = open((char *)dev, O_RDONLY, 0);
    if (fd < 0) {
        printf("@@SER_BLOCK_FAIL:%s:open=%d@@\n", dev, fd);
        return 1;
    }
    printf("@@SER_BLOCK_WAIT:%s@@\n", dev);

    char buf[128];
    int pos = 0;
    while (pos < (int)sizeof(buf) - 1) {
        int n = read(fd, buf + pos, (int)sizeof(buf) - 1 - pos);
        if (n <= 0) {
            close(fd);
            printf("@@SER_BLOCK_FAIL:%s:read=%d@@\n", dev, n);
            return 1;
        }
        int done = 0;
        for (int i = 0; i < n; i++) {
            if (buf[pos + i] == '\n') {
                buf[pos + i] = '\0';
                done = 1;
                break;
            }
        }
        if (done)
            break;
        pos += n;
    }
    buf[sizeof(buf) - 1] = '\0';
    close(fd);
    printf("@@SER_BLOCK_GOT:%s:%s@@\n", dev, buf);
    return 0;
}

static int run_serial_iso(void) {
    fd_t fd1 = open("/dev/com1", O_RDWR, 0);
    fd_t fd2 = open("/dev/com2", O_RDWR, 0);
    if (fd1 < 0 || fd2 < 0) {
        if (fd1 >= 0) close(fd1);
        if (fd2 >= 0) close(fd2);
        printf("@@SER_ISO_FAIL:open=%d,%d@@\n", fd1, fd2);
        return 1;
    }
    printf("@@SER_ISO_READY@@\n");

    char line2[128];
    char line1[128];
    int n2 = read_serial_line(fd2, line2, sizeof(line2));
    int n1 = read_serial_line(fd1, line1, sizeof(line1));
    if (n2 < 0 || n1 < 0) {
        close(fd1);
        close(fd2);
        printf("@@SER_ISO_FAIL:read=%d,%d@@\n", n1, n2);
        return 1;
    }

    char out1[160];
    char out2[160];
    int l1 = sprintf(out1, "FROM_COM1:%s\n", line1);
    int l2 = sprintf(out2, "FROM_COM2:%s\n", line2);
    int w2 = write_all_fd(fd2, out2, l2);
    int w1 = write_all_fd(fd1, out1, l1);

    close(fd1);
    close(fd2);
    if (w1 != l1 || w2 != l2) {
        printf("@@SER_ISO_FAIL:write=%d,%d@@\n", w1, w2);
        return 1;
    }
    printf("@@SER_ISO_GOT:c1=%s:c2=%s@@\n", line1, line2);
    return 0;
}

static int run_serial_burst(const char *dev, int total_bytes) {
    fd_t fd = open((char *)dev, O_WRONLY, 0);
    if (fd < 0) {
        printf("@@SER_BURST_FAIL:%s:open=%d@@\n", dev, fd);
        return 1;
    }
    char chunk[65];
    int sent = 0;
    int seq = 0;
    while (sent < total_bytes) {
        int len = sprintf(chunk, "B%03d_0123456789abcdef0123456789abcdef0123456789abcdef01234\n", seq++);
        if (total_bytes - sent < len) {
            len = total_bytes - sent;
            chunk[len - 1] = '\n';
        }
        int w = write_all_fd(fd, chunk, len);
        if (w != len) {
            close(fd);
            printf("@@SER_BURST_FAIL:%s:write=%d@@\n", dev, w);
            return 1;
        }
        sent += w;
    }
    close(fd);
    printf("@@SER_BURST_DONE:%s:%d@@\n", dev, sent);
    return 0;
}

int main(int argc, char **argv, char **envp) {
    char **use_envp = envp ? envp : default_envp;

    if (argc < 2) {
        printf("usage: regtest <fs|proc|_exit|_stderr>\n");
        return 2;
    }

    if (strcmp(argv[1], "_exit") == 0) {
        return (argc >= 3) ? atoi(argv[2]) : 0;
    }

    if (strcmp(argv[1], "_exec_sigcheck") == 0) {
        // SIGUSR2 must still be SIG_IGN (survives); SIGUSR1 must be SIG_DFL (terminates)
        kill(getpid(), SIGUSR2);
        kill(getpid(), SIGUSR1);
        return 88; // should never reach here
    }

    if (strcmp(argv[1], "_stderr") == 0) {
        const char *text = (argc >= 3) ? argv[2] : "ERR_DEFAULT";
        write(STDERR_FILENO, (char *)text, (int)strlen(text));
        write(STDERR_FILENO, "\n", 1);
        return 0;
    }

    if (strcmp(argv[1], "fs") == 0) {
        test_fs_crud();
        test_fs_dir();
        test_fs_pipe_eof();
        test_fs_pipe_epipe();
        printf("@@SUITE_SUMMARY:fs:%d:%d@@\n", passed_cnt, failed_cnt);
        return failed_cnt ? 1 : 0;
    }

#ifdef XJOS_KERNEL_SELFTEST
    if (strcmp(argv[1], "iowait") == 0) {
        extern int run_io_wait_tests(void);
        return run_io_wait_tests();
    }
    if (strcmp(argv[1], "wait") == 0) {
        extern int run_wait_tests(void);
        return run_wait_tests();
    }
    if (strcmp(argv[1], "io") == 0) {
        extern int run_io_tests(void);
        return run_io_tests();
    }
    if (strcmp(argv[1], "io_persist_write") == 0) {
        extern int run_io_persist_write(void);
        return run_io_persist_write();
    }
    if (strcmp(argv[1], "io_persist_verify") == 0) {
        extern int run_io_persist_verify(void);
        return run_io_persist_verify();
    }
    if (strcmp(argv[1], "devhw") == 0) {
        extern int run_devhw_tests(void);
        return run_devhw_tests();
    }
    if (strcmp(argv[1], "sched") == 0) {
        extern int run_sched_tests(void);
        return run_sched_tests();
    }
#endif

    if (strcmp(argv[1], "proc") == 0) {
        test_proc_fork_exec_wait(use_envp);
        test_proc_exit_status(use_envp);
        test_proc_exit_dirty_file();
        test_proc_exit_concurrent();
        test_proc_waitpid_order();
        test_proc_waitpid_nochild();
        test_proc_sleep_wakeup();
        test_proc_resource_recycle(use_envp);
        test_proc_exec_fail_recovery(use_envp);
        test_proc_orphan_reparent();
        test_proc_waitpid_edge_and_signal();
        test_proc_fork_slot_exhaust();
        printf("@@SUITE_SUMMARY:proc:%d:%d@@\n", passed_cnt, failed_cnt);
        return failed_cnt ? 1 : 0;
    }

    if (strcmp(argv[1], "exit_block") == 0) {
        if ((int)test_cmd(1) != 0) {
            report_fail("exit_cleanup_block_hook", "arm_failed");
        } else {
            pid_t pid = fork();
            if (pid < 0) {
                report_fail("exit_cleanup_block_hook", "fork_failed");
            } else if (pid == 0) {
                fd_t fd = open("/mnt/rt_eblk.txt", O_CREAT | O_WRONLY | O_TRUNC, 0644);
                if (fd >= 0) {
                    (void)write(fd, "EBLK\n", 5);
                    (void)unlink("/mnt/rt_eblk.txt");
                }
                exit(7);
            } else {
                int32 st = -999;
                pid_t wr = waitpid(pid, &st);
                if (wr == pid && st == 7) {
                    char msg[64];
                    sprintf(msg, "pid=%d_st=7_survived_pre_and_post_pde_block", wr);
                    report_pass("exit_cleanup_block_hook", msg);
                } else {
                    char msg[64];
                    sprintf(msg, "wr=%d_pid=%d_st=%d", wr, pid, st);
                    report_fail("exit_cleanup_block_hook", msg);
                }
            }
        }
        printf("@@SUITE_SUMMARY:exit_block:%d:%d@@\n", passed_cnt, failed_cnt);
        return failed_cnt ? 1 : 0;
    }

    if (strcmp(argv[1], "kres") == 0) {
        int rc = (int)test_cmd(2);
        printf("@@KRES_DONE:%d@@\n", rc);
        return rc == 0 ? 0 : 1;
    }

    if (strcmp(argv[1], "irq") == 0) {
        int rc = (int)test();
        if (rc == 0) {
            report_pass("kernel_irq_selftest", "rc=0");
        } else {
            char msg[64];
            sprintf(msg, "rc=%d", rc);
            report_fail("kernel_irq_selftest", msg);
        }
        printf("@@SUITE_SUMMARY:irq:%d:%d@@\n", passed_cnt, failed_cnt);
        return failed_cnt ? 1 : 0;
    }

    if (strcmp(argv[1], "serial_echo") == 0 && argc >= 4) {
        return run_serial_echo(argv[2], atoi(argv[3]));
    }

    if (strcmp(argv[1], "serial_block_rx") == 0 && argc >= 3) {
        return run_serial_block_rx(argv[2]);
    }

    if (strcmp(argv[1], "serial_iso") == 0) {
        return run_serial_iso();
    }

    if (strcmp(argv[1], "serial_burst") == 0 && argc >= 4) {
        return run_serial_burst(argv[2], atoi(argv[3]));
    }

    printf("regtest: unknown suite %s\n", argv[1]);
    return 2;
}
