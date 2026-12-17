# Kernel acceleration and microVM — investigation record

Status: BPF LSM remains investigated/unavailable unprivileged. The minimal
microVM image (`microvm/`, built in CI) verifies real SELinux enforcing in
the `untrusted_app_27` domain and now supports an exec mode that runs
arbitrary Termux Bionic commands, wired to `termux microvm run` and
`termux run --profile android --fidelity microvm`. `--fidelity kernel`
fails closed.

## BPF LSM / kernel-side policy

Measured on the development host (Linux 7.3.8 x86_64, unprivileged user):

```text
$ cat /sys/kernel/security/lsm
capability,landlock,lockdown,yama,bpf
$ cat /proc/sys/kernel/unprivileged_bpf_disabled
2
$ grep '^CapEff' /proc/self/status
CapEff:	0000000000000000
$ python3 - <<'PY'   # syscall(__NR_bpf=321, BPF_PROG_LOAD=5, attr, sizeof attr)
... -> bpf(BPF_PROG_LOAD) -> -1 errno=1 (Operation not permitted)
```

Conclusion:

- BPF LSM is compiled/listed by the kernel, and the host has a BPF LSM hook
  framework, but loading a BPF LSM program requires privileges
  (`CAP_BPF`/`CAP_SYS_ADMIN`) and unprivileged BPF is disabled
  (`unprivileged_bpf_disabled=2`). No privileged/admin changes are made by
  this project; the `doctor --json` field `bpf_lsm` reports only that the LSM
  is listed, not that enforcement is available.
- An optional privileged backend would need: isolated program load + attach
  to LSM hooks (e.g. file_link/file_open/inode_permission), a per-cgroup or
  per-pid map keyed to a Termux Runtime domain, no changes to host-wide
  policy, fail-closed cleanup on exit, and fallback to userspace/seccomp when
  privileges are absent. That maintenance cost is not justified while the
  unprivileged seccomp + Landlock path covers the verified requirements.
- Alternative without privileges: Landlock (write confinement, verified in
  `termux-exec-ns` and existing PRoot helper) and seccomp BPF (verified
  SIGSYS/ENOSYS/EACCES semantics). Neither can evaluate SELinux labels; the
  libsepol evaluator answers label questions in userspace for diagnostics and
  policy packs.

### Controlled probe (`tests/test_kernel_accel_probe.sh`)

The probe never loads a program: it reads `/sys/kernel/security/lsm`,
`unprivileged_bpf_disabled`, `CapEff`, and attempts a zeroed
`bpf(BPF_PROG_LOAD)` in a child (and inside an unprivileged user namespace).
Local result:

```json
{
  "arch": "x86_64",
  "lsm": "capability,landlock,lockdown,yama,bpf",
  "bpf_lsm_listed": true,
  "unprivileged_bpf_disabled": "2",
  "cap_eff": "0000000000000000",
  "has_cap_bpf": false,
  "has_cap_sys_admin": false,
  "bpf_prog_load_probe": "errno=1(Operation not permitted)",
  "userns_root_bpf_prog_load_probe": "errno=1(Operation not permitted)",
  "classification": "HOST_LIMITATION"
}
```

Entering a user namespace (even as namespace root) does not grant
init-namespace `CAP_BPF`; the privileged path is therefore not viable
without administrative changes (not authorized). Benefits vs the hybrid
backend cannot be measured without a runnable implementation; the probe
classifies the path as `HOST_LIMITATION` rather than claiming support.

## MicroVM (maximum fidelity, optional)

Candidate engines evaluated from documentation and host availability:

| Engine | Pros | Cons / fit |
|---|---|---|
| QEMU/KVM (`qemu-system-x86_64` 11.1.4 present, `/dev/kvm` present) | broad device/kernel support, snapshot/migration, available locally and on GitHub runners with KVM | larger startup/complexity; CI KVM availability must be probed, not assumed |
| Firecracker | small, fast boot, snapshots | limited virtio devices, requires matching Linux kernel, not Android kernel out of the box, KVM required |
| crosvm | Rust virtio, snapshot support, Android-adjacent | heavier build/integration, also KVM-focused |

