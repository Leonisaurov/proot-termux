#!/usr/bin/env python3
"""Paired benchmark for the Android compatibility engine (startup, seccomp
syscall overhead, SELinux evaluator). Kept light enough for local runs and CI;
intensive benchmarks belong in dedicated CI jobs."""
import argparse
import json
import csv
import os
import shutil
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
RUNTIME_DIR = os.path.dirname(HERE)
PROBE_SRC = os.path.join(HERE, "android_compat", "probe.c")
PROBE_BIN = os.path.join(HERE, "android_compat", "probe")
PREFIX = "/data/data/com.termux/files/usr"
GUEST_PROBE = PREFIX + "/tmp/tr-bench-probe"
FIXTURE_POLICY = os.path.join(HERE, "selinux", "fixture.policy")


def compile_probe():
    subprocess.run(["cc", "-nostdlib", "-static", "-ffreestanding", "-fno-builtin",
                    "-fno-stack-protector", "-fno-pie", "-no-pie", "-O2",
                    "-o", PROBE_BIN, PROBE_SRC], check=True)


def percentile(values, p):
    if not values:
        return 0.0
    s = sorted(values)
    idx = min(len(s) - 1, max(0, int(round((p / 100.0) * (len(s) - 1)))))
    return s[idx]


def time_cmd(cmd, timeout=60):
    t0 = time.perf_counter_ns()
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
    dt = (time.perf_counter_ns() - t0) / 1e6  # ms
    return dt, p.returncode, p.stdout.decode(errors="replace"), p.stderr.decode(errors="replace")


def find_helper(name, store):
    for cand in (os.path.join(store, "runtime", "bin", name),
                 os.path.join(RUNTIME_DIR, "src", name)):
        if os.access(cand, os.X_OK):
            return cand
    return None


