#!/usr/bin/env python3
"""Differential Android compatibility test runner.

Runs the freestanding raw-syscall probe in several environments and records
observations + classifications (PASS/FAIL/UNSUPPORTED/NOT_TESTED/
HOST_LIMITATION) against the device reference semantics.

The same probe.c compiles for host x86_64/aarch64 and can be copied into a
Termux rootfs or pushed to a physical device / Droidloom / emulator.
"""
import argparse
import json
import os
import platform
import resource
import shutil
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
RUNTIME_DIR = os.path.dirname(os.path.dirname(HERE))
REPO_ROOT = os.path.dirname(RUNTIME_DIR)
TERMUX_CLI = os.path.join(RUNTIME_DIR, "termux")
PROBE_SRC = os.path.join(HERE, "probe.c")
PROBE_BIN = os.path.join(HERE, "probe")
REFERENCE_DEFAULT = os.path.join(HERE, "reference", "android13-termux-target28.json")
GUEST_PREFIX = "/data/data/com.termux/files/usr"
GUEST_TMP = GUEST_PREFIX + "/tmp"


def host_arch():
    m = platform.machine()
    return {"amd64": "x86_64", "arm64": "aarch64"}.get(m, m)


def kernel_release():
    return platform.release()


def compile_probe():
    if not os.path.exists(PROBE_SRC):
        return None
    out = PROBE_BIN
    if os.path.exists(out) and os.path.getmtime(out) >= os.path.getmtime(PROBE_SRC):
        return out
    cc = os.environ.get("CC", "cc")
    cmd = [cc, "-nostdlib", "-static", "-ffreestanding", "-fno-builtin",
           "-fno-stack-protector", "-fno-pie", "-no-pie", "-O2",
           "-o", out, PROBE_SRC]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(f"probe compile failed: {r.stderr}\n")
        return None
    return out


def parse_probe_output(stdout):
    for line in stdout.splitlines():
        if line.startswith("RESULT "):
            fields = {}
            for tok in line.split()[1:]:
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    fields[k] = v
            return fields
    return None


def run_once(cmd, cwd=None, timeout=30):
    def no_core():
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

    t0 = time.monotonic()
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True,
                           timeout=timeout, preexec_fn=no_core)
    except subprocess.TimeoutExpired:
        return {"result": "timeout", "exit_code": None, "signal": None,
                "elapsed_ms": round((time.monotonic() - t0) * 1000, 2),
                "stderr": "timeout"}
    elapsed = round((time.monotonic() - t0) * 1000, 2)
    rec = {"exit_code": p.returncode, "elapsed_ms": elapsed,
           "stderr": p.stderr.strip()[-300:]}
    if p.returncode < 0:
        rec["signal"] = -p.returncode
        rec["result"] = "signal"
        rec["fields"] = None
    else:
        fields = parse_probe_output(p.stdout)
        rec["fields"] = fields
        if fields is None and 128 < p.returncode < 160:
            # A shell wrapper (e.g. `termux run`) reports a child killed by
            # signal N as exit status 128+N and no RESULT line.
            rec["signal"] = p.returncode - 128
            rec["result"] = "signal"
        elif fields is None:
            rec["result"] = "error"
            rec["stdout"] = p.stdout.strip()[-300:]
        else:
            rc = int(fields.get("rc", "0"))
            errno = int(fields.get("errno", "0"))
            rec["rc"] = rc
            rec["errno"] = errno
            if rc >= 0 and p.returncode == 0:
                rec["result"] = "ok"
            elif rc < 0 and p.returncode == 0:
                rec["result"] = "error"
            else:
                rec["result"] = "error"
    return rec


