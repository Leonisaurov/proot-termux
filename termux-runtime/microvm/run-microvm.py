#!/usr/bin/env python3
"""Boot the minimal Termux Runtime microVM image with QEMU.

Two modes:
  * smoke (default): verify real SELinux enforcing in untrusted_app_27 using a
    tiny writable ext4 rootfs fixture (no permissive window: the kernel boots
    with enforcing=1 and the AOSP policy is enforced as soon as it loads).
  * exec (--rootfs-image FILE -- command args...): run an arbitrary command
    inside the labeled read-only ext4 Termux rootfs (per-inode SELinux xattrs,
    rootfs owned by uid 10001) under real SELinux enforcing and the selected
    TRBP seccomp profile. Control files are exchanged through a tiny ephemeral
    ext4 image; writable home/tmp/usr-tmp live on an ephemeral ext4 data image.

Uses KVM when available; if only TCG is available, reports that explicitly as
a HOST_LIMITATION (functional smoke/exec, not a performance result)."""
import argparse
import gzip
import json
import os
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
RUNTIME_DIR = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import imageutil  # noqa: E402

PREFIX = "/data/data/com.termux/files/usr"
HOME = "/data/data/com.termux/files/home"
REQ_MAGIC = b"TRREQ1\0\0"

APP_DATA = "u:object_r:app_data_file:s0:c1,c256,c512,c768"
SHELL_DATA = "u:object_r:shell_data_file:s0"
ROOTFS = "u:object_r:rootfs:s0"
SYSTEM_FILE = "u:object_r:system_file:s0"
DEVICE_DIR = "u:object_r:device:s0"
ZYGOTE_EXEC = "u:object_r:zygote_exec:s0"
CTL_FILES = ("trvm-request", "trvm-stdin", "trvm-stdout", "trvm-stderr", "trvm-result")
CTL_FILE_LABELS = list(CTL_FILES)


def kvm_available():
    return os.access("/dev/kvm", os.R_OK | os.W_OK)


def detect_arch(image, cli_arch="auto"):
    if cli_arch and cli_arch != "auto":
        return cli_arch
    manifest = os.path.join(image, "manifest.json")
    try:
        with open(manifest) as fh:
            arch = json.load(fh).get("arch")
        if arch in ("x86_64", "aarch64"):
            return arch
    except (OSError, ValueError):
        pass
    if os.path.isfile(os.path.join(image, "Image")):
        return "aarch64"
    return "x86_64"


def kernel_image_path(image, arch):
    name = "Image" if arch == "aarch64" else "bzImage"
    cand = os.path.join(image, name)
    if os.path.isfile(cand):
        return cand
    alt = os.path.join(image, "bzImage" if name == "Image" else "Image")
    return alt if os.path.isfile(alt) else cand


def qemu_base(image, mode, arch="x86_64"):
    kernel = kernel_image_path(image, arch)
    initrd = os.path.join(image, "initrd.gz")
    if not (os.path.isfile(kernel) and os.path.isfile(initrd)):
        return None, None, f"missing kernel image ({os.path.basename(kernel)}) or initrd.gz"
    qemu_name = "qemu-system-aarch64" if arch == "aarch64" else "qemu-system-x86_64"
    qemu = shutil.which(qemu_name)
    if not qemu:
        return None, None, f"{qemu_name} not found"
    accel = ("kvm" if kvm_available() else "tcg") if mode == "auto" else mode
    if accel == "kvm" and not kvm_available():
        return None, None, "KVM requested but /dev/kvm is unavailable"
    cmd = [qemu, "-nodefaults", "-no-reboot", "-no-user-config", "-display", "none",
           "-monitor", "none", "-serial", "stdio", "-m", "256M", "-smp", "1"]
    if arch == "aarch64":
        cmd += ["-M", "virt"]
    if accel == "kvm":
        cmd += ["-enable-kvm", "-cpu", "host"]
    else:
        cmd += ["-accel", "tcg,thread=single", "-cpu", "max"]
    cmd += ["-kernel", kernel, "-initrd", initrd]
    return cmd, accel, None


