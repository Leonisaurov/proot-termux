# Known limitations (explicit, per spec §21)

## Execution backends

1. **Direct native exec (`--backend native`)** is impossible on rootless hosts:
   the kernel requires `PT_INTERP=/system/bin/linker64` to exist at that
   absolute host path, and modern Bionic linkers refuse "linker runs program"
   argv-mode (verified: banner + exit 0, program not executed). Available only
   where the host already provides `/system/bin/linker64` (root provision).
2. **ns backend** requires `kernel.unprivileged_userns_clone`/`max_user_namespaces`
   to permit unprivileged user namespaces. On hosts where they are disabled,
   the proot backend is selected automatically (with its measured per-syscall
   cost — `termux doctor --json` reports the selection). The PRoot path can
   run Termux apt as uid 10001 without sudo.
3. **Sandbox hosts that block `uid_map` writes** (e.g. this CI environment's
   seccomp): the C launcher reports `map-write-failed` (exit 126) and the CLI
   falls back to `unshare --map-root-user`; the guest then runs as ns-root, and
   package tools need the uid shim (presenting the Termux app-uid 10001). On
   standard hosts the C launcher maps the guest to uid 10001 directly and no
   shim is used.
4. **Cross-arch runs need host QEMU and PRoot.** Supported Termux OCI targets
   are x86_64, AArch64, ARM (including ARMv7 aliases), and i686. QEMU user mode
   is slower than native execution. Legacy PRoot `-q` exposes the host root at
   `/host-rootfs`; `--isolated=fs` instead requests `--qemu-no-host-root`, which
   requires a QEMU executable without `PT_INTERP` or `DT_NEEDED` entries (a
   loader-free emulator). Dynamic emulators are rejected for filesystem-isolated
   cross-arch runs. This limits
   the guest filesystem view but is not a complete security sandbox. 32-bit
   ARMv7 and i686 also need the host to permit QEMU's `personality(2)` calls.
   This Cloud host's seccomp policy denies them, so local runs here report QEMU
   as blocked. The direct hosted-runner workflow checks native x86_64 plus the
   AArch64, ARMv7, and i686 QEMU targets without that container restriction.

## Fidelity / semantics

5. **Lite mode is not a security sandbox.** It exposes the host kernel and,
   unless `--isolated=devices` is selected, host `/dev` and `/sys`; unless
   `--isolated=fs` is selected, it also exposes the working directory tree.
   PRoot isolation limits guest visibility but does not isolate hostile code
   from the host kernel. A successful run does not prove a package works on an
   Android device.
6. **The Android profile is a selected compatibility policy, not Android.** It
   applies Termux app UID 10001 and maps file ownership/permission checks to
   that identity, hides the host workspace, exposes a minimal device set,
   isolates SysV IPC, and blocks selected kernel interfaces through existing
   PRoot extensions. It uses PRoot's full ptrace path instead of the seccomp
   fast path for consistent syscall emulation, which adds overhead. On 32-bit
   QEMU the host process view remains visible unless PID namespace isolation
   is available and requested. It does not implement a
   general Android permission manager, Binder or Android framework/API
   services. A small read-only `getprop` shim reports the selected API level,
   mapped release, and CPU ABI; it does not provide the Android property
   service, device-specific values, or `Build.VERSION`. APK/package
   installation and graphical rendering are outside this runtime.
   Shared storage can be explicitly mapped from a caller-selected host
   directory with read-only or read-write access, but this is a normal
   directory bind, not Android's FUSE implementation or scoped-storage policy.
   Host ownership and mode bits remain in force and are never changed by the
   runtime.
7. **Kernel seams differ from Android**: syscalls unavailable on Android
   (reboot via seccomp, accept() on arm64) may succeed in the ns backend since
   the guest sees a desktop Linux kernel. Packages relying on Android-specific
   behavior need the proot backend's emulation extensions (proc-isolated,
   virtual_net) — these are opt-in, not default.
8. **PRoot process filtering conflicts with 32-bit QEMU.** Its
   `/proc/self/maps` filtering hides host mappings QEMU needs to select a guest
   address base. ARMv7/i686 reject explicit `--isolated=proc`; the Android
   profile keeps UID/permissions, filesystem/device view, SysV IPC, and syscall
   restrictions while leaving the host process view visible. When supported,
   `--isolated=namespaces` provides a PID namespace without filtering maps.
   These targets still support package operations, snapshots, caches, and
   other PRoot controls.
9. **Linux namespace isolation depends on host policy.** The optional PRoot
   wrapper requires unprivileged user, mount, and PID namespaces plus permission
   to mount a namespace-local `/proc`; adding `net` also requires a network
   namespace. The CLI probes these exact operations, reports them in `doctor`,
    and fails closed when unavailable. Hosted CI currently exercises only the
    fail-closed path; success still needs validation on a host that permits the
    namespaces. PRoot and Linux namespaces still share the host kernel and are
    not a complete security boundary.
