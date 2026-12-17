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

Profiles currently shipped:

| Profile | Android | API | targetSdk | Arch | Notes |
|---|---|---|---|---|---|
| `android13-app-target28-x86_64` | 13 | 33 | 28 | x86_64 (+i686 secondary) | AOSP Bionic allowlist + device-measured deltas |
| `android13-app-target28-x86_64-simulated-selinux` | 13 | 33 | 28 | x86_64 (+i686) | adds hardlink EACCES approximation |
| `android13-app-target28-aarch64` | 13 | 33 | 28 | aarch64 (+arm secondary) | same, for arm64 hosts |
| `android13-app-target28-aarch64-simulated-selinux` | 13 | 33 | 28 | aarch64 (+arm) | adds hardlink EACCES approximation |

The filter is a compact balanced decision tree (~530–650 BPF instructions)
with two AUDIT_ARCH sections. Syscalls not allowed by the policy return
`SECCOMP_RET_TRAP` (SIGSYS). Device-measured lethal syscalls explicitly trap;
device graceful syscalls return `ENOSYS` (exact errno for all but
`close_range` is approximated; see `PROGRESS.md` and the reference JSON).

## SELinux evaluator

`termux-selinux` reads a compiled kernel-format SELinux policy with libsepol
and evaluates access vectors, MLS/MCS constraints, context validity, effective
permission lists, and userspace context transitions (`type_transition`/MLS
rules via `sepol_transition_sid`). It never touches `/sys/fs/selinux`, never
changes host policy, does not execute transitions, and does not label files.
The fixture policy under `tests/selinux/` is synthetic test data, not AOSP
policy.

Real AOSP policy packs are not yet shipped: constructing them requires
building platform + vendor policy with pinned AOSP sources in CI. The pack
format and validator support adding them without changing the evaluator or
CLI. All evaluator output carries `"classification":"simulated"` and
`"engine":"libsepol"`.

## CLI

```bash
# existing default ns backend stays fast
termux run -- uname -a

# fast Android profile: ns backend + seccomp pack + app uid 10001 +
# minimal devices + filesystem isolation + read-only getprop
termux run --profile android --fidelity fast -- bash -c 'id -u; getprop ro.build.version.sdk'

# simulated SELinux hardlink denial (reported as simulation, never enforcing)
termux run --profile android --fidelity fast --selinux simulated -- bash -c 'ln a b'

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
| Real AOSP policy pack | pending | needs CI policy compile (format ready) |
| Real SELinux enforcing | not implemented | requires optional microVM backend |
| ns backend Landlock write confinement | verified locally | rootfs/storage writes + read-only storage denial |
| PRoot hybrid seccomp fast path | verified locally | `Seccomp: 0` host, ~22 ms vs ~30 ms startup, extension emulation intact |
| Kernel BPF LSM acceleration | investigated, not viable unprivileged | see `KERNEL_ACCELERATION.md` |
| MicroVM backend | designed only, fails closed | see `KERNEL_ACCELERATION.md` |
