#!/usr/bin/env python3
"""Build an authentic AOSP Android 13 SELinux policy pack (platform + AOSP
generic vendor) from pinned sources, reproducible offline once cached.

Sources (pinned commits from AOSP android13-release):
  - platform/system/sepolicy: 6f6029407a5e7059e2ae2ac2e6cfd0c9b4e00509
  - platform/external/selinux: 485bf1839c176d68f2552912afee391de83c9714
    (v3.3; Android's checkpolicy truncates 32-bit ioctl xperms to 16 bits,
     matching the kernel ioctl xperm semantics used by AOSP policy)

The script compiles:
  - plat_sepolicy.policy        (public + private platform policy)
  - plat_vendor_sepolicy.policy (platform + AOSP vendor/* policy rules)
and, when the libsepol evaluator is available, evaluates a context/decision
matrix for Termux's app domain (targetSdk 28 -> untrusted_app_27) and later
target SDK domains. Results are written into a manifest with provenance,
hashes, contexts, decisions and a backend enforcement plan.
"""
import argparse
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.error
import urllib.request

RELEASES = {
    "13": {
        "sepolicy_commit": "6f6029407a5e7059e2ae2ac2e6cfd0c9b4e00509",
        "selinux_commit": "485bf1839c176d68f2552912afee391de83c9714",
        "sepolicy_tree_sha256": "6fe2f209333ca1e1511e834c9f194799d981d4d867e69624a8ac1fe61d9f86bb",
        "selinux_tree_sha256": "f5d38b8b0a6e9367831d252204e7e7bb0618098501cd1628db2e315500177ed4",
        "android_api": 33,
        "policy_version": 30,
        "selinux_version": "3.3",
        "domains": [(28, "untrusted_app_27"), (29, "untrusted_app_29"),
                    (30, "untrusted_app_30"), (32, "untrusted_app")],
    },
    "14": {
        "sepolicy_commit": "7595d4f4c36d27150d247701f3f87fb512b68d18",
        "selinux_commit": "48691508f03d1b3861522fdbf7536a9c4d325700",
        "sepolicy_tree_sha256": "05548e288c0626f52372e43f45df2df92cb2d372918e419c834235fabb0b5b9f",
        "selinux_tree_sha256": "a131d6ab458915cca89f686ea8833d2b3dcd38a51fdc5de3a0cda66fda8453c4",
        "android_api": 34,
        "policy_version": 30,
        "selinux_version": "3.5",
        "domains": [(28, "untrusted_app_27"), (29, "untrusted_app_29"),
                    (30, "untrusted_app_30"), (32, "untrusted_app_32"),
                    (34, "untrusted_app")],
    },
}

MLS_SENS = 1
MLS_CATS = 1024
TARGET_ARCH = "arm64"

PATTERNS = [
    "security_classes", "initial_sids", "access_vectors", "global_macros",
    "neverallow_macros", "mls_macros", "mls_decl", "mls", "policy_capabilities",
    "te_macros", "attributes", "ioctl_defines", "ioctl_macros", "*.te",
    "roles_decl", "roles", "users", "initial_sid_contexts", "fs_use",
    "genfs_contexts", "port_contexts",
]
ORDER = {p: i for i, p in enumerate(PATTERNS)}

M4_COMMON = [
    "m4", "--fatal-warnings",
    "-D", f"mls_num_sens={MLS_SENS}", "-D", f"mls_num_cats={MLS_CATS}",
    "-D", f"target_arch={TARGET_ARCH}",
    "-D", "target_with_asan=false",
    "-D", "target_with_dexpreopt=false",
    "-D", "target_with_native_coverage=false",
    "-D", "target_build_variant=user",
    "-D", "target_full_treble=true",
    "-D", "target_compatible_property=true",
    "-D", "target_treble_sysprop_neverallow=true",
    "-D", "target_enforce_sysprop_owner=true",
    "-D", "target_exclude_build_test=false",
    "-D", "target_requires_insecure_execmem_for_swiftshader=false",
    "-D", "target_enforce_debugfs_restriction=true",
    "-D", "target_recovery=false",
    "-s",
]

