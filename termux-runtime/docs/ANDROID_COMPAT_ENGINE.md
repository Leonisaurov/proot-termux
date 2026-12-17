# Android Compatibility Engine

This document describes the compatibility engine added to Termux Runtime. It
is deliberately independent from the execution backend: profiles and policy
packs are shared data, enforcement is backend-specific, and every reported
capability carries an honest classification.

## Layers

1. **Representation** (`policies/seccomp/manifest.json`,
   `policies/selinux/*/manifest.json`): versioned packs with Android release,
   API level, target SDK, architecture/ABI, Bionic source commit, Linux UAPI
   commit, hashes, provenance and limitations.
2. **Analysis** (`scripts/build-seccomp-policy-pack.py`,
   `scripts/termux_policy.py`): offline generation of classic-BPF filters from
   pinned AOSP Bionic allow/block lists and Linux syscall tables; hash/structure
   validation of packs.
3. **Evaluation** (`src/termux-selinux.c`): userspace access-vector and context
   evaluation over a compiled binary SELinux policy using libsepol.
4. **Enforcement**:
   - `src/termux-seccomp-load.h` / `src/termux-seccomp.c`: loads a precompiled
     `.bpf` pack and installs it with `PR_SET_NO_NEW_PRIVS` +
     `PR_SET_SECCOMP`. No policy is compiled at startup.
   - `src/termux-exec-ns.c`: fast ns backend installs the seccomp filter after
     chroot and uid drop, immediately before `execve`; also supports minimal
     devices, read-only file binds and in-launcher Landlock write confinement.
   - PRoot hybrid: existing Android profile switches to PRoot's seccomp fast
     path when the host itself has no seccomp filter (`Seccomp: 0`), while
     retaining all extension syscalls in PRoot's filter.
5. **Simulation**: `--selinux simulated` on the fast backend adds a
   seccomp `SECCOMP_RET_ERRNO(EACCES)` rule for `link`/`linkat` to model the
   measured `untrusted_app` hardlink denial. It is a global approximation, not
   label-aware SELinux; the CLI and JSON output call it simulated.
6. **Backend selection and diagnostics**: `termux doctor --json`,
   `termux policy info/validate/eval`, `termux compatibility report`, and the
   per-run `android-compat:` stderr line. Explicitly requested higher fidelity
   never silently degrades.
7. **Differential validation** (`tests/android_compat/`): one raw-syscall
   probe and reference semantics shared across host, seccomp host, fast ns,
   fast ns + simulated SELinux, and hybrid PRoot (with hooks for external
   devices/emulators).

## Seccomp profiles

Profiles currently shipped (8 BPF packs):

| Profile family | Android | API | targetSdk | Arch | Notes |
|---|---|---|---|---|---|
| `android13-app-target28-<arch>` | 13 | 33 | 28 | x86_64/i686, aarch64/arm | faithful AOSP Bionic allowlist; allowlisted syscalls reach the guest kernel |
| `android13-app-target28-<arch>-simulated-selinux` | 13 | 33 | 28 | same | AOSP-policy-derived `link`/`linkat` -> `EACCES` (global approximation) |
| `android13-app-target28-<arch>-kernel419` | 13 | 33 | 28 | same | emulates Linux 4.19 gaps: `close_range`/`pidfd_open` -> `ENOSYS` |
| `android13-app-target28-<arch>-kernel419-simulated-selinux` | 13 | 33 | 28 | same | kernel419 gaps + hardlink denial |

The filter is a compact balanced decision tree (~500–630 BPF instructions)
with two AUDIT_ARCH sections. Syscalls not allowed by the AOSP policy return
`SECCOMP_RET_TRAP` (SIGSYS). The 12 measured lethal syscalls are verified to
be outside the AOSP allowlist; the 8 "graceful" syscalls (`close_range`,
`statx`, `memfd_create`, `copy_file_range`, `membarrier`, `capget`,
`renameat2`, `pidfd_open`) are **allowlisted** by AOSP Bionic
(`SECCOMP_ALLOWLIST_COMMON.TXT` / `SYSCALLS.TXT`), so the faithful profile
lets the kernel decide. On the reference Linux 4.19 device those return
ENOSYS/success depending on kernel version (`close_range`/`pidfd_open` are
absent from 4.19 and return ENOSYS); the `-kernel419` variant reproduces
those kernel gaps explicitly while `--android-kernel host` keeps host-kernel
semantics (e.g., `close_range` succeeds on Linux 7.3).

## SELinux evaluator

