#!/usr/bin/env python3
"""Build versioned Android app seccomp policy packs (classic BPF binaries).

Sources are pinned AOSP Bionic android13-release policy files plus pinned
Linux UAPI syscall tables. Device-measured deltas for Termux's Android 13
targetSdk 28 profile come from termux-nix docs/ANDROID-CONSTRAINTS.md and
dev/device-syscall-probe.py (physical reference device).

The generated .bpf files contain a struct sock_filter array ready for
prctl(PR_SET_SECCOMP), so the runtime never compiles policy at startup.
"""
import argparse
import base64
import hashlib
import json
import os
import re
import struct
import sys
import time
import urllib.error
import urllib.request

BIONIC_COMMIT = "0b981d1ec055efaef86d8a5d402cf1b3167ba10b"  # android13-release
LINUX_COMMIT = "ffc253263a1375a65fa6c9f62a893e9767fbebfa"   # v6.6

# AUDIT_ARCH_* values (linux/audit.h)
AUDIT_ARCH_X86_64 = 0xC000003E
AUDIT_ARCH_I386 = 0x40000003
AUDIT_ARCH_AARCH64 = 0xC00000B7
AUDIT_ARCH_ARM = 0x40000028

# seccomp return actions (linux/seccomp.h)
SECCOMP_RET_KILL_PROCESS = 0x80000000
SECCOMP_RET_TRAP = 0x00030000
SECCOMP_RET_ERRNO = 0x00050000
SECCOMP_RET_ALLOW = 0x7FFF0000

BPF_LD = 0x00
BPF_W = 0x00
BPF_ABS = 0x20
BPF_JMP = 0x05
BPF_JA = 0x00
BPF_JEQ = 0x10
BPF_JGE = 0x30
BPF_K = 0x00
BPF_RET = 0x06

SECCOMP_DATA_NR_OFFSET = 0
SECCOMP_DATA_ARCH_OFFSET = 4

# termux-nix physical reference measurement (Android 13, kernel 4.19,
# aarch64, targetSdk 28, Seccomp: 2). Keep in sync with
# docs/ANDROID_CONSTRAINTS and termux-nix dev/device-syscall-probe.py.
DEVICE_LETHAL = [
    "openat2", "fchmodat2", "clone3", "open_tree", "move_mount",
    "landlock_create_ruleset", "landlock_add_rule", "landlock_restrict_self",
    "epoll_pwait2", "io_uring_setup", "rseq", "futex_waitv",
]
# These syscalls are allowlisted by AOSP Bionic (SYSCALLS.TXT or
# SECCOMP_ALLOWLIST_COMMON.TXT); on the physical device they are not killed.
# The device's Linux 4.19 kernel lacks close_range (5.9) and pidfd_open (5.3),
# so those returned ENOSYS there; on newer kernels the faithful profile lets
# the kernel decide instead of forcing an errno.
DEVICE_GRACEFUL_ALLOWLISTED = [
    "close_range", "statx", "memfd_create", "copy_file_range",
    "membarrier", "capget", "renameat2", "pidfd_open",
]
# Syscalls allowlisted by AOSP but absent from Linux 4.19 (device kernel).
KERNEL419_MISSING_ENOSYS = ["close_range", "pidfd_open"]

ARCHES = {
    "x86_64": {"audit": AUDIT_ARCH_X86_64, "bionic": "x86_64",
               "secondary": ("i686", "x86", AUDIT_ARCH_I386)},
    "aarch64": {"audit": AUDIT_ARCH_AARCH64, "bionic": "arm64",
                "secondary": ("arm", "arm", AUDIT_ARCH_ARM)},
}