MATRIX = {
    "app_data_file:file": ["read", "write", "execute", "execute_no_trans",
                           "link", "unlink", "rename"],
    "app_data_file:dir": ["read", "write", "search", "add_name", "remove_name"],
    "system_file:file": ["read", "open", "getattr", "execute",
                         "execute_no_trans", "map"],
}


def cache_dir(args):
    if args.cache:
        return args.cache
    env = os.environ.get("TERMUX_RUNTIME_AOSP_CACHE")
    if env:
        return env
    base = os.environ.get("XDG_CACHE_HOME", os.path.expanduser("~/.cache"))
    return os.path.join(base, "termux-runtime", "aosp-selinux")


def fetch_with_retries(url, dest, retries=3):
    last = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "termux-runtime-aosp-pack"})
            with urllib.request.urlopen(req, timeout=120) as resp, open(dest + ".part", "wb") as out:
                shutil.copyfileobj(resp, out)
            os.replace(dest + ".part", dest)
            return
        except urllib.error.HTTPError as exc:
            last = exc
            if exc.code == 429 or 500 <= exc.code < 600:
                time.sleep(2 * (attempt + 1))
                continue
            raise
        except Exception as exc:  # noqa: BLE001
            last = exc
            time.sleep(2 * (attempt + 1))
    raise last


def archive_tree_digest(path):
    h = hashlib.sha256()
    count = 0
    with tarfile.open(path, "r:gz") as tf:
        members = sorted((m for m in tf.getmembers() if m.isfile()), key=lambda m: m.name)
        for m in members:
            h.update(m.name.encode())
            h.update(b"\0")
            h.update(tf.extractfile(m).read())
            h.update(b"\0")
            count += 1
    return h.hexdigest(), count


def safe_extract(tar_path, dest):
    if not os.path.isdir(dest):
        os.makedirs(dest, exist_ok=True)
        with tarfile.open(tar_path, "r:gz") as tf:
            for m in tf.getmembers():
                if m.name.startswith("/") or ".." in m.name.split("/"):
                    raise SystemExit(f"unsafe path in archive: {m.name}")
                if not (m.isfile() or m.isdir() or m.issym()):
                    continue
                tf.extract(m, dest, filter="data")


def ensure_source(cache, name, url, expected_digest, extract_name):
    archive = os.path.join(cache, name + ".tar.gz")
    if not os.path.exists(archive):
        print(f"fetching {url}", file=sys.stderr)
        fetch_with_retries(url, archive)
    digest, count = archive_tree_digest(archive)
    if digest != expected_digest:
        raise SystemExit(f"{name}: source tree digest mismatch {digest} != {expected_digest}")
    extracted = os.path.join(cache, extract_name)
    if not os.path.isdir(extracted):
        print(f"extracting {name} ({count} files)", file=sys.stderr)
        safe_extract(archive, extracted)
    return extracted, digest


def build_tools(cache, selinux_src, selinux_commit):
    tools_dir = os.path.join(cache, "tools", selinux_commit)
    checkpolicy = os.path.join(tools_dir, "checkpolicy")
    if os.path.isfile(checkpolicy) and os.access(checkpolicy, os.X_OK):
        return checkpolicy
    print("building pinned AOSP libsepol + checkpolicy", file=sys.stderr)
    libsepol = os.path.join(selinux_src, "libsepol")
    cflags = ("-std=gnu17 -Wall -O2 -fno-strict-aliasing -I. -I../include "
              "-D_GNU_SOURCE -I../cil/include -DHAVE_REALLOCARRAY -fPIC")
    r = subprocess.run(["make", "-C", "src", "-j2", f"CFLAGS={cflags}"],
                       cwd=libsepol, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stdout[-2000:] + r.stderr[-2000:])
        raise SystemExit("AOSP libsepol build failed")
    lib = os.path.join(libsepol, "src", "libsepol.a")
    chk = os.path.join(selinux_src, "checkpolicy")
    ccflags = "-std=gnu17 -g -Wall -O2 -fno-strict-aliasing -I../libsepol/include"
    r = subprocess.run(
        ["make", "-j2", f"CFLAGS={ccflags}", f"LIBSEPOLA={lib}",
         "LDLIBS_LIBSEPOLA=", "checkpolicy"],
        cwd=chk, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stdout[-2000:] + r.stderr[-2000:])
        raise SystemExit("AOSP checkpolicy build failed")
    os.makedirs(tools_dir, exist_ok=True)
    shutil.copy2(os.path.join(chk, "checkpolicy"), checkpolicy)
    return checkpolicy


