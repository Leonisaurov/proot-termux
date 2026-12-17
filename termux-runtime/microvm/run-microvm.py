#!/usr/bin/env python3
"""Boot the minimal Termux Runtime microVM image with QEMU.

Two modes:
  * smoke (default): verify real SELinux enforcing in untrusted_app_27.
  * exec (--rootfs DIR -- command args...): run an arbitrary command inside
    the Termux Bionic rootfs under real SELinux enforcing with argv/env/cwd,
    stdin/stdout/stderr capture, exit status and timeout cleanup.

Uses KVM when available; if only TCG is available, reports that explicitly as
a HOST_LIMITATION (functional smoke/exec, not a performance result)."""
import argparse
import json
import os
import select
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time

PREFIX = "/data/data/com.termux/files/usr"
HOME = "/data/data/com.termux/files/home"
REQ_MAGIC = b"TRREQ1\0\0"


def kvm_available():
    return os.access("/dev/kvm", os.R_OK | os.W_OK)


def qemu_base(image, mode):
    kernel = os.path.join(image, "bzImage")
    initrd = os.path.join(image, "initrd.gz")
    if not (os.path.isfile(kernel) and os.path.isfile(initrd)):
        return None, None, "missing bzImage or initrd.gz"
    qemu = shutil.which("qemu-system-x86_64")
    if not qemu:
        return None, None, "qemu-system-x86_64 not found"
    accel = ("kvm" if kvm_available() else "tcg") if mode == "auto" else mode
    if accel == "kvm" and not kvm_available():
        return None, None, "KVM requested but /dev/kvm is unavailable"
    cmd = [qemu, "-nodefaults", "-no-reboot", "-no-user-config", "-display", "none",
           "-monitor", "none", "-serial", "stdio", "-m", "128M", "-smp", "1",
           "-kernel", kernel, "-initrd", initrd]
    if accel == "kvm":
        cmd += ["-enable-kvm", "-cpu", "host"]
    else:
        cmd += ["-accel", "tcg,thread=single", "-cpu", "max"]
    return cmd, accel, None


def run_smoke(args):
    cmd, accel, error = qemu_base(args.image, args.mode)
    if error:
        print(json.dumps({"ok": False, "error": error}))
        return 2
    cmd += ["-append", "console=ttyS0 rdinit=/init panic=-1 quiet selinux=1 enforcing=0"]
    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            stdin=subprocess.DEVNULL)
    buf = b""
    marker_seen = False
    timed_out = False
    try:
        while True:
            if time.monotonic() - t0 > args.timeout:
                timed_out = True
                break
            r, _, _ = select.select([proc.stdout], [], [], 0.2)
            if r:
                chunk = os.read(proc.stdout.fileno(), 4096)
                if not chunk:
                    break
                buf += chunk
                text_so_far = buf.decode("utf-8", errors="replace")
                markers = [m for m in (args.marker, "MICROVM_ERROR ", "MICROVM_CHAIN_BAD ")
                           if m in text_so_far]
                if markers:
                    m = markers[0]
                    after = text_so_far.split(m, 1)[1]
                    if "\n" in after:
                        marker_seen = args.marker in text_so_far
                        time.sleep(0.1)
                        break
            if proc.poll() is not None:
                try:
                    buf += os.read(proc.stdout.fileno(), 65536)
                except OSError:
                    pass
                break
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=2)
    boot_ms = round((time.monotonic() - t0) * 1000, 1)
    text = buf.decode("utf-8", errors="replace")
    lines = text.splitlines()
    result_line = next((l for l in lines if args.marker in l), None)
    ctx_line = next((l for l in lines if "MICROVM_APP_CONTEXT" in l), None)
    init_line = next((l for l in lines if "MICROVM_STAGE2" in l), None)
    ok = (marker_seen and result_line is not None and "ok=1" in result_line
          and ctx_line is not None
          and "u:r:untrusted_app_27:s0:c1,c256,c512,c768" in ctx_line
          and init_line is not None and "u:r:init:s0" in init_line)
    out = {
        "ok": ok,
        "accel": accel,
        "boot_ms": boot_ms,
        "timed_out": timed_out,
        "kvm_available": kvm_available(),
        "host_limitation": None if accel == "kvm" else "KVM unavailable: TCG functional smoke only (no performance claim)",
        "result_line": result_line,
        "context_line": ctx_line,
        "init_line": init_line,
        "serial_tail": lines[-25:],
    }
    if args.json_out:
        with open(args.json_out, "w") as fh:
            json.dump(out, fh, indent=2, sort_keys=True)
            fh.write("\n")
    serial_path = os.path.join(args.image, "serial.log")
    try:
        with open(serial_path, "w") as fh:
            fh.write(text)
    except OSError:
        pass
    out["serial_log"] = serial_path
    print(json.dumps(out, indent=2, sort_keys=True))
    return 0 if ok else 1


def write_file_mode(path, data, mode=0o666):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, mode)
    try:
        os.write(fd, data)
    finally:
        os.close(fd)
    os.chmod(path, mode)