SOURCES = {
    "SYSCALLS.TXT": f"https://android.googlesource.com/platform/bionic/+/{BIONIC_COMMIT}/libc/SYSCALLS.TXT",
    "SECCOMP_ALLOWLIST_APP.TXT": f"https://android.googlesource.com/platform/bionic/+/{BIONIC_COMMIT}/libc/SECCOMP_ALLOWLIST_APP.TXT",
    "SECCOMP_BLOCKLIST_APP.TXT": f"https://android.googlesource.com/platform/bionic/+/{BIONIC_COMMIT}/libc/SECCOMP_BLOCKLIST_APP.TXT",
    "SECCOMP_ALLOWLIST_COMMON.TXT": f"https://android.googlesource.com/platform/bionic/+/{BIONIC_COMMIT}/libc/SECCOMP_ALLOWLIST_COMMON.TXT",
    "SECCOMP_BLOCKLIST_COMMON.TXT": f"https://android.googlesource.com/platform/bionic/+/{BIONIC_COMMIT}/libc/SECCOMP_BLOCKLIST_COMMON.TXT",
    "syscall_64.tbl": f"https://raw.githubusercontent.com/torvalds/linux/{LINUX_COMMIT}/arch/x86/entry/syscalls/syscall_64.tbl",
    "syscall_32.tbl": f"https://raw.githubusercontent.com/torvalds/linux/{LINUX_COMMIT}/arch/x86/entry/syscalls/syscall_32.tbl",
    "arm_syscall.tbl": f"https://raw.githubusercontent.com/torvalds/linux/{LINUX_COMMIT}/arch/arm/tools/syscall.tbl",
    "asm-generic-unistd.h": f"https://raw.githubusercontent.com/torvalds/linux/{LINUX_COMMIT}/include/uapi/asm-generic/unistd.h",
}

# Fallback mirrors (plain text) used when a primary host rate-limits (429) or
# is unavailable. Each entry is (url, is_base64).
_AOSP_MIRROR = f"https://raw.githubusercontent.com/aosp-mirror/platform_bionic/{BIONIC_COMMIT}/libc"
_KERNEL_MIRROR = f"https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/plain"
_KERNEL_H = f"?h={LINUX_COMMIT}"
ALTERNATE_SOURCES = {
    "SYSCALLS.TXT": [(f"{_AOSP_MIRROR}/SYSCALLS.TXT", False)],
    "SECCOMP_ALLOWLIST_APP.TXT": [(f"{_AOSP_MIRROR}/SECCOMP_ALLOWLIST_APP.TXT", False)],
    "SECCOMP_BLOCKLIST_APP.TXT": [(f"{_AOSP_MIRROR}/SECCOMP_BLOCKLIST_APP.TXT", False)],
    "SECCOMP_ALLOWLIST_COMMON.TXT": [(f"{_AOSP_MIRROR}/SECCOMP_ALLOWLIST_COMMON.TXT", False)],
    "SECCOMP_BLOCKLIST_COMMON.TXT": [(f"{_AOSP_MIRROR}/SECCOMP_BLOCKLIST_COMMON.TXT", False)],
    "syscall_64.tbl": [(f"{_KERNEL_MIRROR}/arch/x86/entry/syscalls/syscall_64.tbl{_KERNEL_H}", False)],
    "syscall_32.tbl": [(f"{_KERNEL_MIRROR}/arch/x86/entry/syscalls/syscall_32.tbl{_KERNEL_H}", False)],
    "arm_syscall.tbl": [(f"{_KERNEL_MIRROR}/arch/arm/tools/syscall.tbl{_KERNEL_H}", False)],
    "asm-generic-unistd.h": [(f"{_KERNEL_MIRROR}/include/uapi/asm-generic/unistd.h{_KERNEL_H}", False)],
}

SUPPORTED_BIONIC_ARCHES = ["arm", "arm64", "riscv64", "x86", "x86_64"]


def cache_dir(args):
    if args.cache:
        return args.cache
    env = os.environ.get("TERMUX_RUNTIME_POLICY_CACHE")
    if env:
        return env
    base = os.environ.get("XDG_CACHE_HOME", os.path.expanduser("~/.cache"))
    return os.path.join(base, "termux-runtime", "policy-sources")


def source_url(name):
    url = SOURCES[name]
    if "googlesource.com" in url and "format=" not in url:
        url += "?format=TEXT"
    return url


