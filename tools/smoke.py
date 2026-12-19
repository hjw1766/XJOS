#!/usr/bin/env python3
"""Boot XJOS in headless QEMU and verify the user shell is live and functional.

Preserves the original `make check` CLI while running against isolated disk
images over a per-session QMP UNIX socket, checking COM1 + VGA + live shell
readiness + actual userland command output.
"""
import argparse
import os
import shutil
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_harness import (  # noqa: E402
    AssertionMismatchError,
    DEFAULT_SERIAL_MARKER,
    ImageWorkspace,
    QemuSession,
    TestHarnessError,
    print_failure_summary,
)


def main():
    ap = argparse.ArgumentParser(
        description="Boot XJOS in QEMU and verify it reaches a working user shell."
    )
    ap.add_argument(
        "--build",
        default=os.environ.get("BUILD_DIR", "build"),
        help="directory holding master.img/slave.img (default: build)",
    )
    ap.add_argument(
        "--timeout",
        type=float,
        default=60.0,
        help="seconds to wait for boot and shell readiness (default: 60)",
    )
    ap.add_argument(
        "--serial-marker",
        default=DEFAULT_SERIAL_MARKER,
        help="serial log line proving ring-3 hand-off (default: %r)"
        % DEFAULT_SERIAL_MARKER,
    )
    ap.add_argument(
        "--keep-serial",
        default="",
        help="copy the serial log to this path after the run",
    )
    ap.add_argument(
        "--no-probe",
        action="store_true",
        help="skip the post-boot userland command probe",
    )
    ap.add_argument(
        "--probe",
        default="ls /",
        help="command executed at the shell to verify userland (default: 'ls /')",
    )
    ap.add_argument(
        "--expect",
        default="",
        help="substring expected in probe output (default: 'hello.txt' when probe starts with 'ls')",
    )
    ap.add_argument(
        "--log-dir",
        default="",
        help="directory where failure diagnostics are preserved",
    )
    ap.add_argument(
        "--verbose",
        action="store_true",
        default=bool(os.environ.get("SMOKE_VERBOSE", "")),
        help="print step-by-step progress",
    )
    args = ap.parse_args()

    if not os.path.isdir(args.build):
        print("FAIL [check]: build directory not found: %s" % args.build)
        return 1

    diag_root = args.log_dir or os.path.join(args.build, "test-logs")
    started = time.monotonic()

    try:
        with ImageWorkspace(args.build, prefix="xjos-check-") as ws:
            with QemuSession(ws, name="check", verbose=args.verbose) as sess:
                try:
                    boot_sec = sess.boot_and_wait_shell(
                        timeout=args.timeout,
                        serial_marker=args.serial_marker,
                        check_shell_ready=not args.no_probe,
                    )

                    probe_desc = ""
                    if not args.no_probe:
                        out = sess.run_command_capture(
                            args.probe,
                            step_name="userland_probe",
                            timeout=min(20.0, args.timeout),
                        )
                        expect = args.expect
                        if not expect and args.probe.strip().startswith("ls"):
                            expect = "hello.txt"
                        if expect:
                            if expect not in out:
                                raise AssertionMismatchError(
                                    "probe %r output missing %r; got: %r"
                                    % (args.probe, expect, out.strip())
                                )
                        elif not out.strip():
                            raise AssertionMismatchError(
                                "probe %r produced empty output" % args.probe
                            )
                        if args.probe.strip().startswith("ls") and "bin" not in out:
                            raise AssertionMismatchError(
                                "probe %r output missing 'bin'; got: %r"
                                % (args.probe, out.strip())
                            )
                        probe_desc = "; probe %r verified" % args.probe

                    sess.check_vga_clean(context="final check")

                    if args.keep_serial and os.path.exists(sess.serial_path):
                        shutil.copyfile(sess.serial_path, args.keep_serial)
                        print("serial log saved to %s" % args.keep_serial)

                    elapsed = time.monotonic() - started
                    print(
                        "PASS [check]: boot & shell ready in %.1fs (total %.1fs; marker: %r)%s"
                        % (boot_sec, elapsed, args.serial_marker, probe_desc)
                    )
                    return 0

                except TestHarnessError as exc:
                    if args.keep_serial and os.path.exists(sess.serial_path):
                        try:
                            shutil.copyfile(sess.serial_path, args.keep_serial)
                        except OSError:
                            pass
                    diag = sess.preserve_diagnostics(diag_root, "check", str(exc))
                    print_failure_summary("check", exc, sess, diag)
                    return 1
    except Exception as exc:
        print("FAIL [check]: %s: %s" % (type(exc).__name__, exc))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
