#!/usr/bin/env python3
"""Boot XJOS in QEMU and verify it reaches the user shell.

The check is driven by the kernel's own log stream on COM1, not by a screen
scrape: with `-serial file:<path>` the kernel writes its log (including
`execve jump user /bin/sh`) to that file, which is reliable even though the
VGA text buffer stops reflecting the visible screen once the console clears.
"""
import argparse
import os
import socket
import subprocess
import sys
import tempfile
import time

# The kernel logs the user-mode hand-off of /bin/sh: "execve enter" only proves
# that execve was called, "jump user" proves the switch to ring 3 happened.
DEFAULT_SERIAL_MARKER = "execve jump user /bin/sh"
WEAK_SERIAL_MARKERS = (
    "execve enter /bin/sh",
)
FAIL_MARKERS = (
    "panic",
    "assertion failed",
    "EXCEPTION:",
)

TAIL_BYTES = 4000


def read_tail(path, limit=TAIL_BYTES):
    try:
        with open(path, "rb") as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            f.seek(max(0, size - limit))
            return f.read().decode("utf-8", "replace")
    except FileNotFoundError:
        return ""


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def qemu_cmd(build_dir, serial_path, monitor_port=None):
    master = os.path.join(build_dir, "master.img")
    slave = os.path.join(build_dir, "slave.img")
    for image in (master, slave):
        if not os.path.exists(image):
            raise SystemExit("missing image: %s (run `make image` first)" % image)
    cmd = [
        "qemu-system-i386",
        "-m", "32M",
        "-display", "none",
        "-no-reboot",
        "-rtc", "base=localtime",
        "-drive", "file=%s,if=ide,index=0,media=disk,format=raw" % master,
        "-drive", "file=%s,if=ide,index=1,media=disk,format=raw" % slave,
        "-boot", "c",
        "-serial", "file:%s" % serial_path,
    ]
    if monitor_port:
        cmd += ["-monitor", "tcp:127.0.0.1:%d,server,nowait" % monitor_port]
    return cmd


def probe_userland(port, serial_path, command="ls", timeout=20.0):
    """Type `command` at the shell and require the kernel to report its exec.

    A shell prompt alone proves ring 3 was reached once; it does not prove that
    fork/exec/COW still work for a second program. This probe catches exactly
    that class of regression (e.g. a COW copy that walks off the stack top).
    """
    marker = "execve jump user /bin/%s" % command
    deadline = time.time() + timeout
    try:
        sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    except OSError:
        return False, marker
    with sock:
        sock.settimeout(1.0)
        # the shell needs a moment after the ring-3 hand-off before its tty and
        # keyboard path are ready; typing earlier just gets dropped
        time.sleep(1.5)
        for ch in command:
            sock.sendall(("sendkey %s\n" % ch).encode())
            time.sleep(0.15)
        sock.sendall(b"sendkey ret\n")
        while time.time() < deadline:
            if marker in read_tail(serial_path):
                return True, marker
            log = read_tail(serial_path)
            for bad in FAIL_MARKERS:
                if bad in log:
                    return False, bad
            time.sleep(0.25)
    return False, marker


def main():
    ap = argparse.ArgumentParser(description="boot XJOS in QEMU and check it reaches the shell")
    ap.add_argument("--build", default=os.environ.get("BUILD_DIR", "build"),
                    help="directory holding master.img/slave.img (default: build)")
    ap.add_argument("--timeout", type=float, default=60.0,
                    help="seconds to wait for the shell (default: 60)")
    ap.add_argument("--serial-marker", default=DEFAULT_SERIAL_MARKER,
                    help="serial log line that proves user mode (default: %r)" % DEFAULT_SERIAL_MARKER)
    ap.add_argument("--keep-serial", default="",
                    help="copy the serial log here for debugging")
    ap.add_argument("--no-probe", action="store_true",
                    help="skip typing a command at the shell after it appears")
    ap.add_argument("--probe", default="ls",
                    help="command typed at the shell to prove userland still works (default: ls)")
    args = ap.parse_args()

    if not os.path.isdir(args.build):
        raise SystemExit("build directory not found: %s" % args.build)

    fd, serial_path = tempfile.mkstemp(prefix="xjos-serial-", suffix=".log")
    os.close(fd)
    os.unlink(serial_path)  # let qemu create it

    monitor_port = free_port()
    cmd = qemu_cmd(args.build, serial_path, monitor_port)
    level = os.environ.get("SMOKE_VERBOSE", "")
    if level:
        print("+ " + " ".join(cmd))

    started = time.time()
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ok, marker, weak = False, None, None
    try:
        deadline = started + args.timeout
        while time.time() < deadline:
            if proc.poll() is not None:
                break
            log = read_tail(serial_path)
            if args.serial_marker in log:
                ok, marker = True, args.serial_marker
                break
            if weak is None:
                for candidate in WEAK_SERIAL_MARKERS:
                    if candidate in log:
                        weak = candidate
                        break
            time.sleep(0.25)

        # the probe must run while qemu is still alive
        probe_ok, probe_info = True, None
        if ok and not args.no_probe:
            probe_ok, probe_info = probe_userland(monitor_port, serial_path, args.probe)
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)

    elapsed = time.time() - started
    log = read_tail(serial_path)
    if args.keep_serial:
        try:
            with open(serial_path, "rb") as src, open(args.keep_serial, "wb") as dst:
                dst.write(src.read())
            print("serial log saved to %s" % args.keep_serial)
        except OSError as exc:
            print("warning: could not save serial log: %s" % exc)

    if ok:
        if probe_ok:
            suffix = "" if probe_info is None else "; userland probe %r ran" % args.probe
            print("PASS: boot reached user shell in %.1fs (serial marker: %r)%s"
                  % (elapsed, marker, suffix))
            os.unlink(serial_path)
            return 0
        print("FAIL: shell reached in %.1fs but userland probe %r failed (%s)"
              % (elapsed, args.probe, probe_info))
        for bad in FAIL_MARKERS:
            if bad in log:
                print("       kernel reported: %r" % bad)
        lines = [line for line in log.splitlines() if line.strip()]
        print("       last serial lines:")
        for line in lines[-15:]:
            print("         " + line)
        if args.keep_serial:
            try:
                with open(serial_path, "rb") as src, open(args.keep_serial, "wb") as dst:
                    dst.write(src.read())
                print("serial log saved to %s" % args.keep_serial)
            except OSError as exc:
                print("warning: could not save serial log: %s" % exc)
        os.unlink(serial_path)
        sys.exit(1)

    print("FAIL: shell not reached within %.1fs" % elapsed)
    if weak:
        print("       saw %r but not the ring-3 hand-off: execve ran, the switch did not complete" % weak)
    for bad in FAIL_MARKERS:
        if bad in log:
            print("       kernel reported: %r" % bad)
    if not log.strip():
        print("       serial log is empty: the kernel did not log to COM1")
        print("       (serial logging depends on the build's log level)")
    else:
        lines = [line for line in log.splitlines() if line.strip()]
        print("       last serial lines:")
        for line in lines[-15:]:
            print("         " + line)
    sys.exit(1)


if __name__ == "__main__":
    main()
