#!/usr/bin/env python3
"""Comprehensive XJOS filesystem, shell, redirection, pipe, applet, and
sync+reboot persistence regression test (`make fscheck`).

Runs against isolated copies of master.img / slave.img so development images
are never modified. Every step asserts concrete expected guest output.
"""
import argparse
import os
import secrets
import sys
import time
import re

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_harness import (  # noqa: E402
    AssertionMismatchError,
    ImageWorkspace,
    QemuSession,
    TestHarnessError,
    print_failure_summary,
)


def assert_equal(step, got, expected):
    if got != expected:
        raise AssertionMismatchError(
            "step %s: expected %r, got %r" % (step, expected, got)
        )


def assert_contains(step, got, needle):
    if needle not in got:
        raise AssertionMismatchError(
            "step %s: expected substring %r in %r" % (step, needle, got)
        )


def assert_not_contains(step, got, needle):
    if needle in got:
        raise AssertionMismatchError(
            "step %s: unexpected substring %r in %r" % (step, needle, got)
        )


def run_fscheck(build_dir, timeout, diag_root, verbose):
    started = time.monotonic()
    persist_token = "PERSIST_OK_%s" % secrets.token_hex(4)
    steps_passed = []

    def mark(name, detail=""):
        steps_passed.append(name)
        suffix = " (%s)" % detail if detail else ""
        print("  [PASS] %s%s" % (name, suffix), flush=True)

    with ImageWorkspace(build_dir, prefix="xjos-fscheck-") as ws:
        # ---- Boot 1: FS, shell redirection, pipes, applets, syscall FS, sync ----
        with QemuSession(ws, name="fscheck-boot1", verbose=verbose) as sess:
            try:
                boot1_s = sess.boot_and_wait_shell(timeout=timeout)
                mark("boot1_shell_ready", "%.1fs" % boot1_s)

                # 1. File create, write (>), append (>>), read (cat)
                sess.run_command_done(
                    "echo line1_alpha > /mnt/t_rw.txt", "fs_write_create"
                )
                sess.run_command_done(
                    "echo line2_beta >> /mnt/t_rw.txt", "fs_write_append"
                )
                sess.run_command_done(
                    "echo line3_gamma >> /mnt/t_rw.txt", "fs_write_append2"
                )
                out = sess.run_command_capture("cat /mnt/t_rw.txt", "fs_read_cat")
                assert_equal(
                    "fs_read_cat",
                    out.strip(),
                    "line1_alpha\nline2_beta\nline3_gamma",
                )
                mark("file_create_write_append_read")

                # 2. Shell input redirection (<) and stderr redirection (2>)
                out = sess.run_command_capture(
                    "cat < /mnt/t_rw.txt", "shell_redir_stdin"
                )
                assert_equal(
                    "shell_redir_stdin",
                    out.strip(),
                    "line1_alpha\nline2_beta\nline3_gamma",
                )
                sess.run_command_done(
                    "/bin/regtest _stderr ERR_REDIR_42 2> /mnt/t_err.txt",
                    "shell_redir_stderr",
                )
                err_out = sess.run_command_capture(
                    "cat /mnt/t_err.txt", "shell_redir_stderr_verify"
                )
                assert_equal("shell_redir_stderr_verify", err_out.strip(), "ERR_REDIR_42")
                mark("shell_redirection_in_out_err")

                # 3. Applets: touch, wc, head, cat, ls
                sess.run_command_done("touch /mnt/t_empty.txt", "applet_touch")
                wc_empty = sess.run_command_capture(
                    "wc /mnt/t_empty.txt", "applet_wc_empty"
                )
                assert_equal(
                    "applet_wc_empty", wc_empty.strip(), "0 0 0 /mnt/t_empty.txt"
                )

                wc_hello = sess.run_command_capture(
                    "wc /hello.txt", "applet_wc_hello"
                )
                assert_equal("applet_wc_hello", wc_hello.strip(), "1 2 14 /hello.txt")

                cat_hello = sess.run_command_capture(
                    "cat /hello.txt", "applet_cat_hello"
                )
                assert_equal("applet_cat_hello", cat_hello.strip(), "hello xjos!!!")

                head_out = sess.run_command_capture(
                    "head -n 2 /mnt/t_rw.txt", "applet_head"
                )
                assert_equal(
                    "applet_head", head_out.strip(), "line1_alpha\nline2_beta"
                )
                assert_not_contains("applet_head", head_out, "line3_gamma")

                ls_out = sess.run_command_capture("ls /mnt", "applet_ls_present")
                assert_contains("applet_ls_present", ls_out, "t_rw.txt")
                assert_contains("applet_ls_present", ls_out, "t_empty.txt")
                assert_contains("applet_ls_present", ls_out, "t_err.txt")
                mark("applets_touch_wc_head_cat_ls")

                ps = sess.run_command_capture("ps", "task_snapshot")
                if not re.search(r"(?m)^\s*\d+\s+\d+\s+-?\d+\s+running\s+/bin/ps\s*$", ps):
                    raise AssertionMismatchError("ps missing current task: %r" % ps)
                assert_contains("ps", ps, "/bin/sh")
                assert_contains("ps", ps, "idle")
                stats = sess.run_command_capture("kstat", "kernel_snapshot")
                match = re.search(r"ticks=(\d+) tick_ms=(\d+) free_pages=(\d+) tasks=(\d+) ready=(\d+) ready_weight=(\d+)", stats)
                if not match:
                    raise AssertionMismatchError("unexpected kstat format: %r" % stats)
                ticks, tick_ms, free, count, ready, weight = map(int, match.groups())
                if not (ticks and tick_ms and free and 0 <= ready < count and bool(ready) == bool(weight)):
                    raise AssertionMismatchError("inconsistent kstat: %r" % stats)
                mark("ps_and_kstat", stats.strip())

                # 4. File deletion (rm)
                sess.run_command_done("rm /mnt/t_rw.txt", "fs_rm_rw")
                sess.run_command_done("rm /mnt/t_empty.txt", "fs_rm_empty")
                sess.run_command_done("rm /mnt/t_err.txt", "fs_rm_err")
                cat_deleted = sess.run_command_capture(
                    "cat /mnt/t_rw.txt", "fs_rm_verify_cat"
                )
                assert_contains("fs_rm_verify_cat", cat_deleted, "not exists")
                ls_after_rm = sess.run_command_capture("ls /mnt", "fs_rm_verify_ls")
                assert_not_contains("fs_rm_verify_ls", ls_after_rm, "t_rw.txt")
                assert_not_contains("fs_rm_verify_ls", ls_after_rm, "t_empty.txt")
                assert_not_contains("fs_rm_verify_ls", ls_after_rm, "t_err.txt")
                mark("file_delete_rm")

                # 5. Directory creation & deletion (mkdir, rmdir)
                sess.run_command_done("mkdir /mnt/tdir", "fs_mkdir")
                ls_dir = sess.run_command_capture("ls /mnt", "fs_mkdir_verify")
                assert_contains("fs_mkdir_verify", ls_dir, "tdir")
                sess.run_command_done("rmdir /mnt/tdir", "fs_rmdir")
                ls_nodir = sess.run_command_capture("ls /mnt", "fs_rmdir_verify")
                assert_not_contains("fs_rmdir_verify", ls_nodir, "tdir")
                mark("dir_mkdir_rmdir")

                # 6. Shell pipes & EOF propagation
                pipe_cat = sess.run_command_capture(
                    "cat /hello.txt | cat", "shell_pipe_cat"
                )
                assert_equal("shell_pipe_cat", pipe_cat.strip(), "hello xjos!!!")
                pipe_wc = sess.run_command_capture(
                    "cat /hello.txt | wc", "shell_pipe_wc_eof"
                )
                assert_equal("shell_pipe_wc_eof", pipe_wc.strip(), "1 2 14")
                # The upstream cat must not keep its own read end open. Its
                # input exceeds pipe capacity and head exits without reading.
                early = sess.run_command_capture(
                    "cat /bin/regtest.out | head -n 0 | wc", "shell_pipe_early_close"
                )
                assert_equal("shell_pipe_early_close", early.strip(), "0 0 0")
                mark("shell_pipe_and_eof", "including early reader exit")

                # 7. Syscall-level FS & pipe regression suite (/bin/regtest fs)
                fs_cases = sess.run_regtest_suite(
                    "fs",
                    expected_cases=("fs_crud", "fs_dir", "fs_pipe_eof", "fs_pipe_epipe"),
                    timeout=min(45.0, timeout),
                )
                mark("regtest_fs_syscalls", "%d cases" % len(fs_cases))

                # 8. Write unique file and sync before reboot
                sess.run_command_done(
                    "echo %s > /mnt/persist.txt" % persist_token,
                    "persist_write",
                )
                sess.run_command_done(
                    "sync",
                    "persist_sync",
                    wait_serial="task /bin/sync",
                )
                sess.check_vga_clean(context="boot1 final check")
                mark("sync_before_reboot", persist_token)

            except TestHarnessError as exc:
                diag = sess.preserve_diagnostics(diag_root, "fscheck-boot1", str(exc))
                print_failure_summary("fscheck", exc, sess, diag)
                return 1

        # ---- Boot 2: Cold reboot on SAME isolated image to verify persistence ----
        with QemuSession(ws, name="fscheck-boot2", verbose=verbose) as sess2:
            try:
                boot2_s = sess2.boot_and_wait_shell(timeout=timeout)
                mark("boot2_reboot_shell_ready", "%.1fs" % boot2_s)

                persisted = sess2.run_command_capture(
                    "cat /mnt/persist.txt", "persist_verify_cat"
                )
                assert_equal("persist_verify_cat", persisted.strip(), persist_token)

                ls_persist = sess2.run_command_capture(
                    "ls /mnt", "persist_verify_ls"
                )
                assert_contains("persist_verify_ls", ls_persist, "persist.txt")
                assert_not_contains("persist_verify_ls", ls_persist, "t_rw.txt")
                assert_not_contains("persist_verify_ls", ls_persist, "tdir")

                sess2.check_vga_clean(context="boot2 final check")
                mark("persist_verified_after_reboot")

            except TestHarnessError as exc:
                diag = sess2.preserve_diagnostics(diag_root, "fscheck-boot2", str(exc))
                print_failure_summary("fscheck", exc, sess2, diag)
                return 1

    elapsed = time.monotonic() - started
    print(
        "PASS [fscheck]: %d/%d steps verified in %.1fs (isolated 2-boot image)"
        % (len(steps_passed), len(steps_passed), elapsed)
    )
    return 0


def main():
    ap = argparse.ArgumentParser(
        description="Run XJOS filesystem, shell, pipe, applet, and persistence regression checks."
    )
    ap.add_argument(
        "--build",
        default=os.environ.get("BUILD_DIR", "build"),
        help="directory holding master.img/slave.img (default: build)",
    )
    ap.add_argument(
        "--timeout",
        type=float,
        default=90.0,
        help="per-phase timeout in seconds (default: 90)",
    )
    ap.add_argument(
        "--log-dir",
        default="",
        help="directory where failure diagnostics are preserved",
    )
    ap.add_argument(
        "--verbose",
        action="store_true",
        help="print low-level step events",
    )
    args = ap.parse_args()

    if not os.path.isdir(args.build):
        print("FAIL [fscheck]: build directory not found: %s" % args.build)
        return 1

    diag_root = args.log_dir or os.path.join(args.build, "test-logs")
    try:
        return run_fscheck(args.build, args.timeout, diag_root, args.verbose)
    except Exception as exc:
        print("FAIL [fscheck]: %s: %s" % (type(exc).__name__, exc))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
