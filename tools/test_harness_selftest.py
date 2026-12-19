#!/usr/bin/env python3
"""Negative self-test for the XJOS test harness itself.

Verifies that the test framework reliably FAILS (and preserves diagnostics)
under real failure conditions without modifying kernel behavior:
  1. Expected file content mismatch -> FAIL (AssertionMismatchError)
  2. Missing expected completion marker -> FAIL (StepTimeoutError)
  3. QEMU early exit -> FAIL (QemuEarlyExitError, fast detection)
  4. Test/boot timeout -> FAIL (non-zero exit + diagnostics saved)
  5. Empty serial log (blank image) -> FAIL (EmptySerialLogError / non-zero)
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_harness import (  # noqa: E402
    AssertionMismatchError,
    EmptySerialLogError,
    ImageWorkspace,
    QemuEarlyExitError,
    QemuSession,
    StepTimeoutError,
)


def case_content_mismatch(build_dir, diag_root):
    """Run smoke.py with a deliberately wrong --expect string on /hello.txt."""
    tools_dir = os.path.dirname(os.path.abspath(__file__))
    cmd = [
        sys.executable,
        os.path.join(tools_dir, "smoke.py"),
        "--build", build_dir,
        "--probe", "cat /hello.txt",
        "--expect", "DELIBERATE_WRONG_CONTENT_XYZ",
        "--log-dir", diag_root,
    ]
    t0 = time.monotonic()
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    dt = time.monotonic() - t0
    if res.returncode == 0:
        return False, "smoke.py returned 0 despite content mismatch"
    if "AssertionMismatchError" not in res.stdout:
        return False, "missing AssertionMismatchError in output: %s" % res.stdout.strip()
    return True, "rc=%d in %.1fs (AssertionMismatchError detected)" % (res.returncode, dt)


def case_missing_marker(build_dir, diag_root):
    """Boot guest cleanly, then wait for a marker that is never printed."""
    t0 = time.monotonic()
    with ImageWorkspace(build_dir, prefix="xjos-neg-marker-") as ws:
        with QemuSession(ws, name="neg-marker") as sess:
            sess.boot_and_wait_shell(timeout=30.0)
            off = len(sess.read_serial_bytes())
            sess.send_line("echo ACTUAL_OUTPUT > /dev/com1")
            try:
                sess.wait_for_serial_marker(
                    "@@EXPECTED_MARKER_NEVER_EMITTED@@",
                    offset=off,
                    timeout=3.0,
                    context="missing_marker_negtest",
                )
                return False, "wait_for_serial_marker unexpectedly succeeded"
            except StepTimeoutError as exc:
                diag = sess.preserve_diagnostics(diag_root, "neg-marker", str(exc))
                if not os.path.exists(os.path.join(diag, "serial.log")):
                    return False, "diagnostics serial.log was not saved"
                dt = time.monotonic() - t0
                return True, "StepTimeoutError in %.1fs, diag saved (%s)" % (
                    dt, os.path.basename(diag)
                )


def case_qemu_early_exit(build_dir, diag_root):
    """Launch QEMU with an invalid machine flag so QEMU exits immediately."""
    t0 = time.monotonic()
    with ImageWorkspace(build_dir, prefix="xjos-neg-early-") as ws:
        with QemuSession(
            ws,
            name="neg-early-exit",
            extra_qemu_args=["-machine", "nonexistent_machine_xyz"],
        ) as sess:
            try:
                sess.boot_and_wait_shell(timeout=30.0)
                return False, "boot unexpectedly succeeded with invalid machine"
            except QemuEarlyExitError as exc:
                dt = time.monotonic() - t0
                diag = sess.preserve_diagnostics(diag_root, "neg-early", str(exc))
                if dt > 5.0:
                    return False, "early exit took too long (%.1fs)" % dt
                if not os.path.exists(os.path.join(diag, "qemu_stderr.log")):
                    return False, "qemu_stderr.log not preserved"
                return True, "QemuEarlyExitError in %.2fs (<5s), stderr captured" % dt


def case_boot_timeout(build_dir, diag_root):
    """Run smoke.py with an impossibly short timeout (0.3s)."""
    tools_dir = os.path.dirname(os.path.abspath(__file__))
    cmd = [
        sys.executable,
        os.path.join(tools_dir, "smoke.py"),
        "--build", build_dir,
        "--timeout", "0.3",
        "--log-dir", diag_root,
    ]
    t0 = time.monotonic()
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    dt = time.monotonic() - t0
    if res.returncode == 0:
        return False, "smoke.py returned 0 on 0.3s timeout"
    if "Timeout" not in res.stdout and "EmptySerialLogError" not in res.stdout:
        return False, "unexpected failure output: %s" % res.stdout.strip()
    if "diagnostics saved to:" not in res.stdout:
        return False, "diagnostics path not reported on timeout"
    return True, "rc=%d in %.2fs (timeout + diagnostics verified)" % (res.returncode, dt)


def case_empty_serial_log(diag_root):
    """Boot a temporary blank zeroed disk image where nothing writes to COM1."""
    tmp_build = tempfile.mkdtemp(prefix="xjos-neg-blank-")
    try:
        for name, size in (("master.img", 1024 * 1024), ("slave.img", 1024 * 1024)):
            with open(os.path.join(tmp_build, name), "wb") as f:
                f.truncate(size)
        t0 = time.monotonic()
        with ImageWorkspace(tmp_build, prefix="xjos-neg-empty-") as ws:
            with QemuSession(ws, name="neg-empty-serial") as sess:
                try:
                    sess.boot_and_wait_shell(timeout=3.0)
                    return False, "blank disk unexpectedly booted"
                except EmptySerialLogError as exc:
                    dt = time.monotonic() - t0
                    diag = sess.preserve_diagnostics(diag_root, "neg-empty", str(exc))
                    return True, "EmptySerialLogError in %.1fs (%s)" % (
                        dt, os.path.basename(diag)
                    )
    finally:
        shutil.rmtree(tmp_build, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(
        description="Verify XJOS test harness properly detects failures."
    )
    ap.add_argument(
        "--build",
        default=os.environ.get("BUILD_DIR", "build"),
        help="directory holding master.img/slave.img (default: build)",
    )
    args = ap.parse_args()

    diag_root = tempfile.mkdtemp(prefix="xjos-selftest-diag-")
    cases = [
        ("content_mismatch", lambda: case_content_mismatch(args.build, diag_root)),
        ("missing_marker", lambda: case_missing_marker(args.build, diag_root)),
        ("qemu_early_exit", lambda: case_qemu_early_exit(args.build, diag_root)),
        ("boot_timeout", lambda: case_boot_timeout(args.build, diag_root)),
        ("empty_serial_log", lambda: case_empty_serial_log(diag_root)),
    ]

    all_ok = True
    try:
        for name, fn in cases:
            ok, detail = fn()
            status = "PASS" if ok else "FAIL"
            print("  [%s] neg_%s: %s" % (status, name, detail), flush=True)
            if not ok:
                all_ok = False
    finally:
        shutil.rmtree(diag_root, ignore_errors=True)

    if all_ok:
        print("PASS [selftest]: all %d failure-detection checks verified" % len(cases))
        return 0
    print("FAIL [selftest]: one or more failure-detection checks did not trigger")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
