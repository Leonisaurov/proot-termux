---
name: termux-runtime
description: Use and extend this repository's Termux runtime on Linux. Apply when provisioning Termux OCI rootfs images, running or debugging Termux packages, selecting ns/PRoot/native/QEMU backends, working on Android compatibility profiles, isolation, package lifecycle tests, or runtime store/environment management.
---

# Termux Runtime Skill

Use this skill for `termux-runtime/`, its CLI, rootfs store, Android compatibility adapters, and runtime tests. The product runs genuine Termux/Bionic binaries and packages on Linux. It does not reproduce the Termux Android app, APK installation, or Android UI/rendering.

## Read before changing behavior

1. Read the repository `AGENTS.md` and `termux-runtime/README.md`.
2. For architecture or host-kernel questions, read `termux-runtime/docs/ARCHITECTURE.md` and `docs/LIMITATIONS.md`.
3. Check `docs/EXPERIMENTS.md` and the current CI workflow before repeating a test or making a compatibility claim. Historical experiments can lag behind CI results.
4. Inspect `termux-runtime/termux` and the test scripts for the current CLI and implementation. Do not infer support from a planned directory or an old milestone table.

Keep the integration policy in `termux-runtime`; keep generic path translation, ptrace, QEMU integration, and reusable isolation mechanisms in PRoot. Do not make PRoot depend on Termux-specific paths or policy.

## Host and guest paths

Treat these as separate namespaces:

| Context | Typical paths |
|---|---|
| Host | repository checkout, `TERMUX_RUNTIME_STORE`, `TMPDIR`, host QEMU and PRoot executables |
| Termux guest | `$PREFIX` (normally `/data/data/com.termux/files/usr`), `$HOME` (`/data/data/com.termux/files/home`), `/system/bin/linker[64]` |
| Ordinary Linux rootfs guest | `/usr`, `/bin`, `/etc`, `/home` |

- `TERMUX_RUNTIME_STORE` selects the host-side store; by default it is `$HOME/.termux-runtime`.
- Keep temporary files under the caller's writable `$TMPDIR` and runtime state under the chosen store. Do not hardcode a host `/tmp` in reusable scripts.
- For PRoot runs, `PROOT_TMP_DIR` is host-side scratch storage. The launcher points it inside the selected rootfs at `$PREFIX/tmp` so native Bionic execution can use PRoot's loader without exposing host `/tmp` in filesystem-isolated mode.
- Termux absolute paths under `/data/data/com.termux` are guest paths. Do not use them as host file paths.
- Local `.deb` inputs must be under the current workspace; the launcher translates them to `/host/...` for the guest.
- Provisioning adapts the rootfs copy (for example passwd/resolver files and a uid shim); it does not rewrite genuine Termux binaries.

## Preflight and backend choice

Run capability discovery before changing code or installing packages:

```bash
uname -m
command -v unshare proot qemu-aarch64 qemu-arm qemu-i386 qemu-x86_64
df -h "${TMPDIR:-/tmp}" "$HOME"
./termux doctor --json
./termux doctor --arch aarch64 --json
```

Use `termux doctor --arch ARCH` as the source of truth for the selected backend and exact blockers. Do not equate an emulator file being present with the target actually starting.

- `auto` selects the namespace backend (`ns`) when unprivileged user namespaces work, otherwise PRoot when ptrace is available.
- Cross-architecture execution selects PRoot plus the matching host QEMU user emulator. The host must permit QEMU's required syscalls; ARMv7/i686 can fail under restrictive seccomp policies even when QEMU is installed.
- `native` directly executes Bionic binaries and is only viable when the host already provides the target's `/system/bin/linker[64]`. It cannot enforce filesystem or network isolation.
- `ns` executes Bionic natively inside user/mount namespaces, when permitted by the host kernel and container policy.
- `proot` is the fallback for hosts without usable user namespaces and the carrier for PRoot-only isolation features. It requires a built PRoot binary.
- Do not install host dependencies implicitly. Explain when `qemu-user`, PRoot, compiler tools, or namespace support must be supplied by the host.

Provision one rootfs per target before running it:

```bash
./termux setup
./termux setup --arch aarch64
./termux setup --arch armv7
./termux doctor --arch armv7
./termux run --arch armv7 -- uname -m
```

The setup command selects the genuine Termux OCI platform and verifies the OCI config and layer digests. It downloads layers directly; Docker is not required. Check `termux --help` for the current supported architecture aliases.

## Run commands and manage packages