`termux-selinux` reads a compiled kernel-format SELinux policy with libsepol
and evaluates access vectors, MLS/MCS constraints, context validity, effective
permission lists, and userspace context transitions (`type_transition`/MLS
rules via `sepol_transition_sid`). It never touches `/sys/fs/selinux`, never
changes host policy, does not execute transitions, and does not label files.
The fixture policy under `tests/selinux/` is synthetic test data, not AOSP
policy.

Authentic AOSP Android 13 and Android 14 policy packs are now built from
pinned sources by `scripts/build-aosp-selinux-pack.py` (see `POLICY_PACKS.md`):
`aosp-android13-plat-vendor-ts28` and `aosp-android14-plat-vendor-ts28` ship
`plat_sepolicy.policy` (platform) and `plat_vendor_sepolicy.policy` (platform
+ AOSP generic vendor rules), policy version 30, MLS/MCS, with contexts
derived from AOSP `seapp_contexts` / `file_contexts` and decisions evaluated
for `untrusted_app_27` (targetSdk 28) and newer target SDK domains (Android 14
adds `untrusted_app_32` at targetSdk 32 and `untrusted_app` at 34). All evaluator output carries
`"classification":"simulated"` and `"engine":"libsepol"`; the fast backend
consumes the pack's `backend-plan.env` (AOSP-policy-derived hardlink denial +
targetSdk 28 execute allowance) and reports the pack id/hash in its
`android-compat:` line.

## CLI

```bash
# existing default ns backend stays fast
termux run -- uname -a

# fast Android profile: ns backend + seccomp pack + app uid 10001 +
# minimal devices + filesystem isolation + read-only getprop
termux run --profile android --fidelity fast -- bash -c 'id -u; getprop ro.build.version.sdk'

# simulated SELinux hardlink denial driven by the AOSP policy backend plan
termux run --profile android --fidelity fast --selinux simulated -- bash -c 'ln a b'

# reproduce Linux 4.19 kernel gaps explicitly (close_range/pidfd_open ENOSYS)
termux run --profile android --fidelity fast --android-kernel 4.19 -- uname -m

# minimal QEMU microVM image smoke test (real SELinux enforcing, no GUI)
termux microvm status
termux microvm test --image /path/to/image --mode auto

# existing default for --profile android remains the PRoot hybrid profile
termux run --profile android -- getprop ro.build.version.sdk

# diagnostics and policy tools
termux doctor --json
termux compatibility report
termux policy info [--json]
termux policy validate
termux policy eval --policy tests/selinux/fixture.policy \
  --source u:r:untrusted_app_27:s0:c0.c3 \
  --target u:object_r:app_data_file:s0:c0.c3 --class file --perm read --perm link
```

`--selinux real` and `--fidelity microvm` fail closed today: the project does
not claim enforcing SELinux without a real SELinux-enforcing backend.

## Fidelity matrix (verified vs pending)

| Capability | Status | Evidence |
|---|---|---|
| Native Bionic execution (ns) | verified | existing matrix + local runs |
| Seccomp app profile (x86_64, host + guest) | verified | 23/24 PASS + 1 UNSUPPORTED (selinux-only) in differential; M11 tests |
| Seccomp profile (aarch64) | built + validated structurally | not executed locally (x86_64 host); CI arm64 job runs host-seccomp |
| Device-measured lethal syscalls -> SIGSYS | verified | host-seccomp + ns-fast + probe subprocess |
| Device graceful syscalls -> ENOSYS | verified for close_range, approximated for the rest | reference JSON confidence fields |
| Simulated hardlink denial -> EACCES | verified | ns-fast-selinux-sim passes 24/24 |
| SELinux policy evaluator (libsepol) | verified on fixture | 14/14 tests, simulated classification |
| Real AOSP policy packs | verified in CI (`aosp-selinux-pack` job) | AOSP 13 (targetSdk 28/29/30/32) and AOSP 14 (28/29/30/32/34), evaluator reproduces manifest decisions |
| Real SELinux enforcing | verified in CI (`49951531145`, TCG HOST_LIMITATION) and locally with KVM (~936 ms boot, ~127 MB RSS) | independent Linux 6.6 kernel + AOSP policy, `enforce=1`, kernel denies `link()` with EACCES in `untrusted_app_27` |
| ns backend Landlock write confinement | verified locally | rootfs/storage writes + read-only storage denial |
| PRoot hybrid seccomp fast path | verified locally + CI | `Seccomp: 0` host, ~22 ms vs ~30 ms startup, extension emulation intact |
| Kernel BPF LSM acceleration | controlled probe: HOST_LIMITATION | `bpf_lsm` listed, `unprivileged_bpf_disabled=2`, `BPF_PROG_LOAD` EPERM (also in userns) |
| MicroVM arbitrary command backend | still pending | first image verifies boot+enforcing; `--fidelity microvm` still fails closed, `termux microvm test` verifies image |
