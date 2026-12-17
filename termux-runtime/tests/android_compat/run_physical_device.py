#!/usr/bin/env python3
"""Physical-device differential runner (authorized device only).

Preferred transport is the Termux TX bridge (`tx exec`), which runs every
probe and diagnostic inside the real Termux app process context (not
`adb shell` and without requiring the APK to be debuggable). Falling back to
`adb shell run-as com.termux` only works on debuggable builds.

Without an authorized device/TX this script records an honest `NOT_TESTED`
report and changes nothing. With a device it builds the freestanding aarch64
raw-syscall probe, transfers it over TX into a dedicated `$PREFIX/tmp`
directory, runs every reference case in an isolated process (seccomp lethal
cases can kill the child without touching the Termux session), collects
sanitized device metadata, checks SELinux libselinux interfaces with benign
temporary files, compares TRCX/1 contextual resolution against observed
labels, and removes only the temporary paths it created.
"""
import argparse
import base64
import gzip
import json
import os
import platform
import shlex
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
RUNTIME_DIR = os.path.dirname(os.path.dirname(HERE))
PROBE_SRC = os.path.join(HERE, "probe.c")
REFERENCE = os.path.join(HERE, "reference", "android13-termux-target28.json")
CONTEXTS = os.path.join(RUNTIME_DIR, "policies", "selinux",
                        "aosp-android13-plat-vendor-ts28", "contexts.bin")
RESOLVER = os.path.join(RUNTIME_DIR, "src", "termux-context")
TERMUX_PKG = "com.termux"
GUEST_PREFIX = "/data/data/com.termux/files/usr"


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


def tx_status():
    if not shutil.which("tx"):
        return False, "tx CLI not installed"
    try:
        p = subprocess.run(["tx", "status"], capture_output=True, text=True, timeout=20)
    except Exception as exc:
        return False, f"tx status failed: {exc}"
    if p.returncode == 0 and "service=True" in p.stdout and "activity=True" in p.stdout:
        return True, "ok"
    return False, ((p.stderr or p.stdout).strip()[:200] or f"tx status rc={p.returncode}")


def tx_exec(cmd, cwd=None, timeout=30, stdin_text=None):
    args = ["tx", "exec"]
    if cwd:
        args += ["--cwd", cwd]
    if stdin_text is not None:
        args += ["--stdin", stdin_text]
    args += ["--timeout-ms", str(min(300000, max(1000, int(timeout * 1000))))]
    args.append(cmd)
    t0 = time.monotonic()
    try:
        p = subprocess.run(args, capture_output=True, text=True, timeout=timeout + 10)
    except subprocess.TimeoutExpired:
        return {"rc": None, "stdout": "", "stderr": "tx host timeout",
                "elapsed_ms": round((time.monotonic() - t0) * 1000, 1),
                "timed_out": True}
    return {"rc": p.returncode, "stdout": p.stdout, "stderr": p.stderr,
            "elapsed_ms": round((time.monotonic() - t0) * 1000, 1),
            "timed_out": False}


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


def parse_probe_output(stdout):
    for line in stdout.splitlines():
        if line.startswith("RESULT "):
            fields = {}
            extra = []
            for tok in line[7:].split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    fields[k] = v
                else:
                    extra.append(tok)
            if extra:
                fields["extra"] = " ".join(extra)
            return fields
    return None


def observed_from_result(rc, stdout):
    fields = parse_probe_output(stdout)
    if rc is None:
        return {"result": "timeout"}
    if rc < 0 or rc >= 128:
        return {"result": "signal",
                "signal": (rc - 128) if rc >= 128 else -rc}
    if fields is not None:
        try:
            frc = int(fields.get("rc", "-1"))
            ferrno = int(fields.get("errno", "0"))
        except ValueError:
            frc, ferrno = -1, 0
        rec = {"result": "ok" if frc >= 0 else "error",
               "rc": frc, "errno": ferrno}
        if "extra" in fields:
            rec["extra"] = fields["extra"]
        return rec
    return {"result": "error", "returncode": rc, "raw": stdout[-200:]}


