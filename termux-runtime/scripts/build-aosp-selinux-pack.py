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
import functools
import hashlib
import io
import json
import os
import shutil
import struct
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


# ---------------------------------------------------------------------------
# Contextual resolution tables (file_contexts + seapp_contexts)
#
# Semantics mirror AOSP external/selinux libselinux:
#   - label_file.c / label_file.h: anchored full-path matching, last match wins,
#     exact specs sorted after regex specs, stem prefilter, optional file type.
#   - android_platform.c: seapp_contexts precedence and MCS levelFrom mapping,
#     plus app-data path relabeling (pkgdir_selabel_lookup) overriding
#     file_contexts inside /data/data, /data/user, /data/user_de.
# The pack stores a compact read-only binary (TRCX v1) generated offline so
# backends never parse the text policy on a hot path.
# ---------------------------------------------------------------------------

SELINUX_FS_MODE = {
    "--": 0o100000,  # regular file
    "-d": 0o040000,  # directory
    "-l": 0o120000,  # symlink
    "-c": 0o020000,  # char device
    "-b": 0o060000,  # block device
    "-p": 0o010000,  # fifo
    "-s": 0o140000,  # socket
}

META_CHARS = ".^$?*+|[({"


def spec_has_meta(pattern):
    c = 0
    n = len(pattern)
    while c < n:
        ch = pattern[c]
        if ch in META_CHARS:
            return True, c
        if ch == "\\":
            c += 1
        c += 1
    return False, n


def unescape_literal(pattern):
    out = []
    i = 0
    while i < len(pattern):
        if pattern[i] == "\\" and i + 1 < len(pattern):
            out.append(pattern[i + 1])
            i += 2
        else:
            out.append(pattern[i])
            i += 1
    return "".join(out)


def translate_pcre_to_ere(pattern):
    # AOSP file_contexts is written for PCRE2; POSIX ERE covers almost all of
    # it. Translate the handful of PCRE shorthands used (notably \d).
    repl = {
        r"\d": "[0-9]", r"\D": "[^0-9]",
        r"\s": "[[:space:]]", r"\S": "[^[:space:]]",
    }
    out = []
    i = 0
    while i < len(pattern):
        if pattern[i] == "\\" and i + 1 < len(pattern):
            two = pattern[i:i + 2]
            if two in repl:
                out.append(repl[two])
                i += 2
                continue
        out.append(pattern[i])
        i += 1
    return "".join(out)


def get_stem_from_spec(pattern):
    idx = pattern.find("/", 1)
    if idx < 0:
        return ""
    for ch in pattern[:idx]:
        if ch in ".^$?*+|[({":
            return ""
    return pattern[:idx]


def expand_pattern_alternation(pattern):
    """Expand a leading top-level alternation `/(a|b)rest` into concrete
    patterns. Keeps semantics identical (same context/mode/priority) while
    letting the runtime use literal/prefix matches instead of POSIX regexec
    for the common AOSP vendor/odm/product/system_ext rules."""
    if len(pattern) < 4 or pattern[0] != '/' or pattern[1] != '(':
        return [pattern]
    depth = 0
    close = -1
    i = 1
    while i < len(pattern):
        ch = pattern[i]
        if ch == '\\':
            i += 2
            continue
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
            if depth == 0:
                close = i
                break
        i += 1
    if close < 0:
        return [pattern]
    inner = pattern[2:close]
    if '\\' in inner:
        return [pattern]
    branches = []
    depth = 0
    cur = []
    for ch in inner:
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
        if ch == '|' and depth == 0:
            branches.append(''.join(cur))
            cur = []
        else:
            cur.append(ch)
    branches.append(''.join(cur))
    if len(branches) < 2 or any(not b for b in branches):
        return [pattern]
    rest = pattern[close + 1:]
    out = []
    for branch in branches:
        sub = "/" + branch + rest
        out.extend(expand_pattern_alternation(sub))
    return out


