# Termux Runtime — architecture decision record

Status: v0.2 stable closure (vertical slice + Android Compatibility Engine and
optional enforcing microVM), evidence-based
Date: 2026-12-05/06 session; closure 2026-12-17
Base: Leonisaurov/proot-termux (proot core preserved untouched)

## 1. Decision

**Default execution backend: unprivileged user + mount namespaces ("ns backend"),
with the existing PRoot as the fallback backend, and direct native exec as a
root-only variant.**

The ns backend lets the *host kernel itself* load genuine Android/Bionic ELFs:
inside a private mount namespace the runtime rootfs provides
`/system/bin/linker64` at the exact absolute path encoded in every Termux
binary's `PT_INTERP`, so `execve` of a Termux binary requires **no ptrace, no
syscall translation, no LD_PRELOAD, no binary rewriting**. Steady-state cost
measured ≈ native (§Benchmarks).

## 2. Evidence that produced this decision

| Question | Experiment | Result |
|---|---|---|
| Can Bionic binaries be exec'd directly on a rootless host? | A | **No.** Two independent blockers: (1) kernel needs `PT_INTERP` `/system/bin/linker64` on the host filesystem; (2) modern Bionic linkers refuse the historical "linker runs a program" mode — they print their banner and exit 0 without executing the argument. Root-only variant: place `/system/bin/linker64` + prefix binds on the host. |
| Can the kernel load Bionic ELFs natively without root? | C | **Yes.** `unshare --user --map-root-user --mount` + `chroot` into a provisioned rootfs + rbind of host `/proc`, `/sys`, `/dev`, workspace, `resolv.conf`. Genuine Termux bash 5.3, vim 9.2, python 3.14, git, clang 21 ran natively. Termux shebangs (`#!/data/data/com.termux/files/usr/bin/sh`) resolve natively. Zero per-syscall interception. |
| What does the existing PRoot fork cost? | D + B4 | Builds natively on Linux x86_64 with local libtalloc (no root needed). Works without userns (ptrace only). Measured per-syscall cost: **stat 36.9 µs vs 1.98 µs namespace (18.7×)**, read 60.7 vs 8.1 µs (7.5×). This is the fundamental ptrace+translation tax, independent of the fork's excellent optimizations (REV116-122 already reduce stop count; see repo perf docs). |
| Is a full Docker/OCI rootfs needed, or a minimal runtime? | F | `termux/termux-docker:x86_64` = 49 MB compressed layers / 139 MB rootfs containing BOTH the genuine Android runtime (`/system/bin/linker64`, `/system/lib64/bionic`) AND a complete Termux prefix. It is the correct provisioning source; pulled via the OCI registry API, Docker never required at runtime. |

## 3. Runtime architecture

```
termux CLI (bash)                     user-facing commands: doctor/setup/shell/run/install
  │
  ├─ backend ns (default)   kernel-native Bionic exec
  │    ├─ termux-exec-ns (C)  single-process fast path: unshare → uid_map(app-uid 10001)
  │    │                      → mounts → chroot → setresuid → execve   (normal hosts)
  │    └─ util-linux fallback unshare --map-root-user (+ uid shim for pkg tools)
  │                            (hosts whose seccomp blocks uid_map writes, e.g. this CI sandbox)
  ├─ backend proot           Leonisaurov/proot-termux build (ptrace translation; no userns or sudo needed)
  ├─ backend native          direct exec; requires host /system/bin/linker64 (root variant)
  └─ backend proot -q         QEMU user-mode for non-native Termux targets

runtime store (~/.termux-runtime/)
  rootfs/      native-architecture Termux rootfs (termux-docker OCI layers)
  rootfs-ARCH  additional Termux target rootfs (aarch64, arm, i686, etc.)
  runtime/bin  termux-exec-ns, proot
  runtime/lib  libtalloc, libuidshim.so (Bionic-compatible uid interposer),
               libbionic-compat.so (LIBC_R unwinder/memfd shim for the old
               Android 9 system libraries shipped by the OCI rootfs),
               libtermux-selinux-sim-<arch>.so (opt-in simulated libselinux
               shim for --selinux simulated)
  envs/        reflink-first independent environments, scoped by architecture
  snapshots/   atomic rootfs + package-state snapshots, retained after deletion
  shared-cache/apt/ARCH/archives  apt archive cache shared by that architecture
  locks/envs/  per-environment create/run/package/snapshot/restore locks
```

