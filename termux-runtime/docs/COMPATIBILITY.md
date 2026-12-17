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
| Android seccomp app profile | Precompiled versioned BPF packs derived from pinned AOSP Bionic android13-release allow/block lists plus SM-G781U device deltas; lethal syscalls SIGSYS, graceful syscalls ENOSYS (errno exact only for close_range). App uid 10001, minimal devices, no host `/sys`, filesystem isolation, read-only getprop. | `--profile android --fidelity fast` (ns backend, x86_64/aarch64 native only) | Not a full vendor seccomp policy; secondary 32-bit ABI not device-measured; host `/proc` view remains visible; no Binder/framework/FUSE; never applies a foreign-arch filter under QEMU. |
| SELinux policy evaluation (simulated) | `termux-selinux` evaluates compiled binary policies with libsepol (AV/MLS/contexts/transition) in userspace; output is explicitly `classification:"simulated"`. Authentic AOSP Android 13 (targetSdk 28/29/30/32) and Android 14 (28/29/30/32/34) packs (`platform+generic vendor`, version 30) ship with a `backend-plan.env` consumed by the fast backend for the AOSP-policy-derived hardlink `EACCES` approximation. | `termux policy eval`, `termux policy info/validate/plan`, fast backend `--selinux simulated` | Userspace simulation, not kernel SELinux enforcement. No runtime label computation/restorecon; hardlink enforcement is label-agnostic; only decisions in the pack plan are used by the fast backend. |
| MicroVM smoke image (real SELinux enforcing) | Minimal QEMU x86_64 image built in CI: independent Linux 6.6 kernel, AOSP 13 policy loaded into selinuxfs, transitions kernel→init→zygote→`untrusted_app_27`, enforcing=1; kernel allows app-data read/create and denies `link()` with EACCES. Verified in CI run `49951531145` (TCG HOST_LIMITATION) and locally with KVM (~936 ms boot, ~127 MB RSS). | `termux microvm test --image DIR`, CI workflow `termux-runtime-microvm.yml` | No arbitrary Termux Bionic command channel yet, no rootfs/9p transport, no snapshot or persistent mode; `--fidelity microvm` still fails closed. TCG smoke is labelled HOST_LIMITATION when KVM is absent. |
| Hybrid PRoot seccomp fast path | When the host has no active seccomp filter (`Seccomp: 0`), the Android PRoot profile keeps PRoot's seccomp fast path while extensions still emulate swap/bpf/perf/handle/sysvipc; with a host seccomp filter it keeps the full ptrace path. | `--profile android` (PRoot) on Linux hosts | Does not enforce the seccomp policy packs or simulated SELinux on PRoot; differential suite reports those cases UNSUPPORTED. |
| Kernel acceleration (BPF LSM) | Controlled non-destructive probe `tests/test_kernel_accel_probe.sh`; `doctor --json` reports `kvm`/`bpf_lsm`. | Investigation/probe only | BPF LSM is listed but requires `CAP_BPF`/`CAP_SYS_ADMIN`; `BPF_PROG_LOAD` returns EPERM even in a user namespace (`HOST_LIMITATION`). `--fidelity kernel` fails closed. |
| Android framework APIs | Not implemented beyond the read-only `getprop` command adapter above. | None | There is no Binder/property service, `Build.VERSION` API, permission controller, APK lifecycle, or Java framework. The compatibility profile reports its limited scope when started. |
| APK installation and rendering | Not implemented. | None | The runtime handles Termux packages and CLI processes, not APKs, activities, windows, or graphics. |

## Verification status

The Android compatibility engine additions are documented in
[`ANDROID_COMPAT_ENGINE.md`](ANDROID_COMPAT_ENGINE.md),
[`POLICY_PACKS.md`](POLICY_PACKS.md), [`DIFFERENTIAL_TESTS.md`](DIFFERENTIAL_TESTS.md)
and [`KERNEL_ACCELERATION.md`](KERNEL_ACCELERATION.md). Local verification on
2026-12-16/17 passed 33/33 compatibility checks (15 reps benchmark in
`docs/bench-compat-results.csv`) and 14/14 SELinux evaluator checks (see
[`PROGRESS.md`](PROGRESS.md)). CI workflow
`.github/workflows/termux-runtime-compat.yml` run `49949460060` passed all
six jobs including the Android 13 + Android 14 AOSP policy packs; the
architecture matrix passed all four QEMU targets in run `49948582047`. The new microVM workflow
`.github/workflows/termux-runtime-microvm.yml` builds and smoke-tests the
minimal enforcing image (see `PROGRESS.md` for the latest RUN_ID).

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
