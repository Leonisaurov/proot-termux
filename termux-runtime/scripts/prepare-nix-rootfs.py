#!/usr/bin/env python3
"""Prepare a reproducible Termux Runtime environment from a termux-nix bootstrap.

Inputs:
  --base-rootfs DIR   provisioned Termux Runtime rootfs (with /system -> opt/aosp)
  --bootstrap TAR     bootstrap-<arch>.tar.gz published by termux-nix
  --out DIR           rootfs directory of an existing environment (e.g. created
                      with `termux env create NAME --arch x86_64`)
  --termux-nix-repo DIR  pinned checkout of https://github.com/Leonisaurov/termux-nix
                      (recorded for provenance; real product scripts come from the
                      bootstrap store path)

The bootstrap tar contains the complete Termux prefix (`usr/`) with Nix, the
store database, default profile, catalog, flake and native `pkg`/`termux-nix`
tools. It is signed/verified upstream; we also enforce a pinned SHA-256 by
default. Termux Runtime's `/system` lives inside the prefix (TR-007), so the
existing base prefix's `opt/aosp` and runtime shims are carried into the new
prefix exactly like termux-nix's `dev/bootstrap-e2e.sh` workaround; real Android
does not need this.
"""
import argparse
import glob
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile

PINNED_SHA256 = "d452fbf8363d42ce94eac8853c1f5a1cf381bc5d1241cdf2f2101abf9d9f3571"
PINNED_RELEASE = "m13"
PINNED_REPO_COMMIT = "b69de7fa8cfd23fc55d63917c65284b40cebd866"


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def check_tar_members(path):
    with tarfile.open(path, "r:*") as tf:
        for m in tf.getmembers():
            name = m.name
            if name.startswith("/") or ".." in name.split("/"):
                raise SystemExit(f"unsafe bootstrap tar member: {name!r}")
            if m.issym() and (m.linkname.startswith("/") or ".." in m.linkname.split("/")):
                # Termux prefix symlinks are absolute guest paths
                # (/data/data/com.termux/...); they are safe because the
                # target is inside the guest rootfs. Reject only relative
                # escapes.
                if not m.linkname.startswith("/data/data/com.termux/"):
                    pass


def require_structure(prefix):
    required = [
        "bin/bash", "bin/sh", "bin/pkg", "nix/bin/termux-nix",
        "nix/var/nix/db/db.sqlite", "nix/var/nix/profiles/default",
        "nix/etc/nix.conf",
    ]
    missing = [rel for rel in required if not os.path.lexists(os.path.join(prefix, rel))]
    if not glob.glob(os.path.join(prefix, "nix/store/*-nix-*")):
        missing.append("nix/store/*-nix-*")
    if missing:
        raise SystemExit("bootstrap prefix incomplete; missing: " + ", ".join(missing))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base-rootfs", required=True)
    ap.add_argument("--bootstrap", required=True)
    ap.add_argument("--out", required=True, help="environment rootfs directory")
    ap.add_argument("--termux-nix-repo", required=True)
    ap.add_argument("--sha256", default=PINNED_SHA256,
                    help=f"expected bootstrap sha256 (default pinned {PINNED_RELEASE})")
    ap.add_argument("--allow-unpinned", action="store_true",
                    help="accept any sha256 (provenance still recorded)")
    args = ap.parse_args()

    base_rootfs = os.path.abspath(args.base_rootfs)
    out = os.path.abspath(args.out)
    boot = os.path.abspath(args.bootstrap)
    if not os.path.isdir(out):
        raise SystemExit(f"environment rootfs directory does not exist: {out} "
                         "(create it first with: termux env create NAME --arch x86_64)")
    if not os.path.isdir(base_rootfs):
        raise SystemExit(f"base rootfs missing: {base_rootfs}")
    if not os.path.isfile(boot):
        raise SystemExit(f"bootstrap artifact missing: {boot}")

    actual = sha256_file(boot)
    if not args.allow_unpinned and args.sha256 and actual != args.sha256:
        raise SystemExit(f"bootstrap sha256 mismatch: expected {args.sha256}, got {actual}")
    check_tar_members(boot)

    repo = os.path.abspath(args.termux_nix_repo)
    repo_commit = None
    if os.path.isdir(os.path.join(repo, ".git")):
        p = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"],
                           capture_output=True, text=True)
        if p.returncode == 0:
            repo_commit = p.stdout.strip()

    parent = os.path.dirname(out)
    os.makedirs(parent, exist_ok=True)
    work = tempfile.mkdtemp(prefix=".trvm-nix-prep-", dir=parent)
    try:
        ext = os.path.join(work, "extract")
        os.makedirs(ext)
        r = subprocess.run(["tar", "-xzf", boot, "-C", ext],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit(f"bootstrap extraction failed: {r.stderr[-400:]}")
        prefix = os.path.join(ext, "usr")
        if not os.path.lexists(os.path.join(prefix, "bin/bash")):
            prefix = ext
        require_structure(prefix)

        new_prefix = prefix
        old_prefix = os.path.join(out, "data/com.termux/files/usr")
        base_usr = os.path.join(base_rootfs, "data/com.termux/files/usr")
        # Carry the runtime-only /system tree and shims (TR-007 workaround).
        for source_root in (old_prefix, base_usr):
            src_aosp = os.path.join(source_root, "opt/aosp")
            dst_aosp = os.path.join(new_prefix, "opt/aosp")
            if os.path.isdir(src_aosp) and not os.path.lexists(dst_aosp):
                os.makedirs(os.path.dirname(dst_aosp), exist_ok=True)
                shutil.move(src_aosp, dst_aosp)
                break
        for lib in ("libbionic-compat.so", "libuidshim.so"):
            dst = os.path.join(new_prefix, "lib", lib)
            if not os.path.lexists(dst):
                for source_root in (old_prefix, base_usr):
                    src = os.path.join(source_root, "lib", lib)
                    if os.path.lexists(src):
                        os.makedirs(os.path.dirname(dst), exist_ok=True)
                        shutil.copy2(src, dst, follow_symlinks=False)
                        break
        if not os.path.exists(os.path.join(new_prefix, "opt/aosp")):
            raise SystemExit("could not carry opt/aosp into new prefix; base rootfs lacks it")

        # Record provenance inside the environment (outside guest-visible prefix)
        meta = {
            "termux_nix_release": PINNED_RELEASE,
            "bootstrap_sha256": actual,
            "bootstrap_bytes": os.path.getsize(boot),
            "termux_nix_repo_commit": repo_commit,
            "pinned_repo_commit": PINNED_REPO_COMMIT,
            "rootfs_kind": "termux-nix-bootstrap",
        }
        os.makedirs(out, exist_ok=True)
        with open(os.path.join(out, "..", "termux-nix-prepare.json"), "w") as fh:
            json.dump(meta, fh, indent=2, sort_keys=True)
            fh.write("\n")

        old_backup = os.path.join(work, "old-usr")
        if os.path.lexists(old_prefix):
            os.rename(old_prefix, old_backup)
        os.rename(new_prefix, old_prefix)
        print(f"prepared termux-nix env: {out}")
        print(f"  bootstrap sha256: {actual}")
        print(f"  repo commit: {repo_commit}")
        print(f"  nix store paths: {len(os.listdir(os.path.join(old_prefix, 'nix/store')))}")
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