### First minimal image (implemented in `microvm/`, built in CI)

`microvm/build-microvm.sh` builds a pinned independent Linux 6.6 kernel
(`x86_64_defconfig` plus SELinux/SELINUX_DEVELOP/TMPFS_XATTR/initramfs plus
built-in PCI/VIRTIO/VIRTIO_PCI, NET_9P, NET_9P_VIRTIO, 9P_FS,
BINFMT_SCRIPT, NAMESPACES/USER_NS/MULTIUSER; SHA-256 verified tarball), a static init (`microvm/init.c`),
and a deterministic cpio+gzip initramfs carrying the authentic
`aosp-android13-plat-vendor-ts28/plat_vendor_sepolicy.policy`. The image is
built by `.github/workflows/termux-runtime-microvm.yml` and uploaded as an
artifact (`bzImage`, `initrd.gz`, `microvm-init`, `manifest.json`).

Boot flow in the smoke image:

1. init starts in the kernel domain, loads the AOSP policy into selinuxfs,
   creates tmpfs files labeled `init_exec`, `zygote_exec`, and
   `app_data_file:s0:c512,c768` (permissive only during bootstrap setup).
2. exec of `init_exec` -> `u:r:init:s0`; init forks and execs `zygote_exec`
   -> `u:r:zygote:s0`; zygote writes `u:r:untrusted_app_27:s0:c512,c768` to
   `/proc/self/attr/current` (all transitions are allowed by the AOSP policy).
3. The child writes `1` to `/sys/fs/selinux/enforce` and runs tests under
   real kernel SELinux enforcing: read an `app_data_file` succeeds, create in
   the app data dir succeeds, `link()` fails with `EACCES`; the child encodes
   the result in its exit status and the parent in init domain prints
   `MICROVM_RESULT` to the console.

`microvm/run-microvm.py` boots it with QEMU (`-m 128M -smp 1`, no GUI) and
reports `accel=kvm` or `accel=tcg` with an explicit `HOST_LIMITATION` if KVM
is absent (TCG is a functional smoke only, never a performance claim).
`termux microvm test --image DIR` wraps the runner.

Measured verification:

- CI run `49951531145` PASS (runner without KVM, explicit TCG
  `HOST_LIMITATION`): `boot_ms=2168`, `MICROVM_ENFORCE value=1`,
  `MICROVM_RESULT child_exit=95 expected=95 enforce=1 ok=1`; context
  `u:r:untrusted_app_27:s0:c512,c768`; kernel cache saved by an explicit
  `actions/cache/save` step right after building (key
  `microvm-kernel-6.6-v2-…`).
- Same artifact locally with KVM: `boot_ms≈936 ms` (ephemeral boot to marker),
  QEMU max RSS ~127 MB, same enforcing result. Artifact: `bzImage` 10.4 MB,
  `initrd.gz` 510 KB, static init 799 KB, manifest with kernel/policy/init
  SHA-256 hashes.

### Exec mode (implemented)

Kernel cmdline `termux.mode=exec` switches the init to command execution:

- QEMU exports two 9p shares with `security_model=none` and host `access=any`:
  the provisioned Termux rootfs (read-only, SELinux
  `fscontext="u:object_r:rootfs:s0"` for the superblock and
  `context="u:object_r:app_data_file:s0:c1,c256,c512,c768"` for every inode)
  and a private control directory (`fscontext="u:object_r:rootfs:s0"`,
  `context="u:object_r:shell_data_file:s0"`). Quoting is required so the
  kernel SELinux mount-option parser keeps the MLS categories intact; the
  `fscontext` type is in `fs_type`, which allows Bionic's `fstatfs` on
  loaded libraries (`domain fs_type:filesystem getattr`). The runner
  idempotently creates missing empty mountpoints (`tmp`, `home`, `proc`,
  `dev`, `sys`, home and usr/tmp) in the host rootfs before boot; no user
  files are modified.
