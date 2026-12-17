# Termux Runtime

**A lightweight, high-performance Android compatibility layer that runs genuine
Termux binaries, packages, Termux Nix and development tools on ordinary Linux —
without Android, without Docker, and without a mandatory VM or daemon.**

Conceptually similar to Proton: implement the compatibility pieces applications
need, let them use the host kernel directly when possible, and never present a
lower-fidelity fallback as equivalent to a stronger one.

## What problem it solves

Termux binaries are Bionic ELFs whose interpreter is `/system/bin/linker64` and
whose prefix is `/data/data/com.termux/files/usr`. A normal Linux host cannot
execute them directly. Termux Runtime provisions that environment and provides
selectable backends, from an almost-native namespace launch to a small QEMU
microVM with real kernel SELinux enforcing. It is not an Android emulator, does
not implement Binder/Activities/UI, and does not try to reproduce Android as a
whole.

## Why not "just PRoot"?

Conventional PRoot translates every syscall with ptrace. It is portable and
works without privileges, and this repository still ships that PRoot engine as
the `proot` backend and for `proot-termux` packaging. Termux Runtime adds:

- a **fast default backend** (unprivileged user+mount namespaces) where the
  kernel loads the Termux linker directly; steady-state `stat`/`read` stays
  close to native and PRoot's per-syscall cost is not paid;
- versioned **Android seccomp profiles**, app identity/filesystem/getprop
  emulation, and optional **SELinux contextual simulation** (TRCX/1 tables,
  TRDC/1 decisions, Bionic libselinux shim) without a VM;
- an optional **microVM backend** with an independent Linux 6.6 kernel, AOSP
  SELinux policy enforced from boot, per-inode ext4 labels, guest seccomp,
  writable overlay/persistence, optional networking and interactive PTY;
- honest differential testing against a documented physical Android reference,
  plus libsepol policy evaluation and reproducible CI.

## Release

Stable release `proot-5.1.107.99-127` publishes the `proot` aarch64 package
and the `termux-runtime-0.2.0.tar.gz` source bundle with `SHA256SUMS`:
<https://github.com/Leonisaurov/proot-termux/releases/tag/proot-5.1.107.99-127>.
Extract the bundle, run `bash termux-runtime/build.sh`, then
`./termux doctor` and `./termux setup` as below.

## Requirements

- Linux x86_64 or aarch64 (other guest architectures use QEMU user mode on
  x86_64/aarch64 hosts).
- Bash, Python 3, a C compiler with `libtalloc-dev` (for the PRoot fallback),
  `jq`, `curl`, `ca-certificates`, `xz-utils`.
- Optional: Android NDK for the Bionic compatibility/simulated libselinux
  shims; `e2fsprogs`/`fakeroot`/`qemu-system-*`/`qemu-img` for the microVM;
  `qemu-user` for cross-architecture guests.
- No root and no host security changes are required.

## Install and first run

```bash
cd termux-runtime
bash build.sh                         # ns launcher, seccomp helper, landlock, context resolver
./termux doctor                       # host capability audit + selected default backend
./termux setup                        # provision genuine Termux x86_64 rootfs (OCI pull)
./termux run -- uname -a              # fast native backend by default
./termux run --profile android --fidelity fast -- bash -c 'id -u; getprop ro.build.version.sdk'
./termux run --profile android --fidelity fast --selinux simulated -- sh -c 'ln a b'
```

Useful commands:

```bash
./termux setup --arch aarch64                    # provision another architecture
./termux shell [--profile android --fidelity microvm]   # interactive shell
./termux install ripgrep                         # apt/dpkg inside the rootfs
./termux env create work                         # isolated mutable environment
./termux env snapshot work pre-upgrade
./termux env restore work pre-upgrade
./termux env usage --arch aarch64
./termux env clean work --arch aarch64
./termux update                                  # refresh helpers/policy packs/shims
./termux uninstall --yes                         # remove ~/.termux-runtime (explicit)
```

`termux doctor --json` is machine-readable and reports whether user namespaces,
PRoot, Landlock, seccomp packs, SELinux tables/evaluator, microVM image/KVM and
`qemu-img` are available. Missing capabilities are reported as blockers or
`HOST_LIMITATION`; explicitly requested higher fidelity fails closed and never
silently downgrades.

## Backends