def drive_args(path, readonly=False, idx=0, arch="x86_64"):
    ro = ",readonly=on" if readonly else ""
    if arch == "aarch64":
        return ["-drive", f"file={path},if=none,id=hd{idx},format=raw{ro}",
                "-device", f"virtio-blk-device,drive=hd{idx}"]
    return ["-drive", f"file={path},if=virtio,format=raw{ro}"]


def base_tmp():
    t = os.environ.get("TMPDIR") or ""
    if not t or not os.path.isdir(t):
        t = "/tmp/opencode" if os.path.isdir("/tmp/opencode") else tempfile.gettempdir()
    return t


def kernel_cmdline(extra, arch="x86_64", enforcing=True, quiet=True):
    parts = ["console=ttyAMA0" if arch == "aarch64" else "console=ttyS0",
             "rdinit=/init", "panic=-1"]
    if quiet and not os.environ.get("TRVM_NO_QUIET"):
        parts.append("quiet")
    parts.append("selinux=1")
    parts.append("enforcing=1" if enforcing else "enforcing=0")
    parts.extend(extra)
    return " ".join(parts)


def extract_init_from_initrd(initrd_path):
    """Extract /init bytes from the deterministic gzip newc initramfs."""
    with gzip.open(initrd_path, "rb") as fh:
        blob = fh.read()
    off = 0
    while off + 110 <= len(blob):
        if blob[off:off + 6] != b"070701":
            break
        fields = [int(blob[off + 6 + i * 8: off + 6 + (i + 1) * 8], 16) for i in range(13)]
        filesize = fields[6]
        namesize = fields[11]
        name_start = off + 110
        name = blob[name_start:name_start + namesize].split(b"\0", 1)[0].decode("utf-8", "replace")
        data_start = (name_start + namesize + 3) & ~3
        data_end = data_start + filesize
        if name.lstrip("./") == "init":
            return blob[data_start:data_end]
        off = (data_end + 3) & ~3
    raise RuntimeError("initrd.gz does not contain /init")


def find_init_binary(image, tmpdir):
    cand = os.path.join(image, "microvm-init")
    if os.path.isfile(cand) and os.access(cand, os.X_OK):
        return cand
    data = extract_init_from_initrd(os.path.join(image, "initrd.gz"))
    dest = os.path.join(tmpdir, "microvm-init")
    with open(dest, "wb") as fh:
        fh.write(data)
    os.chmod(dest, 0o755)
    return dest


def ensure_rootfs_image(args, image, init_bin, tmpdir, arch="x86_64"):
    if args.rootfs_image:
        p = os.path.abspath(args.rootfs_image)
        if not os.path.isfile(p):
            print(f"microVM rootfs image missing: {p}", file=sys.stderr)
            return None
        return p
    env_img = os.environ.get("TERMUX_MICROVM_ROOTFS_IMAGE")
    if env_img:
        p = os.path.abspath(env_img)
        if not os.path.isfile(p):
            print(f"microVM rootfs image missing (TERMUX_MICROVM_ROOTFS_IMAGE): {p}", file=sys.stderr)
            return None
        return p
    if not args.rootfs:
        print("microVM exec mode requires --rootfs-image FILE (or --rootfs DIR legacy)", file=sys.stderr)
        return None
    rootfs = os.path.abspath(args.rootfs)
    if not os.path.isfile(os.path.join(rootfs, "system", "bin", "linker64")) and \
       not os.path.islink(os.path.join(rootfs, "system", "bin", "linker64")):
        print(f"microVM rootfs missing /system/bin/linker64: {rootfs}", file=sys.stderr)
        return None
    cached = os.path.join(os.path.dirname(rootfs), f"microvm-rootfs-{arch}.img")
    if os.path.isfile(cached) and os.path.getsize(cached) > 0:
        return cached
    # Legacy convenience: build the labeled ext4 rootfs image once and cache it.
    builder = os.path.join(HERE, "build-rootfs-image.py")
    resolver = os.path.join(RUNTIME_DIR, "src", "termux-context")
    contexts = os.path.join(RUNTIME_DIR, "policies", "selinux",
                            "aosp-android13-plat-vendor-ts28", "contexts.bin")
    seccomp_dir = os.path.join(RUNTIME_DIR, "policies", "seccomp")
    print(f"microVM: building labeled rootfs image (one-time): {cached}", file=sys.stderr)
    cmd = [sys.executable, builder, "--rootfs", rootfs, "--out", cached,
           "--init", init_bin, "--contexts", contexts, "--resolver", resolver,
           "--seccomp-dir", seccomp_dir]
    r = subprocess.run(cmd)
    if r.returncode != 0 or not os.path.isfile(cached):
        print("microVM: rootfs image build failed", file=sys.stderr)
        return None
    return cached