def make_envs(args, probe, reference):
    envs = []
    arch = host_arch()
    policy_dir = None
    for cand in (os.path.join(RUNTIME_DIR, "policies", "seccomp"),
                 os.path.join(os.path.expanduser("~/.termux-runtime"),
                              "runtime", "policies", "seccomp")):
        if os.path.isfile(os.path.join(cand, "manifest.json")):
            policy_dir = cand
            break
    seccomp_helper = None
    for cand in (os.path.join(os.path.expanduser("~/.termux-runtime"), "runtime", "bin", "termux-seccomp"),
                 os.path.join(os.path.join(RUNTIME_DIR, "src"), "termux-seccomp")):
        if os.access(cand, os.X_OK):
            seccomp_helper = cand
            break

    workdir = args.workdir
    if not workdir:
        workdir = os.path.join(os.environ.get("TMPDIR", "/tmp/opencode"), f"tr-compat-{os.getpid()}")
    os.makedirs(workdir, exist_ok=True)

    envs.append({
        "name": "host",
        "kind": "baseline",
        "android_profile": False,
        "selinux_simulated": False,
        "run": lambda case: run_once([probe, case, workdir]),
    })

    profile_id = f"android13-app-target28-{arch}"
    if seccomp_helper and policy_dir and os.path.exists(os.path.join(policy_dir, profile_id + ".bpf")) and arch in ("x86_64", "aarch64"):
        prof = os.path.join(policy_dir, profile_id + ".bpf")
        envs.append({
            "name": "host-seccomp",
            "kind": "android-seccomp",
            "android_profile": True,
            "selinux_simulated": False,
            "seccomp_profile": profile_id,
            "run": lambda case, prof=prof: run_once([seccomp_helper, "--profile", prof, "--", probe, case, workdir]),
        })

    store = os.environ.get("TERMUX_RUNTIME_STORE", os.path.expanduser("~/.termux-runtime"))
    rootfs = os.path.join(store, "rootfs")
    guest_probe = GUEST_PREFIX + "/tmp/tr-compat-probe-" + str(os.getpid())
    host_guest_probe = os.path.join(rootfs, guest_probe.lstrip("/"))
    guest_work = GUEST_PREFIX + "/tmp/tr-compat-work-" + str(os.getpid())
    host_guest_work = os.path.join(rootfs, guest_work.lstrip("/"))
    can_guest = (arch in ("x86_64", "aarch64") and
                 os.path.exists(os.path.join(rootfs, "system/bin/linker64")))
    userns_ok = False
    if can_guest:
        try:
            userns_ok = subprocess.run(
                ["unshare", "--user", "--map-root-user", "--mount", "--", "true"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10
            ).returncode == 0
        except Exception:
            userns_ok = False

    if can_guest:
        os.makedirs(os.path.dirname(host_guest_probe), exist_ok=True)
        shutil.copy2(probe, host_guest_probe)
        os.chmod(host_guest_probe, 0o755)
        os.makedirs(host_guest_work, exist_ok=True)

        def cli_runner(extra_opts):
            def runner(case):
                cmd = [TERMUX_CLI, "run", "--profile", "android"] + extra_opts + [
                    "--", guest_probe, case, guest_work]
                return run_once(cmd, timeout=60)
            return runner

        if userns_ok:
            envs.append({
                "name": "ns-fast",
                "kind": "android-seccomp",
                "android_profile": True,
                "selinux_simulated": False,
                "seccomp_profile": profile_id,
                "run": cli_runner(["--fidelity", "fast"]),
            })
            if os.path.exists(os.path.join(policy_dir or "", profile_id + "-simulated-selinux.bpf")):
                envs.append({
                    "name": "ns-fast-selinux-sim",
                    "kind": "android-seccomp",
                    "android_profile": True,
                    "selinux_simulated": True,
                    "seccomp_profile": profile_id + "-simulated-selinux",
                    "run": cli_runner(["--fidelity", "fast", "--selinux", "simulated"]),
                })
        proot_bin = None
        for cand in (os.path.join(RUNTIME_DIR, "..", "proot", "src", "proot"),
                     os.path.join(store, "runtime", "bin", "proot")):
            if os.path.exists(cand):
                proot_bin = cand
                break
        if proot_bin:
            envs.append({
                "name": "proot-android",
                "kind": "android-hybrid",
                "android_profile": True,
                "selinux_simulated": False,
                "seccomp_profile": None,
                "run": cli_runner(["--backend", "proot"]),
            })

    if args.only:
        wanted = set(args.only.split(","))
        envs = [e for e in envs if e["name"] in wanted]
    return envs, rootfs, host_guest_probe, host_guest_work, workdir


def classify(env, case_name, spec, obs):
    exp = spec["expected"]
    klass = spec["class"]
    result = obs["result"]
    if env["kind"] == "baseline":
        if result in ("signal", "ok", "error"):
            return "PASS", "baseline observation (not compared to Android device reference)"
        return "FAIL", f"probe did not execute cleanly: {result}"
    if env["kind"] == "android-hybrid" and klass in ("seccomp-lethal", "seccomp-graceful", "selinux"):
        return "UNSUPPORTED", "hybrid PRoot profile does not enforce seccomp/SELinux policy packs (known gap)"
    if klass == "selinux" and not env["selinux_simulated"]:
        return "UNSUPPORTED", "SELinux is not simulated in this environment (use --selinux simulated on fast backend)"
    if exp["result"] == "signal":
        if result == "signal" and obs.get("signal") == exp.get("signal"):
            return "PASS", f"died by signal {obs.get('signal')} as expected"
        return "FAIL", f"expected signal {exp.get('signal')}, observed {result} signal={obs.get('signal')} rc={obs.get('rc')} errno={obs.get('errno')}"
    if exp["result"] == "not_killed":
        if result == "signal":
            return "FAIL", f"killed by signal {obs.get('signal')}; reference does not kill"
        if result in ("ok", "error"):
            if "errno" in exp and obs.get("errno") != exp["errno"]:
                return "FAIL", f"expected errno {exp['errno']}, observed {obs.get('errno')} rc={obs.get('rc')}"
            return "PASS", f"survived (rc={obs.get('rc')} errno={obs.get('errno')})"
        return "FAIL", f"probe failed: {result}"
    if exp["result"] == "ok":
        if result == "ok" and obs.get("rc", -1) >= 0:
            return "PASS", f"ok (rc={obs.get('rc')})"
        return "FAIL", f"expected ok, observed {result} rc={obs.get('rc')} errno={obs.get('errno')} signal={obs.get('signal')}"
    if exp["result"] == "error":
        if result == "error" and ("errno" not in exp or obs.get("errno") == exp["errno"]):
            return "PASS", f"error errno={obs.get('errno')} as expected"
        return "FAIL", f"expected error errno={exp.get('errno')}, observed {result} rc={obs.get('rc')} errno={obs.get('errno')} signal={obs.get('signal')}"
    return "FAIL", "unknown expectation"


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--reference", default=REFERENCE_DEFAULT)
    ap.add_argument("--out", default=None)
    ap.add_argument("--only", default="", help="comma-separated environment names")
    ap.add_argument("--workdir", default=None)
    ap.add_argument("--strict", action="store_true", help="exit nonzero on UNSUPPORTED/NOT_TESTED too")
    args = ap.parse_args()

    reference = json.load(open(args.reference))
    probe = compile_probe()
    if not probe:
        print(json.dumps({"error": "could not build probe", "results": []}))
        return 2

    envs, rootfs, host_guest_probe, host_guest_work, workdir = make_envs(args, probe, reference)
    report = {
        "schema": 1,
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "host": {"arch": host_arch(), "kernel": kernel_release(),
                 "seccomp_status": next((l.split(":", 1)[1].strip()
                                         for l in open("/proc/self/status") if l.startswith("Seccomp:")), "unknown")},
        "reference": {"id": reference.get("id"), "device": reference.get("device")},
        "environments": [],
    }
    failed = False
    try:
        for env in envs:
            cases = {}
            counts = {"PASS": 0, "FAIL": 0, "UNSUPPORTED": 0, "NOT_TESTED": 0, "HOST_LIMITATION": 0}
            for case_name, spec in reference["cases"].items():
                obs = env["run"](case_name)
                cls, reason = classify(env, case_name, spec, obs)
                counts[cls] += 1
                if cls == "FAIL":
                    failed = True
                cases[case_name] = {
                    "classification": cls,
                    "reason": reason,
                    "observed": obs,
                    "expected": spec["expected"],
                    "reference_class": spec["class"],
                    "confidence": spec.get("confidence"),
                    "evidence": spec.get("evidence"),
                }
            entry = {
                "name": env["name"],
                "kind": env["kind"],
                "android_profile": env["android_profile"],
                "selinux_simulated": env["selinux_simulated"],
                "seccomp_profile": env.get("seccomp_profile"),
                "counts": counts,
                "cases": cases,
            }
            report["environments"].append(entry)
    finally:
        if os.path.exists(host_guest_probe):
            try: os.unlink(host_guest_probe)
            except OSError: pass
        if os.path.isdir(host_guest_work):
            shutil.rmtree(host_guest_work, ignore_errors=True)
        shutil.rmtree(workdir, ignore_errors=True)

    if args.out:
        with open(args.out, "w") as fh:
            json.dump(report, fh, indent=2, sort_keys=True)
            fh.write("\n")
    print(json.dumps({
        "environments": [
            {"name": e["name"], "kind": e["kind"], "counts": e["counts"],
             "failures": {k: v["reason"] for k, v in e["cases"].items() if v["classification"] == "FAIL"}}
            for e in report["environments"]
        ]
    }, indent=2))
    if failed:
        return 1
    if args.strict:
        for e in report["environments"]:
            c = e["counts"]
            if c["UNSUPPORTED"] or c["NOT_TESTED"] or c["HOST_LIMITATION"]:
                return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