| Backend | Command | What it does | Use when |
|---|---|---|---|
| **Fast (ns)** — default | `termux run -- CMD` | Unprivileged user+mount namespace, chroot, native Bionic execution; no ptrace, no daemon. | Ordinary Termux workloads on hosts with user namespaces. |
| **Android fast** | `--profile android --fidelity fast` | Fast backend + TRBP seccomp app profile + app uid 10001 + minimal devices + filesystem isolation + read-only `getprop`. | Fast Android-compatible CLI behavior without VM/PRoot cost. |
| **Android fast + SELinux sim** | `... --selinux simulated` | Adds seccomp hardlink approximation, TRCX/1 label resolution, TRDC/1 decisions and a Bionic libselinux shim (simulation only, never kernel enforcement). | User-space compatibility with SELinux-aware tools; not a security boundary. |
| **PRoot hybrid** | `--profile android` (default for the Android profile when `--fidelity` is omitted) or `--backend proot` | Existing ptrace PRoot engine with extension set, app identity/device/process filtering and read-only getprop. Also fallback on hosts without user namespaces and carrier for QEMU user-mode cross-arch. | Hosts without user namespaces, stronger process filtering, or legacy PRoot behavior. Does not enforce seccomp/SELinux packs (`UNSUPPORTED` in differential tests). |
| **MicroVM (max fidelity)** | `--profile android --fidelity microvm` or `termux microvm run ...` | QEMU x86_64/aarch64 boot of a pinned Linux 6.6 kernel with AOSP SELinux policy enforcing from boot, `untrusted_app_27`, per-inode ext4 labels, guest seccomp, writable overlay, optional persistence/network, interactive PTY. | Real kernel SELinux boundary and max Android fidelity; requires image + QEMU/KVM (TCG functional fallback is labelled `HOST_LIMITATION`). |
| Native (optional) | `--backend native` | Direct host kernel exec when `/system/bin/linker64` is provisioned (root/special host). | Testing only; not the default. |

The general default is the fast namespace backend whenever the host permits it.
The Android compatibility profile keeps PRoot hybrid as its default because it
provides process/device filtering not duplicated by the fast profile; select
`--fidelity fast` explicitly for the lightweight Android path or
`--fidelity microvm` for kernel-enforced SELinux. Explicitly requested
`--fidelity kernel` is unavailable and fails closed.

## MicroVM quick start

A prebuilt image can be supplied via `TERMUX_MICROVM_IMAGE` or installed under
`$TERMUX_RUNTIME_STORE/microvm/<arch>`; the labeled ext4 rootfs image is built
once from the provisioned rootfs and cached (pass
`TERMUX_MICROVM_ROOTFS_IMAGE=FILE` or `--rootfs-image FILE` explicitly if
desired).

```bash
export TERMUX_MICROVM_IMAGE=/path/to/microvm-image   # bzImage/Image + initrd.gz
./termux microvm status
./termux microvm test --image "$TERMUX_MICROVM_IMAGE" --timeout 180
./termux run --profile android --fidelity microvm -- bash -c 'id -u; echo real-selinux'
./termux shell --profile android --fidelity microvm    # interactive PTY automatically
# optional persistence across runs (ephemeral by default)
./termux run --profile android --fidelity microvm --persistent-overlay "$HOME/trvm-overlay.qcow2" -- bash
./termux run --profile android --fidelity microvm --network -- bash -c 'curl -fsSI https://example.com | head -1'
```

- **PTY**: when stdin/stdout are TTYs (or `--pty`), the guest gets a real PTY
  pair via devpts/`TIOCSCTTY`; host `SIGWINCH` is forwarded as a resize marker
  and Ctrl+C/Ctrl+D/job control are handled by the guest line discipline.
  Non-TTY callers keep the byte-exact file-based stdio path.
- **Rootfs**: an ephemeral qcow2 copy-on-write overlay makes the rootfs
  writable without modifying the base image; `--persistent-overlay FILE`
  keeps selected state. Without `qemu-img`, exec reports `writable_rootfs=false`
  and falls back read-only (never silently claimed writable).
- **Nix**: the M13 bootstrap and full functional suite (flake registry,
  search/show/build/profile add/remove/rollback, shell, signed binary cache,
  `pkg` lifecycle, generations) run inside the microVM backend in CI; see
  `docs/NIX_ENVIRONMENT.md`.
- **Limits**: no QEMU RAM snapshot or resident pool (ephemeral default,
  persistence only via overlay); file-mode stdio (non-TTY) delivers after
  completion; aarch64 CI is TCG-functional only.

## Termux Nix

Termux Nix is a first-class consumer. The pinned M13 bootstrap is verified by
SHA-256 and signed manifest before extraction:

```bash
# Components from https://github.com/Leonisaurov/termux-nix (pinned commit)
./termux env create termux-nix --arch x86_64
python3 scripts/prepare-nix-rootfs.py \
  --base-rootfs "$HOME/.termux-runtime/rootfs" \
  --bootstrap bootstrap-x86_64.tar.gz \
  --out "$HOME/.termux-runtime/envs/x86_64/termux-nix/rootfs" \
  --termux-nix-repo /path/to/termux-nix
./termux run --env termux-nix --backend proot -- nix --version
bash tests/test_nix_runtime.sh --env termux-nix --backend proot \
  --termux-nix-repo /path/to/termux-nix --out nix-report.json
```