def collect_files(sepolicy_src, dirs):
    files = []
    for d in dirs:
        for pat in PATTERNS:
            import glob
            for path in sorted(glob.glob(os.path.join(sepolicy_src, d, pat))):
                if os.path.isfile(path):
                    files.append(path)

    def key(path):
        b = os.path.basename(path)
        if b in ORDER:
            return ORDER[b]
        return ORDER["*.te"] if b.endswith(".te") else len(PATTERNS)
    files.sort(key=key)
    return files


def build_conf(sepolicy_src, dirs, out_path):
    files = collect_files(sepolicy_src, dirs)
    with open(out_path, "wb") as out:
        r = subprocess.run(M4_COMMON + files, stdout=out, stderr=subprocess.PIPE)
    if r.returncode != 0:
        sys.stderr.write(r.stderr.decode(errors="replace")[-2000:])
        raise SystemExit(f"m4 failed for {out_path}")
    return len(files)


def compile_policy(checkpolicy, conf, out_policy, policy_version):
    r = subprocess.run([checkpolicy, "-M", "-c", str(policy_version), "-o", out_policy, conf],
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stdout[-2000:] + r.stderr[-2000:])
        raise SystemExit(f"checkpolicy failed for {conf}")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def find_evaluator(arg):
    if arg:
        return arg
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    cand = os.path.join(here, "src", "termux-selinux")
    if os.access(cand, os.X_OK):
        return cand
    return None


def evaluator_eval(evaluator, policy, source, target, klass, perms):
    cmd = [evaluator, "eval", "--policy", policy, "--source", source,
           "--target", target, "--class", klass]
    for p in perms:
        cmd += ["--perm", p]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode == 2:
        raise SystemExit(f"evaluator error: {r.stderr.strip()} {r.stdout.strip()}")
    data = json.loads(r.stdout)
    out = {}
    for entry in data.get("perms", []):
        out[entry["name"]] = bool(entry["allowed"])
    return out


def validate_context(evaluator, policy, context):
    r = subprocess.run([evaluator, "validate-context", "--policy", policy, "--context", context],
                       capture_output=True, text=True)
    if r.returncode not in (0, 1):
        raise SystemExit(f"validate-context error: {r.stderr.strip()}")
    return json.loads(r.stdout).get("valid", False)


