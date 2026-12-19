#ifdef XJOS_KERNEL_SELFTEST
#include <xjos/types.h>
#include <xjos/stdio.h>
#include <xjos/stdlib.h>
#include <xjos/string.h>
#include <xjos/syscall.h>
#include <xjos/fcntl.h>
#include <xjos/errno.h>
#include <xjos/wait_test.h>
#include <hardware/sb16.h>

static int io_pass = 0;
static int io_fail = 0;

static void report(const char *name, bool ok, const char *detail) {
    if (ok) {
        io_pass++;
        printf("@@CASE_PASS:%s:%s@@\n", name, detail);
    } else {
        io_fail++;
        printf("@@CASE_FAIL:%s:%s@@\n", name, detail);
    }
}

static u8 pattern_byte(u32 seed, u32 offset) {
    return (u8)(((offset * 37u) ^ (seed * 17u) ^ (offset >> 5)) + 0x23u);
}

static int write_all(fd_t fd, const char *buf, int len) {
    int off = 0;
    while (off < len) {
        int n = write(fd, (char *)(buf + off), len - off);
        if (n <= 0)
            return n;
        off += n;
    }
    return off;
}

static int read_all(fd_t fd, char *buf, int len) {
    int off = 0;
    while (off < len) {
        int n = read(fd, buf + off, len - off);
        if (n <= 0)
            return off;
        off += n;
    }
    return off;
}

static bool write_pattern_file(const char *path, u32 seed, int total_bytes) {
    fd_t fd = open((char *)path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0)
        return false;
    char blk[1024];
    int written = 0;
    while (written < total_bytes) {
        int chunk = total_bytes - written;
        if (chunk > (int)sizeof(blk))
            chunk = (int)sizeof(blk);
        for (int i = 0; i < chunk; i++)
            blk[i] = (char)pattern_byte(seed, (u32)(written + i));
        if (write_all(fd, blk, chunk) != chunk) {
            close(fd);
            return false;
        }
        written += chunk;
    }
    close(fd);
    return true;
}

static bool verify_pattern_file(const char *path, u32 seed, int total_bytes) {
    fd_t fd = open((char *)path, O_RDONLY, 0);
    if (fd < 0)
        return false;
    char blk[768]; // intentionally non-block-aligned read chunk
    int checked = 0;
    while (checked < total_bytes) {
        int want = total_bytes - checked;
        if (want > (int)sizeof(blk))
            want = (int)sizeof(blk);
        int got = read_all(fd, blk, want);
        if (got != want) {
            close(fd);
            return false;
        }
        for (int i = 0; i < got; i++) {
            if ((u8)blk[i] != pattern_byte(seed, (u32)(checked + i))) {
                close(fd);
                return false;
            }
        }
        checked += got;
    }
    // Confirm EOF
    char extra = 0;
    int tail = read(fd, &extra, 1);
    close(fd);
    return tail <= 0;
}

static bool wait_for_cmd(u32 cmd, int expect) {
    for (int i = 0; i < 150; i++) {
        if ((int)test_cmd(cmd) == expect)
            return true;
        sleep(10);
    }
    return false;
}

static void case_comp_core(void) {
    int rc = (int)test_cmd(TEST_COMP_CORE);
    char msg[48];
    sprintf(msg, "rc=%d", rc);
    report("comp_core", rc == 0, msg);
}

static void case_buf_core(void) {
    int rc = (int)test_cmd(TEST_BUF_CORE);
    char msg[48];
    sprintf(msg, "rc=%d", rc);
    report("buf_core", rc == 0, msg);
}