10. **Provisioning-time adaptations** (documented in ARCHITECTURE.md): passwd
   entries for uid 0/10001, empty `resolv.conf`/`hosts` placeholders, uid shim
   copied into the prefix. These change the *runtime copy* only; genuine
   Termux binaries are never modified.
11. **listdir variance** in B4 (ns 2.6× host reference) is not yet explained
   with paired measurements; flagged for the CI harness rather than claimed
   as a property.

18. **Android fast profile seccomp packs are scoped.** The shipped packs target
    Android 13 / API 33 / targetSdk 28 Bionic allow-list semantics. The 8
    device "graceful" syscalls are allowlisted by AOSP Bionic and left to the
    guest kernel (`kernel_dependent`); the `-kernel419` variant emulates the
    Linux 4.19 gaps (`close_range`/`pidfd_open` -> ENOSYS). Secondary 32-bit
    ABIs use the AOSP allowlist without device deltas. Vendor-specific
    seccomp additions are not modeled. Fast fidelity is rejected for foreign
    target architectures (QEMU user-mode sees host syscalls), and requires
    unprivileged user namespaces; failure never silently downgrades.
19. **Fast Android profile is not full Android isolation.** It applies app
    uid 10001, minimal devices, no host `/sys`, filesystem isolation and a
    read-only getprop shim, but leaves the host `/proc` process view visible
    and does not implement Binder, Android framework APIs, FUSE/scoped
    storage, permission controller, or W^X enforcement. PRoot's proc filter
    remains available on the hybrid profile.
20. **`--selinux simulated` is a simulation, not SELinux enforcement.** The
    fast backend still approximates hardlink denial with a seccomp
    `RET_ERRNO(EACCES)` rule, and additionally preloads a Bionic shim that
    resolves AOSP `file_contexts`/`seapp_contexts` labels and precomputed
    TRDC masks from compact tables. It does not load policy into the kernel,
    run real domain transitions, mediate syscalls by label, or act as a
    security boundary; `setfilecon`/`restorecon` only update a private
    per-run overlay file (never `security.selinux` xattrs or selinuxfs).
    Unlisted TRDC domains/types/classes/perms and MLS mismatches return
    `EOPNOTSUPP`, never allow. `--selinux real` is rejected outside the
    microVM; no fast/hybrid output claims enforcing SELinux. See
    `SELINUX_CONTEXT_RESOLUTION.md`.
21. **SELinux AOSP policy pack scope.** The authentic packs
    `aosp-android13-plat-vendor-ts28` and `aosp-android14-plat-vendor-ts28`
    combine AOSP platform `public+private` with AOSP generic `vendor/*` rules
    (not an OEM policy), policy version 30. Label resolution mirrors AOSP
    `libselinux` semantics but uses POSIX ERE with translated PCRE shorthands
    (not PCRE2) and expands leading alternations; patterns outside the pinned
    corpus using PCRE2-only constructs fail with `EINVAL` rather than matching
    incorrectly. TRDC covers the listed app domains, target types, six
    file-like classes and the documented source MLS level. Evaluator/batch
    decisions remain `classification:"simulated"`; only the microVM loads the
    Android 13 policy into a real SELinux-enforcing kernel. The fast plan is
    pinned to Android 13 targetSdk 28.
22. **Kernel acceleration and microVM scope.** BPF LSM is listed by the local
    kernel but requires `CAP_BPF`/`CAP_SYS_ADMIN`; unprivileged BPF is
    disabled (`unprivileged_bpf_disabled=2`, `bpf(BPF_PROG_LOAD)` EPERM even
    inside a user namespace), classified `HOST_LIMITATION`. The QEMU/Linux
    6.6 microVM (x86_64 and aarch64 images) supports smoke and exec mode:
    arbitrary Termux Bionic commands via a labeled ext4 rootfs (per-inode
    AOSP xattrs, uid 10001, no guest user namespace) behind a writable qcow2
    overlay (ephemeral default; optional `--persistent-overlay FILE`),
    ephemeral ext4 control/data images, argv/env/cwd, binary-safe file stdio
    for non-TTY callers, a real interactive guest PTY over the serial relay
    for TTY callers (input, Ctrl+C/SIGINT, resize/SIGWINCH), optional `--network`
    QEMU user networking, exit/signal status, timeout/cleanup, TRBP seccomp
    profiles, and kernel SELinux enforcing from boot (`enforcing=1` without a
    permissive post-load setup window); `--fidelity microvm` uses it directly
    and Nix M13 runs inside the backend in CI. Limits: no QEMU RAM
    snapshots/resident session (persistent rootfs state is overlay-only);
    aarch64 is TCG-functional in CI; TCG is labelled `HOST_LIMITATION`; the
    file-based stdio path (non-TTY) is delivered after completion, while
    interactive TTY callers use the PTY relay; `--fidelity kernel` fails
    closed. See `KERNEL_ACCELERATION.md`.
