#!/usr/bin/env python3
"""Scheduler & clock correctness verification in one isolated self-test guest."""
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
    "sched_kernel_core",
    "sched_cpu_slice",
    "sched_yield",
    "sched_periodic_sleep",
    "sched_mixed_block",
    "sched_nice_priority",
    "sched_fork_exit_recycle",
    "sched_lifecycle_resources",
    "vm_recycle",
)

RESOURCES = re.compile(r"@@KRES:free_pages=(\d+):tasks=(\d+):files=(\d+):inodes=(\d+)@@")
SCHEDSTAT = re.compile(
    r"@@SCHEDSTAT:pid=(\d+):nice=(-?\d+):weight=(\d+):run=(\d+):ready=(\d+):block=(\d+):turn=(\d+):"
    r"wcnt=(\d+):wsum=(\d+):wmax=(\d+):disp=(\d+):preempt=(\d+):yield=(\d+):blkcnt=(\d+):vrun_us=(\d+)@@"
)
KCORE = re.compile(r"@@SCHED_KCORE:d1=(\d+):d15=(\d+):d50=(\d+):idle_delta=(\d+):acct_err=(\d+)@@")


def snapshot(session):
    offset = len(session.read_serial_bytes())
    session.send_line("/bin/regtest kres > /dev/com1")
    text = session.wait_for_serial_marker(
        "@@KRES_DONE:0@@", offset=offset, timeout=15.0, context="schedcheck resources"
    )
    match = RESOURCES.search(text)
    if not match:
        raise AssertionMismatchError("missing kernel resource snapshot")
    return tuple(map(int, match.groups()))


def verify_stats(serial_chunk, cycle):
    kcore_matches = KCORE.findall(serial_chunk)
    if not kcore_matches:
        raise AssertionMismatchError("cycle %d: missing @@SCHED_KCORE@@ marker" % cycle)
    d1, d15, d50, idle_delta, acct_err = map(int, kcore_matches[-1])
    if d1 < 1 or d15 < 2 or d50 < 5 or idle_delta <= 0 or acct_err != 0:
        raise AssertionMismatchError(
            "cycle %d: bad kernel core metrics d1=%d d15=%d d50=%d idle=%d err=%d"
            % (cycle, d1, d15, d50, idle_delta, acct_err)
        )

    rows = []
    for m in SCHEDSTAT.finditer(serial_chunk):
        rec = {
            "pid": int(m.group(1)),
            "nice": int(m.group(2)),
            "weight": int(m.group(3)),
            "run": int(m.group(4)),
            "ready": int(m.group(5)),
            "block": int(m.group(6)),
            "turn": int(m.group(7)),
            "wcnt": int(m.group(8)),
            "wsum": int(m.group(9)),
            "wmax": int(m.group(10)),
            "disp": int(m.group(11)),
            "preempt": int(m.group(12)),
            "yield": int(m.group(13)),
            "blkcnt": int(m.group(14)),
            "vrun_us": int(m.group(15)),
        }
        if rec["turn"] != rec["run"] + rec["ready"] + rec["block"]:
            raise AssertionMismatchError(
                "cycle %d pid %d conservation violation: turn=%d != run=%d + ready=%d + block=%d"
                % (cycle, rec["pid"], rec["turn"], rec["run"], rec["ready"], rec["block"])
            )
        if rec["run"] > 0 and rec["vrun_us"] == 0:
            raise AssertionMismatchError(
                "cycle %d pid %d nice=%d: run=%d ticks but vruntime truncated to 0"
                % (cycle, rec["pid"], rec["nice"], rec["run"])
            )
        rows.append(rec)

    if len(rows) < 37:
        raise AssertionMismatchError("cycle %d: expected >=37 SCHEDSTAT rows, got %d" % (cycle, len(rows)))
    if not any(r["preempt"] > 0 and r["run"] > 0 for r in rows):
        raise AssertionMismatchError("cycle %d: no task recorded clock preemption" % cycle)
    if not any(r["yield"] > 0 for r in rows):
        raise AssertionMismatchError("cycle %d: no task recorded voluntary yield" % cycle)
    if not any(r["wcnt"] >= 10 and r["block"] >= 30 for r in rows):
        raise AssertionMismatchError("cycle %d: periodic sleeper metrics missing" % cycle)
    if not any(r["nice"] == -20 and r["run"] > 0 and r["vrun_us"] > 0 for r in rows):
        raise AssertionMismatchError("cycle %d: nice=-20 non-zero vruntime check missing" % cycle)

    return len(rows), (d1, d15, d50, idle_delta)


def run(session, args):
    session.boot_and_wait_shell(timeout=args.timeout)
    before = snapshot(session)
    print("  before (pages, tasks, files, inodes):", before, flush=True)
    warm = None
    for cycle in range(1, args.cycles + 1):
        serial_off = len(session.read_serial_bytes())
        cases = session.run_regtest_suite("sched", CASES, timeout=args.timeout)
        serial_chunk = session.read_serial_bytes()[serial_off:].decode("latin1", errors="replace")
        row_cnt, kcore = verify_stats(serial_chunk, cycle)
        if cycle == 1:
            for case, detail in cases.items():
                print("  [PASS] %s (%s)" % (case, detail), flush=True)
            print(
                "  kcore ticks: sleep(1)=%d sleep(15)=%d sleep(50)=%d idle_delta=%d" % kcore,
                flush=True,
            )
        after = snapshot(session)
        print(
            "  cycle %d: %d cases, %d task lifecycles conserved (0 drift), resources %s"
            % (cycle, len(cases), row_cnt, after),
            flush=True,
        )
        if after[1:] != before[1:]:
            raise AssertionMismatchError("live object drift: %s -> %s" % (before, after))
        if warm is None:
            warm = after
        elif warm != after:
            raise AssertionMismatchError("post-warmup resource drift: %s -> %s" % (warm, after))

    out = session.run_command_capture("echo SCHED_ALIVE", "post_sched_shell")
    if out.strip() != "SCHED_ALIVE":
        raise AssertionMismatchError("post-sched shell mismatch: %r" % out)
    session.check_vga_clean(context="schedcheck final check")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", default=os.environ.get("IRQTEST_BUILD_DIR", "build-irqtest"))
    parser.add_argument("--cycles", type=int, default=2, help="cycles in the same VM")
    parser.add_argument("--timeout", type=float, default=60, help="seconds per boot or suite")
    parser.add_argument("--log-dir", default="", help="failure diagnostics directory")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()
    if args.cycles < 1 or args.timeout <= 0:
        parser.error("need at least one cycle and a positive timeout")

    started = time.monotonic()
    root = args.log_dir or os.path.join(args.build, "test-logs")
    with ImageWorkspace(args.build, prefix="xjos-schedcheck-") as ws:
        with QemuSession(ws, name="schedcheck", verbose=args.verbose) as session:
            try:
                run(session, args)
            except TestHarnessError as exc:
                diag = session.preserve_diagnostics(root, "schedcheck", str(exc))
                print_failure_summary("schedcheck", exc, session, diag)
                return 1
    print(
        "PASS [schedcheck]: %d cases x %d cycles in %.1fs"
        % (len(CASES), args.cycles, time.monotonic() - started)
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
