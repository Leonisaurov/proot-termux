#!/usr/bin/env python3
"""Small ext4 image helpers for the microVM block-backed rootfs/control/data.

Uses e2fsprogs `mke2fs -d` (directory input) and `debugfs` for SELinux xattrs
and file extraction. Building an image and setting labels is a host-side,
image-build operation; nothing here touches host SELinux policy.
"""
import hashlib
import os
import shlex
import shutil
import subprocess
import tempfile


def _find_tool(candidates):
    for cand in candidates:
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    for name in candidates:
        if name and "/" not in name:
            found = shutil.which(name)
            if found:
                return found
    raise RuntimeError(f"required host tool not found: {candidates}")


def mke2fs_bin():
    return _find_tool(["/usr/sbin/mke2fs", "/sbin/mke2fs", "mke2fs", "mkfs.ext4"])


def debugfs_bin():
    return _find_tool(["/usr/sbin/debugfs", "/sbin/debugfs", "/usr/bin/debugfs", "debugfs"])


def _run(cmd, what, **kw):
    p = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if p.returncode != 0:
        raise RuntimeError(f"{what} failed rc={p.returncode}: {p.stderr[-800:]}{p.stdout[-400:]}")
    return p


def make_ext4(image, size_bytes, source_dir=None, fakeroot_script=None,
              block_size=4096, inode_size=256, label="trvm"):
    """Create a sparse ext4 image (no journal).

    If source_dir is given, mke2fs populates it with `-d`. If fakeroot_script
    is given, source_dir and the mke2fs call happen inside one fakeroot
    session (allowing fake chown/mknod for image ownership/device nodes); the
    script must create `image`. Otherwise the caller's script is run directly.
    """
    if os.path.exists(image):
        os.unlink(image)
    fd = os.open(image, os.O_CREAT | os.O_RDWR, 0o600)
    try:
        os.ftruncate(fd, int(size_bytes))
    finally:
        os.close(fd)
    if fakeroot_script is not None:
        with tempfile.NamedTemporaryFile("w", prefix="trvm-fr-", suffix=".sh",
                                         delete=False) as fh:
            fh.write("set -euo pipefail\n")
            fh.write(fakeroot_script)
            fh.write("\n")
            script_path = fh.name
        try:
            _run(["fakeroot", "--", "bash", script_path], "fakeroot image build")
        finally:
            try:
                os.unlink(script_path)
            except OSError:
                pass
    else:
        if source_dir is None:
            _run([mke2fs_bin(), "-q", "-F", "-t", "ext4", "-b", str(block_size),
                  "-I", str(inode_size), "-O", "^has_journal", "-L", label, image],
                 "mke2fs")
        else:
            _run([mke2fs_bin(), "-q", "-F", "-t", "ext4", "-b", str(block_size),
                  "-I", str(inode_size), "-O", "^has_journal", "-L", label,
                  "-d", source_dir, image], "mke2fs -d")
    if not os.path.exists(image) or os.path.getsize(image) == 0:
        raise RuntimeError(f"image was not created: {image}")


def _escape_debugfs_path(path):
    if "\n" in path or "\r" in path or "\t" in path:
        raise ValueError(f"unsupported control character in image path: {path!r}")
    return '"' + path.replace("\\", "\\\\").replace('"', '\\"') + '"'


def apply_xattrs(image, labels, tmp_base=None):
    """Set security.selinux xattrs from [(absolute_image_path, context)].

    Values are written with a trailing NUL (like libselinux setxattr).
    """
    if not labels:
        return
    tmp = tempfile.mkdtemp(prefix="trvm-xattr-", dir=tmp_base)
    try:
        value_files = {}
        cmds = []
        for path, ctx in labels:
            if not ctx:
                continue
            if ctx not in value_files:
                val = os.path.join(tmp, "v%d.bin" % len(value_files))
                with open(val, "wb") as fh:
                    fh.write(ctx.encode("utf-8") + b"\0")
                value_files[ctx] = val
            cmds.append("ea_set -f %s %s security.selinux" % (
                shlex.quote(value_files[ctx]), _escape_debugfs_path(path)))
        cmd_file = os.path.join(tmp, "cmds.txt")
        with open(cmd_file, "w") as fh:
            fh.write("\n".join(cmds) + "\n")
        p = subprocess.run([debugfs_bin(), "-w", "-f", cmd_file, image],
                           capture_output=True, text=True)
        out = (p.stdout or "") + (p.stderr or "")
        if p.returncode != 0:
            raise RuntimeError(f"debugfs xattr batch failed rc={p.returncode}: {out[-1200:]}")
        for bad in ("File not found", "Usage:", "Invalid", "Could not", "not found by ext2_lookup"):
            if bad in out:
                raise RuntimeError(f"debugfs xattr batch error ({bad}): {out[-1200:]}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def extract_file(image, guest_path, host_out, tmp_base=None):
    """Extract a regular file from an ext4 image read-only. Returns True if found."""
    if os.path.exists(host_out):
        os.unlink(host_out)
    outdir = os.path.dirname(os.path.abspath(host_out))
    os.makedirs(outdir, exist_ok=True)
    # debugfs dump takes unquoted paths with shell-ish escaping; run with cwd in
    # a space-free temp dir and reference the image by basename where possible.
    cmd = 'dump %s %s' % (_escape_debugfs_path(guest_path), _escape_debugfs_path(host_out))
    p = subprocess.run([debugfs_bin(), "-R", cmd, image], capture_output=True, text=True)
    if not os.path.exists(host_out):
        return False
    return True
