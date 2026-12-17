#!/usr/bin/env python3
"""Representative Termux/Nix consumer corpus across Termux Runtime backends.

Runs benign, reproducible operations from real Termux usage (package manager
queries, file operations, Bionic binaries, shell subprocesses, permissions,
hardlink/SELinux semantics, and Nix when installed) in every available
backend and records an honest capability classification:

  VERIFIED_KERNEL      observed in the microVM under real kernel SELinux enforcing
  VERIFIED_SIMULATION  observed in the fast backend's explicit simulated profile
  POLICY_EVALUATED     AOSP policy decision reproduced by libsepol evaluator
  APPROXIMATE          observed but differs in a documented approximation
  UNSUPPORTED          backend does not implement the behavior under test
  HOST_LIMITATION      required host capability unavailable
  NOT_TESTED           environment/tool/image missing
  FAIL                 unexpected mismatch for a non-SELinux case

The physical-device reference is the documented physical Android 13
reference evidence in termux-runtime/docs and termux-nix docs; this script
never contacts a phone unless --device-tx is used explicitly.
"""
import argparse
import hashlib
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
DEFAULT_STORE = os.environ.get("TERMUX_RUNTIME_STORE", os.path.expanduser("~/.termux-runtime"))
TERMUX_CLI = os.path.join(RUNTIME_DIR, "termux")
PREFIX = "/data/data/com.termux/files/usr"


def sha256_text(text):
    return hashlib.sha256(text.encode("utf-8", "replace")).hexdigest()[:16]