def fetch_url_bytes(url, is_b64, retries=3):
    last_err = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "termux-runtime-policy-pack"})
            with urllib.request.urlopen(req, timeout=30) as resp:
                raw = resp.read()
            return base64.b64decode(raw, validate=False) if is_b64 else raw
        except urllib.error.HTTPError as exc:
            last_err = exc
            # Rate limiting / transient server errors: retry with backoff and
            # then let caller try the next mirror.
            if exc.code == 429 or 500 <= exc.code < 600:
                time.sleep(1.5 * (attempt + 1))
                continue
            raise
        except Exception as exc:  # noqa: BLE001 - network fallback
            last_err = exc
            time.sleep(1.5 * (attempt + 1))
    raise last_err


def fetch_sources(args):
    cdir = cache_dir(args)
    os.makedirs(cdir, exist_ok=True)
    contents = {}
    hashes = {}
    for name in SOURCES:
        path = os.path.join(cdir, name)
        if not os.path.exists(path) and not args.offline:
            candidates = [(source_url(name), "googlesource.com" in source_url(name))]
            candidates += ALTERNATE_SOURCES.get(name, [])
            data = None
            last_err = None
            for url, is_b64 in candidates:
                try:
                    data = fetch_url_bytes(url, is_b64)
                    break
                except Exception as exc:  # noqa: BLE001
                    last_err = exc
                    print(f"warning: fetch failed for {name} from {url}: {exc}", file=sys.stderr)
            if data is None:
                sys.exit(f"failed to fetch source {name}: {last_err}")
            with open(path, "wb") as fh:
                fh.write(data)
        if not os.path.exists(path):
            sys.exit(f"missing cached source {name}; run without --offline once")
        data = open(path, "rb").read()
        contents[name] = data.decode("utf-8")
        hashes[name] = hashlib.sha256(data).hexdigest()
    return contents, hashes


def parse_bionic_syscalls(text, arch):
    names = set()
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        lp = line.find("(")
        rp = line.rfind(")")
        if lp < 0 or rp < 0:
            continue
        before = line[:lp].strip().split()
        if len(before) < 2:
            continue
        fn = before[-1]
        if ":" in fn:
            rest = fn.split(":", 1)[1]
            sysname = rest.split(":", 1)[0]
        else:
            sysname = fn
        sysname = sysname.split("|", 1)[0]
        al = line[rp + 1:].strip().split()
        if not al:
            continue
        arches = set()
        if al[0] == "all":
            arches = set(SUPPORTED_BIONIC_ARCHES)
        else:
            for a in al[0].split(","):
                if a == "lp32":
                    arches |= {"arm", "x86"}
                elif a == "lp64":
                    arches |= {"arm64", "riscv64", "x86_64"}
                elif a in SUPPORTED_BIONIC_ARCHES:
                    arches.add(a)
        if arch in arches:
            names.add(sysname)
    return names


def parse_x86_tbl(text):
    table = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        fields = line.split()
        if len(fields) < 3 or fields[1] == "x32":
            continue
        table[fields[2]] = int(fields[0])
    return table


def parse_arm_tbl(text):
    table = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        fields = line.split()
        if len(fields) < 3 or fields[1] not in ("common", "eabi"):
            continue
        table[fields[2]] = int(fields[0])
    table["__ARM_NR_cacheflush"] = 0x0F0002
    table["__ARM_NR_set_tls"] = 0x0F0005
    if "arm_sync_file_range" in table:
        table["sync_file_range2"] = table["arm_sync_file_range"]
    return table


def parse_generic_unistd(text):
    consts = {}
    nr3264 = {}
    for line in text.splitlines():
        m = re.match(r"#define\s+(__NR3264_\w+|__NR_\w+)\s+(\S+)", line)
        if not m:
            continue
        name, val = m.groups()
        if name.startswith("__NR3264_"):
            nr3264[name] = val
            continue
        if val in nr3264:
            val = nr3264[val]
        try:
            consts[name] = int(val, 0)
        except ValueError:
            continue
    return {k[len("__NR_"):]: v for k, v in consts.items()}


