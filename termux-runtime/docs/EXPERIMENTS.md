# Experiments log — reproducible results

Each experiment below was actually executed in the working session (Debian 13
x86_64 sandbox, kernel 5.10, no root). Scripts live in `tests/`. Nothing here
is projected or assumed; failures are reported as failures.

## Experiment A — completely native execution (direct Bionic exec, no namespaces)

- Genuine Termux `bash`: `ELF 64-bit LSB shared object, x86-64, interpreter
  /system/bin/linker64, for Android 24, built by NDK r29` (readelf-verified),
  `RUNPATH=/data/data/com.termux/files/usr/lib`.
- Kernel exec (`./bash`): **fails** — `cannot execute: required file not found`
  (PT_INTERP target absent on host).
- Explicit linker invocation (`linker64 <prog>`): **fails by design** — modern
  Bionic prints `This is ..., the helper program for dynamic executables.`
  and exits 0 without running the program (verified with LD_DEBUG, exit 0).
- Conclusion: rootless direct exec is impossible without binary rewriting
  (forbidden as default; would be a separate, explicitly-labelled strategy).
  Root variant: create `/system/bin/linker64` on host + bind prefix paths.
- Verdict: **BLOCKED (rootless), BY-DESIGN (linker), root-only variant possible.**

## Experiment C — unprivileged namespace backend

Full pass. Details and exact commands in `tests/exp_c_namespace.sh`,
`tests/exp_c2_apt.sh`, `tests/exp_c3_apt_rootmap.sh`:

- C1 native exec: genuine bionic bash 5.3.20, `uname -m` (Termux coreutils) OK.
- C2 absolute paths: `/data/data/com.termux/files/usr` + `/system/bin/linker64` OK.
- C4 shebangs: `#!/data/data/com.termux/files/usr/bin/sh` scripts executed by
  the kernel natively.
- C5 network: genuine Termux curl HTTPS/HTTP2 200 with host DNS (resolv.conf bind).
- C6/apt: `apt-get update` fetched 606 kB from packages-cf.termux.dev;
  `apt-get install vim` completed incl. maintainer scripts; later
  python/git/openssl-tool/sqlite/make/binutils/clang/cowsay installed.
- uid mapping: guest runs as ns-root on this sandbox (util-linux path);
  the C launcher maps guest to Termux app-uid 10001 on standard hosts
  (single-line uid_map rule), presenting Termux-faithful identity to apt.
- Mandatory runtime dependencies discovered: `/proc` must be visible
  (bionic aborts without `/proc/self/exe`); passwd entry for the namespace uid
  (vim/getpwuid); resolv.conf bind for DNS.

## Experiment D — existing PRoot backend

- Built natively: `proot/scripts/build-native.sh` with locally-compiled
  libtalloc 2.4.2 (no root, no system changes). Binary: proot-5.1.107.99-122,
  accelerators `process_vm=yes, seccomp_filter=yes`.
- ptrace verified available in sandbox (proot /bin/true).
- Same genuine binaries run under `proot -0 -R rootfs`: vim edit test PASS
  (M1.5). Measured overhead: see BENCHMARKS.md B4 (stat 18.7× vs ns backend).
- Verdict: **works; retained as fallback backend and isolation carrier.**

## Experiment F — termux-docker as provisioning source

- Pulled `termux/termux-docker:x86_64` via OCI registry API (anonymous),
  2 layers, 49 MB compressed → 139 MB rootfs. Docker never executed.
- Contents verified: `/system/bin/linker64` (x86-64 ELF), `/system/lib64/`
  bionic (libc, libm, libdl, ld-android…), complete Termux prefix with apt.
