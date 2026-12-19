#!/usr/bin/env python3
"""XJOS interrupt primitives, nested spinlock, and dual-serial (COM1/COM2)
regression test (`make irqcheck`).

Boots a KERNEL_SELFTEST=1 isolated image with two UNIX-socket serial ports
(COM1 + COM2) and verifies:
  1. Initial IF=1 irqsave/irqrestore restores IF=1.
  2. Initial IF=0 irqsave/irqrestore keeps IF=0.
  3. 2-level and 3-level nested irqsave/irqrestore.
  4. Nested distinct spinlocks released in LIFO order restore IF properly.
  5. COM1 continuous bidirectional input/output.
  6. COM2 independent bidirectional input/output (IRQ 3 -> serials[1]).
  7. COM1 & COM2 isolation (no cross-talk).
  8. Blocking serial read on empty FIFO wakes up cleanly when data arrives.
  9. Continuous burst serial output followed by interactive shell command.
 10. Timer, sleep, fork, waitpid regression check under dual-serial load.
 11. Interruptible keyboard and serial waits, concurrent writes and Ctrl+C.
"""
import argparse
import os
import re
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

KIRQ_CASES = (
    "irq_if1_restore",
    "irq_if0_keep_off",
    "irq_nested_2_and_3",
    "spinlock_nested_lifo",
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


def check_io_waits(sess):
    """Drive the guest one event at a time, after it confirms queue state."""
    off = len(sess.read_serial_bytes())
    out = len(sess.read_com2_bytes())
    sess.send_line("/bin/regtest iowait > /dev/com1")
    for step, key in (("FIRST", "a"), ("LAST", "shift-b"), ("CR", None),
                      ("CTRL", "ctrl-c"), ("RESUME", "ret")):
        sess.wait_for_serial_marker("@@IO:%s@@" % step, offset=off, timeout=8,
                                    context="I/O wait " + step)
        if key is None:
            sess.send_com2("\r")
        else:
            sess.send_key(key)
    sess.wait_for_serial_marker("@@IO:DONE:0@@", offset=off, timeout=8,
                                context="I/O wait completion")

    # Three writers share a single port. Their order is scheduler-dependent.
    deadline = time.monotonic() + 5
    while len(sess.read_com2_bytes()) - out < 3 * 513 and time.monotonic() < deadline:
        time.sleep(0.02)
    data = sess.read_com2_bytes()[out:]
    chunks = [data[i:i + 513] for i in range(0, len(data), 513)]
    if sorted(chunks) != [ch * 513 for ch in (b"x", b"y", b"z")]:
        raise AssertionMismatchError("COM2 writers interleaved or lost data (%d bytes)" % len(data))


def check_foreground_cancel(sess):
    off = len(sess.read_serial_bytes())
    sess.send_line("cat /dev/com2 > /dev/com1")
    sess.wait_for_serial_marker("execve jump user /bin/cat", offset=off, timeout=8)
    sess.send_com2("RX_STARTED\n")
    sess.wait_for_serial_marker("RX_STARTED", offset=off, timeout=8)
    sess.send_key("ctrl-c")
    sess.wait_for_serial_marker("task /bin/cat 0x", offset=off, timeout=8,
                                context="foreground Ctrl+C")
    sess.send_line("echo CTRL_OK > /dev/com1")
    sess.wait_for_serial_marker("CTRL_OK", offset=off, timeout=8, context="shell after Ctrl+C")


def run_irqcheck(build_dir, timeout, diag_root, verbose):
    started = time.monotonic()
    steps = []

    def mark(name, detail=""):
        steps.append(name)
        suffix = " (%s)" % detail if detail else ""
        print("  [PASS] %s%s" % (name, suffix), flush=True)

    with ImageWorkspace(build_dir, prefix="xjos-irqcheck-") as ws:
        with QemuSession(
            ws,
            name="irqcheck",
            verbose=verbose,
            com1_duplex=True,
            enable_com2=True,
        ) as sess:
            try:
                boot_s = sess.boot_and_wait_shell(timeout=timeout)
                boot_log = sess.read_serial_text()
                if "Serial com1 (0x3f8, irq 4) init..." not in boot_log:
                    raise AssertionMismatchError("COM1 init line missing in boot log")
                if "Serial com2 (0x2f8, irq 3) init..." not in boot_log:
                    raise AssertionMismatchError("COM2 init line missing in boot log")
                mark("dual_serial_boot_ready", "%.1fs; com1+com2 initialized" % boot_s)

                # 1-4. Kernel IRQ primitives & nested spinlock LIFO self-test
                off = len(sess.read_serial_bytes())
                sess.run_regtest_suite(
                    "irq",
                    expected_cases=("kernel_irq_selftest",),
                    timeout=min(30.0, timeout),
                )
                irq_log = sess.read_serial_text(offset=off)
                kirq_pass = set(re.findall(r"@@KIRQ_PASS:([^@]+)@@", irq_log))
                kirq_fail = set(re.findall(r"@@KIRQ_FAIL:([^@]+)@@", irq_log))
                if kirq_fail:
                    raise AssertionMismatchError(
                        "kernel IRQ self-test failures: %s" % sorted(kirq_fail)
                    )
                missing = [c for c in KIRQ_CASES if c not in kirq_pass]
                if missing:
                    raise AssertionMismatchError(
                        "kernel IRQ self-test missing cases: %s (saw %s)"
                        % (missing, sorted(kirq_pass))
                    )
                if "@@KIRQ_SUMMARY:4:0@@" not in irq_log:
                    raise AssertionMismatchError(
                        "kernel IRQ self-test summary @@KIRQ_SUMMARY:4:0@@ missing"
                    )
                mark("kernel_irq_and_spinlock_selftest", "4/4 cases")

                # 5. COM1 continuous bidirectional input/output
                off1 = len(sess.read_serial_bytes())
                sess.send_line("/bin/regtest serial_echo /dev/com1 4 > /dev/com1")
                sess.wait_for_serial_marker(
                    "@@SER_ECHO_READY:/dev/com1@@",
                    offset=off1,
                    timeout=15.0,
                    context="com1 echo ready",
                )
                for idx in range(1, 5):
                    sess.send_com1("C1_LINE_%02d\n" % idx)
                    time.sleep(0.05)
                seg1 = sess.wait_for_serial_marker(
                    "@@SER_ECHO_DONE:/dev/com1:4@@",
                    offset=off1,
                    timeout=15.0,
                    context="com1 echo done",
                )
                for idx in range(1, 5):
                    exp = "ECHO:C1_LINE_%02d" % idx
                    if exp not in seg1:
                        raise AssertionMismatchError(
                            "COM1 echo missing %r" % exp
                        )
                mark("com1_continuous_io", "4/4 lines echoed")

                # 6. COM2 independent bidirectional input/output
                off1 = len(sess.read_serial_bytes())
                off2 = len(sess.read_com2_bytes())
                sess.send_line("/bin/regtest serial_echo /dev/com2 4 > /dev/com1")
                sess.wait_for_serial_marker(
                    "@@SER_ECHO_READY:/dev/com2@@",
                    offset=off1,
                    timeout=15.0,
                    context="com2 echo ready",
                )
                for idx in range(1, 5):
                    sess.send_com2("C2_LINE_%02d\n" % idx)
                    time.sleep(0.05)
                sess.wait_for_serial_marker(
                    "@@SER_ECHO_DONE:/dev/com2:4@@",
                    offset=off1,
                    timeout=15.0,
                    context="com2 echo done",
                )
                com2_seg = sess.wait_for_com2_marker(
                    "ECHO:C2_LINE_04",
                    offset=off2,
                    timeout=10.0,
                    context="com2 echo output",
                )
                for idx in range(1, 5):
                    exp = "ECHO:C2_LINE_%02d" % idx
                    if exp not in com2_seg:
                        raise AssertionMismatchError(
                            "COM2 echo missing %r; got %r" % (exp, com2_seg)
                        )
                mark("com2_independent_io", "4/4 lines echoed on IRQ 3")

                # 7. COM1 & COM2 isolation (no cross-talk)
                off1 = len(sess.read_serial_bytes())
                off2 = len(sess.read_com2_bytes())
                sess.send_line("/bin/regtest serial_iso > /dev/com1")
                sess.wait_for_serial_marker(
                    "@@SER_ISO_READY@@",
                    offset=off1,
                    timeout=15.0,
                    context="serial_iso ready",
                )
                sess.send_com1("ISO_TO_COM1_AAA\n")
                sess.send_com2("ISO_TO_COM2_BBB\n")
                iso_seg1 = sess.wait_for_serial_marker(
                    "@@SER_ISO_GOT:c1=ISO_TO_COM1_AAA:c2=ISO_TO_COM2_BBB@@",
                    offset=off1,
                    timeout=15.0,
                    context="serial_iso result",
                )
                iso_seg2 = sess.wait_for_com2_marker(
                    "FROM_COM2:ISO_TO_COM2_BBB",
                    offset=off2,
                    timeout=10.0,
                    context="serial_iso com2 output",
                )
                if "FROM_COM1:ISO_TO_COM1_AAA" not in iso_seg1:
                    raise AssertionMismatchError("COM1 missing FROM_COM1 output")
                if "FROM_COM2:" in iso_seg1:
                    raise AssertionMismatchError("COM2 output leaked into COM1")
                if "FROM_COM1:" in iso_seg2 or "ISO_TO_COM1_AAA" in iso_seg2:
                    raise AssertionMismatchError("COM1 output leaked into COM2")
                mark("com1_com2_isolation", "zero cross-talk verified")

                # 8. Blocking serial read wakeup when data arrives later
                off1 = len(sess.read_serial_bytes())
                sess.send_line("/bin/regtest serial_block_rx /dev/com2 > /dev/com1")
                sess.wait_for_serial_marker(
                    "@@SER_BLOCK_WAIT:/dev/com2@@",
                    offset=off1,
                    timeout=15.0,
                    context="serial_block_rx wait",
                )
                time.sleep(0.5)
                mid = sess.read_serial_text(offset=off1)
                if "@@SER_BLOCK_GOT:" in mid:
                    raise AssertionMismatchError(
                        "serial_block_rx returned before any data was sent"
                    )
                sess.send_com2("WAKEUP_OK_987\n")
                sess.wait_for_serial_marker(
                    "@@SER_BLOCK_GOT:/dev/com2:WAKEUP_OK_987@@",
                    offset=off1,
                    timeout=15.0,
                    context="serial_block_rx wakeup",
                )
                mark("serial_blocking_read_wakeup", "blocked 0.5s then woke on COM2 RX")

                # 9. Continuous serial burst output + shell remains usable
                off1 = len(sess.read_serial_bytes())
                sess.send_line("/bin/regtest serial_burst /dev/com1 2048 > /dev/com1")
                sess.wait_for_serial_marker(
                    "@@SER_BURST_DONE:/dev/com1:2048@@",
                    offset=off1,
                    timeout=20.0,
                    context="com1 burst",
                )
                off1 = len(sess.read_serial_bytes())
                off2 = len(sess.read_com2_bytes())
                sess.send_line("/bin/regtest serial_burst /dev/com2 2048 > /dev/com1")
                sess.wait_for_serial_marker(
                    "@@SER_BURST_DONE:/dev/com2:2048@@",
                    offset=off1,
                    timeout=20.0,
                    context="com2 burst",
                )
                # Wait briefly for reader thread to flush the tail of the 2048B burst
                b_deadline = time.monotonic() + 5.0
                while time.monotonic() < b_deadline:
                    if len(sess.read_com2_bytes()) - off2 >= 2048:
                        break
                    time.sleep(0.05)
                com2_burst_len = len(sess.read_com2_bytes()) - off2
                if com2_burst_len < 2048:
                    raise AssertionMismatchError(
                        "COM2 burst received %d bytes, expected >= 2048" % com2_burst_len
                    )

                hello = sess.run_command_capture("cat /hello.txt", "post_burst_shell")
                if hello.strip() != "hello xjos!!!":
                    raise AssertionMismatchError(
                        "post-burst shell cat /hello.txt got %r" % hello.strip()
                    )
                mark("serial_burst_and_shell_alive", "2048B COM1 + 2048B COM2 + shell OK")

                # 10. Snapshot kernel resources before process/exit stress
                kres_re = re.compile(
                    r"@@KRES:free_pages=(\d+):tasks=(\d+):files=(\d+):inodes=(\d+)@@"
                )
                off_b = len(sess.read_serial_bytes())
                sess.send_line("/bin/regtest kres > /dev/com1")
                seg_b = sess.wait_for_serial_marker(
                    "@@KRES_DONE:0@@", offset=off_b, timeout=15.0, context="kres before"
                )
                mb = kres_re.search(seg_b)
                if not mb:
                    raise AssertionMismatchError("missing @@KRES before snapshot@@")
                kres_before = tuple(int(mb.group(i)) for i in range(1, 5))

                check_io_waits(sess)
                mark("keyboard_serial_waits", "FIFO, signals, RX lock, CR, Ctrl+C, 3 x 513B TX")
                check_foreground_cancel(sess)
                mark("foreground_serial_cancel", "Ctrl+C interrupted cat, shell resumed")

                # 11. Controlled blocking cleanup + post-PDE CR3 verification
                off_eb = len(sess.read_serial_bytes())
                sess.run_regtest_suite(
                    "exit_block",
                    expected_cases=("exit_cleanup_block_hook",),
                    timeout=min(30.0, timeout),
                )
                eb_log = sess.read_serial_text(offset=off_eb)
                if not re.search(r"@@KEXIT_HOOK:pre_pde:pid=\d+:wait_res=-62:pde_ok=1@@", eb_log):
                    raise AssertionMismatchError(
                        "missing pre-PDE exit blocking hook evidence in serial log"
                    )
                if not re.search(r"@@KEXIT_HOOK:post_pde:pid=\d+:cr3=0x1000:old_pde_ref=0:0@@", eb_log):
                    raise AssertionMismatchError(
                        "missing post-PDE CR3=0x1000 & freed old_pde evidence in serial log"
                    )
                mark("exit_blocking_and_cr3_switch", "pre+post PDE hooks verified")

                # 12. Full proc regression (exit codes, dirty file, concurrent, recycle, sleep)
                sess.run_regtest_suite(
                    "proc",
                    expected_cases=PROC_CASES,
                    timeout=min(90.0, timeout),
                )
                mark("timer_sleep_fork_waitpid_no_regression", "%d/%d proc cases" % (len(PROC_CASES), len(PROC_CASES)))

                # 13. Snapshot kernel resources after 60+ fork/exec/exit cycles and verify no leak
                off_a = len(sess.read_serial_bytes())
                sess.send_line("/bin/regtest kres > /dev/com1")
                seg_a = sess.wait_for_serial_marker(
                    "@@KRES_DONE:0@@", offset=off_a, timeout=15.0, context="kres after"
                )
                ma = kres_re.search(seg_a)
                if not ma:
                    raise AssertionMismatchError("missing @@KRES after snapshot@@")
                kres_after = tuple(int(ma.group(i)) for i in range(1, 5))

                pages_b, tasks_b, files_b, inodes_b = kres_before
                pages_a, tasks_a, files_a, inodes_a = kres_after
                if tasks_a != tasks_b or files_a != files_b or inodes_a != inodes_b:
                    raise AssertionMismatchError(
                        "resource leak detected: before(pages=%d,tasks=%d,files=%d,inodes=%d) "
                        "after(pages=%d,tasks=%d,files=%d,inodes=%d)"
                        % (pages_b, tasks_b, files_b, inodes_b, pages_a, tasks_a, files_a, inodes_a)
                    )
                if abs(pages_a - pages_b) > 2:
                    raise AssertionMismatchError(
                        "free_pages drifted beyond tolerance: before=%d after=%d"
                        % (pages_b, pages_a)
                    )
                mark(
                    "kernel_resource_no_leak",
                    "pages %d->%d tasks %d files %d inodes %d"
                    % (pages_b, pages_a, tasks_a, files_a, inodes_a),
                )

                sess.check_vga_clean(context="irqcheck final check")

            except TestHarnessError as exc:
                diag = sess.preserve_diagnostics(diag_root, "irqcheck", str(exc))
                print_failure_summary("irqcheck", exc, sess, diag)
                return 1

    elapsed = time.monotonic() - started
    print(
        "PASS [irqcheck]: %d/%d interrupt & dual-serial steps verified in %.1fs"
        % (len(steps), len(steps), elapsed)
    )
    return 0


def main():
    ap = argparse.ArgumentParser(
        description="Run XJOS interrupt primitive and dual-serial regression checks."
    )
    ap.add_argument(
        "--build",
        default=os.environ.get("IRQTEST_BUILD_DIR", "build-irqtest"),
        help="directory holding KERNEL_SELFTEST=1 images (default: build-irqtest)",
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
        print("FAIL [irqcheck]: build directory not found: %s" % args.build)
        return 1

    diag_root = args.log_dir or os.path.join(args.build, "test-logs")
    try:
        return run_irqcheck(args.build, args.timeout, diag_root, args.verbose)
    except Exception as exc:
        print("FAIL [irqcheck]: %s: %s" % (type(exc).__name__, exc))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