Prefer the runtime CLI over handwritten chroot/PRoot commands so backend selection, environment variables, UID mapping, paths, and QEMU setup stay consistent:

```bash
./termux shell
./termux run -- bash -lc 'printf "%s\\n" "$PREFIX"'
./termux run --backend proot -- clang hello.c -o hello
./termux install ripgrep
./termux install --arch aarch64 --backend proot tree
```

- `termux install PKG...` uses the real Termux apt repository and installs packages into the selected rootfs. Check whether a requested operation is supported by `install`; do not assume it is a general `apt` passthrough.
- Local `.deb` installation accepts files under the current workspace; package operations use `dpkg -i` for those files.
- A successful `apt update` or single package install does not prove package lifecycle completeness. For package-management changes, cover update, install, upgrade/reinstall, remove/purge, maintainer scripts, and recovery from interrupted transactions where relevant.
- Preserve repository signatures and TLS verification. The runtime copies a usable host CA bundle when provisioning; do not turn off certificate checks to work around proxy problems.

## Isolation and Android compatibility

The CLI exposes granular `--isolated=fs,net,proc,devices,resources,namespaces,landlock` capabilities, explicit host shared-storage binds, and `--cpu-limit`, `--mem-limit`, `--fd-limit`, and `--proc-limit` PRoot controls. Confirm behavior in the selected backend rather than treating a flag as a universal sandbox:

- `fs` removes the host workspace bind. In PRoot it uses an explicit rootfs instead of convenience `-R` binds; cross-arch mode additionally uses PRoot's loader-free `--qemu-no-host-root` mode.
- `net` uses an unshared network namespace in the namespace backend or PRoot's network-deny policy.
- `proc` selects PRoot's combined process and ptrace isolation.
- `namespaces` wraps PRoot in unprivileged user, mount, and PID namespaces, mounts a new `/proc` in that PID namespace, and implies filesystem plus minimal-device views. `net` combined with `namespaces` adds a network namespace. These requests fail if the exact namespace/mount probe fails; `doctor --json` reports both combinations.
- `landlock` implies filesystem isolation and restricts host writes to the rootfs plus explicit writable binds. It does not limit reads, networking, signals, or all device operations. Require the built helper and a successful `doctor --json` capability result; describe it as write confinement, not a complete security boundary.
- `--storage-dir HOST_DIR` explicitly maps an existing host directory to `/storage/emulated/0`, `/storage/self/primary`, and `/sdcard`; `--storage-access read-only` restricts those PRoot binds. Never chmod/chown the selected host tree. This is not Android FUSE/scoped storage. The simpler `proot/bin/termux-isolated` wrapper supports `--storage-dir` and `--storage-read-only`.
- `devices` hides host `/sys` and exposes only null, zero, full, random, urandom, tty, and pts devices.
- `resources` selects PRoot's resource extension. CPU affinity, memory, fd, and process limits have distinct host/guest effects; read PRoot's option docs before promising a quota.
- The default path exposes host `/proc`, `/dev`, and `/sys`. `fs` limits visible host paths, and `devices` narrows device/sysfs visibility; neither isolates the host kernel or forms a complete security boundary.
- PRoot's `--qemu-no-host-root` requires a static QEMU executable without `PT_INTERP` or `DT_NEEDED` entries. Dynamic QEMU is rejected in this mode.

`--profile android` is a limited PRoot behavior profile: it runs with app UID 10001, hides the host workspace, filters the process view where PRoot filtering works with the selected architecture, exposes the minimal device set, isolates SysV IPC, and applies selected syscall restrictions (swap, BPF, perf, and handle). It uses PRoot's full ptrace path instead of the seccomp fast path to apply those syscall results consistently, with additional syscall overhead. On ARMv7/i686 QEMU, PRoot process filtering is disabled so QEMU can read host `/proc/self/maps`; the host process view is visible unless the caller also requests `--isolated=namespaces` and the host permits it. PRoot's ID translation and permission emulation are useful for selected permission behavior, but the profile is not a general Android permission manager. Its `getprop` shim is read-only and reports only SDK level, mapped release, and selected ABI properties; API level defaults to 35 and `--android-api-level` accepts 24–36. This is not the Android property service, Binder, or `Build.VERSION`. The selected storage directory is still an ordinary host bind with host permissions. The runtime does not recreate Android framework APIs, APK installation, graphical rendering, the Termux Android application, or Android itself. Before claiming an Android behavior is emulated, verify the current profile implementation and add a test that demonstrates it. Keep Android policy in the runtime adapter; add a PRoot core feature only when it is generic and useful outside Termux too.