def parse_file_contexts_file(path):
    specs = []
    with open(path, encoding="utf-8") as fh:
        for raw in fh:
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split()
            if len(parts) == 2:
                pattern, mode_s, ctx = parts[0], None, parts[1]
            elif len(parts) == 3:
                pattern, mode_s, ctx = parts[0], parts[1], parts[2]
            else:
                raise SystemExit(f"invalid file_contexts line in {path}: {raw.strip()}")
            mode = 0
            if mode_s is not None:
                if mode_s not in SELINUX_FS_MODE:
                    raise SystemExit(f"invalid file type {mode_s} in {path}: {raw.strip()}")
                mode = SELINUX_FS_MODE[mode_s]
            orig_has_meta, orig_prefix_len = spec_has_meta(pattern)
            variants = expand_pattern_alternation(pattern)
            for variant in variants:
                v_has_meta, v_prefix_len = spec_has_meta(variant)
                stem = get_stem_from_spec(variant) if len(variants) > 1 else get_stem_from_spec(pattern)
                if not v_has_meta:
                    kind = 1  # exact literal
                    stored = unescape_literal(variant)
                elif variant.endswith("(/.*)?") and not spec_has_meta(variant[:-6])[0]:
                    kind = 2  # literal prefix (base itself or base/...)
                    stored = unescape_literal(variant[:-6])
                elif variant.endswith("(.*)?") and not spec_has_meta(variant[:-5])[0]:
                    kind = 4  # raw literal prefix (base followed by any suffix)
                    stored = unescape_literal(variant[:-5])
                else:
                    kind = 3  # anchored POSIX ERE
                    stored = translate_pcre_to_ere(variant)
                if kind == 3:
                    # Prefilter length must describe the stored (translated) ERE.
                    stored_prefix_len = spec_has_meta(stored)[1]
                else:
                    stored_prefix_len = orig_prefix_len if len(variants) == 1 else v_prefix_len
                specs.append({
                    "kind": kind,
                    "pattern": stored,
                    "mode": mode,
                    "stem": stem,
                    "prefix_len": stored_prefix_len,
                    "ctx": ctx,
                    "sort_exact": not orig_has_meta,
                })
    # libselinux sort_specs(): meta specs first (original order), then exact
    # specs (original order). Lookup walks the array in reverse so the last
    # matching spec in file order wins; exact specs are tested first.
    metas = [s for s in specs if not s["sort_exact"]]
    exacts = [s for s in specs if s["sort_exact"]]
    return metas + exacts


def parse_seapp_file(path):
    rules = []
    with open(path, encoding="utf-8") as fh:
        for raw in fh:
            line = raw.strip()
            if not line or line.startswith("#") or line.startswith("neverallow"):
                continue
            rule = {
                "isSystemServer": False,
                "isEphemeralAppSet": False, "isEphemeralApp": False,
                "user": None, "user_prefix": False,
                "seinfo": None,
                "name": None, "name_prefix": False,
                "isPrivAppSet": False, "isPrivApp": False,
                "isIsolatedComputeSet": False, "isIsolatedCompute": False,
                "isSdkSandboxNextSet": False, "isSdkSandboxNext": False,
                "minTargetSdkVersion": 0,
                "fromRunAs": False,
                "domain": None, "type": None,
                "level": None, "levelFrom": 0,
            }
            for token in line.split():
                if "=" not in token:
                    raise SystemExit(f"invalid seapp_contexts token {token!r} in {path}")
                k, v = token.split("=", 1)
                if k == "isSystemServer":
                    rule["isSystemServer"] = (v.lower() == "true")
                elif k == "isEphemeralApp":
                    rule["isEphemeralAppSet"] = True
                    rule["isEphemeralApp"] = (v.lower() == "true")
                elif k == "user":
                    rule["user"] = v
                    rule["user_prefix"] = v.endswith("*")
                elif k == "seinfo":
                    rule["seinfo"] = v
                elif k == "name":
                    rule["name"] = v
                    rule["name_prefix"] = v.endswith("*")
                elif k == "isPrivApp":
                    rule["isPrivAppSet"] = True
                    rule["isPrivApp"] = (v.lower() == "true")
                elif k == "isIsolatedComputeApp":
                    rule["isIsolatedComputeSet"] = True
                    rule["isIsolatedCompute"] = (v.lower() == "true")
                elif k == "isSdkSandboxNext":
                    rule["isSdkSandboxNextSet"] = True
                    rule["isSdkSandboxNext"] = (v.lower() == "true")
                elif k == "minTargetSdkVersion":
                    rule["minTargetSdkVersion"] = int(v)
                elif k == "fromRunAs":
                    rule["fromRunAs"] = (v.lower() == "true")
                elif k == "domain":
                    rule["domain"] = v
                elif k == "type":
                    rule["type"] = v
                elif k == "level":
                    rule["level"] = v
                elif k == "levelFrom":
                    m = {"none": 0, "app": 1, "user": 2, "all": 3}
                    if v not in m:
                        raise SystemExit(f"invalid levelFrom {v} in {path}")
                    rule["levelFrom"] = m[v]
                elif k == "levelFromUid":
                    rule["levelFrom"] = 1 if v.lower() == "true" else 0
                else:
                    raise SystemExit(f"unknown seapp selector {k} in {path}")
            rules.append(rule)
    rules.sort(key=functools.cmp_to_key(seapp_cmp))
    return rules