23. **Hybrid PRoot seccomp fast path is conditional.** It is enabled only
    when `/proc/self/status` reports `Seccomp: 0`; with a stacked host
    seccomp filter PRoot keeps the full ptrace path so extension emulation is
    not bypassed by `SECCOMP_RET_ERRNO` precedence. The hybrid profile still
    does not enforce the seccomp policy packs or simulated SELinux (reported
    as `UNSUPPORTED` by the differential suite).
24. **Physical-device evidence is scoped.** The 2026-12-17 `VERIFIED_DEVICE`
    run used one authorized Android 13/API 33 aarch64 targetSdk-28 device via
    TX in the real Termux app process (no root, SELinux/seccomp untouched).
    Vendor kernel differences remain: Linux 4.19 `close_range` is ENOSYS but
    this vendor kernel backported `pidfd_open` (returns a valid fd), so those
    kernel-dependent values are not generalized as generic Android 4.19
    behavior; the `-kernel419` profile models the generic gaps and the
    reference JSON records the measured vendor deviation. The device's
    termux-nix bootstrap is `m11 revision 2` (no flake catalog), older than
    the `m13` CI pin, and its prefix uses the termux-nix `pkg` frontend
    without APT/dpkg; destructive lifecycle operations on the owner's profile
    were intentionally not run. Device identifiers (serial/model/fingerprint)
    are not published; raw local evidence stays outside the repository.

## Infrastructure

12. `ghcr.io/leonisaurov/package-builder` image inspection deferred (GHCR
    anonymous manifest API requires auth); the OCI pull path used for
    termux-docker will be reused once credentials are available.
13. Benchmarks in this v1 harness are single-run medians on a sandbox host;
    CI will use alternating paired runs (the repo's established methodology)
    and publish raw results.
14. Environments use reflink copies where supported and independent full copies
    otherwise; they do not hardlink mutable rootfs files. Snapshots duplicate
    the visible tree via the same reflink-first strategy. The apt `.deb` archive
    cache is shared per architecture. Snapshot retention can delete older
    snapshots, and cache trimming removes oldest `.deb` archives to a requested
    soft size cap. These are cleanup policies, not filesystem quotas. Per-tree
    usage may count reflink-shared data more than once; unique physical
    reflink-extent accounting is not implemented. Environment archives require
    host Python 3 for safe import and preserve the rootfs, architecture, and
    base-rootfs identity.
15. **Landlock is write confinement only.** `--isolated=landlock` can restrict
    the PRoot process tree's filesystem writes to the selected rootfs and
    explicitly writable directories when the host kernel provides Landlock.
    It does not stop reads outside those directories, isolate network/system
    calls, or replace a kernel sandbox. Verify this helper on each target
    kernel before relying on it.
16. **The Bionic compatibility shim is a targeted LIBC_R bridge, not a newer
    Android.** The OCI rootfs ships Android 9 system libraries. `termux setup`
    installs `libbionic-compat.so`, which re-exports the `LIBC_R` unwinder
    entry points, `__register_frame`, `__deregister_frame`, and
    `memfd_create` from the NDK's LLVM libunwind, and links `libm.so` where
    Julia's loader expects it. Packages that need other Android 11+ libc
    symbols, newer kernel-facing behavior, or a newer linker still fail; the
    rootfs Bionic itself is not upgraded. On ARM the frame-registration entry
    points are no-ops because the EHABI unwinder uses `.ARM.exidx`. Existing
    environments and snapshots keep their own rootfs copy: those created
    before the shim was installed simply run without the preload.
17. **Native 32-bit guests are best effort.** `termux run|install|apt --arch
    i686|arm --backend ns` executes the guest directly on a compatible 64-bit
    kernel (IA32 on x86_64, AArch32 on aarch64) after an actual probe, and
    fails with an actionable error instead of silently using QEMU. 32-bit
    Bionic refuses PIDs above 65535, so this path runs the guest in a PID
    namespace where it is PID 1. The PRoot backend also skips QEMU when the
    kernel can execute the guest ELF natively; `doctor` reports `abi_native`
    and the probe is skipped when the shell PID already exceeds 65535. The
    QEMU path remains the default (`auto`) when the probe fails. Package
    operations additionally need the per-architecture uid shim built by
    `scripts/build-bionic-compat.sh` (requires an NDK).