def build_request(argv, envp, cwd):
    def u32(n):
        return struct.pack("<I", n)
    out = bytearray(REQ_MAGIC)
    out += u32(len(argv)) + u32(len(envp))
    for item in argv:
        b = os.fsencode(item)
        out += u32(len(b)) + b
    for item in envp:
        b = item.encode("utf-8", "surrogateescape")
        out += u32(len(b)) + b
    b = os.fsencode(cwd)
    out += u32(len(b)) + b
    return bytes(out)


def parse_kv_lines(text):
    out = {}
    for line in text.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def run_exec(args):
    if not args.rootfs:
        print("microVM exec mode requires --rootfs DIR", file=sys.stderr)
        return 2
    rootfs = os.path.abspath(args.rootfs)
    if not os.path.isfile(os.path.join(rootfs, "system", "bin", "linker64")) and \
       not os.path.islink(os.path.join(rootfs, "system", "bin", "linker64")):
        print(f"microVM rootfs missing /system/bin/linker64: {rootfs}", file=sys.stderr)
        return 2
    if "," in rootfs:
        print("microVM rootfs path must not contain commas (QEMU 9p option syntax)", file=sys.stderr)
        return 2
    # The rootfs share is mounted read-only; ensure the empty mountpoints the
    # init uses already exist in the provisioned rootfs (idempotent; no user
    # files are modified).
    for rel in ("tmp", "home", "proc", "dev", "sys", "run",
                "data/data/com.termux/files/home",
                "data/data/com.termux/files/usr/tmp"):
        try:
            os.makedirs(os.path.join(rootfs, rel), exist_ok=True)
        except OSError as exc:
            print(f"microVM rootfs mountpoint {rel}: {exc}", file=sys.stderr)
            return 2
    cmd, accel, error = qemu_base(args.image, args.mode)
    if error:
        print(json.dumps({"ok": False, "error": error}), file=sys.stderr)
        return 2

    command = list(args.command)
    if command and command[0] == "--":
        command = command[1:]
    if not command:
        print("microVM exec mode requires a command", file=sys.stderr)
        return 2

    env = {
        "PATH": PREFIX + "/bin",
        "HOME": HOME,
        "TMPDIR": PREFIX + "/tmp",
        "PREFIX": PREFIX,
        "SHELL": PREFIX + "/bin/bash",
        "TERM": os.environ.get("TERM", "xterm-256color"),
        "LANG": os.environ.get("LANG", "C.UTF-8"),
    }
    for item in args.env or []:
        if "=" not in item:
            print(f"--env expects KEY=VALUE: {item}", file=sys.stderr)
            return 2
        k, v = item.split("=", 1)
        env[k] = v
    envp = [f"{k}={v}" for k, v in env.items()]
    cwd = args.cwd or HOME

    if args.stdin_file:
        try:
            with open(args.stdin_file, "rb") as fh:
                stdin_data = fh.read()
        except OSError as exc:
            print(f"cannot read --stdin-file: {exc}", file=sys.stderr)
            return 2
    elif not sys.stdin.isatty():
        stdin_data = sys.stdin.buffer.read()
    else:
        stdin_data = b""

    base_tmp = os.environ.get("TMPDIR") or "/tmp/opencode"
    if not os.path.isdir(base_tmp):
        base_tmp = tempfile.gettempdir()
    ctl_dir = tempfile.mkdtemp(prefix="trvm-ctl-", dir=base_tmp)
    os.chmod(ctl_dir, 0o777)  # guest uid 10001 must traverse the 9p share
    try:
        for name, data in (("trvm-request", build_request(command, envp, cwd)),
                           ("trvm-stdin", stdin_data),
                           ("trvm-stdout", b""),
                           ("trvm-stderr", b""),
                           ("trvm-result", b"")):
            write_file_mode(os.path.join(ctl_dir, name), data)

        cmd += [
            "-virtfs", f"local,path={rootfs},mount_tag=rootfs,security_model=none,readonly=on,multidevs=remap",
            "-virtfs", f"local,path={ctl_dir},mount_tag=ctl,security_model=none,multidevs=remap",
            "-append", (f"console=ttyS0 rdinit=/init panic=-1 quiet selinux=1 enforcing=0 "
                         f"termux.mode=exec termux.hostuid={os.getuid()} termux.hostgid={os.getgid()}"),
        ]
        t0 = time.monotonic()
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                stdin=subprocess.DEVNULL)
        chunks = []

        def reader():
            try:
                while True:
                    data = proc.stdout.read(4096)
                    if not data:
                        break
                    chunks.append(data)
            except Exception:
                pass

        thread = threading.Thread(target=reader, daemon=True)
        thread.start()
        result_path = os.path.join(ctl_dir, "trvm-result")
        timed_out = False
        done = False
        deadline = t0 + args.timeout
        while True:
            try:
                with open(result_path, "rb") as fh:
                    content = fh.read()
            except OSError:
                content = b""
            if b"done=1" in content:
                done = True
                break
            if time.monotonic() > deadline:
                timed_out = True
                break
            if proc.poll() is not None:
                # Drain briefly; a done marker may have been written just before exit.
                time.sleep(0.05)
                try:
                    with open(result_path, "rb") as fh:
                        content = fh.read()
                except OSError:
                    content = b""
                done = b"done=1" in content
                break
            time.sleep(0.005)
        if done:
            # Let init log the post-child enforcing state before terminating QEMU.
            enforce_deadline = time.monotonic() + 1.0
            while time.monotonic() < enforce_deadline:
                if b"MICROVM_ENFORCE" in b"".join(chunks):
                    break
                time.sleep(0.01)
            time.sleep(0.02)
        boot_ms = round((time.monotonic() - t0) * 1000, 1)
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=2)
        thread.join(timeout=1.0)
        serial = b"".join(chunks).decode("utf-8", errors="replace")
        try:
            with open(result_path, "rb") as fh:
                result_raw = fh.read()
        except OSError:
            result_raw = b""
        result = parse_kv_lines(result_raw.decode("utf-8", errors="replace"))
        stdout_data = b""
        stderr_data = b""
        try:
            with open(os.path.join(ctl_dir, "trvm-stdout"), "rb") as fh:
                stdout_data = fh.read()
            with open(os.path.join(ctl_dir, "trvm-stderr"), "rb") as fh:
                stderr_data = fh.read()
        except OSError:
            pass
        lines = serial.splitlines()
        enforce_line = next((l for l in lines if "MICROVM_ENFORCE" in l), None)
        context_line = next((l for l in lines if "MICROVM_APP_CONTEXT" in l), None)
        error_line = next((l for l in lines if "MICROVM_ERROR" in l or "MICROVM_CHAIN_BAD" in l), None)
        enforce_val = result.get("enforce")
        if enforce_line and "value=" in enforce_line:
            enforce_val = enforce_line.split("value=", 1)[1].split()[0]
        result_context = result.get("context")
        context_ok = bool(result_context and result_context.startswith("u:r:untrusted_app_27:s0:"))
        enforce_ok = enforce_val == "1"
        selinux_ok = context_ok and enforce_ok
        ok = done and not timed_out and selinux_ok
        try:
            exit_code = int(result.get("exit", "-1"))
        except ValueError:
            exit_code = -1
        try:
            sig = int(result.get("signal", "0"))
        except ValueError:
            sig = 0
        meta = {
            "ok": ok,
            "mode": "exec",
            "accel": accel,
            "boot_ms": boot_ms,
            "timed_out": timed_out,
            "done": done,
            "kvm_available": kvm_available(),
            "host_limitation": None if accel == "kvm" else "KVM unavailable: TCG functional execution only (no performance claim)",
            "context": result_context,
            "context_check_ok": context_ok,
            "enforce": enforce_val,
            "enforce_check_ok": enforce_ok,
            "selinux_enforcing_verified": selinux_ok,
            "exit_code": exit_code,
            "signal": sig,
            "errno": result.get("errno"),
            "stdout_bytes": len(stdout_data),
            "stderr_bytes": len(stderr_data),
            "command": command,
            "cwd": cwd,
            "error_line": error_line,
            "context_line": context_line,
            "serial_tail": lines[-20:],
        }
        if args.json_out:
            with open(args.json_out, "w") as fh:
                json.dump(meta, fh, indent=2, sort_keys=True)
                fh.write("\n")
        if args.verbose:
            print(f"microvm-exec: ok={ok} accel={accel} boot_ms={boot_ms} "
                  f"context={result_context} enforce={enforce_val} "
                  f"exit={exit_code} signal={sig}", file=sys.stderr)
        sys.stdout.buffer.write(stdout_data)
        sys.stdout.buffer.flush()
        sys.stderr.buffer.write(stderr_data)
        sys.stderr.buffer.flush()
        if timed_out:
            return 124
        if not ok:
            if error_line:
                print(f"microvm-init: {error_line}", file=sys.stderr)
            return 125
        if sig:
            return 128 + sig
        return exit_code if exit_code >= 0 else 125
    finally:
        shutil.rmtree(ctl_dir, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description="Boot the Termux Runtime microVM image (smoke or exec)")
    ap.add_argument("--image", required=True, help="directory with bzImage and initrd.gz")
    ap.add_argument("--mode", choices=["auto", "kvm", "tcg"], default="auto")
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--json-out", default=None)
    ap.add_argument("--marker", default="MICROVM_RESULT")
    ap.add_argument("--rootfs", default=None,
                    help="host path to a provisioned Termux rootfs (enables exec mode)")
    ap.add_argument("--cwd", default=None, help="guest working directory for exec mode")
    ap.add_argument("--env", action="append", default=[], metavar="KEY=VALUE",
                    help="override/add guest environment variable in exec mode")
    ap.add_argument("--stdin-file", default=None, help="file providing guest stdin in exec mode")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("command", nargs=argparse.REMAINDER,
                    help="-- cmd [args...] (exec mode; requires --rootfs)")
    args = ap.parse_args()
    cmd = list(args.command)
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]
    args.command = cmd
    if args.command or args.rootfs:
        return run_exec(args)
    return run_smoke(args)


if __name__ == "__main__":
    sys.exit(main())
