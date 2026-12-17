# Termux runtime compatibility matrix

This matrix describes behavior implemented by the Linux runtime. It is scoped
to Termux command-line binaries and selected Android-facing conventions. It
does not claim to reproduce Android's application framework or device UI.

| Area | Implemented behavior | Backend / scope | Limits |
|---|---|---|---|
| Termux app identity | PRoot reports app UID/GID `10001` and maps selected ownership and permission checks to that identity. | `--profile android`, PRoot | This is PRoot identity translation; the host process does not become an Android app process. The `ns` backend does not apply the same mapping. |
| Private Termux files | Rootfs mode exposes the selected Termux rootfs and can hide the host workspace with `--isolated=fs`. | PRoot | PRoot filesystem isolation is a visibility policy, not a complete security boundary. |
| Shared storage | An explicitly selected host directory is visible at `/storage/emulated/0`, `/storage/self/primary`, and `/sdcard`. It can also be bound read-only. | `termux run --storage-dir DIR`; `termux-isolated --storage-dir DIR` | This is a directory bind, not Android's FUSE/emulated-storage stack. Host ownership and mode bits remain real; the runtime never chmods or chowns the selected host tree. No shared directory is exposed by default. |
| Termux storage setup alias | When the guest already has the usual `~/storage/shared` link, it resolves through the `/storage/emulated/0` view. | Rootfs guest with Termux's storage symlink | The runtime does not run Android's `termux-setup-storage` service or create Android permission grants. |
| Process visibility | PRoot can filter the process view. On ARMv7/i686 QEMU the filter remains disabled so QEMU can inspect `/proc/self/maps`. A PID namespace can isolate that view when host policy permits it. | `--isolated=proc`, `--isolated=namespaces`, or Android profile | Namespace success depends on the host/container. The current hosted CI runners denied the required unprivileged namespaces. |
| Devices and kernel interfaces | The profile exposes a small device set, hides host `/sys`, isolates SysV IPC, and applies selected PRoot syscall policies for swap, BPF, perf, and handle operations. | Android profile, PRoot | It models selected Linux kernel behavior; it does not reproduce an Android kernel build or SELinux policy. |
| Read-only Android properties | `getprop` reports `ro.build.version.sdk`, its mapped release string, and the selected ABI (`ro.product.cpu.abi`/`abilist`). The API level is configurable from 24 through 37; default is 35. Unknown keys are empty and writes fail. | `--profile android [--android-api-level N]`, PRoot | A static shell adapter only. There is no property service, Binder transport, `Build.VERSION` class, device identity, security patch level, or writable property store. |
| System library version | The OCI rootfs ships Android 9 Bionic. A preloaded `libbionic-compat.so` provides the `LIBC_R` symbols that current Termux packages reference (the `_Unwind_*` unwinder entry points, `__register_frame`, `__deregister_frame`, and `memfd_create`) and the runtime links Julia's expected `libm.so` next to its libraries. | All backends; shim installed by `termux setup` | This covers the LIBC_R symbols observed in installed packages, not the whole Android 11+ libc. It does not upgrade the rootfs Bionic, add Android 10/11 APIs outside that set, or reproduce a full newer Android system image. |
| Host write confinement | Optional Landlock rules restrict filesystem writes to the rootfs and other explicit writable paths. | `--isolated=landlock`; PRoot external wrapper and ns launcher (`termux-exec-ns`) on Linux kernels with Landlock | This limits writes only. It does not hide readable host files, isolate networking, constrain signals or all device operations, or replace a security sandbox. |
| Diagnostics | `termux doctor --json` reports seccomp filter, SELinux evaluator, context resolver, TRCX/TRDC tables, microVM image, KVM and BPF LSM hints; `termux compatibility report` prints the honest coverage summary. | CLI | Availability/configuration probe only; never claims enforcement from a missing or unpermitted backend. |
| Android seccomp app profile | Precompiled versioned BPF packs derived from pinned AOSP Bionic android13-release allow/block lists plus physical reference-device seccomp deltas; lethal syscalls SIGSYS, graceful syscalls ENOSYS (errno exact only for close_range). App uid 10001, minimal devices, no host `/sys`, filesystem isolation, read-only getprop. | `--profile android --fidelity fast` (ns backend, x86_64/aarch64 native only) | Not a full vendor seccomp policy; secondary 32-bit ABI not device-measured; host `/proc` view remains visible; no Binder/framework/FUSE; never applies a foreign-arch filter under QEMU. |
| SELinux policy evaluation (simulated) | `termux-selinux` evaluates compiled binary policies with libsepol (AV/MLS/contexts/transition/batch/class-perms) in userspace; output is explicitly `classification:"simulated"`. Authentic AOSP Android 13/14 packs (`platform+generic vendor`, version 30) ship `backend-plan.env/.json`, TRCX/1 `contexts.bin` and TRDC/1 `decisions.bin`; `termux-selinux batch` precomputes masks for the supported app domains. | `termux policy eval/info/validate/plan/resolve/decide`, fast backend `--selinux simulated` | Userspace simulation, not kernel SELinux enforcement. Only listed domains/types/classes are covered by TRDC; unlisted queries report `EOPNOTSUPP`. OEM policies and Binder/framework checks are out of scope. |
| Simulated libselinux interfaces (fast profile) | Opt-in `--selinux simulated` preloads a Bionic shim over `contexts.bin`/`decisions.bin`: context/file label queries from AOSP `file_contexts`/`seapp_contexts` (including app-data override and MCS levels), `selabel_*`, `matchpathcon`, `security_check_context`, `selinux_check_access` via TRDC (EACCES deny / EOPNOTSUPP unsupported), simulated `setfilecon`/`restorecon` in a per-run private overlay, `getcon`/`is_selinux_enabled`/`is_selinux_mls_enabled`/`security_getenforce` (device-compatible defaults: enabled=1, mls=0, enforce=-1; `TERMUX_SELINUX_ENFORCE=1` overrides). | `--profile android --fidelity fast --selinux simulated`; `termux policy resolve`; `tests/test_selinux_context.sh` | Simulated userspace state only; never touches host/guest `security.selinux` xattrs or selinuxfs. Not a kernel security boundary; POSIX ERE (not PCRE2); AOSP generic vendor rules; uid 10001/example MCS; kernel policy loading/AVC/booleans not overridden. |
| Contextual label resolution and restorecon simulation | `termux-context` resolves file_contexts/seapp contexts from compact TRCX/1 (978 file rules + 36 seapp rules AOSP 13), with exact-over-regex priority, mode filters, stem prefilter, MCS levelFrom, `/data/data`/`/data/user` app-data override; `restorecon` writes only to a private state TSV and is idempotent. | `termux policy resolve ...`, fast backend shim, `tests/test_selinux_context.sh`, unit tests | Simulation of libselinux label semantics; app-data labels use simulated app uid; `security_check_context` checks syntax/type membership, not full constraints; no real xattr writes. |
| MicroVM (real SELinux enforcing, Termux Bionic commands) | QEMU x86_64/aarch64 image with pinned Linux 6.6 kernel, AOSP 13 policy loaded into selinuxfs, **booted with `selinux=1 enforcing=1` and no permissive window after policy load** (only pre-policy mounts/load; kernel→init transition relabels `/init` to `init_exec`), transitions kernel→init→zygote→`untrusted_app_27`, uid 10001 without a user namespace. Exec mode uses a labeled **ext4 rootfs with per-inode `security.selinux` xattrs** (labels resolved from AOSP TRCX, owned 10001) behind a writable qcow2 overlay (ephemeral default, optional `--persistent-overlay FILE`), an ephemeral ext4 control image (`shell_data_file` pre-created files) and an ephemeral ext4 data image (`home`/`tmp`/`usr_tmp` as `app_data_file` MCS, UI mode 1777). Runs arbitrary argv/env/cwd, binary-safe file stdio for non-TTY callers, or a real interactive guest PTY over the serial relay when stdin/stdout are TTYs (`--pty` forced; raw input, Ctrl+C/SIGINT, `SIGWINCH` resize); optional `--network` QEMU user networking; exit/signal propagation, timeout kill/cleanup; installs the selected TRBP seccomp profile in the app child immediately before `execve`; verifies context/enforce at boot (`enforce_boot=1`, `enforce=1`). `--fidelity microvm` dispatches directly; Nix M13 lifecycle is validated inside the microVM backend. | `termux microvm test|run`, `termux run --profile android --fidelity microvm -- CMD`, `tests/test_microvm_exec.sh`, `tests/microvm_pty_test.py`, CI `termux-runtime-microvm.yml` (x86_64 + aarch64 jobs + Nix microVM job), `build-rootfs-image.py` | No RAM snapshot/resident session; persistent rootfs state is an opt-in qcow2 overlay file (never required); file-based stdio (non-TTY) delivers after completion while TTY callers stream over the PTY relay; aarch64 is CI-built/TCG-functional; TCG functional only (no performance claim); labels of files created at runtime come from ext4 transitions in the rootfs overlay/data image, not dynamic restorecon. |
| Hybrid PRoot seccomp fast path | When the host has no active seccomp filter (`Seccomp: 0`), the Android PRoot profile keeps PRoot's seccomp fast path while extensions still emulate swap/bpf/perf/handle/sysvipc; with a host seccomp filter it keeps the full ptrace path. | `--profile android` (PRoot) on Linux hosts | Does not enforce the seccomp policy packs or simulated SELinux on PRoot; differential suite reports those cases UNSUPPORTED. |
| Kernel acceleration (BPF LSM) | Controlled non-destructive probe `tests/test_kernel_accel_probe.sh`; `doctor --json` reports `kvm`/`bpf_lsm`. | Investigation/probe only | BPF LSM is listed but requires `CAP_BPF`/`CAP_SYS_ADMIN`; `BPF_PROG_LOAD` returns EPERM even in a user namespace (`HOST_LIMITATION`). `--fidelity kernel` fails closed. |
| Android framework APIs | Not implemented beyond the read-only `getprop` command adapter above. | None | There is no Binder/property service, `Build.VERSION` API, permission controller, APK lifecycle, or Java framework. The compatibility profile reports its limited scope when started. |
| APK installation and rendering | Not implemented. | None | The runtime handles Termux packages and CLI processes, not APKs, activities, windows, or graphics. |

