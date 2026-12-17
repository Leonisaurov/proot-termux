# Termux Runtime

**A lightweight, high-performance compatibility layer that runs genuine Termux
binaries, packages and development tools on ordinary Linux — without Android,
without Docker, without a VM.**

Conceptually analogous to Proton: translate or provide only what is necessary
for compatibility, and let applications use the host system as directly and
efficiently as possible.

```
./termux doctor                 capability audit + backend selection (JSON available)
./termux setup                  provision genuine Termux rootfs (OCI pull, no Docker)
./termux setup --arch aarch64   provision the AArch64 Termux rootfs
./termux run -- vim main.c      genuine Termux vim editing host files
./termux run -- clang a.c -o a  genuine Termux toolchain build
./termux run --arch armv7 -- uname -m  run the 32-bit ARM Termux userspace
./termux install ripgrep        genuine apt against the real Termux repos
./termux shell --isolated=net   granular isolation capabilities
./termux env create work        separate rootfs with reflink/copy fallback
./termux env snapshot work pre-upgrade
./termux env restore work pre-upgrade
./termux env usage --arch aarch64
./termux env clean work --arch aarch64
./termux run --profile android -- bash
./termux run --profile android --android-api-level 35 -- getprop ro.build.version.sdk
./termux run --profile android --fidelity fast -- bash -c 'id -u; getprop ro.build.version.sdk'
./termux run --profile android --fidelity fast --selinux simulated -- sh -c 'ln a b'
./termux run --profile android --fidelity microvm -- bash -c 'echo real-selinux'
./termux policy info
./termux policy validate
./termux policy plan
./termux policy resolve file --path /system/bin/linker64
./termux policy decide --source u:r:untrusted_app_27:s0:c1,c256,c512,c768 \
  --target u:object_r:app_data_file:s0:c1,c256,c512,c768 --class file --perm link
./termux microvm test --image /path/to/microvm-image
./termux microvm run --image /path/to/microvm-image -- bash -c 'id -u'
./termux compatibility report
./termux run --profile android --storage-dir "$HOME/shared-files" -- ls /storage/emulated/0
./termux run --isolated=landlock -- ./build-script.sh
./termux env export work work.tar.gz
./termux cache trim --arch aarch64 --max-size 2G
```

## How it works (default backend)

Termux binaries are Bionic ELFs whose `PT_INTERP` is the absolute path
`/system/bin/linker64`. The runtime provisions that path — plus the bionic
libraries and the Termux prefix — inside an **unprivileged user + mount
namespace**, then `chroot`s into it. The **kernel itself** loads the Android
linker and the program: no ptrace, no syscall translation, no LD_PRELOAD, no
binary rewriting, no Docker, no daemon.

Measured on this design (see `docs/BENCHMARKS.md`): startup ≈ 9 ms one-time;
steady-state stat/read ≈ native; the ptrace-based PRoot fallback pays
18.7×/stat — which is why PRoot is the *fallback* and isolation *carrier*,
not the default path.

Backends: `ns` (default, native) · `proot` (no-userns hosts; full isolation
extension set from proot-termux) · `native` (root-only direct exec) · PRoot
`-q` with QEMU user-mode for a non-native Termux target.

The runtime supports Termux OCI targets `x86_64`, `aarch64`, `arm` (including
`armv7`), and `i686`. A matching host architecture runs natively; otherwise it
uses the host's QEMU user emulator (`qemu-x86_64`, `qemu-aarch64`, `qemu-arm`,
or `qemu-i386`) and the PRoot binary. Install `qemu-user` on Linux or place the matching emulator in
`$TERMUX_RUNTIME_STORE/runtime/bin`. Run `termux setup --arch ARCH`, then
`termux run --arch ARCH -- COMMAND`; `termux install --arch ARCH PACKAGE`
performs apt operations inside that target. `termux doctor --arch ARCH` checks
that QEMU can actually start the selected Termux shell. Native host architecture
does not need QEMU. PRoot's legacy `-q` mode exposes the host at
`/host-rootfs`. Cross-architecture `--isolated=fs` requests PRoot's
`--qemu-no-host-root` mode, which requires a static QEMU executable without
`PT_INTERP` or `DT_NEEDED` entries; PRoot rejects dynamic emulators for this mode. This limits the
guest filesystem view but is not a complete security sandbox.

## Status (v0.1 vertical slice)

- [x] Genuine Termux vim 9.2: interactive PTY + SIGWINCH resize + vimrc + child
      processes + host-file editing (Milestone 1, 6/6 checks)
