# External research notes (verified findings, spec §6)

Findings marked [verified] were confirmed by executing or reading the artifact
in this session; pointers alone are marked [source].

## Termux runtime and packaging

- **termux/termux-docker** [verified]: `x86_64` tag = 2 OCI layers, 49 MB
  compressed, 139 MB rootfs. Contains BOTH the genuine Android runtime
  (`/system/bin/linker64` x86-64, `/system/lib64/{libc,libm,libdl,ld-android}.so`)
  AND a complete Termux prefix with apt. Its `/etc/passwd` is a symlink to
  `/system/etc/passwd` with uid 1000 ("system") holding the Termux home —
  the source of our provisioning-time passwd adapter. Correct provisioning
  source for this runtime; Docker unnecessary at runtime (registry API pull
  works anonymously).
- **termux/termux-packages** [source]: upstream build definitions mirrored in
  proot-termux's `proot/ci/termux/`; packages are built with the NDK, output
  debs for aarch64/arm/i686/x86_64. The x86_64 pool is the artifact source for
  runtime testing without Android.
- **termux/termux-exec** [source]: LD_PRELOAD-style execve interceptor that
  makes Termux shebangs work on Android. Under the ns backend shebangs are
  resolved by the kernel natively — the interceptor is not needed; it remains
  relevant for the proot backend and Android fidelity studies.

## Android runtime components

- **bionic** [verified, behavioral]: hard-requires `/proc/self/exe` (SIGABRT
  without it — discovered empirically); modern linkers refuse direct program
  invocation; binaries carry `.note.android.ident` (API level) and
  `RUNPATH=$PREFIX/lib`; libc initializes the property area lazily and
  tolerates its absence for the workloads tested.
- **linker namespaces/linkerconfig** [source]: desktop Linux runs use the
  bionic default namespace + LD_LIBRARY_PATH semantics; `/linkerconfig`
  generation is an Android-OS concern, not required for these workloads.
- **libhybris** [source]: not needed for the current scope (no Android
  hardware HAL usage from the guest).

## Native execution and compatibility technologies

- **proot (upstream + this fork)** [verified]: ptrace-based; the fork's
  optimizations (seccomp BPF filter, process_vm fast paths, getcwd/socket-name
  fast paths, MRU binding cache — REV116-122) reduce stop counts substantially
  but the per-syscall tax remains fundamental (measured 18.7×/stat vs
  kernel-native).
- **bubblewrap** [source]: same userns+mount primitive as our ns backend; not
  vendored because our launcher also needs the uid_map app-uid mapping, the
  provisioning adaptations, and zero extra dependencies.
- **Wine/Proton** [philosophy]: the compatibility layer provides the loader and
  semantics; unmodified vendor binaries run against it. Adopted as the design
  north star (spec §1), not as a dependency.
- **seccomp user-notification (proot-next)**, **fake-chroot-ng** [source]:
  evaluated in the repo's own perf docs; SECCOMP_USER_NOTIF requires kernel
  policy support and a worker pool architecture — deferred, not required for
  the desktop use case where namespaces work.

## Android compatibility engine findings (2026-12-16)

- **Bionic seccomp policy** [verified in source]: AOSP `android13-release`
  Bionic commit `0b981d1ec055efa86d8a5d402cf1b3167ba10b`;
  `SYSCALLS.TXT` minus `SECCOMP_BLOCKLIST_{APP,COMMON}` plus
  `SECCOMP_ALLOWLIST_{APP,COMMON}` forms the app allowlist; unmatched
  syscalls hit `SECCOMP_RET_TRAP` (SIGSYS), which explains why probing
  newer syscalls expecting ENOSYS is fatal on Android (Termux Nix M11).
- **Graceful syscall correction** [verified in source]: the 8 device
  "graceful" syscalls are in `SECCOMP_ALLOWLIST_COMMON.TXT` or
  `SYSCALLS.TXT` (`close_range`, `copy_file_range`, `membarrier` in the
  allowlist-common file; `statx`, `memfd_create`, `capget`, `renameat2`,
  `pidfd_open` in SYSCALLS). The device kernel 4.19 lacks `close_range` and
  `pidfd_open`, so they returned ENOSYS there; the faithful profile must
  allow them and let the guest kernel decide. The `-kernel419` variant
  reproduces the 4.19 gaps explicitly.
