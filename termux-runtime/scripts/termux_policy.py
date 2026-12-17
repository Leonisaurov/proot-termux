#!/usr/bin/env python3
"""Policy pack inspection and validation for Termux Runtime.

Reads the versioned policy pack manifests (seccomp BPF binaries and SELinux
policy packs) and verifies hashes and structure without compiling anything.
"""
import argparse
import glob
import hashlib
import json
import os
import struct
import sys


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def load_manifest(path):
    with open(path) as fh:
        return json.load(fh)


def selinux_packs(selinux_dir):
    packs = []
    if not selinux_dir or not os.path.isdir(selinux_dir):
        return packs
    for path in sorted(glob.glob(os.path.join(selinux_dir, "*", "manifest.json"))):
        try:
            packs.append((os.path.dirname(path), load_manifest(path)))
        except Exception as exc:
            packs.append((os.path.dirname(path), {"error": str(exc)}))
    return packs


def cmd_info(args):
    seccomp = None
    if args.seccomp_dir and os.path.isfile(os.path.join(args.seccomp_dir, "manifest.json")):
        seccomp = load_manifest(os.path.join(args.seccomp_dir, "manifest.json"))
    sel = selinux_packs(args.selinux_dir)
    out = {
        "seccomp_manifest": args.seccomp_dir if seccomp else None,
        "seccomp_profiles": seccomp.get("profiles", []) if seccomp else [],
        "seccomp_provenance": {
            "bionic_commit": seccomp.get("bionic_commit"),
            "linux_uapi_commit": seccomp.get("linux_uapi_commit"),
        } if seccomp else None,
        "selinux_packs": [
            {"dir": d, **m} for d, m in sel
        ],
        "classification_note": "All SELinux decisions are simulated in userspace; no pack enables kernel SELinux enforcing.",
    }
    if args.json:
        print(json.dumps(out, indent=2, sort_keys=True))
        return 0
    print("Seccomp policy packs:")
    if not seccomp:
        print("  (none found)")
    else:
        print(f"  manifest: {args.seccomp_dir}/manifest.json")
        print(f"  bionic commit: {seccomp.get('bionic_commit')}")
        print(f"  linux uapi commit: {seccomp.get('linux_uapi_commit')}")
        for p in seccomp.get("profiles", []):
            print(f"  - {p['id']}: android={p.get('android_release')} api={p.get('android_api')} "
                  f"target_sdk={p.get('target_sdk')} arch={p.get('arch')} "
                  f"insns={p.get('bpf_instructions')} sha256={p.get('sha256', '')[:16]}... "
                  f"class={p.get('classification')}")
    print("SELinux policy packs (userspace evaluation/simulation only):")
    if not sel:
        print("  (none found)")
    for d, m in sel:
        if "error" in m:
            print(f"  - {d}: invalid manifest: {m['error']}")
            continue
        print(f"  - {m.get('id')} v{m.get('version')}: classification={m.get('classification')} "
              f"android_api={m.get('android_api')} target_sdk={m.get('target_sdk')} "
              f"domains={','.join(m.get('domains', []))} sha256={str(m.get('sha256',''))[:16]}...")
    return 0


def validate_bpf_header(path):
    with open(path, "rb") as fh:
        data = fh.read(33)
    if len(data) < 32 or data[:4] != b"TRBP":
        return False, "bad magic/size"
    version, _flags, primary, secondary, count = struct.unpack("<HHIII", data[4:20])
    if version != 1 or count == 0 or count > 4096:
        return False, f"bad header version={version} insns={count}"
    size = os.path.getsize(path)
    if size != 32 + count * 8:
        return False, f"size mismatch {size} != {32 + count * 8}"
    return True, f"version=1 primary=0x{primary:x} secondary=0x{secondary:x} insns={count}"


def parse_env_plan(path):
    out = {}
    with open(path) as fh:
        for line in fh:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            out[k] = v
    return out