static void case_buf_exhaust_wait(void) {
    int pinned = (int)test_cmd(TEST_BUF_EXHAUST_BEGIN);
    if (pinned <= 0) {
        report("buf_exhaust_wait", false, "begin_failed");
        (void)test_cmd(TEST_BUF_EXHAUST_END);
        return;
    }

    pid_t c1 = fork();
    if (c1 == 0) {
        int rc = (int)test_cmd(TEST_BUF_EXHAUST_MISS);
        exit(rc == 0 ? 0 : 1);
    }
    pid_t c2 = fork();
    if (c2 == 0) {
        int rc = (int)test_cmd(TEST_BUF_EXHAUST_MISS);
        exit(rc == 0 ? 0 : 2);
    }

    bool ok = (c1 > 0 && c2 > 0);
    if (ok)
        ok = wait_for_cmd(TEST_BUF_WAITERS, 2);
    // While both children sleep on buffer_waiters, cache_lock must NOT be held!
    if (ok)
        ok = ((int)test_cmd(TEST_BUF_HIT_CHECK) == 0);
    // Release one pinned buffer -> wakes c1 -> c1 brelses -> wakes c2!
    if (ok)
        ok = ((int)test_cmd(TEST_BUF_RELEASE_ONE) == 0);

    int32 st1 = -1, st2 = -1;
    if (c1 > 0)
        ok = ok && (waitpid(c1, &st1) == c1) && (st1 == 0);
    if (c2 > 0)
        ok = ok && (waitpid(c2, &st2) == c2) && (st2 == 0);

    int end_rc = (int)test_cmd(TEST_BUF_EXHAUST_END);
    ok = ok && (end_rc == 0);

    char msg[64];
    sprintf(msg, "pinned=%d_st=%d,%d_end=%d", pinned, st1, st2, end_rc);
    report("buf_exhaust_wait", ok, msg);
}

static void case_disk_multisector(void) {
    const char *path = "/mnt/io_multi.bin";
    const int size = 32 * 1024; // 64 sectors / 32 blocks
    bool ok = write_pattern_file(path, 0x31u, size);
    if (ok)
        sync();
    if (ok)
        ok = verify_pattern_file(path, 0x31u, size);
    (void)unlink((char *)path);
    report("disk_multisector_verify", ok, ok ? "32KB_64sec_exact" : "mismatch");
}

static void case_disk_concurrent_files(void) {
    pid_t pids[4];
    bool ok = true;
    for (int i = 0; i < 4; i++) {
        pids[i] = fork();
        if (pids[i] < 0) {
            ok = false;
            break;
        }
        if (pids[i] == 0) {
            char path[32];
            sprintf(path, "/mnt/io_c%d.bin", i);
            u32 seed = 0x50u + (u32)i * 7u;
            bool cok = write_pattern_file(path, seed, 8192);
            if (cok)
                cok = verify_pattern_file(path, seed, 8192);
            (void)unlink(path);
            exit(cok ? 0 : (10 + i));
        }
    }
    for (int i = 0; i < 4; i++) {
        if (pids[i] > 0) {
            int32 st = -1;
            pid_t wr = waitpid(pids[i], &st);
            if (wr != pids[i] || st != 0)
                ok = false;
        }
    }
    report("disk_concurrent_files", ok, ok ? "4procs_x_8KB_ok" : "child_failed");
}

static void case_disk_concurrent_same(void) {
    const char *path = "/mnt/io_shared.bin";
    bool ok = write_pattern_file(path, 0x77u, 8192);
    pid_t pids[4];
    for (int i = 0; i < 4; i++) {
        pids[i] = -1;
        if (!ok)
            continue;
        pids[i] = fork();
        if (pids[i] < 0) {
            ok = false;
            continue;
        }
        if (pids[i] == 0) {
            bool cok = verify_pattern_file(path, 0x77u, 8192);
            if (cok)
                cok = ((int)test_cmd(TEST_BUF_SAME_BLOCK) == 0);
            if (cok)
                cok = verify_pattern_file(path, 0x77u, 8192);
            exit(cok ? 0 : (20 + i));
        }
    }
    for (int i = 0; i < 4; i++) {
        if (pids[i] > 0) {
            int32 st = -1;
            pid_t wr = waitpid(pids[i], &st);
            if (wr != pids[i] || st != 0)
                ok = false;
        }
    }
    (void)unlink((char *)path);
    report("disk_concurrent_same", ok, ok ? "4procs_shared_blocks_ok" : "shared_failed");
}