The suite validates `nix eval`, local store operations, flake registry
(`nix search termux`, `nix flake show termux`), signed-cache reuse
(`nix build termux#hello`, `nix shell termux#hello`), disposable profile
add/remove/rollback, and `pkg` update/install/run/info/files/upgrade/remove/
rollback/clean generations. The independent CI workflow verifies M13 in the
PRoot environment and the microVM workflow verifies the same suite inside the
microVM backend, including signed substituter configuration. Physical-device
M11 validation is documented as non-destructive; the owner's profile is never
modified by tests.

## Android compatibility and fidelity

| Layer | Classification | Notes |
|---|---|---|
| Physical Android 13 reference (aarch64, API 33, targetSdk 28, kernel 4.19.113) | `VERIFIED_DEVICE` | TX inside the real Termux app process; raw probe 24/24, TRCX context/label matches exact; identifiers not published. |
| MicroVM kernel SELinux enforcing | `VERIFIED_KERNEL` | Linux 6.6 + AOSP 13 policy; `enforce_boot=1`, `untrusted_app_27`, per-inode labels, hardlink EACCES; matches device except documented kernel-version values (`close_range`, `membarrier`, `renameat2`); vendor `pidfd_open` backport is recorded separately from generic 4.19. |
| Fast `--selinux simulated` + TRCX/TRDC | `VERIFIED_SIMULATION` | User-space only; TRDC `EACCES`/`EOPNOTSUPP`; offline label resolution works where a physical app cannot read `/system/etc/selinux`; never a kernel boundary. |
| libsepol AOSP 13/14 policy evaluator | `POLICY_EVALUATED` | Authentic AOSP platform + generic vendor policies; context/decision cross-checked against TRDC. |
| Hybrid PRoot | `APPROXIMATE` / `UNSUPPORTED` for seccomp/SELinux packs | Ptrace translation, app identity, proc/devices; no seccomp/SELinux pack enforcement (known gap). |
| TCG CI / restricted runners | `HOST_LIMITATION` | Functional only; no KVM performance claims. |
| Missing Nix/device/host capability | `NOT_TESTED` / `NOT_APPLICABLE` | Never counted as PASS. |

Details: `docs/ANDROID_COMPAT_ENGINE.md`, `docs/DIFFERENTIAL_TESTS.md`,
`docs/SELINUX_CONTEXT_RESOLUTION.md`, `docs/POLICY_PACKS.md`,
`docs/COMPATIBILITY.md`, `docs/LIMITATIONS.md`, `docs/KERNEL_ACCELERATION.md`,
`docs/NIX_ENVIRONMENT.md`, `docs/BENCHMARKS.md`, `docs/ARCHITECTURE.md` and
`docs/PROGRESS.md`.

## Known limitations (summary)

- Not Android as a whole: no Binder, framework/Build.VERSION Java APIs,
  permission controller, APK lifecycle, UI/graphics, or Android FUSE storage.
- Fast/hybrid profiles model selected Android behavior; only the microVM and
  a real device provide kernel-enforced SELinux. `--selinux simulated` is
  explicitly a simulation.
- Seccomp packs target Android 13 / API 33 / targetSdk 28 Bionic semantics;
  the 8 allowlisted "graceful" syscalls depend on the guest kernel. Secondary
  32-bit ABI deltas are not device-measured. Vendor-specific seccomp policies
  are not modeled.
- MicroVM: x86_64/aarch64 images; no RAM snapshot/persistent session (optional
  qcow2 overlay is the persistence mechanism); non-TTY stdio is file-based and
  completes before output is returned; aarch64 is CI TCG-functional.
- Host policy controls user namespaces, Landlock, KVM and BPF LSM; missing
  capabilities are reported and high-fidelity requests fail closed.
- One physical Android reference device is evidence, not a universal claim for
  all vendors, kernels or Android releases.

## Validation and development

```bash
bash tests/test_android_compat.sh          # compat engine + differential + offline regressions
bash tests/test_selinux_context.sh         # TRCX/TRDC/libsepol cross-check
bash tests/test_microvm_exec.sh            # microVM exec/PTY/overlay/seccomp (with MICROVM_IMAGE)
python3 tests/android_compat/run_differential.py --out diff.json
python3 tests/android_compat/corpus.py --out corpus.json   # add --device-tx for authorized TX device
python3 tests/bench_compat.py --reps 15
./termux compatibility report
```

CI workflows cover compatibility/policy packs (x86_64 + aarch64), architecture
matrix (x86_64/aarch64/armv7/i686), microVM x86_64 + aarch64, and Termux Nix
(proot and microVM). Releases follow the repository's existing
`proot-<version>-<revision>` scheme and include downloadable, verified assets.

License: GPL-3.0-or-later for new components (consistent with the termux-packages
fork); the embedded PRoot remains GPL-2.0. See `../LICENSE.md`.
