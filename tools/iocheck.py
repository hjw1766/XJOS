#!/usr/bin/env python3
"""Device completion, IDE PIO/DMA, block queue, buffer cache, floppy and SB16 checks."""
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

IO_CASES = (
    "comp_core",
    "buf_core",
    "buf_exhaust_wait",
    "disk_multisector_verify",
    "disk_concurrent_files",
    "disk_concurrent_same",
    "disk_concurrent_extend",
    "disk_l1_l2_indirect",
    "disk_cache_pressure",
    "io_queues_idle",
)

PERSIST_WRITE_CASES = ("io_persist_write",)
PERSIST_VERIFY_CASES = ("io_persist_verify",)
DEVHW_CASES = ("dev_floppy_rw", "dev_sb16_playback", "dev_hw_idle")

RESOURCES = re.compile(r"@@KRES:free_pages=(\d+):tasks=(\d+):files=(\d+):inodes=(\d+)@@")


def snapshot(session):
    offset = len(session.read_serial_bytes())
    session.send_line("/bin/regtest kres > /dev/com1")
    text = session.wait_for_serial_marker(
        "@@KRES_DONE:0@@", offset=offset, timeout=15.0, context="iocheck resources"
    )
    match = RESOURCES.search(text)
    if not match:
        raise AssertionMismatchError("missing kernel resource snapshot")
    return tuple(map(int, match.groups()))


def run_main_boot(ws, args, root):
    with QemuSession(ws, name="iocheck-main", verbose=args.verbose) as session:
        try:
            session.boot_and_wait_shell(timeout=args.timeout)
            before = snapshot(session)
            print("  before (pages, tasks, files, inodes):", before, flush=True)
            warm = None
            for cycle in range(1, args.cycles + 1):
                cases = session.run_regtest_suite("io", IO_CASES, timeout=args.timeout)
                if cycle == 1:
                    for case, detail in cases.items():
                        print("  [PASS] %s (%s)" % (case, detail), flush=True)
                after = snapshot(session)
                print("  cycle %d: %d cases, resources %s" % (cycle, len(cases), after), flush=True)
                if after[1:] != before[1:]:
                    raise AssertionMismatchError("live object drift: %s -> %s" % (before, after))
                if warm is None:
                    warm = after
                elif warm != after:
                    raise AssertionMismatchError("post-warmup resource drift: %s -> %s" % (warm, after))

            session.run_regtest_suite("io_persist_write", PERSIST_WRITE_CASES, timeout=args.timeout)
            print("  [PASS] io_persist_write (seq8KB + ext16KB + L2 synced before reboot)", flush=True)
            session.check_vga_clean(context="iocheck boot1 final check")
        except TestHarnessError as exc:
            diag = session.preserve_diagnostics(root, "iocheck-main", str(exc))
            print_failure_summary("iocheck-main", exc, session, diag)
            raise


def run_reboot_verify(ws, args, root):
    with QemuSession(ws, name="iocheck-reboot", verbose=args.verbose) as session:
        try:
            session.boot_and_wait_shell(timeout=args.timeout)
            cases = session.run_regtest_suite("io_persist_verify", PERSIST_VERIFY_CASES, timeout=args.timeout)
            for case, detail in cases.items():
                print("  [PASS] %s (%s)" % (case, detail), flush=True)
            out = session.run_command_capture("echo IO_REBOOT_OK", "post_reboot_shell")
            if out.strip() != "IO_REBOOT_OK":
                raise AssertionMismatchError("post-reboot shell mismatch: %r" % out)
            session.check_vga_clean(context="iocheck reboot final check")
        except TestHarnessError as exc:
            diag = session.preserve_diagnostics(root, "iocheck-reboot", str(exc))
            print_failure_summary("iocheck-reboot", exc, session, diag)
            raise


def run_devhw_boot(ws, args, root):
    floppy_img = os.path.join(ws.tmpdir, "floppya.img")
    with open(floppy_img, "wb") as fp:
        fp.truncate(1474560)  # 1.44 MiB

    extra = [
        "-drive", "file=%s,if=floppy,index=0,media=disk,format=raw" % floppy_img,
        "-audiodev", "none,id=snd",
        "-device", "sb16,audiodev=snd",
    ]
    with QemuSession(ws, name="iocheck-devhw", extra_qemu_args=extra, verbose=args.verbose) as session:
        try:
            session.boot_and_wait_shell(timeout=args.timeout)
            cases = session.run_regtest_suite("devhw", DEVHW_CASES, timeout=args.timeout)
            for case, detail in cases.items():
                print("  [PASS] %s (%s)" % (case, detail), flush=True)
            out = session.run_command_capture("echo DEVHW_ALIVE", "post_devhw_shell")
            if out.strip() != "DEVHW_ALIVE":
                raise AssertionMismatchError("post-devhw shell mismatch: %r" % out)
            session.check_vga_clean(context="iocheck devhw final check")
        except TestHarnessError as exc:
            diag = session.preserve_diagnostics(root, "iocheck-devhw", str(exc))
            print_failure_summary("iocheck-devhw", exc, session, diag)
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", default=os.environ.get("IRQTEST_BUILD_DIR", "build-irqtest"))
    parser.add_argument("--cycles", type=int, default=3, help="io stress cycles in one VM boot (min 2)")
    parser.add_argument("--timeout", type=float, default=60, help="seconds per boot or suite")
    parser.add_argument("--skip-hw", action="store_true", help="skip separate floppy/SB16 QEMU boot")
    parser.add_argument("--log-dir", default="", help="failure diagnostics directory")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()
    if args.cycles < 2 or args.timeout <= 0:
        parser.error("need at least two cycles and a positive timeout")

    started = time.monotonic()
    root = args.log_dir or os.path.join(args.build, "test-logs")
    with ImageWorkspace(args.build, prefix="xjos-iocheck-") as ws:
        try:
            run_main_boot(ws, args, root)
            run_reboot_verify(ws, args, root)
            if not args.skip_hw:
                run_devhw_boot(ws, args, root)
        except TestHarnessError:
            return 1

    print(
        "PASS [iocheck]: %d io cases x %d cycles + reboot persistence%s in %.1fs"
        % (
            len(IO_CASES),
            args.cycles,
            "" if args.skip_hw else " + floppy/SB16 HW",
            time.monotonic() - started,
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