def classify_case(spec, observed):
    exp = spec.get("expected", {})
    if exp.get("result") == "signal":
        if observed.get("result") != "signal" or observed.get("signal") != exp.get("signal"):
            return False, f"expected signal {exp.get('signal')}, observed {observed}"
        return True, f"died by signal {observed.get('signal')} as expected"
    if exp.get("result") == "not_killed":
        if observed.get("result") == "signal":
            return False, f"killed by signal {observed.get('signal')}; reference does not kill"
        if observed.get("result") in ("ok", "error"):
            if "errno" in exp and observed.get("errno") != exp["errno"]:
                return False, f"expected errno {exp['errno']}, observed {observed}"
            return True, f"survived (rc={observed.get('rc')} errno={observed.get('errno')})"
        return False, f"probe failed: {observed}"
    if exp.get("result") == "ok":
        if observed.get("result") == "ok" and observed.get("rc", -1) >= 0:
            return True, f"ok (rc={observed.get('rc')})"
        return False, f"expected ok, observed {observed}"
    if exp.get("result") == "error":
        if observed.get("result") == "error" and (
                "errno" not in exp or observed.get("errno") == exp["errno"]):
            return True, f"error errno={observed.get('errno')} as expected"
        return False, f"expected error errno={exp.get('errno')}, observed {observed}"
    return False, "unknown expectation"


def collect_metadata_tx():
    script = r'''
printf 'android_release=%s\n' "$(getprop ro.build.version.release 2>/dev/null)"
printf 'android_api=%s\n' "$(getprop ro.build.version.sdk 2>/dev/null)"
printf 'abi=%s\n' "$(getprop ro.product.cpu.abi 2>/dev/null)"
printf 'kernel_release=%s\n' "$(uname -r)"
printf 'selinux_context=%s\n' "$(cat /proc/self/attr/current 2>/dev/null)"
printf 'uid=%s\n' "$(id -u)"
printf 'seccomp=%s\n' "$(awk '/^Seccomp:/{print $2}' /proc/self/status 2>/dev/null)"
printf 'target_sdk=%s\n' "${TERMUX_APP__TARGET_SDK:-}"
printf 'se_info=%s\n' "${TERMUX_APP__SE_INFO:-}"
printf 'termux_version=%s\n' "${TERMUX_VERSION:-}"
printf 'nix_version=%s\n' "$(nix --version 2>/dev/null | head -n 1)"
printf 'nix_build_marker=%s\n' "$(head -n 1 "$PREFIX"/nix/store/*-nix-*/share/nix/termux-build-marker.txt 2>/dev/null)"
printf 'libandroid_selinux=%s\n' "$(test -f "$PREFIX/lib/libandroid-selinux.so" && echo present || echo absent)"
'''
    res = tx_exec(script, timeout=30)
    meta = {}
    for line in res["stdout"].splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            meta[k.strip()] = v.strip()
    meta["transport"] = "tx (Termux app process, not adb shell)"
    return meta


