#!/usr/bin/env python3
"""Reusable headless QEMU test harness for XJOS regression suites.

Key properties:
- Isolated copies of master.img / slave.img per run (never mutates build images).
- Per-session UNIX-domain QMP socket (no fixed TCP port collisions).
- Event-driven boot & shell readiness checks (COM1 + VGA + live echo handshake).
- Structured step markers and strict assertions (no silent passes on timeout,
  early exit, empty serial log, or missing output).
- Clean process/resource teardown with diagnostic preservation on failure.
"""
import datetime
import json
import os
import re
import secrets
import shutil
import socket
import subprocess
import tempfile
import threading
import time


DEFAULT_SERIAL_MARKER = "execve jump user /bin/sh"
WEAK_SERIAL_MARKERS = (
    "execve enter /bin/sh",
)
SERIAL_FATAL_MARKERS = (
    "!!! panic !!!",
    "assertion failed",
    "EXCEPTION:",
    "Segmentation Fault",
    "fault address ",
)
VGA_FATAL_MARKERS = (
    "!!! panic !!!",
    "failed!!!",
    "EXCEPTION:",
    "Segmentation Fault",
)

# US QWERTY mapping matching src/kernel/driver/keyboard.c scancodes.
SPECIAL_KEYS = {
    " ": "spc",
    "\t": "tab",
    "\n": "ret",
    "-": "minus",
    "_": "shift-minus",
    "=": "equal",
    "+": "shift-equal",
    "[": "bracket_left",
    "{": "shift-bracket_left",
    "]": "bracket_right",
    "}": "shift-bracket_right",
    ";": "semicolon",
    ":": "shift-semicolon",
    "'": "apostrophe",
    '"': "shift-apostrophe",
    "`": "grave_accent",
    "~": "shift-grave_accent",
    "\\": "backslash",
    "|": "shift-backslash",
    ",": "comma",
    "<": "shift-comma",
    ".": "dot",
    ">": "shift-dot",
    "/": "slash",
    "?": "shift-slash",
    "!": "shift-1",
    "@": "shift-2",
    "#": "shift-3",
    "$": "shift-4",
    "%": "shift-5",
    "^": "shift-6",
    "&": "shift-7",
    "*": "shift-8",
    "(": "shift-9",
    ")": "shift-0",
}

KERNEL_LOG_LINE_RE = re.compile(r"^\[src/kernel/[^\n]*\r?\n?", re.MULTILINE)


class TestHarnessError(Exception):
    """Base error for XJOS automated test harness failures."""


class QemuEarlyExitError(TestHarnessError):
    """QEMU terminated unexpectedly before the test step finished."""


class EmptySerialLogError(TestHarnessError):
    """COM1 serial log remained empty."""


class BootTimeoutError(TestHarnessError):
    """Guest failed to boot or reach a usable shell within timeout."""


class StepTimeoutError(TestHarnessError):
    """Guest did not produce the expected step completion marker in time."""


class KernelCrashError(TestHarnessError):
    """Kernel panic, assertion failure, exception, or fault detected."""


class AssertionMismatchError(TestHarnessError):
    """Observed guest output did not match the expected assertion."""


def char_to_sendkey(ch):
    if ch in SPECIAL_KEYS:
        return SPECIAL_KEYS[ch]
    if "a" <= ch <= "z" or "0" <= ch <= "9":
        return ch
    if "A" <= ch <= "Z":
        return "shift-" + ch.lower()
    raise ValueError("Unsupported character for QEMU sendkey: %r" % (ch,))


def strip_kernel_logs(text):
    return KERNEL_LOG_LINE_RE.sub("", text)


def _copy_image(src, dst):
    """Copy a disk image using reflink when supported, else shutil.copyfile."""
    try:
        res = subprocess.run(
            ["cp", "--reflink=auto", src, dst],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )
        if res.returncode == 0 and os.path.exists(dst):
            return
    except OSError:
        pass
    shutil.copyfile(src, dst)