def case_definitions():
    """(name, class, reference, bash script) entries."""
    return [
        {
            "id": "bionic_true",
            "scope": "execution",
            "reference": "Bionic ELF executes natively (exit 0)",
            "script": f"{PREFIX}/bin/true",
            "check": "exit0",
        },
        {
            "id": "bionic_echo_args",
            "scope": "execution",
            "reference": "argv/stdio preserve exact arguments",
            "script": f"{PREFIX}/bin/echo hello world",
            "check": "stdout_eq:hello world",
        },
        {
            "id": "shell_pipeline_subprocess",
            "scope": "processes",
            "reference": "shell pipeline and background wait work",
            "script": "printf 'a\\nb\\n' | grep b; (echo sub); sleep 0.02 & wait; echo done",
            "check": "lines:b,sub,done",
        },
        {
            "id": "file_create_read_rename",
            "scope": "filesystem",
            "reference": "app-data create/read/mv/rm works",
            "script": (
                "D=\"$PREFIX/tmp/trcorpus-$$\"; mkdir -p \"$D\" || exit 80; cd \"$D\" || exit 80; "
                "printf 'hello\\n' > f; cat f; mv f g; test -f g && echo moved; "
                "cd /; rm -rf \"$D\""
            ),
            "check": "lines:hello,moved",
        },
        {
            "id": "symlink_allowed",
            "scope": "selinux",
            "reference": "symlink allowed on Termux device (FRA)",
            "script": (
                "D=\"$PREFIX/tmp/trcorpus-sym-$$\"; mkdir -p \"$D\"; cd \"$D\"; "
                "ln -s target link && readlink link; cd /; rm -rf \"$D\""
            ),
            "check": "stdout_eq:target",
        },
        {
            "id": "hardlink_selinux",
            "scope": "selinux",
            "reference": "hardlink EACCES under untrusted_app/SELinux (verified device)",
            "script": (
                "D=\"$PREFIX/tmp/trcorpus-hl-$$\"; mkdir -p \"$D\"; cd \"$D\"; "
                "printf x > a; ln a b 2>/dev/null; rc=$?; echo hardlink_rc=$rc; "
                "cd /; rm -rf \"$D\""
            ),
            "check": "hardlink",
        },
        {
            "id": "package_dpkg_query",
            "scope": "package-manager",
            "reference": "dpkg-query reports installed bash package",
            "script": ("if ! command -v dpkg-query >/dev/null 2>&1; then exit 43; fi; "
                       "dpkg-query -W -f '${Package} ${Version}\\n' bash 2>/dev/null | head -n 1"),
            "check": "contains:bash",
        },
        {
            "id": "package_count",
            "scope": "package-manager",
            "reference": "installed dpkg database lists Termux packages",
            "script": ("if ! command -v dpkg-query >/dev/null 2>&1; then exit 43; fi; "
                       "dpkg-query -W -f '${Package}\\n' 2>/dev/null | wc -l"),
            "check": "int_ge:50",
        },
        {
            "id": "apt_version",
            "scope": "package-manager",
            "reference": "apt-get runs inside the runtime",
            "script": ("if ! command -v apt-get >/dev/null 2>&1; then exit 43; fi; "
                       "apt-get --version 2>/dev/null | head -n 1"),
            "check": "contains:apt",
        },
        {
            "id": "process_fork_wait",
            "scope": "processes",
            "reference": "fork/wait child PID visible in sandbox",
            "script": "bash -c 'sleep 0.02 & p=$!; wait $p; echo waited:$?'",
            "check": "contains:waited:0",
        },
        {
            "id": "app_uid",
            "scope": "identity",
            "reference": "Termux app runs as app uid (10000..19999); fast profile uses 10001",
            "script": "id -u",
            "check": "uid",
        },
        {
            "id": "nix_version",
            "scope": "nix",
            "reference": "Nix binary reports its version",
            "script": (
                f"if [ ! -x \"{PREFIX}/bin/nix\" ]; then exit 42; fi; "
                f"{PREFIX}/bin/nix --version 2>&1 | head -n 1"
            ),
            "check": "nix_version",
        },
        {
            "id": "nix_eval",
            "scope": "nix",
            "reference": "Nix evaluator computes 1+1",
            "script": (
                f"if [ ! -x \"{PREFIX}/bin/nix\" ]; then exit 42; fi; "
                f"{PREFIX}/bin/nix eval --json --expr '1+1' 2>/dev/null"
            ),
            "check": "nix_eval",
        },
        {
            "id": "nix_manager_state",
            "scope": "nix",
            "reference": "termux-nix manager state reports nix",
            "script": (
                f"if [ ! -f \"{PREFIX}/nix/var/lib/termux-nix/manager\" ]; then exit 42; fi; "
                f"cat \"{PREFIX}/nix/var/lib/termux-nix/manager\""
            ),
            "check": "nix_manager_state",
        },
        {
            "id": "nix_pkg_list",
            "scope": "nix",
            "reference": "termux-nix pkg frontend lists installed packages",
            "script": (
                f"if [ ! -f \"{PREFIX}/nix/var/lib/termux-nix/manager\" ]; then exit 42; fi; "
                "if ! command -v pkg >/dev/null 2>&1; then exit 42; fi; "
                "pkg list-installed 2>/dev/null | grep -cE '^(nix-|termux-)'"
            ),
            "check": "nix_pkg_list",
        },
        {
            "id": "nix_pkg_hello",
            "scope": "nix",
            "reference": "installed termux-nix hello package executes through pkg run",
            "script": (
                f"if [ ! -f \"{PREFIX}/nix/var/lib/termux-nix/manager\" ]; then exit 42; fi; "
                "if ! command -v pkg >/dev/null 2>&1; then exit 42; fi; "
                "if ! pkg list-installed 2>/dev/null | grep -Eq 'hello'; then exit 42; fi; "
                "pkg run hello 2>&1 | head -n 1"
            ),
            "check": "nix_pkg_hello",
        },
        {
            "id": "seccomp_lethal_openat2",
            "scope": "seccomp",
            "reference": "guest probe/shell cannot rely on openat2 in app profile",
            "script": "__SKIP__",
            "check": "skip",
        },
    ]