def seapp_cmp(s1, s2):
    def cmp_bool(a, b):
        return -1 if a and not b else (1 if b and not a else 0)
    for key in ("isSystemServer", "isEphemeralAppSet"):
        c = cmp_bool(s1[key], s2[key])
        if c:
            return c
    if (s1["user"] is not None) != (s2["user"] is not None):
        return -1 if s1["user"] is not None else 1
    if s1["user"] is not None:
        if s1["user_prefix"] != s2["user_prefix"]:
            return -1 if not s1["user_prefix"] else 1
        if s1["user_prefix"] and len(s1["user"]) != len(s2["user"]):
            return -1 if len(s1["user"]) > len(s2["user"]) else 1
    if (s1["seinfo"] is not None) != (s2["seinfo"] is not None):
        return -1 if s1["seinfo"] is not None else 1
    if (s1["name"] is not None) != (s2["name"] is not None):
        return -1 if s1["name"] is not None else 1
    if s1["name"] is not None:
        if s1["name_prefix"] != s2["name_prefix"]:
            return -1 if not s1["name_prefix"] else 1
        if s1["name_prefix"] and len(s1["name"]) != len(s2["name"]):
            return -1 if len(s1["name"]) > len(s2["name"]) else 1
    c = cmp_bool(s1["isPrivAppSet"], s2["isPrivAppSet"])
    if c:
        return c
    # Android 14 selectors: isIsolatedComputeApp / isSdkSandboxNext precede
    # minTargetSdkVersion in android_platform.c precedence.
    for key in ("isIsolatedComputeSet", "isSdkSandboxNextSet"):
        c = cmp_bool(s1[key], s2[key])
        if c:
            return c
    if s1["minTargetSdkVersion"] != s2["minTargetSdkVersion"]:
        return -1 if s1["minTargetSdkVersion"] > s2["minTargetSdkVersion"] else 1
    return cmp_bool(s1["fromRunAs"], s2["fromRunAs"])


SEAPP_FLAGS = {
    "system_server": 1 << 0,
    "ephemeral_set": 1 << 1,
    "ephemeral": 1 << 2,
    "priv_set": 1 << 3,
    "priv": 1 << 4,
    "from_runas": 1 << 5,
    "user_set": 1 << 6,
    "user_prefix": 1 << 7,
    "seinfo_set": 1 << 8,
    "name_set": 1 << 9,
    "name_prefix": 1 << 10,
    "isolated_compute_set": 1 << 11,
    "isolated_compute": 1 << 12,
    "sdk_sandbox_next_set": 1 << 13,
    "sdk_sandbox_next": 1 << 14,
}