def syscall_tables(src):
    return {
        "x86_64": parse_x86_tbl(src["syscall_64.tbl"]),
        "x86": parse_x86_tbl(src["syscall_32.tbl"]),
        "arm": parse_arm_tbl(src["arm_syscall.tbl"]),
        "arm64": parse_generic_unistd(src["asm-generic-unistd.h"]),
    }


def policy_names(src, arch):
    base = parse_bionic_syscalls(src["SYSCALLS.TXT"], arch)
    allow = (parse_bionic_syscalls(src["SECCOMP_ALLOWLIST_APP.TXT"], arch) |
             parse_bionic_syscalls(src["SECCOMP_ALLOWLIST_COMMON.TXT"], arch))
    block = (parse_bionic_syscalls(src["SECCOMP_BLOCKLIST_APP.TXT"], arch) |
             parse_bionic_syscalls(src["SECCOMP_BLOCKLIST_COMMON.TXT"], arch))
    bad = block - base
    if bad:
        raise SystemExit(f"{arch}: blocklist entries not in SYSCALLS.TXT: {sorted(bad)}")
    return (base - block) | allow


def bpf_stmt(code, k):
    return struct.pack("<HBBI", code, 0, 0, k)


def bpf_jump(code, k, jt, jf):
    return struct.pack("<HBBI", code, jt, jf, k)


def build_section(amap, default_action):
    """Emit BPF bytes for one AUDIT_ARCH section (nr already loaded).

    Allowed syscall numbers become contiguous ranges in a balanced decision
    tree; explicit non-default actions (ENOSYS/EACCES) are checked first.
    """
    allowed = sorted(nr for nr, act in amap.items() if act == SECCOMP_RET_ALLOW)
    overrides = sorted((nr, act) for nr, act in amap.items()
                       if act not in (SECCOMP_RET_ALLOW, SECCOMP_RET_TRAP))
    ranges = []
    for nr in allowed:
        if ranges and ranges[-1][1] == nr:
            ranges[-1] = (ranges[-1][0], nr + 1)
        else:
            ranges.append((nr, nr + 1))

    out = []
    for nr, action in overrides:
        # if nr == syscall: return action, else skip the RET
        out.append(bpf_jump(BPF_JMP | BPF_JEQ | BPF_K, nr, 0, 1))
        out.append(bpf_stmt(BPF_RET | BPF_K, action))
    if not ranges:
        out.append(bpf_stmt(BPF_RET | BPF_K, default_action))
        return b"".join(out)

    def emit(lo, hi):
        if hi - lo == 1:
            _begin, end = ranges[lo]
            # nr < end -> allow, else default
            out.append(bpf_jump(BPF_JMP | BPF_JGE | BPF_K, end, 1, 0))
            out.append(bpf_stmt(BPF_RET | BPF_K, SECCOMP_RET_ALLOW))
            out.append(bpf_stmt(BPF_RET | BPF_K, default_action))
            return
        mid = (lo + hi) // 2
        boundary = ranges[mid][0]
        out.append(bpf_jump(BPF_JMP | BPF_JGE | BPF_K, boundary, 0, 1))
        ja_index = len(out)
        out.append(bpf_stmt(BPF_JMP | BPF_JA | BPF_K, 0))
        emit(lo, mid)
        right_start = len(out)
        out[ja_index] = bpf_stmt(BPF_JMP | BPF_JA | BPF_K, right_start - (ja_index + 1))
        emit(mid, hi)

    emit(0, len(ranges))
    return b"".join(out)


def build_bpf(primary_arch, secondary_arch):
    """primary/secondary: (abi, audit, {nr: action}); default = TRAP."""
    entries = [primary_arch] + ([secondary_arch] if secondary_arch else [])
    sections = [(entry[1], build_section(entry[2], SECCOMP_RET_TRAP)) for entry in entries]

    out = []
    out.append(bpf_stmt(BPF_LD | BPF_W | BPF_ABS, SECCOMP_DATA_ARCH_OFFSET))
    patch_sites = []
    for audit, section in sections:
        out.append(bpf_jump(BPF_JMP | BPF_JEQ | BPF_K, audit, 0, 1))
        patch_sites.append((len(out), section))
        out.append(bpf_stmt(BPF_JMP | BPF_JA | BPF_K, 0))
    out.append(bpf_stmt(BPF_RET | BPF_K, SECCOMP_RET_TRAP))
    for ja_pos, section in patch_sites:
        start = len(out)
        out[ja_pos] = bpf_stmt(BPF_JMP | BPF_JA | BPF_K, start - (ja_pos + 1))
        out.append(bpf_stmt(BPF_LD | BPF_W | BPF_ABS, SECCOMP_DATA_NR_OFFSET))
        out.append(section)
    return b"".join(out)