def selinux_probe_tx():
    """Benign libselinux interface + file-label checks inside Termux app context."""
    script = r'''
import ctypes, json, os, shutil, subprocess
lib = ctypes.CDLL(os.environ["PREFIX"] + "/lib/libandroid-selinux.so")
lib.getfilecon.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_void_p)]
lib.getfilecon.restype = ctypes.c_int
lib.getcon.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
lib.getcon.restype = ctypes.c_int
lib.getpidcon.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_void_p)]
lib.getpidcon.restype = ctypes.c_int
lib.setfilecon.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
lib.setfilecon.restype = ctypes.c_int
lib.freecon.argtypes = [ctypes.c_void_p]
lib.freecon.restype = None

def readc(c):
    v = ctypes.string_at(c.value).decode() if c.value else None
    if c.value:
        lib.freecon(c.value)
    return v

def gfc(path):
    c = ctypes.c_void_p()
    r = lib.getfilecon(path.encode(), ctypes.byref(c))
    return {"ret": r, "context": readc(c)}

out = {}
out["is_selinux_enabled"] = lib.is_selinux_enabled()
out["is_selinux_mls_enabled"] = lib.is_selinux_mls_enabled()
ctypes.set_errno(0)
out["security_getenforce"] = lib.security_getenforce()
out["security_getenforce_errno"] = ctypes.get_errno()
c = ctypes.c_void_p()
out["getcon_ret"] = lib.getcon(ctypes.byref(c))
out["getcon"] = readc(c)
c = ctypes.c_void_p()
out["getpidcon_ret"] = lib.getpidcon(os.getpid(), ctypes.byref(c))
out["getpidcon"] = readc(c)
out["file_labels"] = {
    "linker64": gfc("/system/bin/linker64"),
    "app_usr_tmp": gfc(os.environ["PREFIX"] + "/tmp"),
}
d = os.environ["PREFIX"] + "/tmp/trvm-libsel-" + str(os.getpid())
os.makedirs(d, exist_ok=True)
f = d + "/f"
with open(f, "w") as fh:
    fh.write("x")
out["file_labels"]["temp_file"] = gfc(f)
scon = open("/proc/self/attr/current").read().strip()
ctypes.set_errno(0)
out["setfilecon_same_label_ret"] = lib.setfilecon(f.encode(), scon.encode())
out["setfilecon_same_label_errno"] = ctypes.get_errno()
ctypes.set_errno(0)
out["setfilecon_other_type_ret"] = lib.setfilecon(f.encode(), b"u:object_r:system_file:s0")
out["setfilecon_other_type_errno"] = ctypes.get_errno()
for name, cmd in [
    ("chcon_same_type", ["chcon", "-t", "app_data_file", f]),
    ("chcon_other_type", ["chcon", "-t", "system_file", f]),
    ("setfattr_security_selinux", ["setfattr", "-n", "security.selinux",
                                   "-v", "u:object_r:app_data_file:s0", f]),
    ("getfattr_security_selinux", ["getfattr", "-n", "security.selinux",
                                   "--only-values", f]),
]:
    p = subprocess.run(cmd, capture_output=True, text=True)
    out[name] = {"rc": p.returncode, "stdout": p.stdout.strip()[:160],
                 "stderr": p.stderr.strip()[:160]}
shutil.rmtree(d, ignore_errors=True)
print(json.dumps(out, sort_keys=True))
'''
    res = tx_exec("python3 -", timeout=30, stdin_text=script)
    if res["rc"] != 0:
        return {"error": "selinux probe failed", "rc": res["rc"],
                "stderr": res["stderr"][-300:]}
    for line in reversed(res["stdout"].splitlines()):
        line = line.strip()
        if line.startswith("{"):
            try:
                return json.loads(line)
            except ValueError:
                pass
    return {"error": "unparseable selinux probe output", "raw": res["stdout"][-300:]}


def trcx_checks(meta, selinux):
    """Compare TRCX/1 resolution with observed device contexts/labels."""
    checks = []
    if not (os.access(RESOLVER, os.X_OK) and os.path.isfile(CONTEXTS)):
        return checks
    uid = meta.get("uid", "")
    seinfo = meta.get("se_info", "")
    proc_ctx = meta.get("selinux_context", "")
    if uid.isdigit() and seinfo and proc_ctx:
        r = subprocess.run([RESOLVER, "seapp", "--contexts", CONTEXTS,
                            "--kind", "domain", "--uid", uid,
                            "--seinfo", seinfo], capture_output=True, text=True)
        try:
            got = json.loads(r.stdout).get("context")
        except Exception:
            got = None
        checks.append({
            "id": "TRCX seapp domain vs physical /proc/self/attr/current",
            "observed_device": proc_ctx,
            "trcx": got,
            "classification": "VERIFIED_DEVICE" if got == proc_ctx else "FAIL",
        })
        f_labels = (selinux or {}).get("file_labels", {})
        app_tmp = f_labels.get("app_usr_tmp", {}).get("context")
        if app_tmp:
            r = subprocess.run([RESOLVER, "file", "--contexts", CONTEXTS,
                                "--path", GUEST_PREFIX + "/tmp", "--mode", "dir",
                                "--uid", uid, "--seinfo", seinfo,
                                "--package", TERMUX_PKG],
                               capture_output=True, text=True)
            try:
                got = json.loads(r.stdout).get("context")
            except Exception:
                got = None
            checks.append({
                "id": "TRCX app-data file label vs physical getfilecon($PREFIX/tmp)",
                "observed_device": app_tmp,
                "trcx": got,
                "classification": "VERIFIED_DEVICE" if got == app_tmp else "FAIL",
            })
    linker = ((selinux or {}).get("file_labels", {})
              .get("linker64", {}).get("context"))
    if linker:
        r = subprocess.run([RESOLVER, "file", "--contexts", CONTEXTS,
                            "--path", "/system/bin/linker64", "--mode", "file"],
                           capture_output=True, text=True)
        try:
            got = json.loads(r.stdout).get("context")
        except Exception:
            got = None
        checks.append({
            "id": "TRCX system_linker_exec label vs physical getfilecon",
            "observed_device": linker,
            "trcx": got,
            "classification": "VERIFIED_DEVICE" if got == linker else "FAIL",
        })
    return checks