class ImageWorkspace:
    """Isolated copy of master.img and slave.img for one test run (1+ boots)."""

    def __init__(self, build_dir, prefix="xjos-img-"):
        self.build_dir = os.path.abspath(build_dir)
        self.src_master = os.path.join(self.build_dir, "master.img")
        self.src_slave = os.path.join(self.build_dir, "slave.img")
        for img in (self.src_master, self.src_slave):
            if not os.path.exists(img):
                raise FileNotFoundError(
                    "missing image: %s (run `make image` first)" % img
                )
        self.tmpdir = tempfile.mkdtemp(prefix=prefix)
        self.master = os.path.join(self.tmpdir, "master.img")
        self.slave = os.path.join(self.tmpdir, "slave.img")
        _copy_image(self.src_master, self.master)
        _copy_image(self.src_slave, self.slave)

    def cleanup(self):
        if self.tmpdir and os.path.isdir(self.tmpdir):
            shutil.rmtree(self.tmpdir, ignore_errors=True)
            self.tmpdir = None

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        self.cleanup()
        return False



class _SerialUnixChannel:
    """Bidirectional QEMU UNIX-socket serial channel that mirrors RX to a log file."""

    def __init__(self, sock_path, log_path):
        self.sock_path = sock_path
        self.log_path = log_path
        self._sock = None
        self._stop = threading.Event()
        self._thread = None
        self._send_lock = threading.Lock()
        # Ensure log file exists immediately.
        with open(self.log_path, "wb"):
            pass

    def connect(self, deadline, check_alive_fn):
        while time.monotonic() < deadline:
            check_alive_fn("serial socket wait")
            if os.path.exists(self.sock_path):
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                try:
                    sock.connect(self.sock_path)
                    sock.settimeout(0.1)
                    self._sock = sock
                    self._thread = threading.Thread(
                        target=self._reader_loop, daemon=True
                    )
                    self._thread.start()
                    return
                except OSError:
                    sock.close()
            time.sleep(0.01)
        check_alive_fn("serial connect timeout")
        raise BootTimeoutError("timed out waiting for serial socket %s" % self.sock_path)

    def _reader_loop(self):
        try:
            with open(self.log_path, "ab", buffering=0) as fp:
                while not self._stop.is_set():
                    try:
                        chunk = self._sock.recv(4096)
                    except socket.timeout:
                        continue
                    except OSError:
                        break
                    if not chunk:
                        break
                    fp.write(chunk)
        except OSError:
            pass

    def send(self, data):
        if isinstance(data, str):
            data = data.encode("utf-8")
        if self._sock is None:
            raise TestHarnessError("serial socket %s is not connected" % self.sock_path)
        with self._send_lock:
            self._sock.sendall(data)

    def close(self):
        self._stop.set()
        if self._sock is not None:
            try:
                self._sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None
        if self._thread is not None:
            self._thread.join(timeout=1.0)
            self._thread = None


