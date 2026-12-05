#!/usr/bin/env python3
"""Milestone 1 PTY test: genuine Termux vim in interactive mode inside the
namespace backend — validates PTY handling, terminal resize (SIGWINCH),
interactive UI, vimrc sourcing, and clean exit."""
import os, pty, sys, time, fcntl, termios, struct, signal, subprocess

R = "/home/z/my-project/work/termux-docker/rootfs"
WS = "/home/z/my-project"
OUT = WS + "/work/m1"

def build_setup(cmd: str) -> str:
    return f'''
set -u
mount --rbind {WS} {R}/host
mount --rbind /proc {R}/proc
mount --rbind /dev {R}/dev
PREFIX=/data/data/com.termux/files/usr
exec env PATH=$PREFIX/bin HOME=/data/data/com.termux/files/home \\
  TMPDIR=$PREFIX/tmp TERM=xterm-256color /usr/sbin/chroot {R} \\
  $PREFIX/bin/bash -c "{cmd}"
'''

def main():
    master, slave = pty.openpty()
    # 80x24 initial size
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
    proc = subprocess.Popen(
        ["unshare", "--user", "--map-root-user", "--mount", "--", "bash", "-c",
         build_setup("vim /host/work/m1/ptyfile.txt")],
        stdin=slave, stdout=slave, stderr=slave, close_fds=True)
    os.close(slave)
    fcntl.fcntl(master, fcntl.F_SETFL, fcntl.fcntl(master, fcntl.F_GETFL) | os.O_NONBLOCK)

    buf = b""
    deadline = time.time() + 25
    seen_ui = False
    resize_done = False
    alive_after_resize = None
    while time.time() < deadline:
        if proc.poll() is not None:
            break
        try:
            data = os.read(master, 65536)
            if data:
                buf += data
        except (BlockingIOError, OSError):
            data = b""
        if not seen_ui and (b"~" in buf or b"ptyfile" in buf or b"INSERT" in buf or b'"' in buf):
            seen_ui = True
            # resize the terminal: vim must survive SIGWINCH
            fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
            resize_done = True
            time.sleep(0.8)
            alive_after_resize = proc.poll() is None
            os.write(master, b":call writefile([string(exists('g:termux_runtime_config_marker'))], '/host/work/m1/pty_config.marker')\r")
            time.sleep(0.8)
            os.write(master, b":q!\r")
        time.sleep(0.1)
    else:
        pass
    try:
        rc = proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill(); rc = None

    results = {
        "vim-ui-rendered (PTY interactive)": seen_ui,
        "terminal-resize-survived": bool(resize_done and alive_after_resize),
        "clean-exit-code": rc,
    }
    marker_path = OUT + "/pty_config.marker"
    results["vimrc-sourced-in-interactive"] = (
        os.path.exists(marker_path) and open(marker_path).read().strip() == "1")
    for k, v in results.items():
        print(f"{k}: {v}")
    print("PTY-TEST", "PASS" if (seen_ui and rc == 0 and results["vimrc-sourced-in-interactive"]) else "FAIL")

if __name__ == "__main__":
    main()
