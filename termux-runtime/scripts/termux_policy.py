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



def parse_env_plan_map(path):
    return parse_env_plan(path)


def validate_context_table(m, d, resolver):
    errors = 0
    cr = m.get("context_resolution")
    if not isinstance(cr, dict):
        if (m.get("provenance") or {}).get("origin") == "aosp-sources":
            print(f"FAIL: {m.get('id')}: manifest missing context_resolution")
            return 1
        print(f"SKIP: {m.get('id')}: non-AOSP fixture has no context table")
        return 0
    table_rel = cr.get("path")
    table_path = os.path.normpath(os.path.join(d, table_rel)) if table_rel else None
    if not table_path or not os.path.isfile(table_path):
        print(f"FAIL: {m.get('id')}: missing context table {table_path}")
        return 1
    actual_sha = sha256_file(table_path)
    if actual_sha != cr.get("sha256"):
        print(f"FAIL: {m.get('id')}: contexts.bin sha256 mismatch")
        errors += 1
    size = os.path.getsize(table_path)
    if size != cr.get("size_bytes"):
        print(f"FAIL: {m.get('id')}: contexts.bin size mismatch")
        errors += 1
    with open(table_path, "rb") as fh:
        header = fh.read(96)
    if len(header) != 96 or header[:4] != b"TRCX":
        print(f"FAIL: {m.get('id')}: contexts.bin bad magic/header")
        return errors + 1
    import struct
    (version, header_size, flags, fc_count, seapp_count, type_count,
     _r0, fc_off, seapp_off, type_off, strings_off, strings_size,
     _r1) = struct.unpack("<IIIIIIIIIIIII", header[4:56])
    policy_sha = header[56:88].hex()
    stats = cr.get("stats", {})
    checks = [
        (version == 1 and header_size == 96 and flags == 0,
         "TRCX/1 header"),
        (fc_count == stats.get("file_contexts_entries"),
         "file_contexts entry count"),
        (seapp_count == stats.get("seapp_entries"),
         "seapp entry count"),
        (type_count == stats.get("type_names"), "type name count"),
        (strings_size == stats.get("strings_bytes"), "string table size"),
        (policy_sha == m.get("sha256"), "embedded policy sha256 matches manifest"),
        (fc_off + fc_count * 32 <= size and seapp_off + seapp_count * 40 <= size and
         type_off + type_count * 4 <= size and strings_off + strings_size <= size,
         "table section bounds"),
        (strings_off + strings_size == size, "table has no trailing bytes"),
    ]
    for cond, label in checks:
        if not cond:
            print(f"FAIL: {m.get('id')}: contexts.bin {label}")
            errors += 1
    if errors == 0:
        print(f"PASS: {m.get('id')}: contexts.bin TRCX/1 hash/header ok "
              f"({fc_count} file rules, {seapp_count} seapp rules, {type_count} types)")
    if not resolver:
        print(f"SKIP: {m.get('id')}: context resolver unavailable (termux-context not built)")
        return errors
    if not os.access(resolver, os.X_OK):
        print(f"FAIL: {m.get('id')}: context resolver not executable: {resolver}")
        return errors + 1
    import subprocess
    mode_names = {0o100000: "file", 0o040000: "dir", 0o120000: "symlink",
                  0o020000: "char", 0o060000: "block", 0o010000: "fifo",
                  0o140000: "socket"}
    examples = cr.get("examples", [])
    if not examples:
        print(f"FAIL: {m.get('id')}: no context resolution examples")
        return errors + 1
    for ex in examples:
        if ex.get("kind") == "file":
            cmd = [resolver, "file", "--contexts", table_path,
                   "--path", ex["path"],
                   "--mode", mode_names.get(ex.get("mode", 0o100000), "file")]
            if ex.get("uid") is not None:
                cmd += ["--uid", str(ex["uid"])]
            if ex.get("seinfo"):
                cmd += ["--seinfo", ex["seinfo"]]
            if ex.get("package"):
                cmd += ["--package", ex["package"]]
        else:
            cmd = [resolver, "seapp", "--contexts", table_path,
                   "--kind", ex["seapp_kind"], "--uid", str(ex["uid"])]
            if ex.get("seinfo"):
                cmd += ["--seinfo", ex["seinfo"]]
            if ex.get("package"):
                cmd += ["--package", ex["package"]]
        r = subprocess.run(cmd, capture_output=True, text=True)
        try:
            data = json.loads(r.stdout)
        except json.JSONDecodeError:
            print(f"FAIL: {m.get('id')}: resolver returned non-JSON for {ex}: {r.stdout[:120]}")
            errors += 1
            continue
        if data.get("classification") != "simulated":
            print(f"FAIL: {m.get('id')}: resolver classification is not simulated: {data}")
            errors += 1
            continue
        if r.returncode != 0 or data.get("context") != ex.get("context"):
            print(f"FAIL: {m.get('id')}: resolver mismatch for {ex}: got {data}")
            errors += 1
    if errors == 0:
        print(f"PASS: {m.get('id')}: context resolver reproduces all {len(examples)} manifest examples")
    # Backend plan fields must agree with the resolution examples for uid 10001.
    plan_path = os.path.join(d, "backend-plan.env")
    if os.path.isfile(plan_path):
        plan = parse_env_plan(plan_path)
        proc_ex = next((e for e in examples if e.get("kind") == "seapp" and
                        e.get("seapp_kind") == "domain" and e.get("uid") == 10001 and
                        "targetSdkVersion=28" in e.get("seinfo", "")), None)
        data_ex = next((e for e in examples if e.get("kind") == "seapp" and
                        e.get("seapp_kind") == "type" and e.get("uid") == 10001 and
                        "targetSdkVersion=28" in e.get("seinfo", "")), None)
        if plan.get("SELINUX_CONTEXTS_SHA256") != cr.get("sha256") or \
           plan.get("SELINUX_PROCESS_CONTEXT") != (proc_ex or {}).get("context") or \
           plan.get("SELINUX_APP_DATA_CONTEXT") != (data_ex or {}).get("context"):
            print(f"FAIL: {m.get('id')}: backend plan context fields inconsistent with manifest")
            errors += 1
        else:
            print(f"PASS: {m.get('id')}: backend plan context fields match TRCX examples")
    return errors