def _build_smoke_rootfs(init_bin, out_img, workdir, tmp_base):
    stage = os.path.join(workdir, "smoke-rootfs")
    os.makedirs(stage)
    for rel in ("dev", "proc", "sys", "run", "tmp/app", "home"):
        os.makedirs(os.path.join(stage, rel))
    with open(os.path.join(stage, "tmp/app/file"), "w") as fh:
        fh.write("X")
    os.chmod(os.path.join(stage, "tmp/app/file"), 0o666)
    os.chmod(os.path.join(stage, "tmp/app"), 0o755)
    os.chmod(os.path.join(stage, "tmp"), 0o1777)
    shutil.copy2(init_bin, os.path.join(stage, "run/trvm-zygote-exec"))
    os.chmod(os.path.join(stage, "run/trvm-zygote-exec"), 0o755)
    q = shlex.quote
    mke = imageutil.mke2fs_bin()
    dev = os.path.join(stage, "dev")
    fr = [f"chown -R 10001:10001 {q(stage)}"]
    for name, major, minor, mode in [
        ("console", 5, 1, 0o600), ("null", 1, 3, 0o666), ("zero", 1, 5, 0o666),
        ("random", 1, 8, 0o666), ("urandom", 1, 9, 0o666), ("tty", 5, 0, 0o666),
        ("full", 1, 7, 0o666), ("ptmx", 5, 2, 0o666),
    ]:
        fr.append(f"mknod -m {mode:o} {q(os.path.join(dev, name))} c {major} {minor}")
    fr.append(f"{q(mke)} -q -F -t ext4 -b 4096 -I 256 -O ^has_journal "
              f"-L trvm-rootfs -d {q(stage)} {q(out_img)}")
    imageutil.make_ext4(out_img, 32 * 1024 * 1024, fakeroot_script="\n".join(fr))
    labels = [
        ("/", ROOTFS), ("/dev", DEVICE_DIR),
        ("/dev/console", "u:object_r:console_device:s0"),
        ("/dev/null", "u:object_r:null_device:s0"),
        ("/dev/zero", "u:object_r:zero_device:s0"),
        ("/dev/random", "u:object_r:random_device:s0"),
        ("/dev/urandom", "u:object_r:random_device:s0"),
        ("/dev/tty", "u:object_r:owntty_device:s0"),
        ("/dev/full", "u:object_r:null_device:s0"),
        ("/dev/ptmx", "u:object_r:ptmx_device:s0"),
        ("/proc", ROOTFS), ("/sys", ROOTFS), ("/run", ROOTFS), ("/home", ROOTFS),
        ("/tmp", APP_DATA), ("/tmp/app", APP_DATA), ("/tmp/app/file", APP_DATA),
        ("/run/trvm-zygote-exec", ZYGOTE_EXEC),
    ]
    imageutil.apply_xattrs(out_img, labels, tmp_base=tmp_base)


def _terminate(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2)


