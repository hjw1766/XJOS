#!/usr/bin/env python3
"""Wait queue and concurrent pipe checks in one isolated self-test guest."""
import argparse
import os
import re
import time

from qemu_harness import (
    AssertionMismatchError,
    ImageWorkspace,
    QemuSession,
    TestHarnessError,
    print_failure_summary,
)

CASES = (
    "wait_core",
    "wait_fifo_order",
    "pipe_short_io_dup",
    "pipe_fd_rollback",
    "pipe_four_readers",
    "pipe_four_writers",
    "pipe_broadcast_eof",
    "pipe_broadcast_epipe",
    "pipe_partial_write",
    "pipe_signal",
    "pipe_write_signal",
    "pipe_4x4",
    "pipe_recycle",
)

RESOURCES = re.compile(r"@@KRES:free_pages=(\d+):tasks=(\d+):files=(\d+):inodes=(\d+)@@")


def snapshot(session):
    offset = len(session.read_serial_bytes())
    session.send_line("/bin/regtest kres > /dev/com1")
    text = session.wait_for_serial_marker(
        "@@KRES_DONE:0@@", offset=offset, timeout=15.0, context="waitcheck resources"
    )
    match = RESOURCES.search(text)
    if not match:
        raise AssertionMismatchError("missing kernel resource snapshot")
    return tuple(map(int, match.groups()))


def run(session, args):
    session.boot_and_wait_shell(timeout=args.timeout)
    before = snapshot(session)
    print("  before (pages, tasks, files, inodes):", before, flush=True)
    warm = None
    for cycle in range(1, args.cycles + 1):
        cases = session.run_regtest_suite("wait", CASES, timeout=args.timeout)
        if cycle == 1:
            for case, detail in cases.items():
                print("  [PASS] %s (%s)" % (case, detail), flush=True)
        after = snapshot(session)
        print("  cycle %d: %d cases, resources %s" % (cycle, len(cases), after), flush=True)
        # The first guest execution can populate the kernel allocator cache.
        # Check all live object counts from cold boot and pages after warmup.
        if after[1:] != before[1:]:
            raise AssertionMismatchError("live object drift: %s -> %s" % (before, after))
        if warm is None:
            warm = after
        elif warm != after:
            raise AssertionMismatchError("post-warmup resource drift: %s -> %s" % (warm, after))

    out = session.run_command_capture("echo WAIT_ALIVE", "post_wait_shell")
    if out.strip() != "WAIT_ALIVE":
        raise AssertionMismatchError("post-wait shell mismatch: %r" % out)
    session.check_vga_clean(context="waitcheck final check")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", default=os.environ.get("IRQTEST_BUILD_DIR", "build-irqtest"))
    parser.add_argument("--cycles", type=int, default=3, help="cycles in the same VM, minimum 2")
    parser.add_argument("--timeout", type=float, default=45, help="seconds per boot or suite")
    parser.add_argument("--log-dir", default="", help="failure diagnostics directory")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()
    if args.cycles < 2 or args.timeout <= 0:
        parser.error("need at least two cycles and a positive timeout")

    started = time.monotonic()
    root = args.log_dir or os.path.join(args.build, "test-logs")
    with ImageWorkspace(args.build, prefix="xjos-waitcheck-") as ws:
        with QemuSession(ws, name="waitcheck", verbose=args.verbose) as session:
            try:
                run(session, args)
            except TestHarnessError as exc:
                diag = session.preserve_diagnostics(root, "waitcheck", str(exc))
                print_failure_summary("waitcheck", exc, session, diag)
                return 1
    print("PASS [waitcheck]: %d cases x %d cycles in %.1fs" %
          (len(CASES), args.cycles, time.monotonic() - started))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
