#!/usr/bin/env python3
"""Boot the minimal microVM image with QEMU and verify real SELinux enforcing
in the untrusted_app_27 domain. Uses KVM when available; if only TCG is
available, reports that explicitly as a HOST_LIMITATION (functional smoke,
not a performance result)."""
import argparse
import json
import os
import select
import shutil
import subprocess
import sys
import time


def kvm_available():
    return os.access("/dev/kvm", os.R_OK | os.W_OK)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", required=True, help="directory with bzImage and initrd.gz")
    ap.add_argument("--mode", choices=["auto", "kvm", "tcg"], default="auto")
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--json-out", default=None)
    ap.add_argument("--marker", default="MICROVM_RESULT")
    args = ap.parse_args()

    kernel = os.path.join(args.image, "bzImage")
    initrd = os.path.join(args.image, "initrd.gz")
    if not (os.path.isfile(kernel) and os.path.isfile(initrd)):
        print(json.dumps({"ok": False, "error": "missing bzImage or initrd.gz"}))
        return 2
    qemu = shutil.which("qemu-system-x86_64")
    if not qemu:
        print(json.dumps({"ok": False, "error": "qemu-system-x86_64 not found"}))
        return 2
    if args.mode == "auto":
        accel = "kvm" if kvm_available() else "tcg"
    else:
        accel = args.mode
    if accel == "kvm" and not kvm_available():
        print(json.dumps({"ok": False, "error": "KVM requested but /dev/kvm is unavailable"}))
        return 126
    cmd = [qemu, "-nodefaults", "-no-reboot", "-no-user-config", "-display", "none",
           "-monitor", "none", "-serial", "stdio", "-m", "128M", "-smp", "1",
           "-kernel", kernel, "-initrd", initrd]
    if accel == "kvm":
        cmd += ["-enable-kvm", "-cpu", "host"]
    else:
        cmd += ["-accel", "tcg,thread=single", "-cpu", "max"]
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
                markers = [m for m in (args.marker, "MICROVM_ERROR ", "MICROVM_CHAIN_BAD ") if m in text_so_far]
                if markers:
                    m = markers[0]
                    after = text_so_far.split(m, 1)[1]
                    if "\n" in after:
                        marker_seen = args.marker in text_so_far
                        time.sleep(0.1)
                        break
            if proc.poll() is not None:
                # drain remaining output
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
          and "u:r:untrusted_app_27:s0:c512,c768" in ctx_line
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


if __name__ == "__main__":
    sys.exit(main())