def run_smoke(args):
    prep_t0 = time.monotonic()
    arch = detect_arch(args.image, args.arch)
    cmd, accel, error = qemu_base(args.image, args.mode, arch)
    if error:
        print(json.dumps({"ok": False, "error": error}))
        return 2
    work = tempfile.mkdtemp(prefix="trvm-smoke-", dir=base_tmp())
    img = os.path.join(work, "smoke.img")
    try:
        init_bin = find_init_binary(args.image, work)
        _build_smoke_rootfs(init_bin, img, work, base_tmp())
        cmd += drive_args(img, readonly=False, idx=0, arch=arch)
        cmd += ["-append", kernel_cmdline(["termux.mode=smoke"], arch=arch)]
        prep_ms = round((time.monotonic() - prep_t0) * 1000, 1)
        t0 = time.monotonic()
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                stdin=subprocess.DEVNULL)
        buf = b""
        marker_seen = False
        timed_out = False
        try:
            while True:
                if time.monotonic() - t0 > args.timeout:
                    timed_out = True
                    break
                rlist = [proc.stdout]
                import select
                r, _, _ = select.select(rlist, [], [], 0.2)
                if r:
                    chunk = os.read(proc.stdout.fileno(), 4096)
                    if not chunk:
                        break
                    buf += chunk
                    text_so_far = buf.decode("utf-8", errors="replace")
                    markers = [m for m in (args.marker, "MICROVM_ERROR ", "MICROVM_CHAIN_BAD ")
                               if m in text_so_far]
                    if markers:
                        m = markers[0]
                        after = text_so_far.split(m, 1)[1]
                        if "\n" in after:
                            marker_seen = args.marker in text_so_far
                            break
                if proc.poll() is not None:
                    try:
                        buf += os.read(proc.stdout.fileno(), 65536)
                    except OSError:
                        pass
                    break
        finally:
            _terminate(proc)
        boot_ms = round((time.monotonic() - t0) * 1000, 1)
        text = buf.decode("utf-8", errors="replace")
        lines = text.splitlines()
        result_line = next((l for l in lines if args.marker in l), None)
        ctx_line = next((l for l in lines if "MICROVM_APP_CONTEXT" in l), None)
        init_line = next((l for l in lines if "MICROVM_STAGE2" in l), None)
        boot_line = next((l for l in lines if "MICROVM_ENFORCE_BOOT value=" in l), None)
        enforce_boot = None
        if boot_line and "value=" in boot_line:
            enforce_boot = boot_line.split("value=", 1)[1].split()[0]
        ok = (marker_seen and result_line is not None and "ok=1" in result_line
              and ctx_line is not None
              and "u:r:untrusted_app_27:s0:c1,c256,c512,c768" in ctx_line
              and init_line is not None and "u:r:init:s0" in init_line
              and enforce_boot == "1")
        out = {
            "ok": ok,
            "arch": arch,
            "accel": accel,
            "prep_ms": prep_ms,
            "boot_ms": boot_ms,
            "timed_out": timed_out,
            "kvm_available": kvm_available(),
            "host_limitation": None if accel == "kvm" else "KVM unavailable: TCG functional smoke only (no performance claim)",
            "result_line": result_line,
            "context_line": ctx_line,
            "init_line": init_line,
            "enforce_boot": enforce_boot,
            "serial_tail": lines[-25:],
        }
        if args.json_out:
            with open(args.json_out, "w") as fh:
                json.dump(out, fh, indent=2, sort_keys=True)
                fh.write("\n")
        serial_path = os.path.join(args.image, "serial.log")
        try:
            with open(serial_path, "w") as fh:
                fh.write(text)
        except OSError:
            pass
        out["serial_log"] = serial_path
        print(json.dumps(out, indent=2, sort_keys=True))
        return 0 if ok else 1
    finally:
        shutil.rmtree(work, ignore_errors=True)


def write_file_mode(path, data, mode=0o666):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, mode)
    try:
        os.write(fd, data)
    finally:
        os.close(fd)
    os.chmod(path, mode)


def build_request(argv, envp, cwd):
    def u32(n):
        return struct.pack("<I", n)
    out = bytearray(REQ_MAGIC)
    out += u32(len(argv)) + u32(len(envp))
    for item in argv:
        b = os.fsencode(item)
        out += u32(len(b)) + b
    for item in envp:
        b = item.encode("utf-8", "surrogateescape")
        out += u32(len(b)) + b
    b = os.fsencode(cwd)
    out += u32(len(b)) + b
    return bytes(out)