Environment and snapshot copies use `cp -a --reflink=auto`: supported filesystems
share unchanged blocks with copy-on-write; filesystems without reflink support
fall back to full independent copies. The runtime never hardlinks mutable rootfs
files. Restore stages the snapshot beside the destination, renames the previous
environment to a rollback path, then atomically renames the staged tree into
place. A later command recovers an interrupted rename. Each use of a named
environment holds its lock until the guest process exits, so package operations,
snapshots, restores, and deletion cannot race against an active run.
`env snapshot-delete` removes one retained snapshot; `env clean` removes one
environment and all its snapshots under the same lock. `env usage [NAME]`
reports per-tree `du` sizes for the base, environments, snapshots, and shared
apt cache. Reflink-shared blocks may appear in multiple rows, so those sizes
are not a unique physical-store total; no automatic retention or quota is
applied.

### Mandatory vs optional mechanisms (granular capabilities)

| Mechanism | Required for compatibility? | Status |
|---|---|---|
| rootfs with `/system/bin/linker64` + bionic libs + Termux prefix | yes (all backends) | provisioned |
| `/proc` rbind (bionic aborts without `/proc/self/exe`) | yes (ns backend) | verified — bionic `SIGABRT`s otherwise |
| passwd entries for uid 0/10001 (Android-fidelity adapter) | yes for vim/`getpwuid` | provisioned at setup |
| resolv.conf/hosts bind | yes for network ops | per-namespace |
| workspace rbind (`/host`) | no — Lite-mode host integration | `--isolated=fs` disables |
| QEMU host root binding (`/host-rootfs`) | legacy QEMU `-q` mode | `--isolated=fs` uses `--qemu-no-host-root` with a QEMU ELF that has no `PT_INTERP` or `DT_NEEDED` entries |
| network | no | `--isolated=net` uses `unshare --net` or PRoot's deny policy |
| uid shim (getuid→10001) | only on sandbox hosts blocking uid_map; Termux-faithful elsewhere | pkg ops only |
| PRoot extensions (proc-isolated, virtual_net, sysvipc…) | no — isolation/debug features | remain opt-in inside proot backend |
| shared storage host directory | no — explicit Android-compatible file access | binds only a caller-selected existing directory to `/storage/emulated/0` and aliases; read-only mode is available |
| Landlock | no — optional host write confinement | PRoot-only; allowlists writes under the rootfs and explicit writable binds; does not hide reads or isolate other kernel interfaces |

When user namespaces are unavailable, the PRoot backend runs with the Termux
application identity (10001) through PRoot's ID translation. Package files
remain owned by the unprivileged host user. The runtime uses the host CA bundle
for HTTPS traffic through configured host proxies and leaves certificate
verification enabled. PRoot's temporary loader files live under the selected
rootfs's `$PREFIX/tmp` via `PROOT_TMP_DIR`; this keeps same-architecture Bionic
execution working in filesystem-isolated mode without binding host `/tmp`.

`--isolated=proc` selects PRoot's combined process/ptrace isolation. The
`devices` capability omits host `/sys` and binds only `/dev/null`, `/dev/zero`,
`/dev/full`, `/dev/random`, `/dev/urandom`, `/dev/tty`, and `/dev/pts`.
`resources` and explicit `--cpu-limit`, `--mem-limit`, `--fd-limit`, and
`--proc-limit` options use PRoot's existing resource extension. The Android
profile combines app UID 10001, filesystem/process/device controls, SysV IPC
isolation, and selected syscall restrictions (`swap`, `bpf`, `perf`, and
`handle`). These choices model a limited process environment; they do not
provide Android framework APIs or a complete kernel/security boundary. PRoot's
process isolation filters `/proc/self/maps`, which 32-bit QEMU needs when
reserving a guest address space. The runtime rejects explicit
`--isolated=proc` for ARMv7/i686 QEMU targets; the Android profile keeps its
other behaviors and leaves host process visibility on those targets. The
Android profile uses PRoot's full ptrace path instead of the seccomp fast path
so its selected syscall results are consistently emulated, at additional
syscall overhead. The
optional `--isolated=namespaces` wrapper adds user, mount, and PID namespaces,
mounts a namespace-local `/proc` so QEMU can still read maps, and implies the
rootfs/minimal-device views. `net` adds a network namespace. `termux doctor`
probes each combination and the CLI refuses unsupported requests instead of
silently falling back.

Shared storage is an explicit host integration. The runtime does not expose
`/storage` by default, does not modify the host directory's ownership or
permissions, and does not emulate Android's FUSE/scoped-storage service. This
keeps the selected directory independent from the Termux private prefix while
allowing ordinary tools to read and write files through the conventional
Android paths.