def build_contexts_table(comb_sha, fc_specs, seapp_rules):
    all_strings = {""}
    for s in fc_specs:
        all_strings.add(s["pattern"])
        all_strings.add(s["ctx"])
        all_strings.add(s["stem"])
    for r in seapp_rules:
        for key in ("user", "seinfo", "name", "domain", "type", "level"):
            if r[key] is not None:
                all_strings.add(r[key])
        if r["user"] and r["user_prefix"]:
            all_strings.add(r["user"][:-1])
        if r["name"] and r["name_prefix"]:
            all_strings.add(r["name"][:-1])
    # Collect all SELinux type names mentioned by the contexts so the shim can
    # validate context type names without libsepol on the hot path.
    import re as _re
    types = set()
    valid_type = _re.compile(r"^[A-Za-z0-9_]+$")
    for s in fc_specs:
        parts = s["ctx"].split(":")
        if len(parts) >= 3 and valid_type.match(parts[2]):
            types.add(parts[2])
    for r in seapp_rules:
        for key in ("domain", "type"):
            if r[key] and valid_type.match(r[key]):
                types.add(r[key])
    all_strings.update(types)
    sorted_types = sorted(types)
    strings = sorted(all_strings)
    str_offsets = {}
    pos = 0
    for text in strings:
        str_offsets[text] = pos
        pos += len(text.encode()) + 1
    strings_blob = b"".join(text.encode() + b"\0" for text in strings)

    header_size = 96
    fc_count = len(fc_specs)
    seapp_count = len(seapp_rules)
    type_count = len(sorted_types)
    fc_off = header_size
    seapp_off = fc_off + fc_count * 32
    type_off = seapp_off + seapp_count * 40
    strings_off = type_off + type_count * 4
    # align strings to 4
    while strings_off % 4:
        strings_off += 1

    def s_off(text):
        return strings_off + str_offsets[text]

    def field_off(key, text):
        if text is None:
            return s_off("")
        if key in ("user_prefix", "name_prefix") and text:
            text = text[:-1]
        return s_off(text)

    fc_blob = bytearray()
    for s in fc_specs:
        # flags: low 2 bits kind; bit 2 has explicit mode
        flags = s["kind"] | (8 if s["mode"] else 0)
        fc_blob += struct.pack("<IIIIIIII",
                               s_off(s["pattern"]), s_off(s["ctx"]),
                               s["mode"], flags, s["prefix_len"],
                               s_off(s["stem"]), 0, 0)
    seapp_blob = bytearray()
    for r in seapp_rules:
        flags = 0
        if r["isSystemServer"]:
            flags |= SEAPP_FLAGS["system_server"]
        if r["isEphemeralAppSet"]:
            flags |= SEAPP_FLAGS["ephemeral_set"]
            if r["isEphemeralApp"]:
                flags |= SEAPP_FLAGS["ephemeral"]
        if r["isPrivAppSet"]:
            flags |= SEAPP_FLAGS["priv_set"]
            if r["isPrivApp"]:
                flags |= SEAPP_FLAGS["priv"]
        if r["fromRunAs"]:
            flags |= SEAPP_FLAGS["from_runas"]
        if r["isIsolatedComputeSet"]:
            flags |= SEAPP_FLAGS["isolated_compute_set"]
            if r["isIsolatedCompute"]:
                flags |= SEAPP_FLAGS["isolated_compute"]
        if r["isSdkSandboxNextSet"]:
            flags |= SEAPP_FLAGS["sdk_sandbox_next_set"]
            if r["isSdkSandboxNext"]:
                flags |= SEAPP_FLAGS["sdk_sandbox_next"]
        if r["user"] is not None:
            flags |= SEAPP_FLAGS["user_set"]
            if r["user_prefix"]:
                flags |= SEAPP_FLAGS["user_prefix"]
        if r["seinfo"] is not None:
            flags |= SEAPP_FLAGS["seinfo_set"]
        if r["name"] is not None:
            flags |= SEAPP_FLAGS["name_set"]
            if r["name_prefix"]:
                flags |= SEAPP_FLAGS["name_prefix"]
        seapp_blob += struct.pack("<IIIIIIIIII",
                                  flags, r["minTargetSdkVersion"],
                                  field_off("user", r["user"]),
                                  field_off("seinfo", r["seinfo"]),
                                  field_off("name", r["name"]),
                                  field_off("domain", r["domain"]),
                                  field_off("type", r["type"]),
                                  field_off("level", r["level"]),
                                  r["levelFrom"], 0)
    type_blob = bytearray()
    for t in sorted_types:
        type_blob += struct.pack("<I", s_off(t))
    header = struct.pack("<4sIIIIIIIIIIIII",
                         b"TRCX", 1, header_size, 0,
                         fc_count, seapp_count, type_count, 0,
                         fc_off, seapp_off, type_off, strings_off,
                         len(strings_blob), 0)
    header += bytes.fromhex(comb_sha)[:32]
    header += b"\0" * (header_size - len(header))
    blob = header + bytes(fc_blob) + bytes(seapp_blob) + bytes(type_blob)
    blob += b"\0" * (strings_off - len(blob))
    blob += strings_blob
    return blob, {
        "magic": "TRCX", "version": 1, "file_contexts_entries": fc_count,
        "seapp_entries": seapp_count, "type_names": type_count,
        "strings_bytes": len(strings_blob), "size_bytes": len(blob),
    }


def get_pw_name(uid):
    """AOSP android_filesystem_config identifiers relevant to seapp_contexts."""
    table = {
        0: "root", 1000: "system", 1001: "radio", 1002: "bluetooth",
        1027: "nfc", 1037: "shared_relro", 1053: "webview_zygote",
        1068: "secure_element", 1073: "network_stack", 2000: "shell",
    }
    return table.get(uid)


def parse_seinfo_arg(seinfo):
    base = seinfo.split(":", 1)[0] if seinfo else None
    target_sdk = 0
    if ":targetSdkVersion=" in seinfo:
        val = seinfo.split(":targetSdkVersion=", 1)[1].split(":", 1)[0]
        target_sdk = int(val)
    return (base, target_sdk, ":privapp" in seinfo, ":ephemeralapp" in seinfo,
            ":fromRunAs" in seinfo)


def seapp_resolve_ref(rules, kind, uid, seinfo="default", pkgname=None):
    base, target_sdk, is_priv, is_ephemeral, from_runas = parse_seinfo_arg(seinfo)
    userid = uid // 100000
    appid = uid % 100000
    if appid < 10000:
        username = get_pw_name(appid)
    elif appid < 20000:
        username = "_app"
        appid -= 10000
    elif appid < 90000:
        username = "_sdksandbox"
        appid -= 20000
    else:
        username = "_isolated"
        appid -= 90000
    if username is None:
        raise SystemExit(f"seapp resolution: unknown uid {uid}")
    for r in rules:
        if r["isSystemServer"]:
            continue
        if r["isEphemeralAppSet"] and r["isEphemeralApp"] != is_ephemeral:
            continue
        if r["user"] is not None:
            if r["user_prefix"]:
                if not username.lower().startswith(r["user"][:-1].lower()):
                    continue
            elif username.lower() != r["user"].lower():
                continue
        if r["seinfo"] is not None:
            if base is None or base.lower() != r["seinfo"].lower():
                continue
        if r["name"] is not None:
            if pkgname is None:
                continue
            if r["name_prefix"]:
                if not pkgname.lower().startswith(r["name"][:-1].lower()):
                    continue
            elif pkgname.lower() != r["name"].lower():
                continue
        if r["isPrivAppSet"] and r["isPrivApp"] != is_priv:
            continue
        if r["minTargetSdkVersion"] > target_sdk:
            continue
        if r["fromRunAs"] != from_runas:
            continue
        if kind == "type" and not r["type"]:
            continue
        if kind == "domain" and not r["domain"]:
            continue
        lvl = r["level"]
        lf = r["levelFrom"]
        if lf == 1:
            lvl = f"s0:c{appid & 0xff},c{256 + ((appid >> 8) & 0xff)}"
        elif lf == 2:
            lvl = f"s0:c{512 + (userid & 0xff)},c{768 + ((userid >> 8) & 0xff)}"
        elif lf == 3:
            lvl = (f"s0:c{appid & 0xff},c{256 + ((appid >> 8) & 0xff)},"
                   f"c{512 + (userid & 0xff)},c{768 + ((userid >> 8) & 0xff)}")
        elif lf == 0 and lvl is None:
            lvl = "s0"
        if kind == "type":
            return f"u:object_r:{r['type']}:{lvl}"
        return f"u:r:{r['domain']}:{lvl}"
    return None


