#!/usr/bin/env python3
"""Interactive PTY tests for the microVM exec backend.

Runs run-microvm.py attached to a real host PTY (auto PTY mode): verifies a
guest controlling terminal, interactive input, Ctrl+C delivery as SIGINT with
trap/exit propagation, and terminal resize (SIGWINCH -> resize marker ->
guest TIOCSWINSZ)."""
import argparse
import fcntl
import os
import pty
import select
import signal
import struct
import subprocess
import sys
import termios
import time


def set_size(fd, rows, cols):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))


class PtySession:
    def __init__(self, cmd, rows=24, cols=80):
        self.master, slave = pty.openpty()
        set_size(slave, rows, cols)
        self.proc = subprocess.Popen(cmd, stdin=slave, stdout=slave, stderr=slave,
                                     env=dict(os.environ), close_fds=True)
        os.close(slave)
        self.buf = b""

    def pump(self, needle, timeout=20.0):
        end = time.time() + timeout
        while time.time() < end:
            if needle in self.buf:
                return True
            r, _, _ = select.select([self.master], [], [], 0.1)
            if r:
                try:
                    data = os.read(self.master, 4096)
                except OSError:
                    data = b""
                if not data:
                    break
                self.buf += data
                continue
            if self.proc.poll() is not None:
                break
        return needle in self.buf

    def write(self, data):
        os.write(self.master, data)

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        try:
            os.close(self.master)
        except OSError:
            pass


def runner_cmd(args, guest_script):
    return [sys.executable, args.runner, "--image", args.image,
            "--rootfs-image", args.rootfs_image, "--timeout", "60",
            "--", "bash", "-c", guest_script]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--runner", required=True)
    ap.add_argument("--image", required=True)
    ap.add_argument("--rootfs-image", required=True)
    args = ap.parse_args()
    failed = 0
    passed = 0

    # 1. controlling tty, interactive input, Ctrl+C -> SIGINT/trap/exit 42.
    script1 = ("echo PTY_READY; if [ -t 0 ] && [ -t 1 ]; then echo TTY_OK; fi; "
               "echo \"size=$(stty size)\"; read -r line; echo \"GOT:$line\"; "
               "trap 'echo GOTINT; exit 42' INT; echo SLEEP; sleep 30")
    sess = PtySession(runner_cmd(args, script1), 24, 80)
    try:
        ok = (sess.pump(b"PTY_READY") and sess.pump(b"TTY_OK") and
              sess.pump(b"size=24 80"))
        time.sleep(0.3)
        sess.write(b"hello-pty\n")
        ok = ok and sess.pump(b"GOT:hello-pty")
        ok = ok and sess.pump(b"SLEEP")
        time.sleep(0.2)
        sess.write(b"\x03")
        ok = ok and sess.pump(b"GOTINT")
        try:
            rc = sess.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            rc = None
        if ok and rc == 42:
            print("PASS: microVM PTY interactive tty/input/Ctrl+C SIGINT (exit 42)")
            passed += 1
        else:
            print(f"FAIL: microVM PTY interactive (ok={ok} rc={rc} tail={sess.buf[-300:]!r})")
            failed += 1
    finally:
        sess.close()

    # 2. terminal resize via host SIGWINCH -> guest PTY winsize + WINCH.
    script2 = ("echo PTY_READY; echo \"size=$(stty size)\"; "
               "trap 'echo RESIZED $(stty size)' WINCH; sleep 4; echo DONE")
    sess = PtySession(runner_cmd(args, script2), 24, 80)
    try:
        ok = sess.pump(b"PTY_READY") and sess.pump(b"size=24 80")
        time.sleep(0.4)
        set_size(sess.master, 40, 120)
        sess.proc.send_signal(signal.SIGWINCH)
        ok = ok and sess.pump(b"RESIZED 40 120", timeout=8)
        ok = ok and sess.pump(b"DONE", timeout=8)
        try:
            rc = sess.proc.wait(timeout=8)
        except subprocess.TimeoutExpired:
            rc = None
        if ok and rc == 0:
            print("PASS: microVM PTY terminal resize propagates SIGWINCH/winsize (40x120)")
            passed += 1
        else:
            print(f"FAIL: microVM PTY resize (ok={ok} rc={rc} tail={sess.buf[-300:]!r})")
            failed += 1
    finally:
        sess.close()

    print(f"microVM PTY tests: {passed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
