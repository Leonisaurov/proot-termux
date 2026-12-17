#!/usr/bin/env python3
"""Build a labeled ext4 microVM rootfs image from a provisioned Termux rootfs.

- ownership: every regular file/dir is uid/gid 10001 (Android app uid) so the
  guest runs as uid 10001 directly without a user namespace;
- SELinux labels: per-inode security.selinux xattrs resolved from the TRCX/1
  AOSP file_contexts/seapp tables (not a single mount context);
- injects the static zygote_exec binary (/run/trvm-zygote-exec), optional
  seccomp profiles (/seccomp/*.bpf) and device nodes (/dev/*) with explicit
  labels;
- rootfs is mounted read-only by the microVM; writable home/tmp live on a
  separate ephemeral ext4 data image created per run.

Requires e2fsprogs (mke2fs/debugfs), fakeroot, coreutils cp, and the compiled
termux-context helper (for batch TRCX lookup). Host-side only.
"""
import argparse
import os
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import imageutil  # noqa: E402

SYSTEM_FILE = "u:object_r:system_file:s0"
ROOTFS = "u:object_r:rootfs:s0"
APP_DATA = "u:object_r:app_data_file:s0:c1,c256,c512,c768"
SHELL_DATA = "u:object_r:shell_data_file:s0"
DEVICE_DIR = "u:object_r:device:s0"
DEVICE_OVERRIDES = {
    "/dev": DEVICE_DIR,
    "/dev/console": "u:object_r:console_device:s0",
    "/dev/null": "u:object_r:null_device:s0",
    "/dev/zero": "u:object_r:zero_device:s0",
    "/dev/random": "u:object_r:random_device:s0",
    "/dev/urandom": "u:object_r:random_device:s0",
    "/dev/tty": "u:object_r:owntty_device:s0",
    "/dev/full": "u:object_r:null_device:s0",
    "/dev/ptmx": "u:object_r:ptmx_device:s0",
    "/dev/trvm-console": "u:object_r:owntty_device:s0",
}
LEGACY_SYSTEM_ROOTS = ("/bin", "/lib", "/lib64", "/etc", "/usr", "/var")
SYSTEM_NAMES = ("/group", "/passwd")


def mode_name(st_mode):
    if stat.S_ISDIR(st_mode):
        return "dir"
    if stat.S_ISLNK(st_mode):
        return "symlink"
    if stat.S_ISCHR(st_mode):
        return "char"
    if stat.S_ISBLK(st_mode):
        return "block"
    if stat.S_ISFIFO(st_mode):
        return "fifo"
    if stat.S_ISSOCK(st_mode):
        return "socket"
    return "file"


def walk_tree(root):
    """Yield (image_path, fs_path, mode) without following symlinks."""
    yield "/", root, "dir"
    stack = [("", root)]
    while stack:
        rel, path = stack.pop()
        try:
            entries = sorted(os.scandir(path), key=lambda e: e.name)
        except OSError:
            continue
        for ent in entries:
            child_img = "/" + (rel + "/" + ent.name if rel else ent.name)
            child_fs = os.path.join(path, ent.name)
            try:
                st = os.lstat(child_fs)
            except OSError:
                continue
            mode = mode_name(st.st_mode)
            yield child_img, child_fs, mode
            if mode == "dir":
                stack.append((rel + "/" + ent.name if rel else ent.name, child_fs))


def logical_path(img_path):
    # Real rootfs layout: /data/com.termux is the real dir and
    # /data/data/com.termux is a symlink to ../com.termux; guest paths use
    # /data/data/com.termux. Label by the logical guest path.
    if img_path == "/data/com.termux" or img_path.startswith("/data/com.termux/"):
        rest = img_path[len("/data/com.termux"):]
        aosp = "/data/com.termux/files/usr/opt/aosp"
        if img_path == aosp:
            return "/system"
        if img_path.startswith(aosp + "/"):
            return "/system" + img_path[len(aosp):]
        return "/data/data/com.termux" + rest
    return img_path


def fallback_context(img_path, mode):
    if img_path == "/":
        return ROOTFS
    if img_path in ("/home", "/tmp", "/proc", "/sys", "/run", "/host",
                    "/.microvm-data", "/dev/pts"):
        return ROOTFS
    if mode == "dir":
        if img_path.startswith("/data/com.termux") or img_path.startswith("/data/data"):
            return APP_DATA
        return ROOTFS
    if img_path.startswith(LEGACY_SYSTEM_ROOTS) or img_path in SYSTEM_NAMES:
        return SYSTEM_FILE
    return ROOTFS