class QemuSession:
    """Manages one headless QEMU boot against an isolated ImageWorkspace."""

    def __init__(
        self,
        workspace,
        name="session",
        extra_qemu_args=None,
        key_delay=0.03,
        key_hold_ms=10,
        verbose=False,
        com1_duplex=False,
        enable_com2=False,
    ):
        self.workspace = workspace
        self.name = name
        self.extra_qemu_args = list(extra_qemu_args or [])
        self.key_delay = key_delay
        self.key_hold_ms = key_hold_ms
        self.verbose = verbose
        self.com1_duplex = com1_duplex
        self.enable_com2 = enable_com2

        self.session_dir = tempfile.mkdtemp(prefix="xjos-sess-%s-" % name)
        self.serial_path = os.path.join(self.session_dir, "serial.log")
        self.com1_sock_path = os.path.join(self.session_dir, "com1.sock")
        self.com2_path = os.path.join(self.session_dir, "com2.log")
        self.com2_sock_path = os.path.join(self.session_dir, "com2.sock")
        self.qmp_path = os.path.join(self.session_dir, "qmp.sock")
        self._com1_chan = None
        self._com2_chan = None
        self.stderr_path = os.path.join(self.session_dir, "qemu_stderr.log")
        self.vga_bin_path = os.path.join(self.session_dir, "vga.bin")

        self.proc = None
        self._stderr_fp = None
        self._qmp_sock = None
        self._qmp_fp = None
        self._step_seq = 0
        self.steps_log = []
        self.last_vga_text = ""
        self.started_at = None

    def _build_cmd(self):
        cmd = [
            "qemu-system-i386",
            "-m", "32M",
            "-display", "none",
            "-no-reboot",
            "-rtc", "base=localtime",
            "-drive", "file=%s,if=ide,index=0,media=disk,format=raw" % self.workspace.master,
            "-drive", "file=%s,if=ide,index=1,media=disk,format=raw" % self.workspace.slave,
            "-boot", "c",
            "-serial", (
                "unix:%s,server,nowait" % self.com1_sock_path
                if self.com1_duplex
                else "file:%s" % self.serial_path
            ),
            "-qmp", "unix:%s,server,nowait" % self.qmp_path,
        ]
        if self.enable_com2:
            cmd.extend(["-serial", "unix:%s,server,nowait" % self.com2_sock_path])
        cmd.extend(self.extra_qemu_args)
        return cmd

    def _record(self, msg):
        ts = time.monotonic() - self.started_at if self.started_at else 0.0
        entry = "[%6.2fs] %s" % (ts, msg)
        self.steps_log.append(entry)
        if self.verbose:
            print(entry, flush=True)

    def read_serial_bytes(self):
        try:
            with open(self.serial_path, "rb") as f:
                return f.read()
        except FileNotFoundError:
            return b""

    def read_serial_text(self, offset=0):
        data = self.read_serial_bytes()
        if offset > 0:
            data = data[offset:]
        return data.decode("utf-8", "replace")

    def read_com2_bytes(self):
        try:
            with open(self.com2_path, "rb") as f:
                return f.read()
        except FileNotFoundError:
            return b""

    def read_com2_text(self, offset=0):
        data = self.read_com2_bytes()
        if offset > 0:
            data = data[offset:]
        return data.decode("utf-8", "replace")

    def send_com1(self, data):
        if self._com1_chan is None:
            raise TestHarnessError("COM1 duplex channel is not enabled")
        self._com1_chan.send(data)

    def send_com2(self, data):
        if self._com2_chan is None:
            raise TestHarnessError("COM2 channel is not enabled")
        self._com2_chan.send(data)

    def wait_for_com2_marker(self, marker, offset=0, timeout=15.0, context="com2_wait"):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self._check_alive(context)
            self._check_serial_fatal(self.read_serial_text(), context)
            text = self.read_com2_text(offset=offset)
            if marker in text:
                return text
            time.sleep(0.05)
        self._check_alive(context)
        raise StepTimeoutError(
            "timed out after %.1fs waiting for COM2 marker %r (%s)"
            % (timeout, marker, context)
        )

    def read_stderr_text(self):
        try:
            with open(self.stderr_path, "rb") as f:
                return f.read().decode("utf-8", "replace").strip()
        except FileNotFoundError:
            return ""

    def _check_alive(self, context):
        if self.proc is None:
            raise QemuEarlyExitError("QEMU process was not started (%s)" % context)
        rc = self.proc.poll()
        if rc is not None:
            err = self.read_stderr_text()
            detail = " (stderr: %s)" % err if err else ""
            raise QemuEarlyExitError(
                "QEMU exited early with code %d during %s%s" % (rc, context, detail)
            )

    def _check_serial_fatal(self, text, context):
        for bad in SERIAL_FATAL_MARKERS:
            if bad in text:
                raise KernelCrashError(
                    "fatal serial marker %r detected during %s" % (bad, context)
                )

    def _qmp_recv(self, timeout=5.0):
        if self._qmp_sock is None or self._qmp_fp is None:
            raise QemuEarlyExitError("QMP socket is not connected")
        self._qmp_sock.settimeout(timeout)
        while True:
            try:
                line = self._qmp_fp.readline()
            except socket.timeout as exc:
                raise StepTimeoutError("QMP response timed out") from exc
            except OSError as exc:
                self._check_alive("QMP receive")
                raise QemuEarlyExitError("QMP socket error: %s" % exc) from exc
            if not line:
                self._check_alive("QMP EOF")
                raise QemuEarlyExitError("QMP connection closed unexpectedly")
            obj = json.loads(line.decode("utf-8", "replace"))
            if "event" in obj:
                continue
            return obj

    def _qmp_cmd(self, execute, arguments=None, timeout=5.0):
        req = {"execute": execute}
        if arguments is not None:
            req["arguments"] = arguments
        payload = (json.dumps(req) + "\n").encode("utf-8")
        try:
            self._qmp_fp.write(payload)
        except OSError as exc:
            self._check_alive("QMP send %s" % execute)
            raise QemuEarlyExitError("QMP write failed: %s" % exc) from exc
        resp = self._qmp_recv(timeout=timeout)
        if "error" in resp:
            raise TestHarnessError("QMP %s error: %s" % (execute, resp["error"]))
        return resp

    def _qmp_connect(self, deadline):
        while time.monotonic() < deadline:
            self._check_alive("QMP socket wait")
            if os.path.exists(self.qmp_path):
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                try:
                    sock.connect(self.qmp_path)
                    self._qmp_sock = sock
                    self._qmp_fp = sock.makefile("rwb", buffering=0)
                    _greeting = self._qmp_recv(timeout=5.0)
                    self._qmp_cmd("qmp_capabilities", timeout=5.0)
                    return
                except OSError:
                    sock.close()
            time.sleep(0.05)
        self._check_alive("QMP connect timeout")
        raise BootTimeoutError("timed out waiting for QEMU QMP socket")

    def dump_vga_text(self, size=4000):
        """Capture VGA text RAM from 0xb8000 via QMP pmemsave."""
        if self._qmp_sock is None or self.proc is None or self.proc.poll() is not None:
            return self.last_vga_text
        try:
            self._qmp_cmd(
                "pmemsave",
                {"val": 0xB8000, "size": size, "filename": self.vga_bin_path},
                timeout=3.0,
            )
            with open(self.vga_bin_path, "rb") as f:
                raw = f.read()
        except Exception:
            return self.last_vga_text

        chars = [
            chr(raw[i]) if 32 <= raw[i] < 127 else " "
            for i in range(0, len(raw), 2)
        ]
        joined = "".join(chars)
        lines = []
        for row in range(len(joined) // 80):
            line = joined[row * 80 : (row + 1) * 80].rstrip()
            if line:
                lines.append("R%03d: %s" % (row, line))
        text = "\n".join(lines)
        self.last_vga_text = text
        return text

    def check_vga_clean(self, context="vga_check"):
        vga = self.dump_vga_text(size=32768)
        for bad in VGA_FATAL_MARKERS:
            if bad in vga:
                raise KernelCrashError(
                    "fatal VGA marker %r detected during %s" % (bad, context)
                )
        return vga

    def send_line(self, line):
        self._record("SEND: %s" % line)
        for ch in line:
            self._check_alive("send_line")
            key = char_to_sendkey(ch)
            self._qmp_cmd(
                "human-monitor-command",
                {"command-line": "sendkey %s %d" % (key, self.key_hold_ms)},
                timeout=5.0,
            )
            time.sleep(self.key_delay)
        self._check_alive("send_line ret")
        self._qmp_cmd(
            "human-monitor-command",
            {"command-line": "sendkey ret %d" % self.key_hold_ms},
            timeout=5.0,
        )
        time.sleep(self.key_delay)

    def wait_for_serial_marker(self, marker, offset=0, timeout=20.0, context="wait"):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self._check_alive(context)
            text = self.read_serial_text(offset=offset)
            self._check_serial_fatal(text, context)
            if marker in text:
                return text
            time.sleep(0.05)

        self._check_alive(context)
        text = self.read_serial_text(offset=offset)
        self._check_serial_fatal(text, context)
        if not self.read_serial_bytes().strip():
            raise EmptySerialLogError(
                "serial log is empty while waiting for %r (%s)" % (marker, context)
            )
        raise StepTimeoutError(
            "timed out after %.1fs waiting for marker %r (%s)"
            % (timeout, marker, context)
        )

    def start(self):
        cmd = self._build_cmd()
        self.started_at = time.monotonic()
        self._record("START: %s" % " ".join(cmd))
        self._stderr_fp = open(self.stderr_path, "wb")
        self.proc = subprocess.Popen(
            cmd,
            stdout=subprocess.DEVNULL,
            stderr=self._stderr_fp,
        )

    def boot_and_wait_shell(
        self,
        timeout=45.0,
        serial_marker=DEFAULT_SERIAL_MARKER,
        check_shell_ready=True,
    ):
        self.start()
        deadline = self.started_at + timeout

        if self.com1_duplex:
            self._com1_chan = _SerialUnixChannel(self.com1_sock_path, self.serial_path)
            self._com1_chan.connect(deadline, self._check_alive)
        if self.enable_com2:
            self._com2_chan = _SerialUnixChannel(self.com2_sock_path, self.com2_path)
            self._com2_chan.connect(deadline, self._check_alive)

        self._qmp_connect(deadline)
        self._record("QMP connected")

        weak_seen = None
        booted = False
        while time.monotonic() < deadline:
            self._check_alive("boot")
            text = self.read_serial_text()
            self._check_serial_fatal(text, "boot")
            if serial_marker in text:
                booted = True
                break
            if weak_seen is None:
                for cand in WEAK_SERIAL_MARKERS:
                    if cand in text:
                        weak_seen = cand
                        break
            time.sleep(0.05)

        if not booted:
            self._check_alive("boot timeout")
            text = self.read_serial_text()
            self._check_serial_fatal(text, "boot timeout")
            if not text.strip():
                raise EmptySerialLogError(
                    "serial log is empty after %.1fs; kernel did not log to COM1"
                    % (time.monotonic() - self.started_at)
                )
            extra = ""
            if weak_seen:
                extra = " (saw %r but ring-3 hand-off did not complete)" % weak_seen
            raise BootTimeoutError(
                "shell marker %r not seen within %.1fs%s"
                % (serial_marker, timeout, extra)
            )

        self._record("Serial boot marker seen: %s" % serial_marker)

        if not check_shell_ready:
            return time.monotonic() - self.started_at

        # Wait for VGA shell prompt before typing (avoids blind fixed sleep).
        prompt_deadline = min(deadline, time.monotonic() + 10.0)
        prompt_seen = False
        while time.monotonic() < prompt_deadline:
            self._check_alive("vga prompt wait")
            vga = self.dump_vga_text(size=4000)
            for bad in VGA_FATAL_MARKERS:
                if bad in vga:
                    raise KernelCrashError(
                        "fatal VGA marker %r detected before shell prompt" % bad
                    )
            if "[root" in vga:
                prompt_seen = True
                break
            time.sleep(0.05)

        if not prompt_seen:
            raise BootTimeoutError(
                "shell prompt '[root' did not appear on VGA within timeout"
            )
        self._record("VGA shell prompt detected")

        # Live shell readiness handshake over keyboard -> sh -> /bin/echo -> COM1.
        nonce = secrets.token_hex(3)
        ready_tok = "@RDY_%s@" % nonce
        last_err = None
        for attempt in range(2):
            rem = deadline - time.monotonic()
            if rem <= 0.2:
                break
            off = len(self.read_serial_bytes())
            self.send_line("echo %s > /dev/com1" % ready_tok)
            try:
                self.wait_for_serial_marker(
                    ready_tok,
                    offset=off,
                    timeout=min(6.0, rem),
                    context="shell readiness handshake (attempt %d)" % (attempt + 1),
                )
                self._record("Shell readiness handshake OK (%s)" % ready_tok)
                return time.monotonic() - self.started_at
            except StepTimeoutError as exc:
                last_err = exc
        raise BootTimeoutError(
            "shell did not respond to readiness handshake: %s" % last_err
        )

    def _next_tag(self, prefix):
        self._step_seq += 1
        return "@%s%d_%s@" % (prefix, self._step_seq, secrets.token_hex(2))

    def run_command_capture(self, cmd, step_name, timeout=20.0):
        """Run a shell command with stdout redirected to /dev/com1 and return clean stdout."""
        btag = self._next_tag("B")
        etag = self._next_tag("E")
        self._record("STEP %s (capture): %s" % (step_name, cmd))

        off = len(self.read_serial_bytes())
        self.send_line("echo %s > /dev/com1" % btag)
        self.wait_for_serial_marker(
            btag, offset=off, timeout=timeout, context="%s begin marker" % step_name
        )

        # Record offset right after btag appears so we capture strictly this step.
        full_before = self.read_serial_text(offset=off)
        b_idx = full_before.index(btag) + len(btag)

        self.send_line("%s > /dev/com1" % cmd)
        self.send_line("echo %s > /dev/com1" % etag)

        full_after = self.wait_for_serial_marker(
            etag, offset=off, timeout=timeout, context="%s end marker" % step_name
        )
        e_idx = full_after.index(etag, b_idx)
        between = full_after[b_idx:e_idx]
        if between.startswith("\r\n"):
            between = between[2:]
        elif between.startswith("\n"):
            between = between[1:]
        cleaned = strip_kernel_logs(between)
        self._record("STEP %s OK (captured %d bytes)" % (step_name, len(cleaned)))
        return cleaned

    def run_command_done(self, cmd, step_name, timeout=20.0, wait_serial=None):
        """Run a shell command (e.g. with its own redirection) and wait for completion."""
        dtag = self._next_tag("D")
        self._record("STEP %s (done): %s" % (step_name, cmd))

        off = len(self.read_serial_bytes())
        self.send_line(cmd)
        if wait_serial:
            self.wait_for_serial_marker(
                wait_serial,
                offset=off,
                timeout=timeout,
                context="%s kernel/serial marker %r" % (step_name, wait_serial),
            )
        self.send_line("echo %s > /dev/com1" % dtag)
        seg = self.wait_for_serial_marker(
            dtag, offset=off, timeout=timeout, context="%s done marker" % step_name
        )
        self._record("STEP %s OK" % step_name)
        return seg

    def run_regtest_suite(self, suite, expected_cases, timeout=45.0):
        """Run `/bin/regtest <suite> > /dev/com1` and verify all cases pass."""
        self._record("STEP regtest_%s: /bin/regtest %s" % (suite, suite))
        off = len(self.read_serial_bytes())
        self.send_line("/bin/regtest %s > /dev/com1" % suite)

        summary_re = re.compile(
            r"@@SUITE_SUMMARY:%s:(\d+):(\d+)@@" % re.escape(suite)
        )
        deadline = time.monotonic() + timeout
        seg = ""
        m = None
        while time.monotonic() < deadline:
            self._check_alive("regtest %s" % suite)
            seg = self.read_serial_text(offset=off)
            self._check_serial_fatal(seg, "regtest %s" % suite)
            m = summary_re.search(seg)
            if m:
                break
            time.sleep(0.05)

        if not m:
            self._check_alive("regtest %s timeout" % suite)
            raise StepTimeoutError(
                "regtest %s did not emit @@SUITE_SUMMARY@@ within %.1fs"
                % (suite, timeout)
            )

        passed = int(m.group(1))
        failed = int(m.group(2))
        case_pass = dict(re.findall(r"@@CASE_PASS:([^:]+):([^@]*)@@", seg))
        case_fail = dict(re.findall(r"@@CASE_FAIL:([^:]+):([^@]*)@@", seg))

        if failed != 0 or case_fail:
            raise AssertionMismatchError(
                "regtest %s reported failures (passed=%d failed=%d): %s"
                % (suite, passed, failed, case_fail)
            )
        missing = [c for c in expected_cases if c not in case_pass]
        if missing:
            raise AssertionMismatchError(
                "regtest %s missing expected passing cases: %s (saw: %s)"
                % (suite, missing, sorted(case_pass.keys()))
            )
        if passed != len(expected_cases):
            raise AssertionMismatchError(
                "regtest %s passed count %d != expected %d"
                % (suite, passed, len(expected_cases))
            )

        self._record(
            "STEP regtest_%s OK (%d/%d passed)" % (suite, passed, len(expected_cases))
        )
        return case_pass

    def preserve_diagnostics(self, diag_root, label, reason):
        """Persist serial log, VGA dump, QEMU stderr, and step transcript on failure."""
        ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        out_dir = os.path.join(diag_root, "%s-%s-%d" % (label, ts, os.getpid()))
        os.makedirs(out_dir, exist_ok=True)

        vga = self.dump_vga_text(size=32768)
        with open(os.path.join(out_dir, "vga.txt"), "w", encoding="utf-8") as f:
            f.write(vga + "\n")

        if os.path.exists(self.serial_path):
            shutil.copyfile(self.serial_path, os.path.join(out_dir, "serial.log"))
        if os.path.exists(self.com2_path):
            shutil.copyfile(self.com2_path, os.path.join(out_dir, "com2.log"))
        if os.path.exists(self.stderr_path):
            shutil.copyfile(self.stderr_path, os.path.join(out_dir, "qemu_stderr.log"))

        with open(os.path.join(out_dir, "summary.txt"), "w", encoding="utf-8") as f:
            f.write("Session: %s\n" % self.name)
            f.write("Reason: %s\n" % reason)
            f.write("Steps:\n")
            for entry in self.steps_log:
                f.write("  %s\n" % entry)

        return out_dir

    def shutdown_clean(self):
        """Ask QEMU to quit cleanly over QMP and reap the process."""
        if self.proc is None:
            return
        if self.proc.poll() is None:
            if self._qmp_sock is not None and self._qmp_fp is not None:
                try:
                    self._qmp_cmd("quit", timeout=2.0)
                except Exception:
                    pass
                try:
                    self.proc.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    pass
            if self.proc.poll() is None:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=3.0)

    def close(self):
        try:
            self.shutdown_clean()
        finally:
            if self._com1_chan is not None:
                self._com1_chan.close()
                self._com1_chan = None
            if self._com2_chan is not None:
                self._com2_chan.close()
                self._com2_chan = None
            if self._qmp_fp is not None:
                try:
                    self._qmp_fp.close()
                except Exception:
                    pass
                self._qmp_fp = None
            if self._qmp_sock is not None:
                try:
                    self._qmp_sock.close()
                except Exception:
                    pass
                self._qmp_sock = None
            if self._stderr_fp is not None:
                try:
                    self._stderr_fp.close()
                except Exception:
                    pass
                self._stderr_fp = None
            if self.session_dir and os.path.isdir(self.session_dir):
                shutil.rmtree(self.session_dir, ignore_errors=True)
                self.session_dir = None

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        self.close()
        return False


def print_failure_summary(suite_name, exc, session, diag_dir=None):
    print("FAIL [%s]: %s: %s" % (suite_name, type(exc).__name__, exc))
    if diag_dir:
        print("       diagnostics saved to: %s" % diag_dir)
    if session is not None:
        err = session.read_stderr_text()
        if err:
            print("       qemu stderr: %s" % err.splitlines()[-1])
        serial = session.read_serial_text()
        lines = [ln for ln in serial.splitlines() if ln.strip()]
        if lines:
            print("       last serial lines:")
            for ln in lines[-12:]:
                print("         " + ln)
        else:
            print("       serial log is empty")