def check_case(case, env_name, rc, out, err):
    """Return (classification, reason). FAIL only for non-SELinux mismatches."""
    check = case["check"]
    out = out.strip()
    if check == "skip":
        return "NOT_TESTED", "covered by the raw-syscall differential probe (run_differential.py)"
    if rc == 43:
        return ("NOT_APPLICABLE",
                "APT/dpkg package manager absent in this environment (e.g. termux-nix pkg frontend); see nix_* cases")
    if check == "nix_version":
        if rc == 42:
            return "NOT_TESTED", "nix binary not present in this rootfs/environment"
        if rc == 0 and ("nix (" in out or out.startswith("nix")):
            return "PASS", f"observed {out.splitlines()[0][:80] if out else ''}"
        return "FAIL", f"nix --version rc={rc} out={out[:120]!r} err={err[-120:]!r}"
    if check == "nix_eval":
        if rc == 42:
            return "NOT_TESTED", "nix binary not present in this rootfs/environment"
        if rc == 0 and out.strip() == "2":
            return "PASS", "nix eval --json 1+1 -> 2"
        return "FAIL", f"nix eval rc={rc} out={out[:120]!r} err={err[-120:]!r}"
    if check == "nix_manager_state":
        if rc == 42:
            return "NOT_TESTED", "termux-nix manager state not present in this environment"
        if rc == 0 and out.strip() == "nix":
            return "PASS", "termux-nix manager state is nix"
        return "FAIL", f"termux-nix manager state rc={rc} out={out[:120]!r} err={err[-120:]!r}"
    if check == "nix_pkg_list":
        if rc == 42:
            return "NOT_TESTED", "termux-nix pkg frontend not present in this environment"
        try:
            val = int(out.splitlines()[-1].strip()) if out.strip() else 0
        except ValueError:
            val = 0
        if rc == 0 and val >= 1:
            return "PASS", f"pkg list-installed reports {val} nix/termux entries"
        return "FAIL", f"termux-nix pkg list-installed rc={rc} count={val} out={out[:120]!r}"
    if check == "nix_pkg_hello":
        if rc == 42:
            return "NOT_TESTED", "termux-nix pkg/hello not present in this environment"
        if rc == 0 and "Hello, world!" in out:
            return "PASS", "pkg run hello -> Hello, world!"
        return "FAIL", f"pkg run hello rc={rc} out={out[:120]!r} err={err[-120:]!r}"
    if check == "hardlink":
        m = None
        for line in out.splitlines():
            if line.startswith("hardlink_rc="):
                try:
                    m = int(line.split("=", 1)[1])
                except ValueError:
                    m = None
        if env_name == "ns-fast-selinux-sim":
            if rc == 0 and m not in (0, None):
                return "VERIFIED_SIMULATION", "hardlink denied via simulated AOSP decision (seccomp RET_ERRNO EACCES); not a kernel SELinux boundary"
            return "FAIL", f"simulated SELinux should deny hardlink (rc={rc} observed={m})"
        if env_name == "microvm":
            if rc == 0 and m not in (0, None):
                return "VERIFIED_KERNEL", "hardlink denied by real kernel SELinux enforcing in untrusted_app_27"
            return "FAIL", f"microVM kernel SELinux should deny hardlink (rc={rc} observed={m})"
        if env_name == "physical-termux":
            if rc == 0 and m not in (0, None):
                return "VERIFIED_DEVICE", "hardlink denied by real SELinux in physical Termux app process (ln failed; exact EACCES validated by raw probe)"
            return "FAIL", f"physical device SELinux should deny hardlink (rc={rc} observed={m})"
        if env_name in ("ns-fast", "proot-android"):
            if rc == 0 and m == 0:
                if env_name == "ns-fast":
                    return "UNSUPPORTED", "fast profile without --selinux simulated does not model hardlink denial"
                return "UNSUPPORTED", "hybrid PRoot does not enforce SELinux pack (known gap)"
            return "FAIL", f"unexpected hardlink result rc={rc} observed={m}"
        return "FAIL", f"hardlink observed={m} rc={rc}"
    if check == "uid":
        if rc != 0 or not out.isdigit():
            return "FAIL", f"id -u failed rc={rc} out={out!r}"
        uid = int(out)
        if 10000 <= uid <= 19999:
            return "PASS", f"app uid {uid}"
        if env_name == "proot-android" and uid == 0:
            return "APPROXIMATE", "hybrid PRoot runs as uid 0 in namespace (known TR-002 gap)"
        return "APPROXIMATE", f"non-app uid {uid}"
    if check == "exit0":
        return ("PASS", "exit 0") if rc == 0 else ("FAIL", f"expected exit 0, got {rc}")
    if check.startswith("stdout_eq:"):
        want = check.split(":", 1)[1]
        return ("PASS", f"stdout == {want!r}") if rc == 0 and out == want else \
            ("FAIL", f"rc={rc} stdout={out!r} expected {want!r}")
    if check.startswith("lines:"):
        want = check.split(":", 1)[1].split(",")
        got = out.splitlines()
        if rc == 0 and got == want:
            return "PASS", f"lines {want}"
        return "FAIL", f"rc={rc} lines={got!r} expected {want!r}"
    if check.startswith("contains:"):
        want = check.split(":", 1)[1]
        if rc == 0 and want in out:
            return "PASS", f"output contains {want!r}"
        return "FAIL", f"rc={rc} output={out[:120]!r} missing {want!r}"
    if check.startswith("int_ge:"):
        want = int(check.split(":", 1)[1])
        try:
            val = int(out.splitlines()[-1].strip())
        except Exception:
            return "FAIL", f"not an integer: {out[:80]!r}"
        if rc == 0 and val >= want:
            return "PASS", f"{val} >= {want}"
        return "FAIL", f"count {val} < {want} rc={rc}"
    return "FAIL", f"unknown check {check}"