def validate_decision_table(m, d, resolver):
    errors = 0
    dt = m.get("decision_table")
    if not isinstance(dt, dict):
        if (m.get("provenance") or {}).get("origin") == "aosp-sources":
            print(f"FAIL: {m.get('id')}: manifest missing decision_table")
            return 1
        return 0
    path_rel = dt.get("path") or "decisions.bin"
    path = os.path.normpath(os.path.join(d, path_rel))
    if not os.path.isfile(path):
        print(f"FAIL: {m.get('id')}: missing decision table {path}")
        return 1
    actual = sha256_file(path)
    if actual != dt.get("sha256"):
        print(f"FAIL: {m.get('id')}: decisions.bin sha256 mismatch")
        errors += 1
    if os.path.getsize(path) != dt.get("size_bytes"):
        print(f"FAIL: {m.get('id')}: decisions.bin size mismatch")
        errors += 1
    blob = open(path, "rb").read()
    if len(blob) < 104 or blob[:4] != b"TRDC":
        print(f"FAIL: {m.get('id')}: decisions.bin bad magic/header")
        return errors + 1
    import struct
    vals = struct.unpack("<4s15I", blob[:64])
    (_magic, version, hsize, domains, types, classes, entries, perms,
     dom_off, type_off, cls_off, perm_off, ent_off, str_off, str_size, _r) = vals
    sha = blob[64:96].hex()
    checks = [
        (version == 1 and hsize == 104, "TRDC/1 header"),
        (domains == len(dt.get("domains", [])), "domain count"),
        (types == dt.get("types"), "type count"),
        (classes == len(dt.get("classes", [])), "class count"),
        (entries == domains * types * classes and entries == dt.get("entries"), "entry count"),
        (perms == dt.get("perm_entries"), "permission entry count"),
        (sha == m.get("sha256"), "embedded policy sha256"),
        (dom_off + domains * 4 <= len(blob) and type_off + types * 8 <= len(blob) and
         cls_off + classes * 12 <= len(blob) and perm_off + perms * 8 <= len(blob) and
         ent_off + entries * 4 <= len(blob) and str_off + str_size == len(blob),
         "section bounds"),
    ]
    for cond, label in checks:
        if not cond:
            print(f"FAIL: {m.get('id')}: decisions.bin {label}")
            errors += 1
    if errors == 0:
        print(f"PASS: {m.get('id')}: decisions.bin TRDC/1 hash/header ok "
              f"({domains} domains x {types} types x {classes} classes, {entries} masks)")
    if resolver and os.access(resolver, os.X_OK) and isinstance(m.get("decisions"), dict):
        import subprocess
        checked = 0
        for sdk in ("28", "30"):
            info = m["decisions"].get(sdk)
            if not info:
                continue
            level = info["context"].split(":", 3)[-1]
            src = info["context"]
            tgt = f"u:object_r:app_data_file:{level}"
            expected = info["decisions"].get("app_data_file:file", {})
            if not expected:
                continue
            cmd = [resolver, "decide", "--decisions", path, "--source", src,
                   "--target", tgt, "--class", "file"]
            for perm in expected:
                cmd += ["--perm", perm]
            r = subprocess.run(cmd, capture_output=True, text=True)
            try:
                data = json.loads(r.stdout)
            except json.JSONDecodeError:
                print(f"FAIL: {m.get('id')}: decide non-JSON for sdk {sdk}: {r.stdout[:120]}")
                errors += 1
                continue
            got = {p["name"]: p.get("allowed") for p in data.get("perms", [])
                   if p.get("supported", True)}
            mismatches = {k: (expected[k], got.get(k)) for k in expected if got.get(k) != expected[k]}
            if data.get("classification") != "simulated" or data.get("engine") != "decision-table" or mismatches:
                print(f"FAIL: {m.get('id')}: TRDC decisions differ from manifest for sdk {sdk}: {mismatches}")
                errors += 1
            else:
                checked += 1
        if errors == 0 and checked:
            print(f"PASS: {m.get('id')}: TRDC precomputed masks reproduce manifest app_data decisions for targetSdk 28/30")
    plan_path = os.path.join(d, "backend-plan.env")
    if os.path.isfile(plan_path):
        plan = parse_env_plan(plan_path)
        if plan.get("SELINUX_DECISIONS_SHA256") != dt.get("sha256"):
            print(f"FAIL: {m.get('id')}: backend plan decisions sha inconsistent")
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
                errors += validate_context_table(m, d, args.context_resolver)
                errors += validate_decision_table(m, d, args.context_resolver)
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
        p.add_argument("--context-resolver", default=None)
        if name == "info":
            p.add_argument("--json", action="store_true")
    args = ap.parse_args()
    if args.context_resolver is None:
        cand = os.path.join(here, "src", "termux-context")
        if os.access(cand, os.X_OK):
            args.context_resolver = cand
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