- Used directly as the runtime store rootfs. Re-import without Docker is
  proven by construction (this runtime's `termux setup`).
- `ghcr.io/leonisaurov/package-builder:latest` registry reachability: GHCR
  responded (auth required for anonymous manifest API); inspection of the
  image itself deferred to the CI phase (needs auth token).

## Experiment G — QEMU user-mode cross-arch

The runtime selects Termux OCI images by target architecture and invokes the
matching host QEMU user emulator through PRoot `-q`. Validated platform
manifests: `x86_64` (OCI `amd64`), `aarch64` (`arm64`), `arm` (`arm`), and
`i686` (`386`). The CLI accepts common aliases including `armv7` and `x86`.
QEMU is a host dependency; setup does not silently install host packages.
Cross-architecture execution requires PRoot. Legacy `-q` still exposes the
host root at `/host-rootfs`; the new `--qemu-no-host-root` mode is used for
`--isolated=fs` and accepts only QEMU executables without `PT_INTERP` or
`DT_NEEDED` entries. It binds
the emulator itself read-only at `/host-qemu` and switches the runtime to an
explicit rootfs without PRoot's recommended host path binds.

Runtime validation used `termux run --arch ARCH -- uname -m` for native x86_64
and AArch64 under QEMU. The expanded x86_64 and AArch64 PRoot integration runs
both pass on this x86_64 Cloud host. An AArch64 `tree` package was installed
from the target's Termux apt repository and ran under QEMU. The
AArch64 `--isolated=fs` run also passed, including checks for `/host-rootfs`
and a host-only sentinel file.
ARMv7 and i686 rootfs provisioning and manifest selection passed. This Cloud
host's seccomp policy returns `EPERM` for QEMU's required `personality(2)` call,
so local startup remains blocked here. The direct GitHub-hosted runner matrix
for ARMv7 and i686 has passed. The expanded workflow now also includes native
x86_64 and runs environment, apt-cache, snapshot, recovery, and isolation
regressions. In its first run, x86_64 and AArch64 passed. ARMv7 and i686 passed
package lifecycle, shared-cache, snapshot/restore, and dpkg recovery checks,
then exposed that PRoot's process-filtered `/proc/self/maps` prevents 32-bit
QEMU from reserving its guest address space. The runtime initially rejected
both `--isolated=proc` and `--profile android` for those two targets. The
corrected matrix (CI run 47611278418) passed all four architectures and
verified that behavior. The current revision keeps the Android profile's
identity, permission, device, and syscall behavior on ARMv7/i686 while leaving
the host process view visible; it rejects only an explicit PRoot process
filter. An optional PRoot wrapper now adds user, mount, PID, and (when
requested) network namespaces after probing host support. Runtime tests cover
the partial profile, syscall policy, namespaces, and storage cleanup.
CI run 47616673588 passed all four architectures. Its syscall checks exposed
and then verified the combined-flag refresh fix. Every hosted runner reported
unprivileged user/mount/PID namespaces unavailable, so the matrix confirms
fail-closed behavior; successful namespace creation still needs a host that
permits these namespaces.

## Milestones validated this session

| Milestone | Result |
|---|---|
| M1 vim (interactive PTY, resize SIGWINCH, vimrc sourcing, child procs, host-file edit, ELF identity) | **PASS** (6/6 checks) |
| M2 bash/coreutils/git/curl/openssl/sqlite/python + make workload | **PASS** (git commit, python compute+IO, openssl sha256, sqlite sum) |
| M3 package management (apt update/install/lifecycle scripts/alternatives) | **PASS** (x86_64 and AArch64 cover lifecycle and interrupted-transaction recovery) |
| M4 toolchain: clang+make compile→execute loop inside runtime | **PASS** (`built-by-termux-make`, binary runs in-runtime) |
| M5 cross-arch | Native x86_64 and AArch64 execution **PASS**; ARMv7/i686 direct-runner smoke matrix **PASS**; this host blocks 32-bit QEMU's `personality(2)` query |
| M6 isolated mode | **PASS** on x86_64, AArch64, ARMv7, and i686 in CI run 47616673588; x86_64 syscall policy, ARM32 partial profile, and namespace fail-closed checks passed; successful namespace creation remains untested on hosted runners |

## Environment store and Android compatibility (x86_64 and AArch64 integration PASS)

- `termux env create` creates an architecture-scoped independent rootfs using
  reflinks when available and full copies otherwise. Base and sibling
  environments remain unchanged when one environment is modified.
- `snapshot` includes the complete rootfs and dpkg state. `restore` stages and
  atomically swaps the tree with rollback; retained snapshots can recreate a
  deleted environment. Named environment runs and package operations hold a
  lock for their lifetime.
- `env snapshot-delete`, `env clean`, and `env usage` now cover explicit
  snapshot removal, named environment plus snapshot cleanup, and per-tree size
  reporting. The updated fixture tests pass locally and preserve sibling
  environments, the base rootfs, and the shared apt cache. Reported `du` sizes
  may count shared reflink extents in multiple rows.
- `apt` and `install` bind a shared `.deb` archive cache scoped by target
  architecture. The CI regression downloads an archive in one environment and
  checks that `apt clean` from a sibling clears that same cache.
- `--profile android` is a limited PRoot behavior profile: app UID 10001,
  app-owned file visibility/mode checks, hidden workspace, minimal devices,
  SysV IPC isolation, and selected kernel syscall restrictions. It
  does not implement Android framework APIs, APK installation, or graphical
  rendering. The prior x86_64 PRoot and AArch64 QEMU profile assertions passed
  in run 47611278418. CI run 47616673588 also passed x86_64 syscall-error
  assertions and ARMv7/i686 profile checks. The profile uses PRoot's full
  ptrace path to keep those syscall results consistent under hosted runner
  policies. On ARMv7/i686, PRoot process filtering is omitted so QEMU can read
  `/proc/self/maps`; host process visibility remains unless the new PID
  namespace option is supported and requested. Hosted runners currently block
  user namespaces, so namespace success remains to be checked elsewhere.

## Rootless PRoot follow-up

On a sandbox host with unprivileged user namespaces disabled and no sudo,
`termux doctor --json` selected the PRoot backend. Running as the Termux UID
(`10001`) through PRoot allowed apt to update its signed package index and
install Vim 9.2 without host root privileges. The HTTPS proxy presented a CA
not present in the OCI rootfs, so runtime setup imports the host CA bundle and
keeps TLS verification enabled. PRoot handles the `fs`, `net`, and `proc`
isolation options directly. The same fallback completed the Python, Git,
OpenSSL, SQLite, and Make workloads, then used Termux clang 21 to build and run
a Bionic executable in the rootfs. A local `.deb` also installed through the
runtime CLI.

## Additional runtime controls (local verification, 2026-12-06)

- `tests/test_env_store.sh` passed on x86_64. It covers snapshot retention,
  explicit pruning, archive export/import, path-traversal archive rejection,
  cache trimming by age/size, and refusal to trim while the shared cache lock
  is held.
- `tests/test_qemu_matrix.sh x86_64` passed on this Cloud host. It verified the
  shared directory through `/storage/emulated/0`, `/storage/self/primary`, and
  `/sdcard`, including read-only enforcement; the Android profile's `getprop`
  API/release/ABI values and rejected writes; and Landlock's fail-closed result.
- The runtime helper build completed. `termux doctor` reported Landlock
  unavailable on this host, so its confinement success path was not exercised
  locally. GitHub CI initially exposed invalid directory-only rights on device
  file rules; after narrowing rules by path type, run `47624515013` passed the
  Landlock success path with rootfs writes, explicit writable storage, and
  read-only storage enforcement.
- Namespace support also remains unavailable here. The matrix checks the
  fail-closed error path and retains conditional assertions for successful
  user/mount/PID and network namespace runs on a capable host.

The updated workflow passed run `47624515013`: it runs the store regressions
once and the runtime matrix on x86_64, AArch64, ARMv7, and i686. The run checked
storage aliases and read-only enforcement, Android API/release/ABI properties,
package and snapshot lifecycle, and Landlock on x86_64. All four hosted runners
still reject user/mount/PID/network namespaces, so only their fail-closed path
is verified.

## Bionic LIBC_R compatibility (local verification, 2026-12-06)

The Termux OCI rootfs ships Android 9 Bionic (`LIBC_N/O/P` version nodes only),
while current Termux packages reference libc symbols that Bionic exports under
`LIBC_R` since Android 11. Installing `julia_1.12.6_aarch64.deb` into the
AArch64 rootfs failed to load:

```
CANNOT LINK EXECUTABLE "julia": cannot locate symbol "_Unwind_GetRegionStart"
```

`readelf` showed the references across the installed packages: the five
`_Unwind_*` entry points, `__register_frame`, `__deregister_frame`, and
`memfd_create`, all at `LIBC_R`. `scripts/build-bionic-compat.sh` builds
`src/libbionic-compat-<arch>.so` from the NDK's LLVM libunwind (`--whole-archive`
with hidden symbols renamed to `__bcompat_*`) plus a syscall-based
`memfd_create`, exported through `src/bionic-compat.map`. `termux setup`
installs it in the prefix and the runtime preloads it for guest commands.

