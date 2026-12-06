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
./termux run -- vim main.c      genuine Termux vim editing host files
./termux run -- clang a.c -o a  genuine Termux toolchain build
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
extension set from proot-termux) · `native` (root-only direct exec) · `qemu`
(AArch64, pending).

## Status (v0.1 vertical slice — all claims measured)

- [x] Genuine Termux vim 9.2: interactive PTY + SIGWINCH resize + vimrc + child
      processes + host-file editing (Milestone 1, 6/6 checks)
- [x] Genuine Termux bash/coreutils/python/git/openssl/sqlite workloads (Milestone 2)
- [x] Genuine apt against packages-cf.termux.dev incl. maintainer scripts (Milestone 3 groundwork)
- [x] Termux clang 21 + make compile→execute loop inside the runtime (Milestone 4 groundwork)
- [x] Cross-backend benchmarks (namespace vs PRoot vs native) with raw CSV
- [x] Host capability detection with exact blocker reporting (no fabricated success)
- [ ] AArch64 via QEMU (Milestone 5)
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
uses its network policy for `net`, hides the host workspace bind for `fs`,
and enables PRoot's process isolation for `proc`. Request combinations with
`--isolated=fs,net,proc`; process isolation selects PRoot automatically.

License: GPL-3.0-or-later for new components (consistent with the termux-packages
fork); the embedded PRoot remains GPL-2.0. See LICENSE.md at the repo root.
