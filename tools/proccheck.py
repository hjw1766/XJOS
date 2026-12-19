#!/usr/bin/env python3
"""XJOS process lifecycle, exit status, waitpid, and sleep wakeup regression test
(`make proccheck`).

Runs `/bin/regtest proc` inside an isolated QEMU session and verifies every
case passes plus the interactive shell remains responsive afterwards.
"""
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_harness import (  # noqa: E402
    AssertionMismatchError,
    ImageWorkspace,
    QemuSession,
    TestHarnessError,
    print_failure_summary,
)

PROC_CASES = (
    "proc_fork_exec_wait",
    "proc_exit_status",
    "proc_exit_dirty_file",
    "proc_exit_concurrent",
    "proc_waitpid_order",
    "proc_waitpid_nochild",
    "proc_sleep_wakeup",
    "proc_resource_recycle",
    "proc_exec_fail_recovery",
    "proc_orphan_reparent",
    "proc_waitpid_edge_and_signal",
    "proc_fork_slot_exhaust",
)


def main():
    ap = argparse.ArgumentParser(
        description="Run XJOS process lifecycle, exit status, and sleep regression checks."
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
        help="timeout in seconds (default: 90)",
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
        print("FAIL [proccheck]: build directory not found: %s" % args.build)
        return 1

    diag_root = args.log_dir or os.path.join(args.build, "test-logs")
    started = time.monotonic()

    try:
        with ImageWorkspace(args.build, prefix="xjos-proccheck-") as ws:
            with QemuSession(ws, name="proccheck", verbose=args.verbose) as sess:
                try:
                    boot_s = sess.boot_and_wait_shell(timeout=args.timeout)
                    print("  [PASS] boot_shell_ready (%.1fs)" % boot_s, flush=True)

                    results = sess.run_regtest_suite(
                        "proc",
                        expected_cases=PROC_CASES,
                        timeout=min(60.0, args.timeout),
                    )
                    for case in PROC_CASES:
                        print("  [PASS] %s (%s)" % (case, results[case]), flush=True)

                    # Verify shell is still alive and responsive after proc tests.
                    post = sess.run_command_capture(
                        "echo PROC_SHELL_ALIVE", "post_proc_shell_alive"
                    )
                    if post.strip() != "PROC_SHELL_ALIVE":
                        raise AssertionMismatchError(
                            "post-proc shell check mismatch: got %r" % post.strip()
                        )
                    print("  [PASS] post_proc_shell_alive", flush=True)

                    sess.check_vga_clean(context="proccheck final check")

                    elapsed = time.monotonic() - started
                    print(
                        "PASS [proccheck]: %d/%d process cases + shell liveness verified in %.1fs"
                        % (len(PROC_CASES), len(PROC_CASES), elapsed)
                    )
                    return 0

                except TestHarnessError as exc:
                    diag = sess.preserve_diagnostics(diag_root, "proccheck", str(exc))
                    print_failure_summary("proccheck", exc, sess, diag)
                    return 1
    except Exception as exc:
        print("FAIL [proccheck]: %s: %s" % (type(exc).__name__, exc))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