def make_action_map(abi, src, tables, sim_selinux=False, device_profile=True,
                    kernel419=False):
    names = policy_names(src, abi)
    table = tables[abi]
    missing = sorted(n for n in names if n not in table)
    if missing:
        raise SystemExit(f"{abi}: bionic syscall names missing from Linux table: {missing}")
    # Verify the AOSP allowlist already allows the device-measured graceful
    # group; fail loudly if a source pin changes that assumption.
    if device_profile and abi in ("x86_64", "arm64"):
        for name in DEVICE_GRACEFUL_ALLOWLISTED:
            if name not in names:
                raise SystemExit(f"{abi}: expected allowlisted graceful syscall {name} missing from AOSP policy")
        for name in DEVICE_LETHAL:
            if name in names:
                raise SystemExit(f"{abi}: expected lethal syscall {name} unexpectedly allowlisted")
    amap = {table[n]: SECCOMP_RET_ALLOW for n in names}
    if device_profile and abi in ("x86_64", "arm64"):
        for name in DEVICE_LETHAL:
            nr = table[name]
            amap[nr] = SECCOMP_RET_TRAP
        if kernel419:
            for name in KERNEL419_MISSING_ENOSYS:
                if name in table:
                    amap[table[name]] = SECCOMP_RET_ERRNO | 38  # ENOSYS
        if sim_selinux:
            for name in ("link", "linkat"):
                if name in table:
                    nr = table[name]
                    amap[nr] = SECCOMP_RET_ERRNO | 13  # EACCES
    elif sim_selinux:
        # Secondary 32-bit ABI: hardlink simulation still applies; keep the
        # AOSP allowlist for the rest (not measured on device).
        for name in ("link", "linkat"):
            if name in table:
                amap[table[name]] = SECCOMP_RET_ERRNO | 13
    return amap


def bpf_header(primary_audit, secondary_audit, insn_count):
    magic = b"TRBP"
    return struct.pack("<4sHHIIIIII", magic, 1, 0, primary_audit,
                       secondary_audit, insn_count, 0, 0, 0)


