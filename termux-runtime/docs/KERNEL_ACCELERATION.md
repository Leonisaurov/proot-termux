# Kernel acceleration and microVM — investigation record

Status: investigated; neither backend is enabled by default or claimed as
implemented. `--fidelity kernel` and `--fidelity microvm` currently fail
closed with a clear message (no silent fallback).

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

## MicroVM (maximum fidelity, optional)

Candidate engines evaluated from documentation and host availability:

| Engine | Pros | Cons / fit |
|---|---|---|
| QEMU/KVM (`qemu-system-x86_64` 11.1.4 present, `/dev/kvm` present) | broad device/kernel support, snapshot/migration, available locally and on GitHub runners with KVM | larger startup/complexity; CI KVM availability must be probed, not assumed |
| Firecracker | small, fast boot, snapshots | limited virtio devices, requires matching Linux kernel, not Android kernel out of the box, KVM required |
| crosvm | Rust virtio, snapshot support, Android-adjacent | heavier build/integration, also KVM-focused |

Why no microVM image is shipped yet:

- A faithful microVM needs an Android-compatible kernel with SELinux enabled,
  an AOSP/vendor policy compiled for that kernel, an enforcing init that
  transitions to the Termux app domain, Bionic `/system` + Termux rootfs, and
  a host-guest command channel. The development host kernel's active LSMs
  (`capability,landlock,lockdown,yama,bpf`) do not include SELinux, so it
  cannot serve as the guest kernel; building Android/Linux kernels and policy
  images belongs in CI, not on the laptop, and requires a versioned image
  pipeline that does not exist yet.
- Required image contract for a future backend:
  - `$STORE/microvm/<arch>/{kernel,initrd|rootfs,manifest.json}`;
  - manifest declares kernel version, Android release/API, target SDK,
    SELinux policy sha256, expected `getenforce`/context, and command channel;
  - backend probes `/dev/kvm`, refuses without KVM unless explicitly allowed
    to fall back (never silently), boots ephemeral or snapshot-restored guest,
    runs the command inside the Termux app domain, verifies
    `/proc/self/attr/current` is not privileged, and tears down.
- Current behavior: `termux run --profile android --fidelity microvm ...`
  exits with "not available ... no silent fallback"; `termux doctor --json`
  exposes `kvm` and `bpf_lsm` fields for future selection.
- Next steps: add an opt-in CI workflow that builds a pinned kernel + minimal
  SELinux policy + initramfs from pinned sources, verifies enforcing inside
  the guest, and publishes a versioned artifact consumed by this contract.
