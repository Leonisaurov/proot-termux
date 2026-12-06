#!/usr/bin/env python3
"""Extract a Termux runtime environment archive without following archive links."""
import os
import pathlib
import stat
import sys
import tarfile


def fail(message):
    raise ValueError(message)


def normalized_name(member):
    name = member.name
    path = pathlib.PurePosixPath(name)
    if not name or name.startswith("/") or ".." in path.parts or "" in path.parts:
        fail(f"unsafe archive path: {name!r}")
    parts = path.parts
    if not parts or parts[0] not in {"rootfs", "arch", "base-id"}:
        fail(f"unexpected archive path: {name!r}")
    return parts


def validate_symlink_target(member, parts):
    if not member.issym() or member.linkname.startswith("/"):
        return
    stack = list(parts[:-1])
    for component in pathlib.PurePosixPath(member.linkname).parts:
        if component in {"", "."}:
            continue
        if component == "..":
            if len(stack) <= 1:
                fail(f"symlink escapes the rootfs: {member.name!r} -> {member.linkname!r}")
            stack.pop()
        else:
            stack.append(component)


def ensure_directory(root, parts):
    current = root
    for part in parts:
        current = os.path.join(current, part)
        try:
            os.mkdir(current, 0o755)
        except FileExistsError:
            mode = os.lstat(current).st_mode
            if not stat.S_ISDIR(mode):
                fail(f"archive path traverses a non-directory: {current}")
    return current


def extract(archive_path, destination):
    root = os.path.realpath(destination)
    with tarfile.open(archive_path, "r:*") as archive:
        members = archive.getmembers()
        by_name = {}
        symlinks = set()
        for member in members:
            parts = normalized_name(member)
            name = "/".join(parts)
            if name in by_name:
                fail(f"duplicate archive path: {name}")
            by_name[name] = (member, parts)
            if member.issym():
                symlinks.add(name)
                validate_symlink_target(member, parts)
            elif not (member.isdir() or member.isfile()):
                fail(f"unsupported archive object: {name}")
        for name, (_, parts) in by_name.items():
            for length in range(1, len(parts)):
                if "/".join(parts[:length]) in symlinks:
                    fail(f"archive path descends through a symlink: {name}")

        directories = []
        for member, parts in by_name.values():
            target = os.path.join(root, *parts)
            if member.isdir():
                ensure_directory(root, parts)
                directories.append((target, member.mode & 0o777))

        for member, parts in by_name.values():
            if member.isdir():
                continue
            parent = ensure_directory(root, parts[:-1])
            target = os.path.join(parent, parts[-1])
            if member.issym():
                os.symlink(member.linkname, target)
                continue
            source = archive.extractfile(member)
            if source is None:
                fail(f"archive file has no payload: {member.name}")
            flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
            if hasattr(os, "O_NOFOLLOW"):
                flags |= os.O_NOFOLLOW
            fd = os.open(target, flags, member.mode & 0o777)
            try:
                with source, os.fdopen(fd, "wb", closefd=False) as output:
                    while True:
                        chunk = source.read(1024 * 1024)
                        if not chunk:
                            break
                        output.write(chunk)
                os.fchmod(fd, member.mode & 0o777)
            finally:
                os.close(fd)

        for directory, mode in sorted(directories, key=lambda item: item[0].count(os.sep), reverse=True):
            os.chmod(directory, mode)

    rootfs_path = os.path.join(root, "rootfs")
    if not stat.S_ISDIR(os.lstat(rootfs_path).st_mode):
        fail("archive does not contain a rootfs directory")
    for required in ("arch", "base-id"):
        path = os.path.join(root, required)
        if not os.path.isfile(path) or os.path.islink(path):
            fail(f"archive does not contain a regular {required} file")


def main():
    if len(sys.argv) != 3:
        print("usage: import_env_archive.py ARCHIVE EMPTY_DESTINATION", file=sys.stderr)
        return 2
    try:
        if os.listdir(sys.argv[2]):
            fail("destination must be an empty directory")
        extract(sys.argv[1], sys.argv[2])
    except (OSError, EOFError, KeyError, tarfile.TarError, ValueError) as error:
        print(f"environment import rejected: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