Environment archives include the rootfs, target architecture, and base-rootfs
identity. Imports stage into the runtime store and use a path-safe extractor
that rejects archive traversal, hardlinks, device nodes, and paths descending
through symlinks. Snapshot retention and apt archive trimming are soft cleanup
policies; the runtime does not claim disk quotas or unique reflink accounting.

For a non-native target, the CLI selects the matching Termux OCI platform,
uses PRoot's `-q` integration to launch the host's QEMU user emulator, and
sets QEMU's interpreter prefix to `/` so Bionic's `/system/bin/linker[64]` and
guest libraries resolve through the selected rootfs. Supported Termux
platforms are `x86_64`, `aarch64`, `arm` (ARMv7 aliases), and `i686`. Legacy
PRoot QEMU mode binds the host root at `/host-rootfs`. Filesystem-isolated QEMU
runs use PRoot's `--qemu-no-host-root` mode, which requires QEMU without
`PT_INTERP` or `DT_NEEDED` entries; dynamic host programs may then need explicit
bindings. This controls the guest filesystem view, not access to the host
kernel or a complete security sandbox.

### Android compatibility engine (additive, backend-independent)

The engine layers profiles/policy packs, analysis, evaluation, enforcement,
simulation, diagnostics and differential validation independently of the
execution backend (details in `ANDROID_COMPAT_ENGINE.md`):

- **Seccomp packs:** precompiled classic BPF binaries in
  `policies/seccomp/` generated offline from pinned AOSP Bionic
  `android13-release` allow/block lists and Linux v6.6 syscall tables, with
  physical reference device seccomp deltas. `termux-exec-ns` installs the filter immediately
  before `execve` after chroot and uid drop (`--seccomp-profile`), so the
  fast ns backend keeps one process and native execution.
- **Fast Android profile:** `--profile android --fidelity fast` selects ns,
  app uid 10001, minimal devices, no host `/sys`, filesystem isolation,
  read-only getprop bind, and the versioned seccomp pack; `--selinux
  simulated` selects the hardlink-EACCES approximation variant. Explicit
  `--selinux real` and `--fidelity microvm` fail closed.
- **SELinux evaluator:** `src/termux-selinux.c` links libsepol statically
  from a private build prefix and answers userspace policy questions
  (AV/MLS/contexts), always classified `simulated`; never loads kernel
  policy.
- **Landlock for ns:** `termux-exec-ns --landlock-write` applies write
  confinement after chroot/uid drop because an external wrapper cannot mount
  the user namespace with `no_new_privs` already set.
- **Hybrid PRoot:** `PROOT_NO_SECCOMP` is applied only when the host has an
  active seccomp filter; on `Seccomp: 0` hosts the Android PRoot profile uses
  PRoot's seccomp fast path while extension syscalls remain in the filter.
- **MicroVM (optional max fidelity):** independent Linux 6.6 kernel with
  real AOSP SELinux enforcing from boot, per-inode ext4 labels, guest TRBP
  seccomp, read-only base rootfs behind an ephemeral writable qcow2 overlay
  (optional `--persistent-overlay`), optional QEMU user network, binary-safe
  file stdio for non-TTY callers and a real guest PTY over the serial relay
  for interactive terminals (Ctrl+C/signals/resize). Nix M13 functional suite
  runs inside this backend in CI (`KERNEL_ACCELERATION.md`, `NIX_ENVIRONMENT.md`).
- **Diagnostics:** `termux doctor --json` adds `seccomp_filter`,
  `selinux_evaluator`, `android_fast_profile`, `kvm`, `bpf_lsm`,
  `qemu_img`, `microvm_pty`, `microvm_overlay`;
  `termux policy info|validate|eval` and `termux compatibility report`
  expose packs, simulation classification and the honest coverage matrix.

## 4. Non-goals kept non-goals (spec §2 compliance)

- No CPU emulation for matching arches (ns backend is native exec).
- No Docker daemon, resident VM/KVM service, or background daemon in the
  default execution path; the microVM is an explicit, ephemeral-by-default
  optional backend.
- No syscall interception unless the user selects the proot backend.
- No global host path modification (rootless by design; `/system` is never touched on the host).
- No security-sandbox claims for Lite mode (see LIMITATIONS.md).

## 5. Why not replace PRoot?

The spec forbids discarding existing PRoot functionality. The fork's PRoot
remains (a) the fallback backend for hosts without userns, (b) the carrier of
all isolation/Android-fidelity features (proc-isolated, virtual networking,
resource limits, control-fd…), (c) the path for Android-adjacent semantics the
ns backend does not provide. The ns backend is additive: it removes PRoot from
the default path because measurements show a 18.7× stat / 7.5× read advantage
for the no-isolation case, while every isolation feature stays available.