def app_data_pkgname(path):
    for prefix in ("/data/data/",):
        if path.startswith(prefix):
            rest = path[len(prefix):]
            parts = rest.split("/", 1)
            return parts[0] if parts and parts[0] else None
    for prefix in ("/data/user/", "/data/user_de/"):
        if path.startswith(prefix):
            rest = path[len(prefix):]
            parts = rest.split("/", 2)
            if len(parts) >= 2 and parts[0].isdigit():
                return parts[1] if parts[1] else None
            return None
    for prefix in ("/data/misc_ce/", "/data/misc_de/"):
        if path.startswith(prefix):
            rest = path[len(prefix):]
            parts = rest.split("/", 3)
            if len(parts) >= 3 and parts[0].isdigit() and parts[1] == "sdksandbox":
                return parts[2] if parts[2] else None
    return None


def file_resolve_ref(fc_specs, rules, path, mode=0o100000, uid=10001,
                     seinfo="default", pkgname=None):
    import re
    # libselinux normalizes duplicate and trailing slashes
    while "//" in path:
        path = path.replace("//", "/")
    if len(path) > 1 and path.endswith("/"):
        path = path[:-1]
    file_stem = path[:path.find("/", 1)] if path.find("/", 1) > 0 else ""
    match = None
    for s in reversed(fc_specs):
        if s["mode"] and mode & 0o170000 != s["mode"]:
            continue
        if s["stem"] and s["stem"] != file_stem:
            continue
        if s["kind"] == 1:
            ok = path == s["pattern"]
        elif s["kind"] == 2:
            base = s["pattern"]
            ok = path == base or path.startswith(base + "/")
        elif s["kind"] == 4:
            ok = path.startswith(s["pattern"])
        else:
            ok = re.match("^(?:" + s["pattern"] + ")$", path, re.DOTALL) is not None
        if ok:
            if s["ctx"] == "<<none>>":
                return None
            match = s["ctx"]
            break
    if match is None:
        return None
    pkg = app_data_pkgname(path)
    if pkg:
        ctx = seapp_resolve_ref(rules, "type", uid, seinfo, pkg or pkgname)
        if ctx:
            match = ctx
    return match


def resolution_examples(fc_specs, rules):
    examples = []
    def add(kind, **kw):
        if kind == "seapp":
            got = seapp_resolve_ref(rules, kw["seapp_kind"], kw["uid"], kw["seinfo"], kw.get("package"))
        else:
            got = file_resolve_ref(fc_specs, rules, kw["path"], kw["mode"],
                                   kw.get("uid", 10001), kw.get("seinfo", "default"),
                                   kw.get("package"))
        item = dict(kind=kind, context=got, **kw)
        examples.append(item)
    add("seapp", seapp_kind="domain", uid=10001,
        seinfo="default:targetSdkVersion=28", package="com.termux")
    add("seapp", seapp_kind="type", uid=10001,
        seinfo="default:targetSdkVersion=28", package="com.termux")
    add("seapp", seapp_kind="domain", uid=10001,
        seinfo="default:targetSdkVersion=30", package="com.termux")
    add("seapp", seapp_kind="domain", uid=10001,
        seinfo="default:targetSdkVersion=24", package="com.termux")
    add("file", path="/system/lib64/libc.so", mode=0o100000)
    add("file", path="/system/bin/linker64", mode=0o100000)
    add("file", path="/system/bin", mode=0o040000)
    add("file", path="/data/local/tmp/probe", mode=0o100000)
    add("file", path="/data/data/com.termux/files/usr/bin/bash", mode=0o100000,
        uid=10001, seinfo="default:targetSdkVersion=28", package="com.termux")
    add("file", path="/data/data/com.termux/files/usr/opt/aosp/system/bin/linker64",
        mode=0o100000, uid=10001, seinfo="default:targetSdkVersion=28",
        package="com.termux")
    add("file", path="/dev/null", mode=0o020000)
    add("file", path="/vendor/bin/hw/android.hardware.audio@2.0-service", mode=0o100000)
    return examples