static void case_disk_cache_pressure(void) {
    const char *path = "/mnt/io_press.bin";
    const int size = 48 * 1024; // 48 blocks / 96 sectors
    bool ok = write_pattern_file(path, 0x9Au, size);
    if (ok)
        sync();
    if (ok)
        ok = verify_pattern_file(path, 0x9Au, size);
    (void)unlink((char *)path);
    if (ok)
        sync();
    report("disk_cache_pressure", ok, ok ? "48KB_sync_verify_ok" : "pressure_failed");
}

static bool write_block_at(fd_t fd, u32 blk_idx, u32 seed) {
    char blk[1024];
    for (int i = 0; i < 1024; i++)
        blk[i] = (char)pattern_byte(seed, blk_idx * 1024u + (u32)i);
    if (lseek(fd, (off_t)(blk_idx * 1024u), SEEK_SET) != (off_t)(blk_idx * 1024u))
        return false;
    return write_all(fd, blk, 1024) == 1024;
}

static bool verify_block_at(fd_t fd, u32 blk_idx, u32 seed, bool expect_zero) {
    char blk[1024];
    memset(blk, 0xCC, sizeof(blk));
    if (lseek(fd, (off_t)(blk_idx * 1024u), SEEK_SET) != (off_t)(blk_idx * 1024u))
        return false;
    if (read_all(fd, blk, 1024) != 1024)
        return false;
    for (int i = 0; i < 1024; i++) {
        u8 exp = expect_zero ? 0 : pattern_byte(seed, blk_idx * 1024u + (u32)i);
        if ((u8)blk[i] != exp)
            return false;
    }
    return true;
}