- [x] Genuine Termux bash/coreutils/python/git/openssl/sqlite workloads (Milestone 2)
- [x] Genuine apt against packages-cf.termux.dev incl. maintainer scripts (Milestone 3 groundwork)
- [x] Termux clang 21 + make compile→execute loop inside the runtime (Milestone 4 groundwork)
- [x] Cross-backend benchmarks (namespace vs PRoot vs native) with raw CSV
- [x] Host capability detection with exact blocker reporting (no fabricated success)
- [x] Architecture matrix for native x86_64 and QEMU AArch64, ARMv7, and i686
- [x] Separate environments with reflink-first copies, safe full-copy fallback,
      atomic snapshots/restores, rollback, and per-environment locking
- [x] Environment archive import/export with path-safe extraction
- [x] Snapshot retention and bounded shared apt archive cache cleanup
- [x] Shared per-architecture apt archive cache
- [x] Explicit host shared-storage directory mapped to Android's conventional
      emulated-storage paths, with read-only access available
- [x] Optional Landlock host write confinement when supported by the kernel
- [x] Limited Android compatibility profile for app identity, filesystem and
      process visibility, devices, SysV IPC, selected kernel interfaces, and
      a read-only `getprop` subset
- [x] Native Android Compatibility Engine:
      - [x] versioned precompiled seccomp app policy packs (pinned AOSP Bionic
            allowlist + SM-G781U device deltas, x86_64/aarch64)
      - [x] fast Android profile on ns backend: seccomp pack, app uid 10001,
            minimal devices, fs isolation, read-only getprop
            (`termux run --profile android --fidelity fast`)
      - [x] Termux Nix M11 differential regression (openat2/fchmodat2 SIGSYS
            vs portable fallback)
      - [x] userspace SELinux policy evaluator via libsepol (simulation only)
            + authentic AOSP Android 13 platform+generic vendor policy pack
            (version 30, targetSdk 28/29/30/32 decisions, reproducible CI build)
      - [x] Landlock write confinement in the ns launcher
      - [x] hybrid PRoot seccomp fast path when the host has no seccomp filter
      - [x] Linux 4.19 kernel-gap seccomp variants (`--android-kernel 4.19`)
      - [x] differential probe/runner, paired compatibility benchmarks,
            selective CI workflows (compat + QEMU matrix passing on GitHub)
      - [x] AOSP contextual SELinux label resolution (TRCX/1 `file_contexts`
            + `seapp_contexts`, MCS levels, app-data override), precomputed
            TRDC/1 access masks, simulated libselinux Bionic shim and
            simulated `restorecon` overlay (opt-in `--selinux simulated`)
      - [x] Termux/Nix consumer corpus across fast/simulated/proot/microVM
            backends with honest classification matrix
      - [x] minimal QEMU microVM image (independent Linux 6.6 kernel, real
            SELinux enforcing in untrusted_app_27 via AOSP policy)
      - [x] microVM arbitrary Termux Bionic command execution (9p rootfs,
            stdio/exit/env/cwd, real SELinux enforcing, `--fidelity microvm`)
      - [ ] microVM snapshots/persistent sessions, seccomp filter inside
            microVM, kernel BPF LSM backend (privileged; see docs)

Read `docs/ARCHITECTURE.md` for the evidence-based decision record,
`docs/EXPERIMENTS.md` for what was actually run, `docs/LIMITATIONS.md` for
what is explicitly not true yet, and `docs/ANDROID_COMPAT_ENGINE.md`,
`docs/POLICY_PACKS.md`, `docs/DIFFERENTIAL_TESTS.md`,
`docs/KERNEL_ACCELERATION.md`, `docs/SELINUX_CONTEXT_RESOLUTION.md`,
`docs/PROGRESS.md` for the Android compatibility engine, policy packs,
contextual SELinux/libselinux simulation, differential suite, kernel/microVM
status and current progress/evidence.

## Build

```bash
bash build.sh          # builds the namespace launcher, uid shim, and Landlock helper
./scripts/build-bionic-compat.sh   # optional: per-arch LIBC_R shims (needs an Android NDK)
./termux setup         # provisions ~/.termux-runtime (49 MB download)
./termux doctor
```

The Bionic compatibility shims let current Termux packages load against the
Android 9 system libraries in the OCI rootfs; without an NDK the runtime simply
skips them. `termux setup` installs whatever shims were built into the rootfs.

On hosts without unprivileged user namespaces, build the PRoot fallback from
the repository root with `bash proot/scripts/build-native.sh --skip-package`.
The runtime finds the resulting `proot/src/proot` automatically. The PRoot
backend runs as the Termux app UID and supports package installs without
`sudo`. Use `termux install --backend proot <package>` to select it directly.
Setup copies the host CA bundle into the runtime so HTTPS verification remains
enabled when accessing repositories through the host's configured proxy.

## Validation