ANSI_WARN_PREFIX = "\x1b[1;33m[warn]"


def clean_stdout(text):
    lines = []
    for line in text.splitlines(keepends=True):
        stripped = line.lstrip()
        if stripped.startswith("\x1b[") and ("[warn]" in line or "[ok]" in line or "[!!]" in line):
            continue
        if stripped.startswith("[warn]") or stripped.startswith("android-compat:"):
            continue
        lines.append(line)
    return "".join(lines)


def run_cli_env(args, env_name, extra_opts, case, timeout):
    if case["check"] == "skip":
        return {"rc": None, "stdout": "", "stderr": "", "elapsed_ms": 0, "timed_out": False}
    cmd = [TERMUX_CLI, "run", "--profile", "android"]
    if args.env:
        cmd += ["--env", args.env]
    cmd += extra_opts
    cmd += ["--", "bash", "-c", case["script"]]
    t0 = time.monotonic()
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        rc, out, err = p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return {"rc": None, "stdout": "", "stderr": "timeout",
                "elapsed_ms": round((time.monotonic() - t0) * 1000, 1),
                "timed_out": True}
    return {"rc": rc, "stdout": clean_stdout(out), "stderr": err,
            "elapsed_ms": round((time.monotonic() - t0) * 1000, 1),
            "timed_out": False}


def run_microvm(args, case, timeout):
    runner = os.path.join(RUNTIME_DIR, "microvm", "run-microvm.py")
    if args.microvm_rootfs_image:
        rootarg = ["--rootfs-image", args.microvm_rootfs_image]
    else:
        rootarg = ["--rootfs", args.restore_rootfs]
    cmd = ["python3", runner, "--image", args.microvm_image] + rootarg + [
           "--mode", args.microvm_mode, "--timeout", str(timeout),
           "--", "bash", "-c", case["script"]]
    t0 = time.monotonic()
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout + 25)
        return {"rc": p.returncode, "stdout": p.stdout, "stderr": p.stderr,
                "elapsed_ms": round((time.monotonic() - t0) * 1000, 1),
                "timed_out": p.returncode == 124}
    except subprocess.TimeoutExpired:
        return {"rc": None, "stdout": "", "stderr": "host timeout",
                "elapsed_ms": round((time.monotonic() - t0) * 1000, 1),
                "timed_out": True}


def tx_status():
    """Return (ok, reason) for the termux-bridge TX transport."""
    if not shutil.which("tx"):
        return False, "tx CLI not installed"
    try:
        p = subprocess.run(["tx", "status"], capture_output=True, text=True, timeout=20)
    except Exception as exc:
        return False, f"tx status failed: {exc}"
    if p.returncode == 0 and "service=True" in p.stdout and "activity=True" in p.stdout:
        return True, "ok"
    return False, ((p.stderr or p.stdout).strip()[:200] or f"tx status rc={p.returncode}")


def tx_exec(cmd, cwd=None, timeout=30):
    """Run one command through TX in the real Termux app process context."""
    args = ["tx", "exec"]
    if cwd:
        args += ["--cwd", cwd]
    args += ["--timeout-ms", str(min(300000, max(1000, int(timeout * 1000))))]
    args.append(cmd)
    t0 = time.monotonic()
    try:
        p = subprocess.run(args, capture_output=True, text=True, timeout=timeout + 10)
    except subprocess.TimeoutExpired:
        return {"rc": None, "stdout": "", "stderr": "tx host timeout",
                "elapsed_ms": round((time.monotonic() - t0) * 1000, 1),
                "timed_out": True}
    return {"rc": p.returncode, "stdout": clean_stdout(p.stdout), "stderr": p.stderr,
            "elapsed_ms": round((time.monotonic() - t0) * 1000, 1),
            "timed_out": False}