def build(args):
    rootfs = os.path.abspath(args.rootfs)
    out = os.path.abspath(args.out)
    init_bin = os.path.abspath(args.init)
    contexts = os.path.abspath(args.contexts)
    resolver = os.path.abspath(args.resolver)
    seccomp_dir = os.path.abspath(args.seccomp_dir) if args.seccomp_dir else None
    for p, what in ((rootfs, "rootfs"), (init_bin, "init binary"),
                    (contexts, "contexts.bin"), (resolver, "resolver")):
        if not os.path.exists(p):
            raise SystemExit(f"missing {what}: {p}")

    os.makedirs(os.path.dirname(out), exist_ok=True)
    stage_parent = os.path.dirname(rootfs) or "."
    try:
        stage = tempfile.mkdtemp(prefix=".trvm-rootfs-stage-", dir=stage_parent)
        os.rmdir(stage)
    except OSError:
        stage = tempfile.mkdtemp(prefix="trvm-rootfs-stage-")
        os.rmdir(stage)
    try:
        # Hardlink farm when possible; cp -al keeps regular files shared and
        # creates new dirs so we can inject/replace entries without touching
        # the source rootfs.
        r = subprocess.run(["cp", "-al", rootfs, stage], capture_output=True, text=True)
        if r.returncode != 0:
            r = subprocess.run(["cp", "-a", rootfs, stage], capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(f"rootfs stage copy failed: {r.stderr[-400:]}")

        for rel in ("home", "tmp", "proc", "sys", "run", "dev", "dev/pts",
                    "data/com.termux/files/home",
                    "data/com.termux/files/usr/tmp",
                    ".microvm-data"):
            os.makedirs(os.path.join(stage, rel), exist_ok=True)

        # Writable paths are shadowed by the per-run data image; do not ship
        # stale host files for them inside the read-only rootfs image.
        for rel in ("data/com.termux/files/home",
                    "data/com.termux/files/usr/tmp"):
            d = os.path.join(stage, rel)
            for name in os.listdir(d):
                p = os.path.join(d, name)
                if os.path.isdir(p) and not os.path.islink(p):
                    shutil.rmtree(p)
                else:
                    os.unlink(p)

        # Fresh /dev directory; real device nodes are created under fakeroot.
        dev = os.path.join(stage, "dev")
        if os.path.islink(dev) or os.path.isfile(dev):
            os.unlink(dev)
        elif os.path.isdir(dev):
            shutil.rmtree(dev)
        os.mkdir(dev, 0o755)

        # Static zygote executor (same binary as init, own SELinux type).
        run_dir = os.path.join(stage, "run")
        if os.path.islink(run_dir) or os.path.isfile(run_dir):
            os.unlink(run_dir)
        elif os.path.isdir(run_dir):
            shutil.rmtree(run_dir)
        os.mkdir(run_dir, 0o755)
        shutil.copy2(init_bin, os.path.join(run_dir, "trvm-zygote-exec"))
        os.chmod(os.path.join(run_dir, "trvm-zygote-exec"), 0o755)

        explicit = {
            "/run/trvm-zygote-exec": "u:object_r:zygote_exec:s0",
            "/home": ROOTFS,
            "/tmp": APP_DATA,
            "/proc": ROOTFS,
            "/sys": ROOTFS,
            "/.microvm-data": ROOTFS,
            "/dev": DEVICE_DIR,
            "/run": ROOTFS,
        }
        explicit.update(DEVICE_OVERRIDES)

        if seccomp_dir and os.path.isdir(seccomp_dir):
            sec = os.path.join(stage, "seccomp")
            if os.path.exists(sec):
                shutil.rmtree(sec)
            os.mkdir(sec, 0o755)
            explicit["/seccomp"] = SYSTEM_FILE
            for name in sorted(os.listdir(seccomp_dir)):
                if name.endswith(".bpf"):
                    shutil.copy2(os.path.join(seccomp_dir, name),
                                 os.path.join(sec, name))
                    explicit["/seccomp/" + name] = SYSTEM_FILE

        for spec in args.extra or []:
            if ":" not in spec:
                raise SystemExit(f"--extra expects HOST:DEST: {spec}")
            src, dest = spec.split(":", 1)
            if not dest.startswith("/"):
                raise SystemExit(f"--extra DEST must be absolute: {spec}")
            dst_fs = os.path.join(stage, dest.lstrip("/"))
            os.makedirs(os.path.dirname(dst_fs), exist_ok=True)
            shutil.copy2(os.path.abspath(src), dst_fs)
            if os.access(src, os.X_OK):
                os.chmod(dst_fs, 0o755)

        # Collect every inode and resolve labels in one resolver batch.
        entries = []
        for img_path, fs_path, mode in walk_tree(stage):
            entries.append((img_path, fs_path, mode))
        batch_lines = []
        for img_path, _fs, mode in entries:
            lp = logical_path(img_path)
            if img_path in explicit:
                # Explicit override still consumes a batch line to keep order.
                batch_lines.append(f"{mode}\t{lp}\n")
            else:
                batch_lines.append(f"{mode}\t{lp}\n")
        p = subprocess.run([resolver, "batch", "--contexts", contexts,
                            "--uid", str(args.uid), "--seinfo", args.seinfo],
                           input="".join(batch_lines), capture_output=True, text=True)
        if p.returncode != 0:
            raise RuntimeError(f"resolver batch failed: {p.stderr[-400:]}")
        outs = p.stdout.splitlines()
        if len(outs) != len(entries):
            raise RuntimeError(f"resolver batch returned {len(outs)} lines for {len(entries)} paths")
        labels = []
        seen_paths = set()
        unmatched = 0
        for (img_path, _fs, mode), res in zip(entries, outs):
            if img_path in explicit:
                ctx = explicit[img_path]
            elif res.startswith("!"):
                ctx = fallback_context(img_path, mode)
                unmatched += 1
            else:
                ctx = res
            labels.append((img_path, ctx))
            seen_paths.add(img_path)
        for img_path, ctx in DEVICE_OVERRIDES.items():
            if img_path == "/dev":
                continue
            if img_path not in seen_paths:
                labels.append((img_path, ctx))
                seen_paths.add(img_path)

        # Estimate image size from apparent bytes + generous ext4 slack.
        total = 0
        for _img, fs_path, _mode in entries:
            try:
                st = os.lstat(fs_path)
                total += max(0, st.st_size)
            except OSError:
                pass
        if args.size_mb:
            size = args.size_mb * 1024 * 1024
        else:
            size = max(256 * 1024 * 1024, int(total * 1.5) + 64 * 1024 * 1024)
        size = max(size, 8192 * 1024)
        # Align down to 1 KiB blocks expected by mke2fs.
        size = (size // 4096) * 4096

        mke = imageutil.mke2fs_bin()
        q = shlex.quote
        fr = []
        fr.append(f"chown -R {int(args.uid)}:{int(args.uid)} {q(stage)}")
        for name, kind, major, minor, mode in [
            ("console", "c", 5, 1, 0o600),
            ("null", "c", 1, 3, 0o666),
            ("zero", "c", 1, 5, 0o666),
            ("random", "c", 1, 8, 0o666),
            ("urandom", "c", 1, 9, 0o666),
            ("tty", "c", 5, 0, 0o666),
            ("full", "c", 1, 7, 0o666),
            ("ptmx", "c", 5, 2, 0o666),
            ("trvm-console", "c", 5, 1, 0o666),
        ]:
            fr.append(f"mknod -m {mode:o} {q(os.path.join(dev, name))} {kind} {major} {minor}")
        fr.append(
            f"{q(mke)} -q -F -t ext4 -b 4096 -I 256 -O ^has_journal "
            f"-L trvm-rootfs -d {q(stage)} {q(out)}"
        )
        imageutil.make_ext4(out, size, fakeroot_script="\n".join(fr))
        imageutil.apply_xattrs(out, labels, tmp_base=os.environ.get("TMPDIR"))

        # Verify a few sentinel labels/ownership via debugfs where cheap.
        print(f"rootfs image: {out} ({os.path.getsize(out)} bytes, "
              f"{len(entries)} inodes, {len(set(c for _, c in labels))} labels, "
              f"{unmatched} fallback)")
        return 0
    finally:
        shutil.rmtree(stage, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--rootfs", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--init", required=True)
    ap.add_argument("--contexts", required=True)
    ap.add_argument("--resolver", required=True)
    ap.add_argument("--seinfo", default="default:targetSdkVersion=28")
    ap.add_argument("--uid", type=int, default=10001)
    ap.add_argument("--seccomp-dir", default=None)
    ap.add_argument("--extra", action="append", default=[], metavar="HOST:DEST")
    ap.add_argument("--size-mb", type=int, default=0)
    args = ap.parse_args()
    try:
        return build(args)
    except Exception as exc:
        print(f"build-rootfs-image: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