def eval_policy(evaluator, policy_path, source, target, klass, perms):
    import subprocess
    cmd = [evaluator, "eval", "--policy", policy_path, "--source", source,
           "--target", target, "--class", klass]
    for p in perms:
        cmd += ["--perm", p]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode == 2:
        return None, r.stderr.strip() or r.stdout.strip()
    try:
        data = json.loads(r.stdout)
    except json.JSONDecodeError:
        return None, "non-JSON evaluator output"
    return {e["name"]: bool(e["allowed"]) for e in data.get("perms", [])}, None


def validate_selinux_decisions(m, d, policy_path, evaluator):
    errors = 0
    plan_path = os.path.join(d, "backend-plan.env")
    if os.path.isfile(plan_path) and isinstance(m.get("decisions"), dict):
        plan = parse_env_plan(plan_path)
        sdk = str(plan.get("SELINUX_TARGET_SDK", ""))
        dec = m["decisions"].get(sdk, {}).get("decisions", {})
        checks = [
            ("SELINUX_HARDLINK_APP_DATA_DENY",
             dec.get("app_data_file:file", {}).get("link") is False),
            ("SELINUX_EXECUTE_APP_DATA_ALLOWED",
             dec.get("app_data_file:file", {}).get("execute_no_trans") is True),
            ("SELINUX_READ_SYSTEM_FILE_ALLOWED",
             dec.get("system_file:file", {}).get("read") is True),
            ("SELINUX_WRITE_APP_DATA_ALLOWED",
             dec.get("app_data_file:file", {}).get("write") is True),
        ]
        for key, expected in checks:
            got = plan.get(key) == "1"
            if got != expected:
                print(f"FAIL: {m.get('id')}: backend plan {key}={plan.get(key)} inconsistent with manifest decisions")
                errors += 1
        if plan.get("SELINUX_POLICY_SHA256") != m.get("sha256"):
            print(f"FAIL: {m.get('id')}: backend plan policy sha256 mismatch")
            errors += 1
        elif errors == 0:
            print(f"PASS: {m.get('id')}: backend plan matches manifest decisions (targetSdk {sdk})")
    if evaluator and os.access(evaluator, os.X_OK) and isinstance(m.get("decisions"), dict):
        for sdk, info in sorted(m["decisions"].items()):
            source = info["context"]
            domain = info["domain"]
            ok = True
            for key, expected in info["decisions"].items():
                tname, klass = key.split(":")
                if tname == "app_data_file":
                    # context levels are shared; transform domain type to file label
                    level = info["context"].split(":", 3)[-1]
                    target = f"u:object_r:app_data_file:{level}"
                else:
                    target = "u:object_r:system_file:s0"
                allowed, err = eval_policy(evaluator, policy_path, source, target, klass, list(expected.keys()))
                if allowed is None:
                    print(f"FAIL: {m.get('id')}: evaluator error for targetSdk {sdk} {key}: {err}")
                    ok = False
                    break
                if allowed != expected:
                    print(f"FAIL: {m.get('id')}: manifest decisions differ from evaluator for sdk={sdk} {key}: {allowed} != {expected}")
                    ok = False
                    break
            if ok:
                print(f"PASS: {m.get('id')}: evaluator reproduces all manifest decisions for targetSdk {sdk} ({domain})")
            else:
                errors += 1
    return errors


