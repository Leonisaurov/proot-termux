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

## Cross-architecture

- **QEMU user-mode** [implemented; AArch64 verified]: PRoot `-q` runs foreign
  Termux binaries for the OCI targets x86_64, AArch64, ARMv7, and i686. QEMU
  stays an optional host dependency. Legacy `-q` exposes `/host-rootfs`;
  `--isolated=fs` uses the opt-in `--qemu-no-host-root` mode with a static,
  dependency-free emulator and binds only that executable. AArch64 filesystem
  isolation is verified; the Cloud host denies the `personality(2)` calls that
  ARMv7/i686 QEMU needs, so those smoke probes run in direct-runner CI.
