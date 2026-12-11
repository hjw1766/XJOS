"""Guest file-system check: boot, run a small shell script over the monitor,
then report whether anything crashed.

Usage: python3 tools/fscheck.py [--build DIR]
"""
import argparse
import os
import socket
import subprocess
import tempfile
import time

KEYMAP = {" ": "spc", "/": "slash", ".": "dot", "-": "minus", ">": "shift-dot",
          "|": "shift-backslash"}
PORT = 5789


def send(sock, script):
    for line in script:
        for ch in line:
            sock.sendall(("sendkey %s\n" % KEYMAP.get(ch, ch)).encode())
            time.sleep(0.06)
        sock.sendall(b"sendkey ret\n")
        time.sleep(0.7)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default=os.environ.get("BUILD_DIR", "build"))
    ap.add_argument("--timeout", type=float, default=120)
    args = ap.parse_args()

    serial = tempfile.NamedTemporaryFile(delete=False, suffix=".log").name
    cmd = ["qemu-system-i386", "-m", "32M", "-display", "none", "-no-reboot",
           "-drive", "file=%s/master.img,if=ide,index=0,media=disk,format=raw" % args.build,
           "-drive", "file=%s/slave.img,if=ide,index=1,media=disk,format=raw" % args.build,
           "-boot", "c", "-serial", "file:" + serial,
           "-monitor", "tcp:127.0.0.1:%d,server,nowait" % PORT]

    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    dead = time.time() + args.timeout
    try:
        sock = None
        for _ in range(600):
            try:
                sock = socket.create_connection(("127.0.0.1", PORT), timeout=1)
                break
            except OSError:
                if time.time() > dead:
                    break
                time.sleep(0.1)
        if sock is None:
            raise SystemExit("FAIL: no monitor socket")
        while time.time() < dead:
            if "execve jump user /bin/sh" in open(serial, "rb").read().decode("utf-8", "ignore"):
                break
            time.sleep(0.1)
        time.sleep(1.5)
        send(sock, ["echo hi > /mnt/x", "cat /mnt/x", "ls /mnt", "rm /mnt/x",
                    "mkdir /mnt/d", "ls /mnt", "rmdir /mnt/d",
                    "echo keep > /mnt/y", "sync"])
        time.sleep(2)
        sock.sendall(b"quit\n")
        time.sleep(2)
    finally:
        if proc.poll() is None:
            proc.kill()
        proc.wait()

    log = open(serial, "rb").read().decode("utf-8", "ignore")
    bad = [m for m in ("Segmentation Fault", "assertion failed", "panic") if m in log]
    print("FAIL: %s" % bad[0] if bad else "PASS: guest file-system script ran")
    return 1 if bad else 0


raise SystemExit(main())