def cmd_validate(args):
    errors = 0
    if args.seccomp_dir:
        mpath = os.path.join(args.seccomp_dir, "manifest.json")
        if not os.path.isfile(mpath):
            print(f"FAIL: missing {mpath}")
            errors += 1
        else:
            manifest = load_manifest(mpath)
            for p in manifest.get("profiles", []):
                fpath = os.path.join(args.seccomp_dir, p["file"])
                if not os.path.isfile(fpath):
                    print(f"FAIL: {p['id']}: missing {fpath}")
                    errors += 1
                    continue
                actual = sha256_file(fpath)
                if actual != p.get("sha256"):
                    print(f"FAIL: {p['id']}: sha256 mismatch {actual} != {p.get('sha256')}")
                    errors += 1
                    continue
                ok, detail = validate_bpf_header(fpath)
                if not ok:
                    print(f"FAIL: {p['id']}: {detail}")
                    errors += 1
                    continue
                print(f"PASS: {p['id']}: sha256 ok, TRBP {detail}")
    if args.selinux_dir:
        for d, m in selinux_packs(args.selinux_dir):
            if "error" in m:
                print(f"FAIL: {d}: invalid manifest: {m['error']}")
                errors += 1
                continue
            if not m.get("sha256"):
                print(f"FAIL: {m.get('id', d)}: manifest missing sha256")
                errors += 1
                continue
            sp = m.get("selinux_policy", {})
            policy_rel = sp.get("path")
            if policy_rel:
                policy_path = os.path.normpath(os.path.join(d, policy_rel))
                if not os.path.isfile(policy_path):
                    print(f"FAIL: {m.get('id')}: missing policy {policy_path}")
                    errors += 1
                    continue
                expected = sp.get("sha256", m.get("sha256"))
                actual = sha256_file(policy_path)
                if actual != expected:
                    print(f"FAIL: {m.get('id')}: policy sha256 mismatch")
                    errors += 1
                    continue
                print(f"PASS: {m.get('id')}: policy sha256 ok ({actual[:16]}...), "
                      f"classification={m.get('classification')}")
                errors += validate_selinux_decisions(m, d, policy_path, args.evaluator)
            else:
                print(f"PASS: {m.get('id')}: manifest sha256 present (policy path external/not included)")
    if args.evaluator and os.access(args.evaluator, os.X_OK) and args.selinux_dir:
        for d, m in selinux_packs(args.selinux_dir):
            sp = m.get("selinux_policy", {}) if isinstance(m, dict) else {}
            if sp.get("path"):
                policy_path = os.path.normpath(os.path.join(d, sp["path"]))
                if os.path.isfile(policy_path):
                    import subprocess
                    r = subprocess.run([args.evaluator, "info", "--policy", policy_path],
                                       capture_output=True, text=True)
                    if r.returncode == 0:
                        try:
                            info = json.loads(r.stdout)
                            if info.get("classification") == "simulated":
                                print(f"PASS: evaluator reads {m.get('id')} (engine={info.get('engine')}, version {info.get('version')})")
                            else:
                                print(f"FAIL: evaluator classification is not simulated: {r.stdout.strip()}")
                                errors += 1
                        except json.JSONDecodeError:
                            print(f"FAIL: evaluator returned non-JSON for {m.get('id')}")
                            errors += 1
                    else:
                        print(f"FAIL: evaluator rejected {policy_path}: {r.stderr.strip()}")
                        errors += 1
    if errors:
        print(f"policy validate: {errors} error(s)")
        return 1
    print("policy validate: all checks passed")
    return 0


def main():
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="action", required=True)
    for name in ("info", "validate"):
        p = sub.add_parser(name)
        p.add_argument("--seccomp-dir", default=None)
        p.add_argument("--selinux-dir", default=None)
        p.add_argument("--evaluator", default=None)
        if name == "info":
            p.add_argument("--json", action="store_true")
    args = ap.parse_args()
    if args.seccomp_dir is None:
        cand = os.path.join(here, "policies", "seccomp")
        if os.path.isfile(os.path.join(cand, "manifest.json")):
            args.seccomp_dir = cand
    if args.selinux_dir is None:
        cand = os.path.join(here, "policies", "selinux")
        if os.path.isdir(cand):
            args.selinux_dir = cand
    if args.action == "info":
        return cmd_info(args)
    return cmd_validate(args)


if __name__ == "__main__":
    sys.exit(main())