def collect_device_metadata_tx(timeout=30):
    script = r'''
printf 'android_release=%s\n' "$(getprop ro.build.version.release 2>/dev/null)"
printf 'android_api=%s\n' "$(getprop ro.build.version.sdk 2>/dev/null)"
printf 'abi=%s\n' "$(getprop ro.product.cpu.abi 2>/dev/null)"
printf 'kernel_release=%s\n' "$(uname -r)"
printf 'selinux_context=%s\n' "$(cat /proc/self/attr/current 2>/dev/null)"
printf 'uid=%s\n' "$(id -u)"
printf 'seccomp=%s\n' "$(awk '/^Seccomp:/{print $2}' /proc/self/status 2>/dev/null)"
printf 'target_sdk=%s\n' "${TERMUX_APP__TARGET_SDK:-}"
printf 'termux_version=%s\n' "${TERMUX_VERSION:-}"
printf 'nix_version=%s\n' "$(nix --version 2>/dev/null | head -n 1)"
printf 'nix_build_marker=%s\n' "$(head -n 1 "$PREFIX"/nix/store/*-nix-*/share/nix/termux-build-marker.txt 2>/dev/null)"
printf 'libandroid_selinux=%s\n' "$(test -f "$PREFIX/lib/libandroid-selinux.so" && echo present || echo absent)"
'''
    res = tx_exec(script, timeout=timeout)
    meta = {}
    for line in res["stdout"].splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            meta[k.strip()] = v.strip()
    meta["transport"] = "tx (Termux app process, not adb shell)"
    return meta


def run_device_tx(case, workdir, timeout):
    if case["check"] == "skip":
        return {"rc": None, "stdout": "", "stderr": "", "elapsed_ms": 0,
                "timed_out": False}
    cmd = "bash -c " + shlex.quote(case["script"])
    return tx_exec(cmd, cwd=workdir, timeout=timeout)


