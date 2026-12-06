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

Cross-architecture mode supports the Termux OCI targets `x86_64`, `aarch64`,
`arm` (including the `armv7` alias), and `i686`. It uses the host's QEMU user
emulator (`qemu-x86_64`, `qemu-aarch64`, `qemu-arm`, or `qemu-i386`) and the
PRoot binary. Install `qemu-user` on Linux or place the matching emulator in
`$TERMUX_RUNTIME_STORE/runtime/bin`. Run `termux setup --arch ARCH`, then
`termux run --arch ARCH -- COMMAND`; `termux install --arch ARCH PACKAGE`
performs apt operations inside that target. `termux doctor --arch ARCH` checks
that QEMU can actually start the selected Termux shell. Native host architecture
does not need QEMU. PRoot's legacy `-q` mode exposes the host at
`/host-rootfs`. Cross-architecture `--isolated=fs` requests PRoot's
`--qemu-no-host-root` mode, which requires a static QEMU executable without
`PT_INTERP` or `DT_NEEDED` entries; PRoot rejects dynamic emulators for this mode. This limits the
guest filesystem view but is not a complete security sandbox.

## Status (v0.1 vertical slice — all claims measured)

- [x] Genuine Termux vim 9.2: interactive PTY + SIGWINCH resize + vimrc + child
      processes + host-file editing (Milestone 1, 6/6 checks)
- [x] Genuine Termux bash/coreutils/python/git/openssl/sqlite workloads (Milestone 2)
- [x] Genuine apt against packages-cf.termux.dev incl. maintainer scripts (Milestone 3 groundwork)
- [x] Termux clang 21 + make compile→execute loop inside the runtime (Milestone 4 groundwork)
- [x] Cross-backend benchmarks (namespace vs PRoot vs native) with raw CSV
- [x] Host capability detection with exact blocker reporting (no fabricated success)
- [x] Cross-architecture rootfs selection and QEMU user-mode integration for
      AArch64, ARMv7, and i686 targets (AArch64 verified; see host seccomp note)
- [ ] Android fidelity profile (validate+report only in v0.1)
- [ ] Snapshot/restore, shared caches, reflink envs (store layout prepared)

Read `docs/ARCHITECTURE.md` for the evidence-based decision record,
`docs/EXPERIMENTS.md` for what was actually run, `docs/LIMITATIONS.md` for
what is explicitly not true yet.

## Build

```bash
bash build.sh          # builds termux-exec-ns + libuidshim.so (gcc, no root)
./termux setup         # provisions ~/.termux-runtime (49 MB download)
./termux doctor
```

On hosts without unprivileged user namespaces, build the PRoot fallback from
the repository root with `bash proot/scripts/build-native.sh --skip-package`.
The runtime finds the resulting `proot/src/proot` automatically. The PRoot
backend runs as the Termux app UID and supports package installs without
`sudo`. Use `termux install --backend proot <package>` to select it directly.
Setup copies the host CA bundle into the runtime so HTTPS verification remains
enabled when accessing repositories through the host's configured proxy.

Isolation capabilities are applied by the selected backend. The PRoot backend
uses its network policy for `net`, switches to the rootfs without PRoot's
recommended host path binds for `fs`, and enables PRoot's process isolation
for `proc`. Cross-architecture `fs` mode also binds only the static QEMU
executable read-only; `/proc`, `/dev`, and `/sys` still reflect the host.
Request combinations with
`--isolated=fs,net,proc`; process isolation selects PRoot automatically.

License: GPL-3.0-or-later for new components (consistent with the termux-packages
fork); the embedded PRoot remains GPL-2.0. See LICENSE.md at the repo root.
