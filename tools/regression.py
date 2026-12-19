#!/usr/bin/env python3
"""Run the full XJOS automated regression suite (`make regression`)."""
import argparse
import os
import subprocess
import sys
import time


def main():
    ap = argparse.ArgumentParser(description="Run all XJOS regression test suites.")
    ap.add_argument(
        "--build",
        default=os.environ.get("BUILD_DIR", "build"),
        help="directory holding master.img/slave.img (default: build)",
    )
    ap.add_argument(
        "--irq-build",
        default=os.environ.get("IRQTEST_BUILD_DIR", "build-irqtest"),
        help="directory holding KERNEL_SELFTEST=1 images for irqcheck and waitcheck (default: build-irqtest)",
    )
    ap.add_argument(
        "--log-dir",
        default="",
        help="directory where failure diagnostics are preserved",
    )
    ap.add_argument(
        "--verbose",
        action="store_true",
        help="pass --verbose to child suites",
    )
    args = ap.parse_args()

    suites = (
        ("check", "smoke.py", args.build),
        ("fscheck", "fscheck.py", args.build),
        ("proccheck", "proccheck.py", args.build),
        ("irqcheck", "irqcheck.py", args.irq_build),
        ("waitcheck", "waitcheck.py", args.irq_build),
        ("iocheck", "iocheck.py", args.irq_build),
        ("schedcheck", "schedcheck.py", args.irq_build),
    )

    tools_dir = os.path.dirname(os.path.abspath(__file__))
    results = []
    total_start = time.monotonic()
    overall_ok = True

    for name, script, bdir in suites:
        print("=== Running regression suite: %s ===" % name, flush=True)
        cmd = [sys.executable, os.path.join(tools_dir, script), "--build", bdir]
        if args.log_dir:
            cmd += ["--log-dir", args.log_dir]
        if args.verbose:
            cmd.append("--verbose")
        t0 = time.monotonic()
        res = subprocess.run(cmd)
        dt = time.monotonic() - t0
        ok = res.returncode == 0
        results.append((name, ok, dt))
        if not ok:
            overall_ok = False

    total_dt = time.monotonic() - total_start
    print("\n=== Regression Summary (total %.1fs) ===" % total_dt)
    for name, ok, dt in results:
        print("  %-12s : %s (%.1fs)" % (name, "PASS" if ok else "FAIL", dt))

    if overall_ok:
        print("PASS [regression]: all %d suites passed" % len(results))
        return 0
    failed_names = [n for n, ok, _ in results if not ok]
    print("FAIL [regression]: failed suites: %s" % ", ".join(failed_names))
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
