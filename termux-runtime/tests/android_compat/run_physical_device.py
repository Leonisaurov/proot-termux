#!/usr/bin/env python3
"""Physical-device differential runner (prepared for authorized access only).

No device is contacted unless `adb devices` shows an authorized `device` and
`--serial`/ANDROID_SERIAL selects it. Without one this script records an honest
`NOT_TESTED` report and changes nothing. With a serial it pushes the same
freestanding raw-syscall probe used by the host differential suite into the
Termux app home via `run-as com.termux` and compares each reference case.
"""
import argparse
import json
import os
import platform
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PROBE_SRC = os.path.join(HERE, "probe.c")
REFERENCE = os.path.join(HERE, "reference", "android13-termux-target28.json")
GUEST_PROBE = "files/home/trvm-device-probe"
GUEST_WORK = "files/usr/tmp"
TERMUX_PKG = "com.termux"


def adb_cmd(serial):
    cmd = ["adb"]
    if serial:
        cmd += ["-s", serial]
    return cmd


def find_device(serial):
    if not shutil.which("adb"):
        return None, "adb not installed"
    try:
        p = subprocess.run(adb_cmd(serial) + ["devices"], capture_output=True, text=True, timeout=15)
    except Exception as exc:
        return None, f"adb devices failed: {exc}"
    for line in p.stdout.splitlines()[1:]:
        fields = line.split()
        if len(fields) >= 2 and fields[1] == "device" and (not serial or fields[0] == serial):
            return fields[0], None
    return None, "no authorized physical device attached (NOT_TESTED)"


def build_probe(out_path):
    cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    ndk = os.environ.get("ANDROID_NDK_HOME") or ""
    if not ndk:
        for base in (os.path.expanduser("~/opt/android-sdk/ndk"),
                     os.path.expanduser("~/Android/Sdk/ndk")):
            if os.path.isdir(base):
                versions = sorted(os.listdir(base))
                if versions:
                    ndk = os.path.join(base, versions[-1])
                    break
    base_cmd = []
    if ndk and os.path.isdir(ndk):
        pre = None
        for dp, _, fns in os.walk(os.path.join(ndk, "toolchains", "llvm", "prebuilt")):
            if "clang" in fns and dp.endswith("bin"):
                pre = dp
                break
        if pre:
            cc = os.path.join(pre, "clang")
            sysroot = os.path.join(os.path.dirname(pre), "sysroot")
            base_cmd = [cc, "--target=aarch64-linux-android24", f"--sysroot={sysroot}"]
    if not cc and not base_cmd:
        return None
    cmd = (base_cmd or [cc]) + [
        "-nostdlib", "-static", "-ffreestanding", "-fno-builtin",
        "-fno-stack-protector", "-fno-pie", "-no-pie", "-O2",
        "-o", out_path, PROBE_SRC]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        return None
    return out_path


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--serial", default=os.environ.get("ANDROID_SERIAL", ""))
    ap.add_argument("--out", default=None)
    ap.add_argument("--probe", default=None, help="prebuilt aarch64 static probe")
    args = ap.parse_args()
    report = {
        "schema": 1,
        "timestamp": __import__("time").strftime("%Y-%m-%dT%H:%M:%SZ", __import__("time").gmtime()),
        "classification_matrix": {
            "VERIFIED_DEVICE": "observed on an authorized physical Termux app process",
            "NOT_TESTED": "no authorized physical device attached in this run",
            "HOST_LIMITATION": "adb/Termux packaging/toolchain unavailable for the device run",
        },
        "host": {"arch": platform.machine(), "python": platform.python_version()},
        "reference": os.path.basename(REFERENCE),
        "cases": {},
    }
    serial, err = find_device(args.serial)
    if not serial:
        report["classification"] = "NOT_TESTED"
        report["reason"] = err
        if args.out:
            os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
            with open(args.out, "w") as fh:
                json.dump(report, fh, indent=2, sort_keys=True)
                fh.write("\n")
        summary = {"classification": "NOT_TESTED", "reason": err, "out": args.out}
        print(json.dumps(summary, indent=2, sort_keys=True))
        return 0

    probe = args.probe
    if not probe:
        tmp = os.path.join(os.environ.get("TMPDIR", os.path.dirname(args.out or "/tmp")),
                           f"trvm-device-probe-{os.getpid()}")
        probe = build_probe(tmp)
        if not probe:
            report["classification"] = "HOST_LIMITATION"
            report["reason"] = "could not build static aarch64 raw-syscall probe"
            if args.out:
                open(args.out, "w").write(json.dumps(report, indent=2, sort_keys=True) + "\n")
            print(json.dumps(report, indent=2, sort_keys=True))
            return 77
    adb = adb_cmd(serial)
    # Push probe bytes into the Termux app home via run-as (no root, no reinstall).
    with open(probe, "rb") as fh:
        data = fh.read()
    p = subprocess.run(adb + ["shell", "run-as", TERMUX_PKG,
                              f"sh -c 'cat > {GUEST_PROBE} && chmod 700 {GUEST_PROBE}'"],
                       input=data, capture_output=True, timeout=30)
    if p.returncode != 0:
        report["classification"] = "HOST_LIMITATION"
        report["reason"] = "Termux app run-as unavailable or non-debuggable"
        report["stderr"] = p.stderr.decode("utf-8", "replace")[-300:]
        if args.out:
            open(args.out, "w").write(json.dumps(report, indent=2, sort_keys=True) + "\n")
        print(json.dumps(report, indent=2, sort_keys=True))
        return 77
    ref = json.load(open(REFERENCE))
    all_pass = True
    try:
        for name, spec in ref.get("cases", {}).items():
            p = subprocess.run(adb + ["shell", "run-as", TERMUX_PKG, GUEST_PROBE, name, GUEST_WORK],
                               capture_output=True, text=True, timeout=20)
            out = p.stdout
            fields = {}
            for line in out.splitlines():
                if line.startswith("RESULT "):
                    for tok in line[7:].split():
                        if "=" in tok:
                            k, v = tok.split("=", 1)
                            fields[k] = v
            if p.returncode < 0 or p.returncode >= 128:
                observed = {"result": "signal", "signal": p.returncode - 128 if p.returncode >= 128 else -p.returncode}
            elif fields:
                observed = {"result": "ok" if int(fields.get("rc", "-1")) >= 0 else "error",
                            "rc": int(fields.get("rc", "-1")), "errno": int(fields.get("errno", "0"))}
            else:
                observed = {"result": "error", "raw": out[-200:]}
            report["cases"][name] = {"expected": spec.get("expected"), "observed": observed,
                                     "class": spec.get("class")}
            exp = spec.get("expected", {})
            if exp.get("result") == "signal":
                if observed.get("result") != "signal" or observed.get("signal") != exp.get("signal"):
                    all_pass = False
            elif exp.get("result") == "not_killed" and observed.get("result") == "signal":
                all_pass = False
    finally:
        subprocess.run(adb + ["shell", "run-as", TERMUX_PKG, "rm", "-f", GUEST_PROBE],
                       capture_output=True, timeout=15)
    report["classification"] = "VERIFIED_DEVICE" if all_pass else "FAIL"
    if args.out:
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w") as fh:
            json.dump(report, fh, indent=2, sort_keys=True)
            fh.write("\n")
    print(json.dumps({"classification": report["classification"], "out": args.out,
                      "cases": len(report["cases"])}, indent=2, sort_keys=True))
    return 0 if all_pass else 1


if __name__ == "__main__":
    sys.exit(main())