def extract_context_lines(sepolicy_src):
    seapp = open(os.path.join(sepolicy_src, "private", "seapp_contexts")).read().splitlines()
    lines = [l.strip() for l in seapp if "domain=untrusted_app" in l and l.strip() and not l.strip().startswith("#")]
    sys_line = None
    with open(os.path.join(sepolicy_src, "private", "file_contexts")) as fh:
        for line in fh:
            if line.startswith("/system(/.*)?"):
                sys_line = line.strip()
                break
    return lines, sys_line


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap.add_argument("--release", default="13", choices=sorted(RELEASES))
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--cache", default=None)
    ap.add_argument("--evaluator", default=None)
    ap.add_argument("--check", action="store_true",
                    help="verify committed pack matches a fresh reproducible build")
    args = ap.parse_args()

    rel = RELEASES[args.release]
    sep_commit = rel["sepolicy_commit"]
    sel_commit = rel["selinux_commit"]
    policy_version = rel["policy_version"]
    pack_id = f"aosp-android{args.release}-plat-vendor-ts28"
    if args.out_dir is None:
        args.out_dir = os.path.join(here, "policies", "selinux", pack_id)
    sepolicy_url = f"https://android.googlesource.com/platform/system/sepolicy/+archive/{sep_commit}.tar.gz"
    selinux_url = f"https://android.googlesource.com/platform/external/selinux/+archive/{sel_commit}.tar.gz"

    cache = cache_dir(args)
    os.makedirs(cache, exist_ok=True)
    sep_src, sep_digest = ensure_source(cache, f"system-sepolicy-{args.release}", sepolicy_url,
                                        rel["sepolicy_tree_sha256"],
                                        f"sepolicy-{args.release}-{sep_commit}")
    sel_src, sel_digest = ensure_source(cache, f"external-selinux-{args.release}", selinux_url,
                                        rel["selinux_tree_sha256"],
                                        f"selinux-{args.release}-{sel_commit}")
    checkpolicy = build_tools(cache, sel_src, sel_commit)

    work = os.path.join(cache, "out", pack_id)
    if os.path.isdir(work):
        shutil.rmtree(work)
    os.makedirs(work)

    plat_conf = os.path.join(work, "plat_sepolicy.conf")
    combined_conf = os.path.join(work, "plat_vendor_sepolicy.conf")
    n_plat = build_conf(sep_src, ["public", "private"], plat_conf)
    n_comb = build_conf(sep_src, ["public", "private", "vendor"], combined_conf)
    plat_pol = os.path.join(work, "plat_sepolicy.policy")
    comb_pol = os.path.join(work, "plat_vendor_sepolicy.policy")
    compile_policy(checkpolicy, plat_conf, plat_pol, policy_version)
    compile_policy(checkpolicy, combined_conf, comb_pol, policy_version)
    plat_sha = sha256_file(plat_pol)
    comb_sha = sha256_file(comb_pol)

    evaluator = find_evaluator(args.evaluator)
    decisions = {}
    contexts = {"aosp_seapp_contexts_lines": [], "file_contexts_system_file": None}
    validation_checks = []
    if evaluator:
        seapp_lines, sys_line = extract_context_lines(sep_src)
        contexts["aosp_seapp_contexts_lines"] = seapp_lines
        contexts["file_contexts_system_file"] = sys_line
        # Concrete Termux-like app contexts: targetSdk 28 uses untrusted_app_27
        # with MLS categories assigned per app (levelFrom=all); use the
        # category pair observed on the physical SM-G781U.
        levels = "s0:c512,c768"
        for target_sdk, domain in rel["domains"]:
            src = f"u:r:{domain}:{levels}"
            valid = validate_context(evaluator, comb_pol, src)
            if not valid:
                raise SystemExit(f"AOSP policy rejected expected context {src}")
            dom_dec = {}
            for key, perms in MATRIX.items():
                tname, klass = key.split(":")
                if tname == "app_data_file":
                    tgt = f"u:object_r:app_data_file:{levels}"
                else:
                    tgt = "u:object_r:system_file:s0"
                dom_dec[key] = evaluator_eval(evaluator, comb_pol, src, tgt, klass, perms)
            decisions[str(target_sdk)] = {
                "domain": domain,
                "context": src,
                "decisions": dom_dec,
            }
        # Expectations grounded in the physical device + AOSP policy.
        def check(cond, label):
            if not cond:
                raise SystemExit(f"AOSP policy validation failed: {label}")
            validation_checks.append(label)
        d28 = decisions["28"]["decisions"]
        check(d28["app_data_file:file"]["read"] is True, "targetSdk28 app_data_file file read allowed")
        check(d28["app_data_file:file"]["write"] is True, "targetSdk28 app_data_file file write allowed")
        check(d28["app_data_file:file"]["execute_no_trans"] is True,
              "targetSdk28 app_data_file execute_no_trans allowed (Termux targetSdk 28)")
        check(d28["app_data_file:file"]["link"] is False,
              "app_data_file hardlink denied (TE) matching physical device EACCES")
        check(d28["app_data_file:dir"]["add_name"] is True,
              "app_data_file dir add_name allowed")
        check(d28["system_file:file"]["execute_no_trans"] is True,
              "system_file execute_no_trans allowed")
        d30 = decisions["30"]["decisions"]
        check(d30["app_data_file:file"]["execute_no_trans"] is False,
              "targetSdk30 app_data_file execute_no_trans denied (W^X policy)")
    else:
        validation_checks.append("evaluator unavailable: policy compiled but decisions not evaluated")

    backend_plan = None
    if "28" in decisions:
        d28 = decisions["28"]["decisions"]
        backend_plan = {
            "pack_id": pack_id,
            "policy_sha256": comb_sha,
            "domain": "untrusted_app_27",
            "target_sdk": 28,
            "context": decisions["28"]["context"],
            "hardlink_app_data_deny": d28["app_data_file:file"]["link"] is False,
            "execute_app_data_allowed": d28["app_data_file:file"]["execute_no_trans"] is True,
            "read_system_file_allowed": d28["system_file:file"]["read"] is True,
            "write_app_data_allowed": d28["app_data_file:file"]["write"] is True,
            "enforcement_mapping": {
                "link": "seccomp RET_ERRNO(EACCES) on link/linkat via fast seccomp pack variant",
                "execute_no_trans": "allowed: not restricted by fast backend (matches targetSdk 28)",
            },
            "not_emulated": [
                "per-path SELinux label computation (seapp/file_contexts/restorecon)",
                "label-dependent decisions for arbitrary targets outside app_data_file/system_file",
                "full domain transitions and setexeccon",
                "Binder/framework permission checks",
            ],
        }

    manifest = {
        "id": pack_id,
        "version": "1.0.0",
        "classification": "simulated",
        "provenance": {
            "origin": "aosp-sources",
            "android_release": args.release,
            "platform_sources_commit": sep_commit,
            "selinux_tooling_commit": sel_commit,
            "selinux_tooling_version": rel["selinux_version"],
            "aosp_derived": True,
            "platform_policy_binary": "plat_sepolicy.policy",
            "vendor_policy_binary": "plat_vendor_sepolicy.policy",
            "notes": ("Compiled from AOSP system/sepolicy public+private (platform) "
                      "and plus AOSP vendor/* rules (combined platform+generic vendor). "
                      "Not a device OEM policy; targetSdk 28 Termux maps to untrusted_app_27."),
            "system_sepolicy_tree_sha256": sep_digest,
            "external_selinux_tree_sha256": sel_digest,
            "compiled_files": {"platform": n_plat, "platform_vendor": n_comb},
        },
        "sha256": comb_sha,
        "android_api": rel["android_api"],
        "archs": ["any"],
        "domains": [d for _, d in rel["domains"]],
        "target_sdk": 28,
        "supported_target_sdks": [sdk for sdk, _ in rel["domains"]],
        "selinux_policy": {
            "type": "kernel-binary",
            "path": "plat_vendor_sepolicy.policy",
            "source": f"AOSP system/sepolicy {sep_commit} public+private+vendor",
            "version": policy_version,
            "mls": True,
            "sha256": comb_sha,
            "size_bytes": os.path.getsize(comb_pol),
            "compile_command": f"m4 --fatal-warnings <AOSP defs> public+private(+vendor) | checkpolicy -M -c {policy_version}",
        },
        "platform_policy": {
            "path": "plat_sepolicy.policy",
            "source": f"AOSP system/sepolicy {sep_commit} public+private",
            "sha256": plat_sha,
            "size_bytes": os.path.getsize(plat_pol),
        },
        "contexts": {
            **contexts,
            "termux_app_domain_target_sdk_28": "untrusted_app_27",
            "termux_process_context_example": "u:r:untrusted_app_27:s0:c512,c768",
            "device_observed_termux_context": "u:r:untrusted_app_27:s0:c12,c259,c512,c768",
            "termux_app_data_file_example": "u:object_r:app_data_file:s0:c512,c768",
            "termux_system_file_example": "u:object_r:system_file:s0",
            "derivation_notes": [
                "domain from private/seapp_contexts: user=_app minTargetSdkVersion=28 domain=untrusted_app_27 type=app_data_file levelFrom=all",
                "app data labels are assigned with the app's MLS categories (levelFrom=all); c512,c768 is an example pair, device reference observed c12,c259,c512,c768",
                "system_file label from private/file_contexts /system(/.*)?",
            ],
        },
        "decisions": decisions,
        "backend_plan": backend_plan,
        "limitations": [
            "simulated userspace evaluation only; never loads or enforces policy in the kernel",
            "combined binary includes AOSP generic vendor rules, not a specific OEM/vendor policy",
            "no seapp_contexts/file_contexts label computation at runtime; contexts are supplied explicitly",
            "fast backend approximates only link/linkat denial via seccomp EACCES; other decisions are reported/evaluated, not kernel-enforced",
            f"policy version {policy_version} (Android {args.release}); other Android releases need separate pinned packs",
        ],
        "validation_evidence": {
            "script": "termux-runtime/scripts/build-aosp-selinux-pack.py",
            "evaluator": os.path.basename(evaluator) if evaluator else None,
            "checks": validation_checks,
            "result": f"{len(validation_checks)} checks passed" if evaluator else "not evaluated",
        },
    }

    # Emit deterministic files.
    outputs = {
        "plat_sepolicy.policy": open(plat_pol, "rb").read(),
        "plat_vendor_sepolicy.policy": open(comb_pol, "rb").read(),
        "manifest.json": (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode(),
    }
    if backend_plan is not None:
        env_lines = [
            f"SELINUX_PACK_ID={pack_id}",
            f"SELINUX_POLICY_SHA256={comb_sha}",
            f"SELINUX_DOMAIN={backend_plan['domain']}",
            f"SELINUX_TARGET_SDK={backend_plan['target_sdk']}",
            f"SELINUX_HARDLINK_APP_DATA_DENY={1 if backend_plan['hardlink_app_data_deny'] else 0}",
            f"SELINUX_EXECUTE_APP_DATA_ALLOWED={1 if backend_plan['execute_app_data_allowed'] else 0}",
            f"SELINUX_READ_SYSTEM_FILE_ALLOWED={1 if backend_plan['read_system_file_allowed'] else 0}",
            f"SELINUX_WRITE_APP_DATA_ALLOWED={1 if backend_plan['write_app_data_allowed'] else 0}",
        ]
        outputs["backend-plan.env"] = ("\n".join(env_lines) + "\n").encode()
        outputs["backend-plan.json"] = (json.dumps(backend_plan, indent=2, sort_keys=True) + "\n").encode()

    if args.check:
        drifts = []
        for name, blob in outputs.items():
            path = os.path.join(args.out_dir, name)
            if not os.path.isfile(path) or open(path, "rb").read() != blob:
                drifts.append(path)
        if drifts:
            for p in drifts:
                print(f"DRIFT: {p}", file=sys.stderr)
            return 1
        print(f"ok: AOSP {pack_id} pack matches reproducible build "
              f"(combined={comb_sha[:12]}, platform={plat_sha[:12]})")
        return 0

    os.makedirs(args.out_dir, exist_ok=True)
    for name, blob in outputs.items():
        with open(os.path.join(args.out_dir, name), "wb") as fh:
            fh.write(blob)
    print(f"built {pack_id}: platform_sha256={plat_sha[:12]} combined_sha256={comb_sha[:12]} "
          f"checks={len(validation_checks)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