From `termux-runtime/`, run `bash tests/test_env_store.sh` for isolated
environment, safe archive, snapshot-retention, and cache-pruning checks. Run
`bash tests/test_qemu_matrix.sh ARCH` for the full runtime and Android-profile
matrix on `x86_64`, `aarch64`, `armv7`, or `i686`; cross-architecture cases
need static QEMU user emulators, and package tests need network access to the
Termux repository. The GitHub workflow builds the helpers and runs this matrix
on direct Ubuntu runners.

`termux env create NAME` makes a separate mutable rootfs for one architecture.
Reflink-capable filesystems share unchanged data with copy-on-write; other
filesystems receive independent copies. `termux env snapshot NAME LABEL` saves
the rootfs and package database, and `restore` can recreate a deleted
environment from a retained snapshot. Environment runs and package operations
hold a per-environment lock so a restore cannot replace a rootfs in use. A
per-architecture apt archive cache is shared across these environments.
`termux env snapshot-delete NAME LABEL` removes one retained snapshot;
`termux env clean NAME` removes that environment and all its snapshots.
`termux env usage NAME` reports that environment and its snapshots;
`termux env usage` reports the base rootfs, all environments and snapshots, and
the shared apt cache for the selected architecture. Sizes are per tree and may
count reflink-shared data more than once.
`termux env snapshot NAME LABEL --keep N` prunes older snapshots after saving;
`termux env prune NAME --keep N` applies that retention rule on demand.
`termux env export NAME FILE` writes a compressed rootfs archive with the
architecture and base-rootfs identity. `termux env import FILE NAME` validates
and extracts the archive into a new environment; imports require host Python 3
and a usable rootfs for the archive architecture.
`termux cache trim --max-size SIZE` removes the oldest `.deb` archive files
until the selected architecture's shared apt cache reaches the requested soft
size limit. Cache usage and trimming share a lock with apt operations; this is
a cache cap, not a filesystem quota.

Shared storage is opt-in. `termux run --storage-dir HOST_DIR` exposes an
existing host directory at `/storage/emulated/0`, `/storage/self/primary`, and
`/sdcard`. `--storage-access read-only` prevents writes through those guest
bindings. The runtime does not change host ownership or permissions. This is a
directory bind for normal file operations; it does not implement Android's
FUSE storage layer, scoped-storage mediation, or permission service. If the
usual `~/storage/shared` Termux link exists, it resolves through the same
guest storage view. `proot/bin/termux-isolated` accepts `--storage-dir` and
`--storage-read-only` as well.

Isolation capabilities are applied by the selected backend. The PRoot backend
uses its network policy for `net`, switches to the rootfs without PRoot's
recommended host path binds for `fs`, and enables PRoot's process isolation
for `proc`. Cross-architecture `fs` mode also binds only the static QEMU
executable read-only. `--isolated=devices` provides a minimal device view and
omits host `/sys`; `--isolated=resources` enables PRoot resource controls.
`--isolated=namespaces` adds user, mount, and PID namespaces around PRoot,
automatically selects the rootfs and minimal device views, and fails with a
capability error if the host blocks those namespaces. Add `net` to also use a
network namespace. `termux doctor --json` reports whether these namespace
combinations passed their real mount/proc probes.
`--isolated=landlock` implies filesystem isolation and applies kernel Landlock
rules that allow writes only inside the selected rootfs and directories the
runtime explicitly exposes as writable. It limits writes but does not hide
readable host files, isolate networking, constrain signals, or cover every
device operation. `termux doctor --json` reports helper availability and the
Landlock ABI version supported by the host.
`--profile android` combines app UID 10001 and its PRoot ownership/permission
view, filesystem/process/device visibility controls, SysV IPC isolation, and
selected syscall restrictions. PRoot process filtering is incompatible with
32-bit ARMv7/i686 QEMU because QEMU needs host mappings from `/proc/self/maps`;
the runtime rejects explicit `--isolated=proc` for those targets and runs the
Android profile without PRoot's process filter. In that partial profile the
host process view stays visible; add `--isolated=namespaces` to isolate it with
a PID namespace when the host supports it. The Android profile uses PRoot's
full ptrace path instead of its seccomp fast path so the selected syscall
results are emulated consistently; this adds syscall overhead. The profile
also provides a read-only `getprop` catalog for API level, Android release,
and the selected CPU ABI; `--android-api-level` selects that compatibility
level (default 35). Unknown properties return empty, and property writes are
rejected. This is a command-line adapter, not Android's property service.
It does not recreate Binder, `Build.VERSION`, permission-controller APIs, APK
installation, or UI. Request
combinations with `--isolated=fs,net,proc,devices`; these controls reduce
exposure but do not create a complete security boundary.

See [`docs/COMPATIBILITY.md`](docs/COMPATIBILITY.md) for the behavior matrix
and the Android framework APIs that remain outside this runtime.

License: GPL-3.0-or-later for new components (consistent with the termux-packages
fork); the embedded PRoot remains GPL-2.0. See LICENSE.md at the repo root.