static bool run_concurrent_extend_file(const char *path, u32 seed_base) {
    // Seed recycled disk blocks with non-zero bytes first
    if (!write_pattern_file("/mnt/io_dirty.bin", seed_base ^ 0xA5u, 20 * 1024))
        return false;
    (void)unlink("/mnt/io_dirty.bin");

    fd_t init_fd = open((char *)path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (init_fd < 0)
        return false;
    close(init_fd);

    // 4 child processes concurrently extend the SAME file across direct + L1 indirect blocks
    pid_t pids[4];
    bool ok = true;
    for (int c = 0; c < 4; c++) {
        pids[c] = fork();
        if (pids[c] < 0) {
            ok = false;
            break;
        }
        if (pids[c] == 0) {
            fd_t fd = open((char *)path, O_RDWR, 0);
            if (fd < 0)
                exit(30 + c);
            u32 base = (u32)c * 4096u;
            char chunk[512];
            for (u32 off = 0; off < 4096u; off += 512u) {
                for (int i = 0; i < 512; i++)
                    chunk[i] = (char)pattern_byte(seed_base + (u32)c, base + off + (u32)i);
                if (lseek(fd, (off_t)(base + off), SEEK_SET) != (off_t)(base + off)) {
                    close(fd);
                    exit(40 + c);
                }
                if (write_all(fd, chunk, 512) != 512) {
                    close(fd);
                    exit(50 + c);
                }
            }
            close(fd);
            exit(0);
        }
    }
    for (int c = 0; c < 4; c++) {
        if (pids[c] > 0) {
            int32 st = -1;
            if (waitpid(pids[c], &st) != pids[c] || st != 0)
                ok = false;
        }
    }
    return ok;
}

static bool verify_concurrent_extend_file(const char *path, u32 seed_base) {
    fd_t fd = open((char *)path, O_RDONLY, 0);
    if (fd < 0)
        return false;
    char buf[512];
    for (int c = 0; c < 4; c++) {
        u32 base = (u32)c * 4096u;
        for (u32 off = 0; off < 4096u; off += 512u) {
            if (read_all(fd, buf, 512) != 512) {
                close(fd);
                return false;
            }
            for (int i = 0; i < 512; i++) {
                if ((u8)buf[i] != pattern_byte(seed_base + (u32)c, base + off + (u32)i)) {
                    close(fd);
                    return false;
                }
            }
        }
    }
    char extra = 0;
    int tail = read(fd, &extra, 1);
    close(fd);
    return tail <= 0;
}

static const u32 l2_test_blocks[5] = { 6, 7, 518, 519, 1031 };

static bool write_l1_l2_file(const char *path, u32 seed) {
    fd_t fd = open((char *)path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0)
        return false;
    bool ok = true;
    for (int i = 0; i < 5 && ok; i++)
        ok = write_block_at(fd, l2_test_blocks[i], seed + (u32)i);
    close(fd);
    return ok;
}

static bool verify_l1_l2_file(const char *path, u32 seed) {
    fd_t fd = open((char *)path, O_RDONLY, 0);
    if (fd < 0)
        return false;
    bool ok = true;
    for (int i = 0; i < 5 && ok; i++)
        ok = verify_block_at(fd, l2_test_blocks[i], seed + (u32)i, false);
    // Verify sparse holes read as all zeros
    if (ok) ok = verify_block_at(fd, 100, 0, true);
    if (ok) ok = verify_block_at(fd, 600, 0, true);
    close(fd);
    return ok;
}

static void case_disk_concurrent_extend(void) {
    const char *path = "/mnt/io_ext.bin";
    bool ok = run_concurrent_extend_file(path, 0xB0u);
    if (ok)
        ok = verify_concurrent_extend_file(path, 0xB0u);
    (void)unlink((char *)path);
    report("disk_concurrent_extend", ok, ok ? "4procs_extend_16KB_L1_exact" : "extend_failed");
}

static void case_disk_l1_l2_indirect(void) {
    const char *path = "/mnt/io_l2.bin";
    bool ok = write_l1_l2_file(path, 0xD0u);
    if (ok)
        ok = verify_l1_l2_file(path, 0xD0u);
    (void)unlink((char *)path);
    report("disk_l1_l2_indirect", ok, ok ? "L1_518_L2_519_1031_holes_ok" : "l1_l2_failed");
}

static void case_io_idle(void) {
    int rc = (int)test_cmd(TEST_IO_IDLE);
    char msg[48];
    sprintf(msg, "rc=%d", rc);
    report("io_queues_idle", rc == 0, msg);
}

int run_io_tests(void) {
    io_pass = 0;
    io_fail = 0;
    case_comp_core();
    case_buf_core();
    case_buf_exhaust_wait();
    case_disk_multisector();
    case_disk_concurrent_files();
    case_disk_concurrent_same();
    case_disk_concurrent_extend();
    case_disk_l1_l2_indirect();
    case_disk_cache_pressure();
    case_io_idle();
    printf("@@SUITE_SUMMARY:io:%d:%d@@\n", io_pass, io_fail);
    return io_fail ? 1 : 0;
}

int run_io_persist_write(void) {
    io_pass = 0;
    io_fail = 0;
    bool ok = write_pattern_file("/mnt/io_p.bin", 0xC5u, 8192);
    if (ok)
        ok = run_concurrent_extend_file("/mnt/io_pe.bin", 0xE0u);
    if (ok)
        ok = write_l1_l2_file("/mnt/io_p2.bin", 0xF0u);
    if (ok)
        sync();
    report("io_persist_write", ok, ok ? "seq8KB_ext16KB_L2_synced" : "write_failed");
    printf("@@SUITE_SUMMARY:io_persist_write:%d:%d@@\n", io_pass, io_fail);
    return io_fail ? 1 : 0;
}

int run_io_persist_verify(void) {
    io_pass = 0;
    io_fail = 0;
    bool ok = verify_pattern_file("/mnt/io_p.bin", 0xC5u, 8192);
    if (ok)
        ok = verify_concurrent_extend_file("/mnt/io_pe.bin", 0xE0u);
    if (ok)
        ok = verify_l1_l2_file("/mnt/io_p2.bin", 0xF0u);
    (void)unlink("/mnt/io_p.bin");
    (void)unlink("/mnt/io_pe.bin");
    (void)unlink("/mnt/io_p2.bin");
    if (ok)
        sync();
    report("io_persist_verify", ok, ok ? "seq8KB_ext16KB_L2_reboot_exact" : "reboot_mismatch");
    printf("@@SUITE_SUMMARY:io_persist_verify:%d:%d@@\n", io_pass, io_fail);
    return io_fail ? 1 : 0;
}

int run_devhw_tests(void) {
    io_pass = 0;
    io_fail = 0;

    // 1. Real QEMU Floppy (/dev/fda): seek + multi-sector DMA write & readback
    bool fd_ok = false;
    fd_t fda = open("/dev/fda", O_RDWR, 0);
    if (fda >= 0) {
        static char wbuf[2048];
        static char rbuf[2048];
        for (int i = 0; i < 2048; i++)
            wbuf[i] = (char)pattern_byte(0xFDu, (u32)i);
        memset(rbuf, 0, sizeof(rbuf));

        int s1 = lseek(fda, 36 * 512, SEEK_SET); // track 1, head 0, sector 1
        int w = (s1 == 36 * 512) ? write(fda, wbuf, sizeof(wbuf)) : -1;
        int s2 = lseek(fda, 36 * 512, SEEK_SET);
        int r = (s2 == 36 * 512) ? read(fda, rbuf, sizeof(rbuf)) : -1;
        close(fda);
        fd_ok = (w == (int)sizeof(wbuf) && r == (int)sizeof(rbuf) &&
                 memcmp(wbuf, rbuf, sizeof(wbuf)) == 0);
    }
    report("dev_floppy_rw", fd_ok, fd_ok ? "fda_track1_4sec_dma_ok" : "fda_failed");

    // 2. Real QEMU SB16 (/dev/sb16): MONO8 + STEREO16 DMA playback completion
    bool sb_ok = false;
    fd_t sb = open("/dev/sb16", O_WRONLY, 0);
    if (sb >= 0) {
        static char pcm[1024];
        memset(pcm, 0x80, sizeof(pcm));
        int r1 = ioctl(sb, SB16_CMD_ON, 0);
        int r2 = ioctl(sb, SB16_CMD_MONO8, 0);
        int r3 = ioctl(sb, SB16_CMD_VOLUME, 0x88);
        int w1 = write(sb, pcm, sizeof(pcm));
        int r4 = ioctl(sb, SB16_CMD_STEREO16, 0);
        int w2 = write(sb, pcm, sizeof(pcm));
        int r5 = ioctl(sb, SB16_CMD_OFF, 0);
        close(sb);
        sb_ok = (r1 == 0 && r2 == 0 && r3 == 0 && w1 == (int)sizeof(pcm) &&
                 r4 == 0 && w2 == (int)sizeof(pcm) && r5 == 0);
    }
    report("dev_sb16_playback", sb_ok, sb_ok ? "sb16_mono8_stereo16_ok" : "sb16_failed");

    // 3. All device/IDE/buffer queues idle after hardware exercise
    int idle_rc = (int)test_cmd(TEST_IO_IDLE);
    char msg[32];
    sprintf(msg, "rc=%d", idle_rc);
    report("dev_hw_idle", idle_rc == 0, msg);

    printf("@@SUITE_SUMMARY:devhw:%d:%d@@\n", io_pass, io_fail);
    return io_fail ? 1 : 0;
}
#endif
