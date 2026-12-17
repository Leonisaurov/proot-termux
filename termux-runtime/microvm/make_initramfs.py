#!/usr/bin/env python3
"""Create a deterministic gzip-compressed newc cpio initramfs with /init,
/policy and minimal device nodes."""
import argparse
import gzip
import os
import stat
import sys


def newc_entry(name, mode, data=b"", ino=0, rdevmajor=0, rdevminor=0, nlink=1):
    namebytes = name.encode() + b"\0"
    # newc header: 6-byte magic "070701" + 13 8-hex-digit fields = 110 bytes.
    fields = [
        ino, mode, 0, 0, nlink, 0, len(data), 0, 0,
        rdevmajor, rdevminor, len(namebytes), 0,
    ]
    header = b"070701" + b"".join(f"{v:08x}".encode() for v in fields)
    out = header + namebytes
    out += b"\0" * ((4 - (len(out) % 4)) % 4)
    out += data
    out += b"\0" * ((4 - (len(out) % 4)) % 4)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--init", required=True)
    ap.add_argument("--policy", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    init_data = open(args.init, "rb").read()
    policy_data = open(args.policy, "rb").read()
    entries = [
        ("dev", stat.S_IFDIR | 0o755, b"", 0, 0, 0, 2),
        ("proc", stat.S_IFDIR | 0o755, b"", 0, 0, 0, 2),
        ("sys", stat.S_IFDIR | 0o755, b"", 0, 0, 0, 2),
        ("tmp", stat.S_IFDIR | 0o1777, b"", 0, 0, 0, 2),
        ("dev/console", stat.S_IFCHR | 0o600, b"", 0, 5, 1, 1),
        ("dev/null", stat.S_IFCHR | 0o666, b"", 0, 1, 3, 1),
        ("init", stat.S_IFREG | 0o755, init_data, 0, 0, 0, 1),
        ("policy", stat.S_IFREG | 0o644, policy_data, 0, 0, 0, 1),
    ]
    blob = b""
    for ino, (name, mode, data, _u, maj, mino, nlink) in enumerate(entries, start=1):
        blob += newc_entry(name, mode, data, ino=ino, rdevmajor=maj,
                           rdevminor=mino, nlink=nlink)
    blob += newc_entry("TRAILER!!!", 0, b"", ino=0, nlink=1)
    # Deterministic gzip (mtime=0, no filename).
    with open(args.out, "wb") as fh:
        fh.write(gzip.compress(blob, compresslevel=6, mtime=0))
    print(f"initramfs: {args.out} ({os.path.getsize(args.out)} bytes, "
          f"init={len(init_data)}, policy={len(policy_data)})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