Verified on this host:

- `termux run --arch aarch64 -- julia --version` -> `julia version 1.12.6`
  (proot + QEMU, automatic preload).
- `termux run --arch aarch64 -- julia -e 'println(sum(1:10)); try error("boom")
  catch e; println("caught: ", e) end'` -> `55`, `caught: ErrorException("boom")`
  (the unwinder is functional, not a stub).
- A probe linked against the API 30 libc stub with an undefined
  `_Unwind_GetRegionStart@LIBC_R` and `-z now` printed `probe-ok` under the
  x86_64 ns backend, and the same probe fails to load without the shim.
- `bash`, `apt-get`, and `dpkg` behaved normally with the shim preloaded.

Julia's loader also resolves system `libm.so` next to its own libraries; the
old linker cannot satisfy that lookup through `RTLD_NOLOAD`, so
`termux setup` links `$PREFIX/lib/julia/libm.so` to the rootfs `libm.so`.

CI coverage: the workflow builds the four shims plus a LIBC_R probe per
architecture with the runner's NDK, and `tests/test_qemu_matrix.sh` runs the
probe inside each matrix guest (x86_64, AArch64, ARMv7, i686). The probe must
print `probe-ok` with the shim and fail with `cannot locate symbol
"_Unwind_GetRegionStart"` when the shim is moved away. The GitHub run is
pending; local runs passed on x86_64 (ns) and AArch64 (proot + QEMU), and the
ARMv7/i686 shims and probes build cleanly but have no local 32-bit rootfs to
execute against.