- **Authentic AOSP SELinux policy** [verified in CI]: pinned `system/sepolicy`
  commit `6f6029407a5e7059e2ae2ac2e6cfd0c9b4e00509` and
  `external/selinux` v3.3 commit
  `485bf1839c176d68f2552912afee391de83c9714`; AOSP checkpolicy truncates
  32-bit ioctl xperm constants to the low 16 bits (driver/function) as the
  kernel uses them, while upstream checkpolicy 3.12 rejects >0xffff values.
  The resulting version-30 policy evaluates `untrusted_app_27` (targetSdk 28):
  `execute_no_trans` on app_data_file allowed, `link` denied (TE);
  `untrusted_app_30` denies `execute_no_trans` (W^X), matching AOSP.
- **Android 14 policy extension** [verified locally/CI]: pinned
  `system/sepolicy` `7595d4f4c36d27150d247701f3f87fb512b68d18` and
  `external/selinux` v3.5 `48691508f03d1b3861522fdbf7536a9c4d325700`
  compile with the same pinned toolchain; Android 14 adds
  `untrusted_app_32` for targetSdk 32 and maps targetSdk 34 to
  `untrusted_app`; decisions evaluate to the same link-deny / targetSdk-28
  execute-allow pattern.
- **MicroVM bootstrap** [verified in CI]: AOSP policy allows
  `kernel --init_exec--> init`, `init --zygote_exec--> zygote`, and
  `zygote appdomain:process dyntransition`; `untrusted_app_27` cannot write
  console_device in evaluator output, so the smoke image reports results via
  exit status to the init domain.
- **Linux syscall tables** [verified]: pinned v6.6 commit
  `ffc253263a1375a65fa6c9f62a893e9767fbebfa` for x86_64/i386/arm64/arm;
  generated BPF packs are deterministic (~500–630 instructions).
- **SELinux userspace** [verified]: libsepol/checkpolicy v3.12.1 built from
  release tarballs (sha256 checked) in a private prefix; libsepol provides
  policydb/sidtab/AV evaluation in userspace; the evaluator is a simulation,
  not kernel traffic enforcement. AOSP `untrusted_app_27` policy allows
  `execute_no_trans` on `app_data_file` for targetApi ≤28; device hardlink
  denial is SELinux `EACCES`.
- **Host capabilities** [verified local]: Linux 7.3.8 x86_64, `Seccomp: 0`,
  unprivileged userns works, Landlock ABI 11; `/dev/kvm` present with QEMU
  11.1.4; `/sys/kernel/security/lsm` lists `bpf` but
  `unprivileged_bpf_disabled=2` and `bpf(BPF_PROG_LOAD)` returns EPERM, so
  BPF LSM acceleration is not viable unprivileged. Host kernel does not
  list SELinux in active LSMs, so a microVM needs its own SELinux-enabled
  kernel image (see `KERNEL_ACCELERATION.md`).
- **Physical Android 13 reference device** [documented in termux-nix; model identifier omitted]:
  Android 13/API 33, targetSdk 28, kernel 4.19.113, aarch64, SELinux
  Enforcing, `Seccomp: 2`; lethal syscall list vs graceful list recorded in
  `docs/ANDROID-CONSTRAINTS.md`; exact errno unknown for 7 graceful syscalls.

## Cross-architecture

- **QEMU user-mode** [implemented; AArch64 verified]: PRoot `-q` runs foreign
  Termux binaries for the OCI targets x86_64, AArch64, ARMv7, and i686. QEMU
  stays an optional host dependency. Legacy `-q` exposes `/host-rootfs`;
  `--isolated=fs` uses the opt-in `--qemu-no-host-root` mode with a static,
  dependency-free emulator and binds only that executable. AArch64 filesystem
  isolation is verified; the Cloud host denies the `personality(2)` calls that
  ARMv7/i686 QEMU needs, so those smoke probes run in direct-runner CI.