- Init mounts devtmpfs with real AOSP device labels (`null_device`,
  `zero_device`, `random_device`), tmpfs over `/tmp`, home and usr/tmp
  (`fscontext=tmpfs`, `context="u:object_r:app_data_file:s0:c1,c256,c512,c768"`,
  mode 1777, ephemeral writes), proc and the control share. The init-domain
  parent does not chroot; it keeps the `zygote_exec` file labeled in the
  initramfs. It forks and the zygote-domain child drops to the host QEMU
  uid/gid passed on the kernel cmdline, creates an unprivileged user namespace
  **before chroot** (`create_user_ns` rejects chrooted callers) mapping inside
  uid/gid **10001** to that host uid/gid, restores the dumpable flag (so proc
  inodes are owned by the mapped uid), chroots into the 9p rootfs, verifies it
  is in `u:r:zygote:s0`, dyntransitions to
  `u:r:untrusted_app_27:s0:c1,c256,c512,c768` and verifies the context. It
  signals the init-domain parent over a pipe and blocks in the go-pipe read;
  the parent waits until `/proc/<pid>/syscall` shows the child blocked in
  `read(fd 11)` (the pipe is `init`-labeled via `fs_use_task pipefs`, so that
  read's SELinux check must happen while the kernel is still permissive —
  enforcing it first would return `EACCES`), then switches the kernel to
  enforcing through an enforce fd/`/selinux/enforce` and writes the go byte
  before the command runs. Commands resolve `argv[0]` with the request's
  `PATH` through `execve` (glibc `execvpe` ignores a caller-supplied `envp`
  PATH).
- Control protocol uses pre-created regular files (the app domain may read/
  write existing `shell_data_file` files but cannot create entries):
  `trvm-request` (length-prefixed magic `TRREQ1`, argv/env/cwd),
  `trvm-stdin`, `trvm-stdout`, `trvm-stderr`, `trvm-result`
  (`exit=`, `signal=`, `errno=`, `context=`, `done=1`). The control directory
  is mode 0777 and files 0666 so guest uid 10001 can traverse/read/write the
  9p share while SELinux restricts the labels to `shell_data_file` (existing
  files only; the app domain cannot create names there). The host waits for
  `done=1`, reads serial `MICROVM_ENFORCE value=1`, verifies the context
  prefix, propagates stdout/stderr bytes and exit/signal status, and kills
  QEMU + removes the control directory on timeout/cleanup.
- Verified behavior: Bionic binary exec; argv/env/cwd; binary stdin/stdout/
  stderr; real kernel SELinux hardlink denial (`ln` fails, target absent);
  timeout returns 124 with no MICROVM_ERROR and clean QEMU termination;
  `termux run --profile android --fidelity microvm -- CMD` dispatches here
  and fails closed when image/rootfs are missing. The microVM workflow runs
  `tests/test_microvm_exec.sh` and the consumer corpus; TCG runs are labelled
  `HOST_LIMITATION`.

Still pending / explicit limits:

- x86_64 image/rootfs only; 9p rootfs uses one mount label
  (`app_data_file:s0`) instead of per-file AOSP labels; writable home/usr/tmp
  are ephemeral tmpfs; the uid-mapping requires rootfs files to be owned by
  the host QEMU user (normal provisioned rootfs, which is never chowned);
  guest processes run inside a user namespace (uid 10001 maps to host QEMU
  uid, so kernel-visible kuid is the host uid while the guest sees 10001);
- stdio/stdin is captured through files per command, not an interactive
  streaming channel;
- the Android seccomp BPF profile is not installed inside the microVM yet
  (real SELinux applies; corpus marks the seccomp case `NOT_TESTED` there);
- snapshot-restore (QEMU savevm/migration) and persistent sessions are not
  implemented;
- `termux doctor --json` reports `kvm`/`bpf_lsm`/`microvm_image` hints and
  SELinux context/decision table availability; KVM is used when available,
  TCG is functional only.