## Namespace launcher fast path (local verification, 2026-12-06)

Per-invocation latency of `termux run ... -- true` on this x86_64 host,
20 runs per sample, interleaved samples:

| Path | Time |
|---|---:|
| `--backend proot` | ~62 ms |
| `--backend ns` through util-linux `unshare` + bash prep | ~53 ms |
| `--backend ns` through the C launcher (`termux-exec-ns`) | ~34 ms |

The launcher alone takes ~8 ms vs ~54 ms for the unshare path. It performs
unshare, uid/gid maps, mounts, chroot and exec in one process instead of
forking `mount` seven times plus `bash`, `chroot` and `env`.

The launcher had never worked: it read `getuid()` after
`unshare(CLONE_NEWUSER)`, where the uid is unmapped and reports nobody
(65534), so the kernel rejected the `uid_map` write. It now captures the host
ids before unshare, maps guest root with `--root-id` (the default runtime path)
or the Termux app uid 10001 (the Android-faithful mode), searches PATH, and
exits 125 on failure so the CLI falls back to the unshare path. Storage binds
and the shared apt cache are handled by the launcher too; unshare remains only
as the fallback when the launcher is blocked.

The ns prep also skips its per-run `mkdir`/`touch` when the mount targets
already exist, and the guest bash wrapper became the guest `env`, so the host
loader no longer reports the guest-only shim path. The full x86_64 matrix
passed with the fast path.

## Native 32-bit Termux on a 64-bit kernel (local verification, 2026-12-06)

The i686 rootfs can run directly on an x86_64 host (IA32 compat) instead of
QEMU, which matters for heavy native builds such as Julia, whose build does not
cross-compile normally. Two obstacles were found and fixed:

- 32-bit Bionic refuses PIDs above 65535. `termux-exec-ns --pid-ns` unshares a
  PID namespace and forks, so the guest is PID 1; a fresh procfs is mounted
  for the namespace's own /proc view.
- The ns package path preloads a uid shim, and the host-built one is 64-bit.
  `scripts/build-bionic-compat.sh` also builds `libuidshim-<arch>.so` per ABI
  from the NDK, and setup installs the matching one into each rootfs.

Verified on this x86_64 host with the i686 rootfs (no QEMU):

- `termux run --arch i686 --backend ns -- uname -m` -> `i686`.
- `bash -c 'echo pid=$$; cat /proc/self/status'` -> PID 1 in the guest.
- `termux apt --arch i686 --backend ns update` and
  `... install -y tree` complete; `tree --version` prints `tree v2.3.2`.
  (Package lists need an initial `apt update`.)

The probe runs a real guest binary and the runtime fails with an actionable
error when it does not work, instead of silently falling back to QEMU.

## Native ABI under PRoot (local verification, 2026-12-06)

PRoot does not emulate instructions; it translates syscalls.  When the kernel
itself can execute the guest ELF (IA32 on x86_64, AArch32 on aarch64), a 32-bit
Termux rootfs runs under PRoot at native speed with no QEMU.  Verified here
with the i686 rootfs inside a PID namespace (32-bit Bionic rejects
PIDs > 65535, and this host has large PIDs):

- `proot -R rootfs-i686 uname -m` -> `i686`.
- `proot -i 10001:10001 -R rootfs-i686 apt-get -s install vim` completes.

The runtime now probes this (`doctor` reports `abi_native`) and skips QEMU when
it works; `termux run|install|apt` use PRoot directly.  The probe is skipped
immediately when the shell PID already exceeds 65535, and only negative
results are cached in `$STORE/metadata/native-abi-<arch>` (remove it to
re-probe).  On GitHub's hosted runners, user namespaces are blocked by the
Ubuntu AppArmor policy (`uid_map` writes fail), so PRoot plus this probe is the
best available path for 32-bit targets; ARMv7 on x86_64 still needs QEMU
because the kernel cannot run ARM code.