PRoot process isolation filters `/proc/self/maps`; 32-bit QEMU needs those host mappings to reserve its guest address space. Therefore explicit `--isolated=proc` is rejected for ARMv7/i686 QEMU targets with an actionable error. Keep ordinary package/runtime operations and independent isolation controls available; do not work around the conflict by hiding the QEMU failure.

## Runtime store and environments

The runtime store contains native and additional architecture rootfs images plus runtime binaries/libraries. Named environments provide create/list/snapshot/snapshots/restore/delete commands:

```bash
./termux env create work --arch aarch64
./termux env snapshot work before-upgrade --arch aarch64
./termux apt --arch aarch64 --env work upgrade -y
./termux env restore work before-upgrade --arch aarch64
./termux env delete work --arch aarch64
./termux env snapshot-delete work before-upgrade --arch aarch64
./termux env usage work --arch aarch64
./termux env clean work --arch aarch64
```

Creation and snapshots use `cp -a --reflink=auto`; supported filesystems share unchanged blocks, with independent full copies as fallback. Mutable files are not hardlinked. Snapshots include the package database and can recreate an environment after deletion. Restore stages beside the target and swaps directory names with rollback. A named environment's `run`, `install`, `apt`, `doctor`, snapshot/restore/delete, and clean operations use a per-environment lock; a guest process holds it until exit. Each architecture has one shared apt `.deb` archive directory, and `apt clean` intentionally clears that cache. `env snapshot-delete` removes one retained snapshot; `env clean` removes a named environment and all of its snapshots; `env prune --keep N` retains the newest N by timestamp. `env export` and `env import` transfer rootfs plus architecture/base identity; imports use a path-safe Python extractor and require Python 3. `cache trim --max-size SIZE` deletes oldest `.deb` files to a soft byte cap under a per-architecture cache lock. `env usage` reports per-tree sizes, which can count reflink-shared blocks more than once. These controls are retention and cleanup policies, not hard quotas. Preserve these semantics in disk-usage and concurrency claims. For environment/snapshot extensions, define:

- whether packages and mutable user data are included;
- copy-on-write/reflink behavior and a safe fallback;
- atomic create/restore semantics and interruption recovery;
- disk usage, cleanup, locking, and rootfs-version identity;
- whether caches are immutable/shared or writable per environment.

Test that restoring a snapshot restores both package database and filesystem state, and that deleting an environment cannot remove another environment's data or the base rootfs.

## Tests and CI

Choose the smallest test that exercises the changed layer, then the integration matrix:

```bash
bash -n ./termux
bash ./tests/test_env_store.sh
bash ./tests/exp_c_namespace.sh
bash ./tests/exp_c2_apt.sh
bash ./tests/exp_c3_apt_rootmap.sh
bash ./tests/test_qemu_matrix.sh ARCH
```

Run test scripts from `termux-runtime/` unless they document another working directory. The live direct-runner workflow covers native x86_64 and QEMU AArch64, ARMv7, and i686; direct hosted runners avoid container seccomp policies that may block 32-bit QEMU's `personality(2)`.

For Android-profile work, add focused host-vs-guest tests for each promised permission/API/kernel behavior, including API-level, ABI, unknown-key, and setter behavior for the `getprop` shim. Test both `ns` and PRoot where applicable; a result from one backend must not be generalized to the others. For isolation changes, include a host sentinel and verify the intended pseudo-filesystem and network behavior as well as the hidden path. `test_qemu_matrix.sh` covers architecture-specific runtime behavior, while `test_env_store.sh` covers safe archive transfer, retention, pruning, and cache locking.

## Troubleshooting

1. Capture `termux doctor --json`, host architecture, requested target, selected backend, and the full failing command/output.
2. Classify the blocker before editing: missing rootfs, missing emulator, `personality(2)`/seccomp, namespace/uid-map policy, ptrace availability, network/TLS, package repository, or guest path mismatch.
3. Reproduce with the smallest command (`uname -m`, then one package operation); do not change PRoot, runtime policy, and CI together without evidence.
4. Keep `$TERMUX_RUNTIME_STORE`, guest `$TMPDIR`, and host `$TMPDIR` distinct. Preserve proxy variables when needed; run `env -i` only when setting the required host/guest environment explicitly.
5. Update README, limitations, experiments, and CI when new coverage changes a compatibility claim.