def generate_profile(arch_name, src, tables, sim_selinux, device_profile,
                     kernel419=False):
    info = ARCHES[arch_name]
    primary = (arch_name, info["audit"], make_action_map(
        info["bionic"], src, tables, sim_selinux, device_profile, kernel419))
    secondary = None
    if info["secondary"]:
        sname, sbionic, saudit = info["secondary"]
        secondary = (sname, saudit, make_action_map(
            sbionic, src, tables, sim_selinux, False, False))  # no 64-bit device deltas
    code = build_bpf(primary, secondary)
    insn_count = len(code) // 8
    if insn_count > 4096:
        raise SystemExit(f"profile {arch_name}: {insn_count} BPF instructions exceeds limit")
    header = bpf_header(info["audit"], info["secondary"][2] if info["secondary"] else 0, insn_count)
    return header + code, {
        "arch": arch_name,
        "primary_bionic_arch": info["bionic"],
        "secondary_arch": info["secondary"][0] if info["secondary"] else None,
        "bpf_instructions": insn_count,
        "allowed_primary": sum(1 for v in primary[2].values() if v == SECCOMP_RET_ALLOW),
        "allowed_secondary": (sum(1 for v in secondary[2].values() if v == SECCOMP_RET_ALLOW)
                               if secondary else 0),
        "kernel_profile": "linux-4.19-gaps-enosys" if kernel419 else "host-kernel",
        "device_overrides": {
            "lethal_trap": DEVICE_LETHAL,
            "graceful_allowlisted": DEVICE_GRACEFUL_ALLOWLISTED,
            "kernel419_missing_enosys": KERNEL419_MISSING_ENOSYS if kernel419 else [],
            "simulated_selinux_hardlink_eacces": bool(sim_selinux),
        } if device_profile else {},
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap.add_argument("--out-dir", default=os.path.join(here, "policies", "seccomp"))
    ap.add_argument("--cache", default=None)
    ap.add_argument("--offline", action="store_true")
    ap.add_argument("--check", action="store_true",
                    help="verify committed artifacts match freshly generated output")
    args = ap.parse_args()

    src, hashes = fetch_sources(args)
    tables = syscall_tables(src)
    profiles = []
    artifacts = {}

    for arch_name in ("x86_64", "aarch64"):
        for suffix, sim, k419 in (
            ("", False, False),
            ("-simulated-selinux", True, False),
            ("-kernel419", False, True),
            ("-kernel419-simulated-selinux", True, True),
        ):
            pid = f"android13-app-target28-{arch_name}{suffix}"
            blob, meta = generate_profile(arch_name, src, tables, sim, True, k419)
            artifacts[pid + ".bpf"] = blob
            profiles.append({
                "id": pid,
                "file": pid + ".bpf",
                "sha256": hashlib.sha256(blob).hexdigest(),
                "size": len(blob),
                "android_release": "13",
                "android_api": 33,
                "target_sdk": 28,
                "policy_family": "android-app-untrusted_app",
                "classification": "simulated-seccomp-policy",
                "bionic_source_commit": BIONIC_COMMIT,
                "linux_uapi_commit": LINUX_COMMIT,
                "selinux_simulation": bool(sim),
                "limits": [
                    "Models the Bionic app allowlist; not a full vendor seccomp policy.",
                    "Secondary 32-bit ABI uses the AOSP allowlist without physical-device deltas (not measured).",
                    "Allowlisted syscalls (close_range, statx, memfd_create, copy_file_range, membarrier, capget, renameat2, pidfd_open) are passed to the guest kernel; ENOSYS vs success depends on kernel version/features. The -kernel419 variant emulates Linux 4.19 gaps (close_range, pidfd_open -> ENOSYS).",
                    "Seccomp filter cannot distinguish SELinux labels; the -simulated-selinux variants approximate the AOSP-policy-derived untrusted_app link() denial globally (EACCES).",
                ],
                **meta,
            })

    manifest = {
        "schema": 1,
        "generator": "scripts/build-seccomp-policy-pack.py",
        "bionic_commit": BIONIC_COMMIT,
        "linux_uapi_commit": LINUX_COMMIT,
        "sources": [{"name": k, "url": source_url(k), "sha256": hashes[k]} for k in SOURCES],
        "profiles": profiles,
    }
    os.makedirs(args.out_dir, exist_ok=True)
    manifest_path = os.path.join(args.out_dir, "manifest.json")
    manifest_bytes = (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode()

    if args.check:
        ok = True
        for fname, blob in artifacts.items():
            path = os.path.join(args.out_dir, fname)
            if not os.path.exists(path) or open(path, "rb").read() != blob:
                print(f"DRIFT: {path}", file=sys.stderr)
                ok = False
        if not os.path.exists(manifest_path) or open(manifest_path, "rb").read() != manifest_bytes:
            print(f"DRIFT: {manifest_path}", file=sys.stderr)
            ok = False
        if not ok:
            sys.exit(1)
        print(f"ok: {len(profiles)} seccomp profiles match manifest")
        return

    for fname, blob in artifacts.items():
        with open(os.path.join(args.out_dir, fname), "wb") as fh:
            fh.write(blob)
    with open(manifest_path, "wb") as fh:
        fh.write(manifest_bytes)
    for p in profiles:
        print(f"built {p['id']}: {p['bpf_instructions']} insns, allowed={p['allowed_primary']}, sha256={p['sha256'][:12]}")


if __name__ == "__main__":
    main()