def write_report(report, out):
    if out:
        os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
        with open(out, "w") as fh:
            json.dump(report, fh, indent=2, sort_keys=True)
            fh.write("\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--serial", default=os.environ.get("ANDROID_SERIAL", ""))
    ap.add_argument("--transport", choices=["auto", "tx", "run-as"], default="auto")
    ap.add_argument("--out", default=None)
    ap.add_argument("--probe", default=None, help="prebuilt aarch64 static probe")
    ap.add_argument("--no-selinux", action="store_true")
    args = ap.parse_args()
    report = {
        "schema": 1,
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "classification_matrix": {
            "VERIFIED_DEVICE": "observed on an authorized physical Termux app process",
            "NOT_TESTED": "no authorized physical device/TX access in this run",
            "HOST_LIMITATION": "adb/TX, Termux packaging or toolchain unavailable for the device run",
        },
        "host": {"arch": platform.machine(), "python": platform.python_version()},
        "reference": os.path.basename(REFERENCE),
        "cases": {},
    }

    tx_ok, tx_reason = tx_status()
    use_tx = args.transport == "tx" or (args.transport == "auto" and tx_ok)
    if use_tx and not tx_ok:
        report["classification"] = "NOT_TESTED"
        report["reason"] = f"tx transport requested but unavailable: {tx_reason}"
        write_report(report, args.out)
        print(json.dumps({"classification": "NOT_TESTED", "reason": report["reason"],
                          "out": args.out}, indent=2, sort_keys=True))
        return 0

    if not use_tx:
        serial, err = find_device(args.serial)
        if not serial:
            report["classification"] = "NOT_TESTED"
            report["reason"] = err
            write_report(report, args.out)
            print(json.dumps({"classification": "NOT_TESTED", "reason": err,
                              "out": args.out}, indent=2, sort_keys=True))
            return 0
        report["device"] = {"serial_present": True, "transport": "adb shell run-as"}
    else:
        report["device"] = collect_metadata_tx()

    probe = args.probe
    if not probe:
        tmp = os.path.join(os.environ.get("TMPDIR", "/tmp/opencode"),
                           f"trvm-device-probe-{os.getpid()}")
        probe = build_probe(tmp)
        if not probe:
            report["classification"] = "HOST_LIMITATION"
            report["reason"] = "could not build static aarch64 raw-syscall probe"
            write_report(report, args.out)
            print(json.dumps(report, indent=2, sort_keys=True))
            return 77

    ref = json.load(open(REFERENCE))
    all_pass = True
    selinux = None
    if use_tx:
        pid = os.getpid()
        guest_probe = f"{GUEST_PREFIX}/tmp/trvm-device-probe-{pid}"
        guest_work = f"{GUEST_PREFIX}/tmp/trvm-device-work-{pid}"
        with open(probe, "rb") as fh:
            payload = base64.b64encode(gzip.compress(fh.read(), 9)).decode()
        tx_exec(f"mkdir -p {shlex.quote(guest_work)}", timeout=15)
        try:
            tx_exec(f"rm -f {shlex.quote(guest_probe)} {shlex.quote(guest_probe)}.b64",
                    timeout=15)
            for i in range(0, len(payload), 1500):
                chunk = payload[i:i + 1500]
                r = tx_exec(
                    f"printf '%s' '{chunk}' >> {shlex.quote(guest_probe)}.b64",
                    timeout=30)
                if r["rc"] != 0:
                    raise RuntimeError(f"TX probe upload failed: {r['stderr'][-200:]}")
            r = tx_exec(
                f"base64 -d {shlex.quote(guest_probe)}.b64 | gzip -d > "
                f"{shlex.quote(guest_probe)} && chmod 700 {shlex.quote(guest_probe)} "
                f"&& rm -f {shlex.quote(guest_probe)}.b64", timeout=30)
            if r["rc"] != 0:
                raise RuntimeError(f"TX probe decode failed: {r['stderr'][-200:]}")
            if not args.no_selinux:
                selinux = selinux_probe_tx()
            for name, spec in ref.get("cases", {}).items():
                cmd = (f"{shlex.quote(guest_probe)} {shlex.quote(name)} "
                       f"{shlex.quote(guest_work)}")
                res = tx_exec(cmd, cwd=guest_work, timeout=20)
                observed = observed_from_result(res["rc"], res["stdout"])
                ok, reason = classify_case(spec, observed)
                if not ok:
                    all_pass = False
                report["cases"][name] = {
                    "expected": spec.get("expected"),
                    "observed": observed,
                    "class": spec.get("class"),
                    "classification": "VERIFIED_DEVICE" if ok else "FAIL",
                    "reason": reason,
                }
        finally:
            tx_exec(f"rm -f {shlex.quote(guest_probe)} {shlex.quote(guest_probe)}.b64; "
                    f"rm -rf {shlex.quote(guest_work)}", timeout=15)
    else:
        adb = adb_cmd(args.serial)
        guest_probe = "files/home/trvm-device-probe"
        guest_work = "files/usr/tmp"
        with open(probe, "rb") as fh:
            data = fh.read()
        p = subprocess.run(adb + ["shell", "run-as", TERMUX_PKG,
                                  f"sh -c 'cat > {guest_probe} && chmod 700 {guest_probe}'"],
                           input=data, capture_output=True, timeout=30)
        if p.returncode != 0:
            report["classification"] = "HOST_LIMITATION"
            report["reason"] = "Termux app run-as unavailable or non-debuggable"
            report["stderr"] = p.stderr.decode("utf-8", "replace")[-300:]
            write_report(report, args.out)
            print(json.dumps(report, indent=2, sort_keys=True))
            return 77
        try:
            for name, spec in ref.get("cases", {}).items():
                p = subprocess.run(adb + ["shell", "run-as", TERMUX_PKG,
                                          guest_probe, name, guest_work],
                                   capture_output=True, text=True, timeout=20)
                observed = observed_from_result(p.returncode, p.stdout)
                ok, reason = classify_case(spec, observed)
                if not ok:
                    all_pass = False
                report["cases"][name] = {
                    "expected": spec.get("expected"),
                    "observed": observed,
                    "class": spec.get("class"),
                    "classification": "VERIFIED_DEVICE" if ok else "FAIL",
                    "reason": reason,
                }
        finally:
            subprocess.run(adb + ["shell", "run-as", TERMUX_PKG, "rm", "-f", guest_probe],
                           capture_output=True, timeout=15)

    if selinux is not None:
        report["selinux"] = selinux
    report["trcx_checks"] = trcx_checks(report.get("device", {}), selinux)
    if any(c.get("classification") == "FAIL" for c in report["trcx_checks"]):
        all_pass = False
    report["counts"] = {
        "VERIFIED_DEVICE": sum(1 for c in report["cases"].values()
                               if c["classification"] == "VERIFIED_DEVICE"),
        "FAIL": sum(1 for c in report["cases"].values()
                    if c["classification"] == "FAIL"),
    }
    report["classification"] = "VERIFIED_DEVICE" if all_pass else "FAIL"
    write_report(report, args.out)
    print(json.dumps({"classification": report["classification"], "out": args.out,
                      "cases": len(report["cases"]),
                      "trcx_checks": len(report["trcx_checks"]),
                      "counts": report["counts"]}, indent=2, sort_keys=True))
    return 0 if all_pass else 1


if __name__ == "__main__":
    sys.exit(main())