def parse_kv_lines(text):
    out = {}
    for line in text.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def _build_ctl_image(out_img, workdir, files, tmp_base):
    stage = os.path.join(workdir, "ctl-src")
    os.makedirs(stage)
    os.chmod(stage, 0o777)
    for name, data in files.items():
        write_file_mode(os.path.join(stage, name), data, 0o666)
    size = max(64 * 1024 * 1024, (sum(len(v) for v in files.values()) * 2 + 32 * 1024 * 1024))
    size = (size // 4096) * 4096
    imageutil.make_ext4(out_img, size, source_dir=stage, label="trvm-ctl")
    labels = [("/", SHELL_DATA)] + [("/" + name, SHELL_DATA) for name in files]
    imageutil.apply_xattrs(out_img, labels, tmp_base=tmp_base)


def _build_data_image(out_img, workdir, tmp_base):
    stage = os.path.join(workdir, "data-src")
    for name in ("home", "tmp", "usr_tmp"):
        p = os.path.join(stage, name)
        os.makedirs(p)
        os.chmod(p, 0o1777)
    q = shlex.quote
    mke = imageutil.mke2fs_bin()
    fr = [f"chown -R 10001:10001 {q(stage)}",
          f"{q(mke)} -q -F -t ext4 -b 4096 -I 256 -O ^has_journal "
          f"-L trvm-data -d {q(stage)} {q(out_img)}"]
    imageutil.make_ext4(out_img, 256 * 1024 * 1024, fakeroot_script="\n".join(fr))
    labels = [("/", ROOTFS), ("/home", APP_DATA), ("/tmp", APP_DATA), ("/usr_tmp", APP_DATA)]
    imageutil.apply_xattrs(out_img, labels, tmp_base=tmp_base)


def run_exec(args):
    prep_t0 = time.monotonic()
    arch = detect_arch(args.image, args.arch)
    cmd, accel, error = qemu_base(args.image, args.mode, arch)
    if error:
        print(json.dumps({"ok": False, "error": error}), file=sys.stderr)
        return 2
    command = list(args.command)
    if command and command[0] == "--":
        command = command[1:]
    if not command:
        print("microVM exec mode requires a command", file=sys.stderr)
        return 2

    tmp_base = base_tmp()
    work = tempfile.mkdtemp(prefix="trvm-ctl-", dir=tmp_base)
    try:
        init_bin = find_init_binary(args.image, work)
        rootfs_img = ensure_rootfs_image(args, args.image, init_bin, work, arch=arch)
        if not rootfs_img:
            return 2

        env = {
            "PATH": PREFIX + "/bin",
            "HOME": HOME,
            "TMPDIR": PREFIX + "/tmp",
            "PREFIX": PREFIX,
            "SHELL": PREFIX + "/bin/bash",
            "TERM": os.environ.get("TERM", "xterm-256color"),
            "LANG": os.environ.get("LANG", "C.UTF-8"),
        }
        for item in args.env or []:
            if "=" not in item:
                print(f"--env expects KEY=VALUE: {item}", file=sys.stderr)
                return 2
            k, v = item.split("=", 1)
            env[k] = v
        envp = [f"{k}={v}" for k, v in env.items()]
        cwd = args.cwd or HOME

        if args.stdin_file:
            try:
                with open(args.stdin_file, "rb") as fh:
                    stdin_data = fh.read()
            except OSError as exc:
                print(f"cannot read --stdin-file: {exc}", file=sys.stderr)
                return 2
        elif not sys.stdin.isatty():
            stdin_data = sys.stdin.buffer.read()
        else:
            stdin_data = b""

        ctl_img = os.path.join(work, "ctl.img")
        data_img = os.path.join(work, "data.img")
        _build_ctl_image(ctl_img, work, {
            "trvm-request": build_request(command, envp, cwd),
            "trvm-stdin": stdin_data,
            "trvm-stdout": b"",
            "trvm-stderr": b"",
            "trvm-result": b"",
        }, tmp_base)
        _build_data_image(data_img, work, tmp_base)

        profile = args.seccomp_profile
        if not profile or profile == "auto":
            profile = f"android13-app-target28-{arch}"
        cmd += drive_args(rootfs_img, readonly=True, idx=0, arch=arch)
        cmd += drive_args(ctl_img, readonly=False, idx=1, arch=arch)
        cmd += drive_args(data_img, readonly=False, idx=2, arch=arch)
        cmd += [
            "-append", kernel_cmdline([
                "termux.mode=exec",
                f"termux.seccomp={profile}",
            ], arch=arch),
        ]
        prep_ms = round((time.monotonic() - prep_t0) * 1000, 1)
        t0 = time.monotonic()
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                stdin=subprocess.DEVNULL)
        chunks = []
        timed_out = False
        marker_seen = False
        import select
        eof = False
        deadline = t0 + args.timeout
        sel_reader = proc.stdout.fileno()
        while True:
            if time.monotonic() > deadline:
                timed_out = True
                break
            timeout = min(0.05, max(0.0, deadline - time.monotonic()))
            r, _, _ = select.select([sel_reader], [], [], timeout)
            if r:
                data = os.read(sel_reader, 4096)
                if not data:
                    eof = True
                else:
                    chunks.append(data)
                    text = b"".join(chunks).decode("utf-8", errors="replace")
                    if ("MICROVM_COMMAND_DONE" in text and "\n" in text.split("MICROVM_COMMAND_DONE", 1)[1]) or \
                       ("MICROVM_ERROR " in text and "\n" in text.split("MICROVM_ERROR ", 1)[1]) or \
                       ("MICROVM_CHAIN_BAD " in text and "\n" in text.split("MICROVM_CHAIN_BAD ", 1)[1]):
                        marker_seen = "MICROVM_COMMAND_DONE" in text
                        break
            if eof or proc.poll() is not None:
                # drain what is left
                try:
                    while True:
                        data = os.read(sel_reader, 65536)
                        if not data:
                            break
                        chunks.append(data)
                except OSError:
                    pass
                break
        boot_ms = round((time.monotonic() - t0) * 1000, 1)
        _terminate(proc)
        serial = b"".join(chunks).decode("utf-8", errors="replace")

        result_host = os.path.join(work, "result.out")
        out_host = os.path.join(work, "stdout.out")
        err_host = os.path.join(work, "stderr.out")
        have_result = imageutil.extract_file(ctl_img, "/trvm-result", result_host, tmp_base)
        if have_result:
            with open(result_host, "rb") as fh:
                result_raw = fh.read()
        else:
            result_raw = b""
        if imageutil.extract_file(ctl_img, "/trvm-stdout", out_host, tmp_base):
            with open(out_host, "rb") as fh:
                stdout_data = fh.read()
        else:
            stdout_data = b""
        if imageutil.extract_file(ctl_img, "/trvm-stderr", err_host, tmp_base):
            with open(err_host, "rb") as fh:
                stderr_data = fh.read()
        else:
            stderr_data = b""

        result = parse_kv_lines(result_raw.decode("utf-8", errors="replace"))
        done = bool(marker_seen and "done=1" in result_raw.decode("utf-8", errors="replace"))
        lines = serial.splitlines()
        enforce_line = next((l for l in lines if "MICROVM_ENFORCE " in l), None)
        boot_line = next((l for l in lines if "MICROVM_ENFORCE_BOOT value=" in l), None)
        enforce_boot = None
        if boot_line and "value=" in boot_line:
            enforce_boot = boot_line.split("value=", 1)[1].split()[0]
        context_line = next((l for l in lines if "MICROVM_APP_CONTEXT" in l), None)
        error_line = next((l for l in lines
                           if "MICROVM_ERROR" in l or "MICROVM_CHAIN_BAD" in l), None)
        enforce_val = result.get("enforce")
        if enforce_line and "value=" in enforce_line:
            enforce_val = enforce_line.split("value=", 1)[1].split()[0]
        result_context = result.get("context")
        context_ok = bool(result_context and result_context.startswith("u:r:untrusted_app_27:s0:"))
        enforce_ok = enforce_val == "1" and enforce_boot == "1"
        selinux_ok = context_ok and enforce_ok
        ok = done and not timed_out and selinux_ok
        try:
            exit_code = int(result.get("exit", "-1"))
        except ValueError:
            exit_code = -1
        try:
            sig = int(result.get("signal", "0"))
        except ValueError:
            sig = 0
        meta = {
            "ok": ok,
            "mode": "exec",
            "arch": arch,
            "accel": accel,
            "prep_ms": prep_ms,
            "boot_ms": boot_ms,
            "timed_out": timed_out,
            "done": done,
            "kvm_available": kvm_available(),
            "host_limitation": None if accel == "kvm" else "KVM unavailable: TCG functional execution only (no performance claim)",
            "context": result_context,
            "context_check_ok": context_ok,
            "enforce": enforce_val,
            "enforce_boot": enforce_boot,
            "enforce_check_ok": enforce_ok,
            "selinux_enforcing_verified": selinux_ok,
            "exit_code": exit_code,
            "signal": sig,
            "errno": result.get("errno"),
            "stdout_bytes": len(stdout_data),
            "stderr_bytes": len(stderr_data),
            "command": command,
            "cwd": cwd,
            "seccomp_profile": profile,
            "error_line": error_line,
            "context_line": context_line,
            "serial_tail": lines[-20:],
        }
        if args.json_out:
            with open(args.json_out, "w") as fh:
                json.dump(meta, fh, indent=2, sort_keys=True)
                fh.write("\n")
        if args.verbose:
            print(f"microvm-exec: ok={ok} accel={accel} boot_ms={boot_ms} "
                  f"context={result_context} enforce={enforce_val} "
                  f"exit={exit_code} signal={sig} profile={profile}", file=sys.stderr)
        sys.stdout.buffer.write(stdout_data)
        sys.stdout.buffer.flush()
        sys.stderr.buffer.write(stderr_data)
        sys.stderr.buffer.flush()
        if timed_out:
            return 124
        if not ok:
            if error_line:
                print(f"microvm-init: {error_line}", file=sys.stderr)
            return 125
        if sig:
            return 128 + sig
        return exit_code if exit_code >= 0 else 125
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description="Boot the Termux Runtime microVM image (smoke or exec)")
    ap.add_argument("--image", required=True, help="directory with bzImage/Image and initrd.gz")
    ap.add_argument("--mode", choices=["auto", "kvm", "tcg"], default="auto")
    ap.add_argument("--arch", choices=["auto", "x86_64", "aarch64"], default="auto")
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--json-out", default=None)
    ap.add_argument("--marker", default="MICROVM_RESULT")
    ap.add_argument("--rootfs", default=None,
                    help="host path to a provisioned Termux rootfs (legacy; builds cached image)")
    ap.add_argument("--rootfs-image", default=None,
                    help="labeled ext4 rootfs image built by build-rootfs-image.py")
    ap.add_argument("--seccomp-profile", default=None,
                    help="TRBP profile id under /seccomp (default per image arch, or 'off')")
    ap.add_argument("--cwd", default=None, help="guest working directory for exec mode")
    ap.add_argument("--env", action="append", default=[], metavar="KEY=VALUE",
                    help="override/add guest environment variable in exec mode")
    ap.add_argument("--stdin-file", default=None, help="file providing guest stdin in exec mode")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("command", nargs=argparse.REMAINDER,
                    help="-- cmd [args...] (exec mode; requires --rootfs-image/--rootfs)")
    args = ap.parse_args()
    cmd = list(args.command)
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]
    args.command = cmd
    if args.command or args.rootfs or args.rootfs_image:
        return run_exec(args)
    return run_smoke(args)


if __name__ == "__main__":
    sys.exit(main())