def userns_available():
    try:
        return subprocess.run(["unshare", "--user", "--map-root-user", "--mount", "--", "true"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              timeout=10).returncode == 0
    except Exception:
        return False


def policy_checks(args):
    checks = []
    resolver = os.path.join(RUNTIME_DIR, "src", "termux-context")
    evaluator = os.path.join(RUNTIME_DIR, "src", "termux-selinux")
    pack = os.path.join(RUNTIME_DIR, "policies", "selinux",
                        "aosp-android13-plat-vendor-ts28")
    contexts = os.path.join(pack, "contexts.bin")
    policy = os.path.join(pack, "plat_vendor_sepolicy.policy")
    if os.access(resolver, os.X_OK) and os.path.isfile(contexts):
        for desc, argv, want in [
            ("AOSP file_contexts linker label",
             [resolver, "file", "--contexts", contexts, "--path",
              "/system/bin/linker64", "--mode", "file"],
             "u:object_r:system_linker_exec:s0"),
            ("AOSP seapp targetSdk28 domain",
             [resolver, "seapp", "--contexts", contexts, "--kind", "domain",
              "--uid", "10001", "--seinfo", "default:targetSdkVersion=28"],
             "u:r:untrusted_app_27:s0:c1,c256,c512,c768"),
            ("AOSP app-data contextual override",
             [resolver, "file", "--contexts", contexts, "--path",
              "/data/data/com.termux/files/usr/bin/bash", "--mode", "file",
              "--uid", "10001", "--seinfo", "default:targetSdkVersion=28"],
             "u:object_r:app_data_file:s0:c1,c256,c512,c768"),
        ]:
            r = subprocess.run(argv, capture_output=True, text=True)
            try:
                data = json.loads(r.stdout)
            except Exception:
                data = {}
            ok = r.returncode == 0 and data.get("classification") == "simulated" and \
                data.get("context") == want
            checks.append({
                "id": desc,
                "classification": "VERIFIED_SIMULATION" if ok else "FAIL",
                "observed": data.get("context"),
                "expected": want,
                "evidence": "TRCX/1 precomputed AOSP table",
            })
    if os.access(evaluator, os.X_OK) and os.path.isfile(policy):
        for desc, src, tgt, klass, perms, allowed in [
            ("AOSP targetSdk28 read+execute allowed, hardlink denied",
             "u:r:untrusted_app_27:s0:c512,c768",
             "u:object_r:app_data_file:s0:c512,c768", "file",
             ["read", "execute_no_trans", "link"], False),
            ("AOSP targetSdk28 read allowed", "u:r:untrusted_app_27:s0:c512,c768",
             "u:object_r:app_data_file:s0:c512,c768", "file", ["read"], True),
            ("AOSP targetSdk30 W^X execute_no_trans denied",
             "u:r:untrusted_app_30:s0:c512,c768",
             "u:object_r:app_data_file:s0:c512,c768", "file",
             ["execute_no_trans"], False),
        ]:
            cmd = [evaluator, "eval", "--policy", policy, "--source", src,
                   "--target", tgt, "--class", klass]
            for p in perms:
                cmd += ["--perm", p]
            r = subprocess.run(cmd, capture_output=True, text=True)
            try:
                data = json.loads(r.stdout)
            except Exception:
                data = {}
            ok = (r.returncode == (0 if allowed else 1)
                  and data.get("classification") == "simulated"
                  and data.get("allowed") is allowed)
            checks.append({
                "id": desc,
                "classification": "POLICY_EVALUATED" if ok else "FAIL",
                "observed": {p["name"]: p["allowed"] for p in data.get("perms", [])},
                "expected_allowed": allowed,
                "evidence": "libsepol userspace evaluator on authentic AOSP 13 policy",
            })
    return checks


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", default=None)
    ap.add_argument("--env", default="", help="Termux Runtime environment name (optional)")
    ap.add_argument("--store", default=DEFAULT_STORE)
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--microvm-image", default="")
    ap.add_argument("--microvm-rootfs-image",
                    default=os.environ.get("TERMUX_MICROVM_ROOTFS_IMAGE", ""),
                    help="labeled ext4 rootfs image for the microVM")
    ap.add_argument("--microvm-mode", choices=["auto", "kvm", "tcg"], default="auto")
    ap.add_argument("--no-microvm", action="store_true")
    ap.add_argument("--device-tx", action="store_true",
                    help="also run the corpus on a physical Termux device via the tx bridge")
    ap.add_argument("--device-timeout", type=float, default=30.0)
    args = ap.parse_args()
    args.restore_rootfs = os.path.join(args.store, "rootfs")
    # With --env, use that environment's rootfs for the microVM too.
    if args.env:
        env_rootfs = os.path.join(args.store, "envs",
                                  platform.machine().replace("amd64", "x86_64"),
                                  args.env, "rootfs")
        if os.path.isdir(env_rootfs):
            args.restore_rootfs = env_rootfs

    cases = [c for c in case_definitions()]
    report = {
        "schema": 1,
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "host": {"arch": platform.machine(), "kernel": platform.release()},
        "reference": {
            "device": "Android 13 physical reference (API 33, targetSdk 28, aarch64, SELinux Enforcing)",
            "source": "termux-nix docs/ANDROID-CONSTRAINTS.md + termux-runtime reference JSON",
            "physical_device_run": "NOT_TESTED (no authorized device access in this run)",
        },
        "environments": [],
        "policy_checks": [],
    }

    rootfs = args.restore_rootfs
    rootfs_ok = os.path.exists(os.path.join(rootfs, PREFIX.lstrip("/"), "bin", "bash"))
    userns = userns_available()
    env_specs = []
    if rootfs_ok and userns:
        env_specs.append(("ns-fast", ["--fidelity", "fast"]))
        shim = os.path.join(RUNTIME_DIR, "src", "libtermux-selinux-sim-x86_64.so")
        if os.path.isfile(shim):
            env_specs.append(("ns-fast-selinux-sim", ["--fidelity", "fast", "--selinux", "simulated"]))
    if rootfs_ok:
        proot_bin = os.path.join(os.path.dirname(RUNTIME_DIR), "proot", "src", "proot")
        if os.path.exists(proot_bin) or os.path.exists(os.path.join(args.store, "runtime", "bin", "proot")):
            env_specs.append(("proot-android", ["--backend", "proot"]))
    microvm_arch = "x86_64"
    try:
        with open(os.path.join(args.microvm_image, "manifest.json")) as fh:
            microvm_arch = json.load(fh).get("arch", "x86_64")
    except (OSError, ValueError):
        if os.path.isfile(os.path.join(args.microvm_image, "Image")):
            microvm_arch = "aarch64"
    microvm_qemu = "qemu-system-aarch64" if microvm_arch == "aarch64" else "qemu-system-x86_64"
    microvm_ok = (not args.no_microvm and args.microvm_image and
                  (os.path.isfile(os.path.join(args.microvm_image, "bzImage")) or
                   os.path.isfile(os.path.join(args.microvm_image, "Image"))) and
                  os.path.isfile(os.path.join(args.microvm_image, "initrd.gz")) and
                  shutil.which(microvm_qemu) and rootfs_ok and
                  (not args.microvm_rootfs_image or os.path.isfile(args.microvm_rootfs_image)))

    if rootfs_ok and not userns:
        hl_cases = {}
        for case in cases:
            hl_cases[case["id"]] = {
                "classification": "HOST_LIMITATION",
                "reason": "unprivileged user namespaces unavailable on this host/runner",
                "scope": case["scope"],
                "reference": case["reference"],
                "observed": None,
            }
        report["environments"].append({
            "name": "ns-fast",
            "kind": "fast",
            "counts": {"HOST_LIMITATION": len(cases)},
            "note": "unprivileged user namespaces unavailable; never reported as PASS",
            "cases": hl_cases,
        })
        report["environments"].append({
            "name": "ns-fast-selinux-sim",
            "kind": "fast-simulated-selinux",
            "counts": {"HOST_LIMITATION": len(cases)},
            "note": "unprivileged user namespaces unavailable; never reported as PASS",
            "cases": {k: dict(v) for k, v in hl_cases.items()},
        })
    if not env_specs and not microvm_ok and not rootfs_ok:
        report["environments"].append({
            "name": "none",
            "kind": "unavailable",
            "counts": {"HOST_LIMITATION": len(cases)},
            "note": "no usable rootfs/userns/proot/microVM environment on this host",
            "cases": {},
        })
    for env_name, opts in env_specs:
        counts = {}
        results = {}
        for case in cases:
            obs = run_cli_env(args, env_name, opts, case, args.timeout)
            cls, reason = check_case(case, env_name, obs["rc"], obs["stdout"], obs["stderr"])
            counts[cls] = counts.get(cls, 0) + 1
            results[case["id"]] = {
                "classification": cls,
                "reason": reason,
                "scope": case["scope"],
                "reference": case["reference"],
                "observed": {
                    "rc": obs["rc"],
                    "stdout": obs["stdout"][-500:],
                    "stderr": obs["stderr"][-500:],
                    "elapsed_ms": obs["elapsed_ms"],
                    "timed_out": obs.get("timed_out", False),
                },
            }
        report["environments"].append({
            "name": env_name,
            "kind": "microvm-real-selinux" if env_name == "microvm" else
                    ("fast-simulated-selinux" if "selinux-sim" in env_name else
                     ("fast" if env_name == "ns-fast" else "hybrid-proot")),
            "counts": counts,
            "cases": results,
        })
    if microvm_ok:
        counts = {}
        results = {}
        # Nix is checked without booting when absent from the rootfs listing.
        host_nix = os.path.exists(os.path.join(rootfs, PREFIX.lstrip("/"), "bin", "nix"))
        sk = 0
        for case in cases:
            if case["check"] == "skip" or (case["scope"] == "nix" and not host_nix):
                cls = "NOT_TESTED"
                reason = ("covered by raw-syscall differential probe"
                          if case["check"] == "skip"
                          else "nix binary not present in microVM rootfs")
                obs = {"rc": None, "stdout": "", "stderr": "", "elapsed_ms": 0,
                       "timed_out": False}
            else:
                obs = run_microvm(args, case, args.timeout)
                cls, reason = check_case(case, "microvm", obs["rc"], obs["stdout"], obs["stderr"])
            counts[cls] = counts.get(cls, 0) + 1
            results[case["id"]] = {
                "classification": cls,
                "reason": reason,
                "scope": case["scope"],
                "reference": case["reference"],
                "observed": {
                    "rc": obs["rc"],
                    "stdout": obs["stdout"][-500:],
                    "stderr": obs["stderr"][-500:],
                    "elapsed_ms": obs["elapsed_ms"],
                    "timed_out": obs.get("timed_out", False),
                },
            }
        report["environments"].append({
            "name": "microvm",
            "kind": "microvm-real-selinux",
            "counts": counts,
            "cases": results,
        })

    device_metadata = None
    if args.device_tx:
        tx_ok, tx_reason = tx_status()
        if not tx_ok:
            report["environments"].append({
                "name": "physical-termux",
                "kind": "physical-device",
                "counts": {"NOT_TESTED": len(cases)},
                "note": f"physical Termux device unavailable via tx: {tx_reason}",
                "cases": {
                    c["id"]: {
                        "classification": "NOT_TESTED",
                        "reason": f"tx unavailable: {tx_reason}",
                        "scope": c["scope"],
                        "reference": c["reference"],
                        "observed": None,
                    } for c in cases
                },
            })
            report["reference"]["physical_device_run"] = f"NOT_TESTED ({tx_reason})"
        else:
            dev_work = f"{PREFIX}/tmp/trcorpus-dev-{os.getpid()}"
            tx_exec(f"mkdir -p {shlex.quote(dev_work)}", timeout=15)
            device_metadata = collect_device_metadata_tx()
            counts = {}
            results = {}
            try:
                for case in cases:
                    obs = run_device_tx(case, dev_work, args.device_timeout)
                    cls, reason = check_case(case, "physical-termux",
                                             obs["rc"], obs["stdout"], obs["stderr"])
                    counts[cls] = counts.get(cls, 0) + 1
                    results[case["id"]] = {
                        "classification": cls,
                        "reason": reason,
                        "scope": case["scope"],
                        "reference": case["reference"],
                        "observed": {
                            "rc": obs["rc"],
                            "stdout": obs["stdout"][-500:],
                            "stderr": obs["stderr"][-500:],
                            "elapsed_ms": obs["elapsed_ms"],
                            "timed_out": obs.get("timed_out", False),
                        },
                    }
            finally:
                tx_exec(f"rm -rf {shlex.quote(dev_work)}", timeout=15)
            report["environments"].append({
                "name": "physical-termux",
                "kind": "physical-device",
                "metadata": device_metadata,
                "counts": counts,
                "cases": results,
            })
            report["reference"]["physical_device_run"] = (
                "VERIFIED_DEVICE (tx transport in Termux app process)"
                if not counts.get("FAIL") else
                "FAIL (physical device run had mismatches)")
    report["device_metadata"] = device_metadata

    report["policy_checks"] = policy_checks(args)
    failed = False
    for env in report["environments"]:
        if env["counts"].get("FAIL", 0):
            failed = True
    for chk in report["policy_checks"]:
        if chk["classification"] == "FAIL":
            failed = True
    report["failed"] = failed
    report["classification_matrix"] = {
        "VERIFIED_DEVICE": "observed on an authorized physical Termux app process via tx (or NOT_TESTED if unavailable)",
        "VERIFIED_KERNEL": "microvm environment (real Linux 6.6 + AOSP SELinux enforcing)",
        "VERIFIED_SIMULATION": "ns-fast-selinux-sim modeled behavior / TRCX context resolution",
        "POLICY_EVALUATED": "libsepol evaluator on compiled AOSP 13 policy",
        "APPROXIMATE": "observed with documented approximation (e.g. PRoot uid 0)",
        "UNSUPPORTED": "behavior intentionally not implemented by that backend profile",
        "NOT_APPLICABLE": "environment variant lacks the interface (e.g. APT/dpkg absent on a termux-nix prefix); not a runtime incompatibility",
        "HOST_LIMITATION": "host capability unavailable (e.g. runner without userns)",
        "NOT_TESTED": "tool/image/device not available",
    }
    if args.out:
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w") as fh:
            json.dump(report, fh, indent=2, sort_keys=True)
            fh.write("\n")
    summary = {
        "environments": [
            {"name": e["name"], "kind": e.get("kind", "unknown"), "counts": e["counts"]}
            for e in report["environments"]
        ],
        "policy_checks": [
            {"id": c["id"], "classification": c["classification"],
             "observed": c["observed"]}
            for c in report["policy_checks"]
        ],
        "failed": failed,
    }
    print(json.dumps(summary, indent=2, sort_keys=True))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