DECISION_CLASSES = ["file", "dir", "lnk_file", "chr_file", "sock_file", "fifo_file"]
DECISION_SOURCE_LEVEL = "s0:c1,c256,c512,c768"


def build_decision_table(evaluator, policy_path, domains, target_types,
                         same_level_types, policy_sha):
    """Precompute compact TE/class access masks for supported app domains.

    Layout (TRDC/1, little-endian):
      header 104 bytes:
        magic[4]="TRDC", version=1, header_size=104,
        domain_count, type_count, class_count, entry_count, perm_count,
        domains_off, types_off, classes_off, perms_off, entries_off,
        strings_off, strings_size, reserved u32, policy_sha[32],
        reserved u64
      domains: u32 string offsets
      types: u32 string offset + u32 flags (bit0 = target uses source MLS level)
      classes: name_off u32, perm_start u32, perm_count u32 (12 bytes)
      perms: name_off u32, bit u32 (8 bytes), class-contiguous
      entries: u32 allowed mask, indexed
        ((domain_index * type_count + sorted_type_index) * class_count + class_index)
      strings: NUL-terminated sorted string table
    """
    import subprocess
    class_perms = {}
    for klass in DECISION_CLASSES:
        r = subprocess.run([evaluator, "class-perms", "--policy", policy_path,
                            "--class", klass], capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit(f"class-perms failed for {klass}: {r.stderr.strip()} {r.stdout.strip()}")
        data = json.loads(r.stdout)
        class_perms[klass] = [(it["name"], int(it["bit"]))
                              for it in data.get("perms", [])]

    queries = []
    index = []
    for domain in domains:
        src = f"u:r:{domain}:{DECISION_SOURCE_LEVEL}"
        for tname in sorted(target_types):
            lvl = DECISION_SOURCE_LEVEL if tname in same_level_types else "s0"
            tgt = f"u:object_r:{tname}:{lvl}"
            for klass in DECISION_CLASSES:
                queries.append(f"{src}\t{tgt}\t{klass}\n")
                index.append((domain, tname, klass))
    r = subprocess.run([evaluator, "batch", "--policy", policy_path],
                       input="".join(queries), capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"evaluator batch failed: {r.stderr.strip()}")
    lines = r.stdout.splitlines()
    if len(lines) != len(index):
        raise SystemExit(f"batch output mismatch: {len(lines)} != {len(index)}")
    masks = {}
    for (domain, tname, klass), line in zip(index, lines):
        if not line.startswith("OK "):
            raise SystemExit(f"batch query failed for {domain}/{tname}/{klass}: {line}")
        masks[(domain, tname, klass)] = int(line.split()[1], 16)

    sorted_types = sorted(target_types)
    strings = {""}
    strings.update(domains)
    strings.update(sorted_types)
    ordered_perms = []
    class_ranges = []
    for klass in DECISION_CLASSES:
        strings.add(klass)
        start = len(ordered_perms)
        plist = sorted(class_perms[klass], key=lambda x: (x[1], x[0]))
        for name, bit in plist:
            strings.add(name)
            ordered_perms.append((name, bit))
        class_ranges.append((klass, start, len(plist)))
    sorted_strings = sorted(strings)
    offsets = {}
    pos = 0
    for text in sorted_strings:
        offsets[text] = pos
        pos += len(text.encode()) + 1
    strings_blob = b"".join(text.encode() + b"\0" for text in sorted_strings)

    header_size = 104
    domain_count = len(domains)
    type_count = len(sorted_types)
    class_count = len(DECISION_CLASSES)
    entry_count = domain_count * type_count * class_count
    domains_off = header_size
    types_off = domains_off + domain_count * 4
    classes_off = types_off + type_count * 8
    perms_off = classes_off + class_count * 12
    entries_off = perms_off + len(ordered_perms) * 8
    strings_off = entries_off + entry_count * 4
    while strings_off % 4:
        strings_off += 1

    def soff(text):
        return strings_off + offsets[text]

    header_fields = [
        b"TRDC", 1, header_size, domain_count, type_count, class_count,
        entry_count, len(ordered_perms), domains_off, types_off, classes_off,
        perms_off, entries_off, strings_off, len(strings_blob), 0,
    ]
    header = struct.pack("<4s" + "I" * 15, *header_fields)
    header += bytes.fromhex(policy_sha)[:32] + b"\0" * 8
    if len(header) != header_size:
        raise SystemExit(f"TRDC header size mismatch {len(header)} != {header_size}")
    body = bytearray()
    for d in domains:
        body += struct.pack("<I", soff(d))
    for t in sorted_types:
        body += struct.pack("<II", soff(t), 1 if t in same_level_types else 0)
    for klass, start, count in class_ranges:
        body += struct.pack("<III", soff(klass), start, count)
    for name, bit in ordered_perms:
        body += struct.pack("<II", soff(name), bit)
    for domain in domains:
        for tname in sorted_types:
            for klass in DECISION_CLASSES:
                body += struct.pack("<I", masks[(domain, tname, klass)])
    blob = bytearray(header) + body
    if len(blob) < strings_off:
        blob += b"\0" * (strings_off - len(blob))
    blob += strings_blob
    return bytes(blob), {
        "format": "TRDC/1",
        "domains": domains,
        "types": type_count,
        "classes": DECISION_CLASSES,
        "entries": entry_count,
        "perm_entries": len(ordered_perms),
        "size_bytes": len(blob),
        "source_level": DECISION_SOURCE_LEVEL,
        "scope": ("precomputed TE/class decisions for the listed app domains and target types; "
                  "MLS level matching is enforced by the consumer for same-level target types; "
                  "unlisted domains/types/classes/permissions are reported unsupported, never allowed"),
    }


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

    # Contextual resolution tables derived from the same pinned AOSP source.
    fc_sources = [
        os.path.join(sep_src, "private", "file_contexts"),
        os.path.join(sep_src, "vendor", "file_contexts"),
    ]
    fc_specs = []
    fc_source_meta = []
    for src in fc_sources:
        if os.path.isfile(src):
            fc_specs.extend(parse_file_contexts_file(src))
            relpath = os.path.relpath(src, sep_src)
            fc_source_meta.append({"path": relpath, "sha256": sha256_file(src)})
    seapp_src = os.path.join(sep_src, "private", "seapp_contexts")
    seapp_rules = parse_seapp_file(seapp_src) if os.path.isfile(seapp_src) else []
    contexts_blob, contexts_meta = build_contexts_table(comb_sha, fc_specs, seapp_rules)
    contexts_sha = hashlib.sha256(contexts_blob).hexdigest()
    examples = resolution_examples(fc_specs, seapp_rules)
    # Every example must resolve to a context; catch table/parser regressions
    # at build time rather than committing a broken pack.
    for ex in examples:
        if not ex.get("context"):
            raise SystemExit(f"context resolution example did not resolve: {ex}")
    resolved_proc = seapp_resolve_ref(seapp_rules, "domain", 10001,
                                      "default:targetSdkVersion=28", "com.termux")
    resolved_data = seapp_resolve_ref(seapp_rules, "type", 10001,
                                      "default:targetSdkVersion=28", "com.termux")

    evaluator = find_evaluator(args.evaluator)
    decisions = {}
    contexts = {"aosp_seapp_contexts_lines": [], "file_contexts_system_file": None}
    validation_checks = []
    if evaluator:
        seapp_lines, sys_line = extract_context_lines(sep_src)
        contexts["aosp_seapp_contexts_lines"] = seapp_lines
        contexts["file_contexts_system_file"] = sys_line
        # Concrete Termux-like app contexts: targetSdk 28 uses untrusted_app_27
        # with MLS categories assigned per app (levelFrom=all); use an example
        # app category pair.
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

    decision_blob = None
    decision_meta = None
    if evaluator:
        import re as _re
        valid_type = _re.compile(r"^[A-Za-z0-9_]+$")
        target_types = set()
        same_level_types = set()
        for sitem in fc_specs:
            parts = sitem["ctx"].split(":")
            if len(parts) >= 3 and valid_type.match(parts[2]):
                target_types.add(parts[2])
        for rule in seapp_rules:
            if rule["type"] and valid_type.match(rule["type"]):
                target_types.add(rule["type"])
                same_level_types.add(rule["type"])
        domains = []
        for _sdk, dom in rel["domains"]:
            if dom not in domains:
                domains.append(dom)
        decision_blob, decision_meta = build_decision_table(
            evaluator, comb_pol, domains, target_types, same_level_types, comb_sha)
        decision_sha = hashlib.sha256(decision_blob).hexdigest()
        decision_meta["path"] = "decisions.bin"
        decision_meta["sha256"] = decision_sha
    else:
        decision_sha = None

    backend_plan = None
    if "28" in decisions:
        d28 = decisions["28"]["decisions"]
        backend_plan = {
            "pack_id": pack_id,
            "policy_sha256": comb_sha,
            "domain": "untrusted_app_27",
            "target_sdk": 28,
            "context": decisions["28"]["context"],
            "process_context_uid_10001": resolved_proc,
            "app_data_context_uid_10001": resolved_data,
            "contexts_bin": "contexts.bin",
            "contexts_bin_sha256": contexts_sha,
            "contexts_bin_format": "TRCX/1",
            "decisions_bin": "decisions.bin",
            "decisions_bin_sha256": decision_sha,
            "decisions_bin_format": "TRDC/1",
            "hardlink_app_data_deny": d28["app_data_file:file"]["link"] is False,
            "execute_app_data_allowed": d28["app_data_file:file"]["execute_no_trans"] is True,
            "read_system_file_allowed": d28["system_file:file"]["read"] is True,
            "write_app_data_allowed": d28["app_data_file:file"]["write"] is True,
            "enforcement_mapping": {
                "link": "seccomp RET_ERRNO(EACCES) on link/linkat via fast seccomp pack variant",
                "execute_no_trans": "allowed: not restricted by fast backend (matches targetSdk 28)",
                "context_labels": "simulated userspace resolution from precomputed AOSP file_contexts/seapp_contexts via LD_PRELOAD libandroid-selinux shim (not kernel-enforced)",
                "access_decisions": "precomputed per-path/context label and selected decisions; not a kernel security boundary",
            },
            "not_emulated": [
                "kernel SELinux enforcement or AVC mediation (simulated userspace state only)",
                "Binder/framework permission checks",
                "full domain transitions beyond seapp_contexts domain selection",
                "OEM/vendor-specific seapp_contexts not present in AOSP generic vendor",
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
            "device_observed_termux_context": "u:r:untrusted_app_27:s0:<device-app-MCS>",
            "termux_app_data_file_example": "u:object_r:app_data_file:s0:c512,c768",
            "termux_system_file_example": "u:object_r:system_file:s0",
            "derivation_notes": [
                "domain from private/seapp_contexts: user=_app minTargetSdkVersion=28 domain=untrusted_app_27 type=app_data_file levelFrom=all",
                "app data labels are assigned with the app's MLS categories (levelFrom=all); c512,c768 is an example pair, device reference shows app/package-specific MCS categories (values omitted)",
                "system_file label from private/file_contexts /system(/.*)?",
            ],
        },
        "decisions": decisions,
        "backend_plan": backend_plan,
        "decision_table": decision_meta,
        "context_resolution": {
            "format": "TRCX/1",
            "path": "contexts.bin",
            "sha256": contexts_sha,
            "size_bytes": len(contexts_blob),
            "stats": contexts_meta,
            "sources": {
                "file_contexts": fc_source_meta,
                "seapp_contexts": {
                    "path": "private/seapp_contexts",
                    "sha256": sha256_file(seapp_src) if os.path.isfile(seapp_src) else None,
                },
            },
            "semantics": [
                "file_contexts: anchored full-path match, last matching rule wins, exact specs checked before regex specs, stem prefilter as in AOSP libselinux label_file.c",
                "seapp_contexts: AOSP android_platform.c selector precedence, targetSdkVersion from seinfo, MCS categories computed from uid (levelFrom=app|user|all)",
                "app data paths (/data/data/<pkg>, /data/user/<n>/<pkg>, /data/user_de/<n>/<pkg>) use seapp_contexts type labels with the app's MCS categories, overriding file_contexts as in pkgdir_selabel_lookup",
                "regex engine for table matching is POSIX ERE with PCRE shorthands used by AOSP (\\d) translated at pack build time; PCRE2-specific features outside the AOSP file_contexts corpus are not supported",
                "consumer-side shim resolves labels only inside the isolated test environment; it never reads or writes host security.selinux labels",
            ],
            "examples": examples,
        },
        "limitations": [
            "simulated userspace evaluation only; never loads or enforces policy in the kernel",
            "combined binary includes AOSP generic vendor rules, not a specific OEM/vendor policy",
            "context resolution mirrors AOSP libselinux semantics from pinned file_contexts/seapp_contexts, but is a userspace simulation, not kernel SELinux enforcement",
            "fast backend approximates only link/linkat denial via seccomp EACCES and exposes simulated labels/decisions via an opt-in shim; it is not a security boundary",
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
        "contexts.bin": contexts_blob,
        "manifest.json": (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode(),
    }
    if decision_blob is not None:
        outputs["decisions.bin"] = decision_blob
    if backend_plan is not None:
        env_lines = [
            f"SELINUX_PACK_ID={pack_id}",
            f"SELINUX_POLICY_SHA256={comb_sha}",
            f"SELINUX_DOMAIN={backend_plan['domain']}",
            f"SELINUX_TARGET_SDK={backend_plan['target_sdk']}",
            f"SELINUX_APP_UID=10001",
            f"SELINUX_CONTEXTS_BIN=contexts.bin",
            f"SELINUX_CONTEXTS_SHA256={contexts_sha}",
            f"SELINUX_DECISIONS_BIN=decisions.bin",
            f"SELINUX_DECISIONS_SHA256={decision_sha}",
            f"SELINUX_PROCESS_CONTEXT={resolved_proc}",
            f"SELINUX_APP_DATA_CONTEXT={resolved_data}",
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