def unshare_ok(rootfs):
    if not os.path.isfile(os.path.join(rootfs, "system/bin/linker64")):
        return False
    try:
        return subprocess.run(["unshare", "--user", "--map-root-user", "--mount", "--", "true"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              timeout=10).returncode == 0
    except Exception:
        return False


def parse_bench(stdout):
    for line in stdout.splitlines():
        if line.startswith("BENCH "):
            vals = {}
            for tok in line.split()[1:]:
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    vals[k] = v
            return int(vals.get("ns_per_op", "0"))
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(RUNTIME_DIR, "docs", "bench-compat-results.csv"))
    ap.add_argument("--reps", type=int, default=15)
    args = ap.parse_args()
    store = os.environ.get("TERMUX_RUNTIME_STORE", os.path.expanduser("~/.termux-runtime"))
    rootfs = os.path.join(store, "rootfs")
    launcher = find_helper("termux-exec-ns", store)
    seccomp_helper = find_helper("termux-seccomp", store)
    selinux_eval = find_helper("termux-selinux", store)
    policy = os.path.join(RUNTIME_DIR, "policies", "seccomp", "android13-app-target28-x86_64.bpf")
    if not os.path.isfile(policy):
        cand = os.path.join(store, "runtime", "policies", "seccomp", "android13-app-target28-x86_64.bpf")
        if os.path.isfile(cand):
            policy = cand
    if not (launcher and os.path.isfile(os.path.join(rootfs, "system/bin/linker64"))):
        print("SKIP: runtime store/rootfs/launcher not available", file=sys.stderr)
        return 77
    compile_probe()
    host_probe = os.path.join(rootfs, GUEST_PROBE.lstrip("/"))
    os.makedirs(os.path.dirname(host_probe), exist_ok=True)
    shutil.copy2(PROBE_BIN, host_probe)
    os.chmod(host_probe, 0o755)
    rows = []

    def add(component, metric, unit, values, note=""):
        rows.append({
            "component": component,
            "metric": metric,
            "unit": unit,
            "reps": len(values),
            "p50": f"{statistics.median(values):.3f}",
            "p95": f"{percentile(values, 95):.3f}",
            "p99": f"{percentile(values, 99):.3f}",
            "min": f"{min(values):.3f}",
            "max": f"{max(values):.3f}",
            "note": note,
        })

    base_launch = [launcher, rootfs, "--no-host-bind", "--minimal-devices", "--no-host-sys", "--",
                   PREFIX + "/bin/env", "PATH=" + PREFIX + "/bin", PREFIX + "/bin/true"]
    prof_launch = [launcher, rootfs, "--no-host-bind", "--minimal-devices", "--no-host-sys",
                   "--seccomp-profile", policy, "--",
                   PREFIX + "/bin/env", "PATH=" + PREFIX + "/bin", PREFIX + "/bin/true"]

    # Cold launcher startup, alternating order to reduce drift.
    base_ms, prof_ms = [], []
    for i in range(args.reps):
        if i % 2 == 0:
            d, rc, _, _ = time_cmd(base_launch); base_ms.append(d)
            d, rc2, _, _ = time_cmd(prof_launch); prof_ms.append(d)
        else:
            d, rc2, _, _ = time_cmd(prof_launch); prof_ms.append(d)
            d, rc, _, _ = time_cmd(base_launch); base_ms.append(d)
        assert rc == 0 and rc2 == 0, f"launcher failed rc={rc}/{rc2}"
    add("ns-launcher", "cold-start base (no seccomp)", "ms", base_ms)
    add("ns-launcher", "cold-start +seccomp-profile", "ms", prof_ms,
        "includes policy read/validate/prctl plus 1 BPF eval per syscall")
    med_base = statistics.median(base_ms)
    med_prof = statistics.median(prof_ms)
    add("ns-launcher", "delta profile vs base", "%", [(med_prof - med_base) / med_base * 100.0],
        "median delta, same host/run")

    # Guest syscall microbenchmarks, alternating no profile vs profile.
    for bench in ("bench_stat", "bench_open", "bench_getpid"):
        def run_guest(profile):
            cmd = [launcher, rootfs, "--no-host-bind", "--minimal-devices", "--no-host-sys"]
            if profile:
                cmd += ["--seccomp-profile", policy]
            cmd += ["--", PREFIX + "/bin/env", "PATH=" + PREFIX + "/bin",
                    GUEST_PROBE, bench, PREFIX + "/tmp"]
            d, rc, out, err = time_cmd(cmd)
            val = parse_bench(out)
            if val is None:
                raise RuntimeError(f"{bench} failed rc={rc}: {err[-200:]}")
            return val
        vals_off, vals_on = [], []
        for i in range(min(args.reps, 9)):
            if i % 2 == 0:
                vals_off.append(run_guest(False)); vals_on.append(run_guest(True))
            else:
                vals_on.append(run_guest(True)); vals_off.append(run_guest(False))
        add("seccomp-bpf", f"guest {bench} without profile", "ns/op", vals_off)
        add("seccomp-bpf", f"guest {bench} with profile", "ns/op", vals_on)
        off = statistics.median(vals_off); on = statistics.median(vals_on)
        add("seccomp-bpf", f"guest {bench} overhead", "%", [(on - off) / off * 100.0],
            "median paired delta; BPF filter evaluation cost")

    # Termux CLI fast android profile end-to-end startup.
    cli = os.path.join(RUNTIME_DIR, "termux")
    cli_vals = []
    for _ in range(min(args.reps, 9)):
        d, rc, _, err = time_cmd([cli, "run", "--profile", "android", "--fidelity", "fast", "--", "true"])
        if rc != 0:
            raise RuntimeError(f"termux fast profile failed: {err[-300:]}")
        cli_vals.append(d)
    add("termux-cli", "android --fidelity fast startup", "ms", cli_vals,
        "includes bash CLI parsing, seccomp profile, app uid, ns mounts")

    # Policy helper load cost (separate from execution cost).
    if seccomp_helper and os.path.isfile(policy):
        vals = []
        for _ in range(args.reps):
            d, rc, out, err = time_cmd([seccomp_helper, "--describe", policy])
            assert rc == 0, err
            vals.append(d)
        add("policy-pack", "seccomp profile read/validate", "ms", vals,
            "offline BPF pack; no runtime compilation")
    aosp_policy = os.path.join(RUNTIME_DIR, "policies", "selinux",
                               "aosp-android13-plat-vendor-ts28", "plat_vendor_sepolicy.policy")
    if selinux_eval and os.path.isfile(FIXTURE_POLICY):
        vals_info, vals_eval = [], []
        for _ in range(args.reps):
            d, rc, out, err = time_cmd([selinux_eval, "info", "--policy", FIXTURE_POLICY])
            assert rc == 0, err
            vals_info.append(d)
            d, rc, out, err = time_cmd([selinux_eval, "eval", "--policy", FIXTURE_POLICY,
                                        "--source", "u:r:untrusted_app_27:s0:c0.c3",
                                        "--target", "u:object_r:app_data_file:s0:c0.c3",
                                        "--class", "file", "--perm", "read"])
            assert rc == 0, err
            vals_eval.append(d)
        add("selinux-evaluator", "libsepol policy load (info)", "ms", vals_info,
            "fixture 2.7 KB; simulated evaluation, no kernel policy")
        add("selinux-evaluator", "eval decision (one-shot CLI)", "ms", vals_eval,
            "includes process start + policy load; not an enforcement path")
    if selinux_eval and os.path.isfile(aosp_policy):
        vals_info, vals_eval = [], []
        for _ in range(args.reps):
            d, rc, out, err = time_cmd([selinux_eval, "info", "--policy", aosp_policy])
            assert rc == 0, err
            vals_info.append(d)
            d, rc, out, err = time_cmd([
                selinux_eval, "eval", "--policy", aosp_policy,
                "--source", "u:r:untrusted_app_27:s0:c512,c768",
                "--target", "u:object_r:app_data_file:s0:c512,c768",
                "--class", "file", "--perm", "read", "--perm", "execute_no_trans", "--perm", "link"])
            assert rc in (0, 1), err
            vals_eval.append(d)
        add("selinux-evaluator", "AOSP 13 policy load (info)", "ms", vals_info,
            "571 KB combined AOSP platform+vendor policy; simulated")
        add("selinux-evaluator", "AOSP 13 eval decision (one-shot CLI)", "ms", vals_eval,
            "Termux targetSdk28 context; read/execute_no_trans/link decision")

    # Precomputed AOSP label/decision table: in-process lookup cost (no CLI fork).
    resolver = find_helper("termux-context", store)
    ctx_bin = os.path.join(RUNTIME_DIR, "policies", "selinux",
                           "aosp-android13-plat-vendor-ts28", "contexts.bin")
    dec_bin = os.path.join(RUNTIME_DIR, "policies", "selinux",
                           "aosp-android13-plat-vendor-ts28", "decisions.bin")
    if resolver and os.path.isfile(ctx_bin) and os.path.isfile(dec_bin):
        vals = []
        for _ in range(args.reps):
            d, rc, out, err = time_cmd([resolver, "bench", "--contexts", ctx_bin,
                                        "--decisions", dec_bin, "--iterations", "20000"])
            assert rc == 0, err
            vals.append(d)
        add("selinux-context", "TRCX/1 table open + 20k lookups (one-shot CLI)", "ms", vals,
            "in-process file_contexts/seapp/TRDC lookups; CLI startup included")
        try:
            info = json.loads(out)
            add("selinux-context", "TRCX/1 per lookup (in-process)", "ns/op",
                [info["ns_per_file_lookup"], info["ns_per_seapp_resolve"]],
                "paired sample from last run: file lookup, seapp resolve")
            add("selinux-context", "TRDC/1 per decision (in-process)", "ns/op",
                [info["ns_per_decision"]], "allowed mask lookup for app_data read")
        except Exception:
            pass

    # Fast Android profile startup: selinux disabled vs simulated (plan + variant).
    if unshare_ok(rootfs):
        cli_off, cli_sim = [], []
        for i in range(min(args.reps, 9)):
            def run_cli(extra):
                cmd = [cli, "run", "--profile", "android", "--fidelity", "fast"] + extra + ["--", "true"]
                d, rc, out, err = time_cmd(cmd)
                if rc != 0:
                    raise RuntimeError(f"termux fast profile failed: {err[-300:]}")
                return d
            if i % 2 == 0:
                cli_off.append(run_cli([])); cli_sim.append(run_cli(["--selinux", "simulated"]))
            else:
                cli_sim.append(run_cli(["--selinux", "simulated"])); cli_off.append(run_cli([]))
        add("termux-cli", "fast profile selinux=off", "ms", cli_off)
        add("termux-cli", "fast profile selinux=simulated (+AOSP plan)", "ms", cli_sim,
            "sources backend-plan.env and selects AOSP-derived simulated seccomp variant")
        med_off = statistics.median(cli_off); med_sim = statistics.median(cli_sim)
        add("termux-cli", "simulated SELinux plan overhead", "%",
            [(med_sim - med_off) / med_off * 100.0], "median paired delta")

    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    with open(args.out, "w", newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=list(rows[0].keys()), lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)
    try:
        os.unlink(host_probe)
    except OSError:
        pass
    for r in rows:
        print(f"{r['component']:18s} {r['metric']:42s} p50={r['p50']:>9s} p95={r['p95']:>9s} {r['unit']}")
    print(f"wrote {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