## Verification status

Physical-device validation (2026-12-17) ran through the TX bridge inside the
real Termux app process on an authorized Android 13/API 33 aarch64 targetSdk
28 device: raw-syscall probe **24/24 VERIFIED_DEVICE**, TRCX context/label
comparison **3/3 VERIFIED_DEVICE**, consumer corpus 12 PASS / 1 VERIFIED_DEVICE
(SELinux hardlink EACCES) / 3 NOT_APPLICABLE (APT absent in a termux-nix
prefix) / 1 NOT_TESTED (raw seccomp covered by probe), failed=false. The
device-visible libselinux status (`enabled=1`, `mls=0`, `enforce=-1`) now
matches the fast shim defaults; microVM (Linux 6.6) matches every probe case
except kernel-feature-dependent values (`close_range` ok vs device ENOSYS,
`membarrier` mask) and the `-kernel419` profile matches the device
`close_range`/generic-4.19 gaps. See `DIFFERENTIAL_TESTS.md` and
`NIX_ENVIRONMENT.md`.

The Android compatibility engine additions are documented in
[`ANDROID_COMPAT_ENGINE.md`](ANDROID_COMPAT_ENGINE.md),
[`POLICY_PACKS.md`](POLICY_PACKS.md), [`SELINUX_CONTEXT_RESOLUTION.md`](SELINUX_CONTEXT_RESOLUTION.md),
[`DIFFERENTIAL_TESTS.md`](DIFFERENTIAL_TESTS.md) and
[`KERNEL_ACCELERATION.md`](KERNEL_ACCELERATION.md). Local verification on
2026-12-16/17 passed 39/39 compatibility checks, 48/48 SELinux context checks
(TRCX/1, TRDC/1, selabel text semantics, restorecon simulation, 155 TRDC/libsepol cross-checks), 14/14 SELinux
evaluator checks, the Termux/Nix consumer corpus, TX physical-device probe
(24/24 `VERIFIED_DEVICE`, TRCX 3/3 exact) and microVM exec suite (20/20,
including PTY, overlay persistence and seccomp; Nix M13 inside microVM in CI).
CI workflows `.github/workflows/termux-runtime-compat.yml` and
`.github/workflows/termux-runtime-microvm.yml` pass all jobs on x86_64 and
aarch64; the architecture matrix passes all four QEMU targets. See
[`PROGRESS.md`](PROGRESS.md) for the latest verified RUN_IDs.

The architecture and package lifecycle matrix is recorded in
[`EXPERIMENTS.md`](EXPERIMENTS.md). The current code adds executable checks
for shared storage and property values to every architecture job, plus
environment-transfer, snapshot-retention, and cache-pruning checks on x86_64.
CI run `47624515013` passed all four architectures. It checked the storage and
property behavior across the matrix, environment transfer/retention/cache
pruning on x86_64, and successful Landlock confinement with writable and
read-only storage. All four hosted runners denied user/mount/PID/network
namespaces, so the matrix verified fail-closed behavior; successful namespace
creation still requires a host that permits those namespaces. This Cloud host
also passed the x86_64 matrix and store tests, but does not expose Landlock.
